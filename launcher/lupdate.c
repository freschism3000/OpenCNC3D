/*
 * lupdate.c -- see lupdate.h.
 *
 * THE SITE IS THE SOURCE OF TRUTH, and it already was before this file existed.
 * opencnc3d.com's Builds section is drawn from three routes, and the launcher
 * reads exactly the same three:
 *
 *   GET /api/builds       the newest release: its tag, and every asset with an
 *                         id, a size, a platform (macos|windows) and a kind
 *                         (full|binaries)
 *   GET /api/changelog    the changelog, entry by entry, bodies in markdown
 *   GET /api/download?asset=<id>
 *                         a 302 to a short-lived signed GitHub asset URL
 *
 * So there is no second place to publish to and no key to ship. The repo is
 * private and its release assets are not public, but the site proxies them, which
 * means the launcher and the website cannot disagree about what the newest build
 * is: they are reading one answer. Putting a build on the site puts it in every
 * launcher, and there is no third step to forget.
 *
 * WHAT THE SITE DOES NOT SAY, and what this does about it. /api/builds gives a
 * size per asset, no checksum, and nothing about whether the DATA changed between
 * two builds. Both matter:
 *
 *   - Without a checksum, a truncated or proxy-mangled download can only be
 *     caught by its length. That catches the common failure and nothing subtle.
 *   - Without a data fingerprint the launcher cannot prove the small binary-only
 *     package is enough, so every update becomes the full 500 MB one.
 *
 * Both are answered by ONE SMALL FILE published as an ordinary release asset
 * beside the zips (`OpenCNC3D-vX.Y.Z-manifest.txt`, written by
 * tools/launcher/make-manifest.sh). The launcher looks for it in the asset list
 * and, finding it, gets a SHA-256 for every zip and the data fingerprint for this
 * platform. Not finding it, it falls back to the full package checked by length,
 * which is correct and merely larger. That fallback is why none of this needs a
 * change to the website.
 */

#include "lupdate.h"
#include "lcfg.h"
#include "ljson.h"
#include "lnet.h"
#include "lpath.h"
#include "lzip.h"
#include "lmodule.h"

#include <SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <windows.h>
#define LU_PLATFORM "windows"
#else
#include <unistd.h>
#define LU_PLATFORM "macos"
#endif

/* The site, unless a build was pointed somewhere else. A staging deployment, a
 * local `next dev`, or the selftest's fake site are the only reasons to;
 * tools/launcher/make-config.sh is where that is set. */
#define LU_SITE (LCFG_BASE[0] ? LCFG_BASE : "https://opencnc3d.com")

#define LU_API_CAP (4 * 1024 * 1024) /* /api/changelog is the big one */

typedef struct
{
    long long id;
    char name[256];
    long long size;
    char sha[80]; /* empty unless the release published a manifest asset */
} LU_Asset;

struct LU_State
{
    SDL_mutex *lock;
    SDL_Thread *worker;

    char dir[1024];
    char installed[64];
    char installed_data[80];

    /* Written by the worker under the lock, read by the UI thread. */
    LU_Phase phase;
    int progress; /* thousandths, -1 unknown */
    char status[256];
    char latest[64];
    char latest_data[80];
    LU_Asset full, bins, manifest;
    char *notes;
    int notes_dirty;
    int cancel;

    /* The install lock (lz_lock). Taken by lu_create when it can be, and asked
     * for again by an update when it could not. */
    LZ_Lock lk;
    int locked;

    /* lu_create_fresh: the first install into this folder (see lupdate.h). */
    int fresh;
    long long dl_done, dl_total; /* bytes of the package, for a size readout */
    int unreachable;             /* the last check never reached the site     */

    /* lu_want: the one build this state may install, "" for the newest. */
    char want[64];
};

/* ------------------------------------------------------------------------ *
 * The little accessors. Every one takes the lock, because the whole point of
 * the worker is that the UI thread never waits on the network.
 * ------------------------------------------------------------------------ */

static void lu_set(LU_State *u, LU_Phase phase, const char *status)
{
    SDL_LockMutex(u->lock);
    u->phase = phase;
    if (status)
        snprintf(u->status, sizeof u->status, "%s", status);
    SDL_UnlockMutex(u->lock);
    /* a failure reaches the log too: the status line is gone with the window */
    if (phase == LU_FAILED)
        fprintf(stderr, "LAUNCHER|update|failed|%s\n", status ? status : "");
}

LU_Phase lu_phase(const LU_State *u)
{
    LU_Phase p;
    if (!u)
        return LU_NOTCONFIGURED;
    SDL_LockMutex(u->lock);
    p = u->phase;
    SDL_UnlockMutex(u->lock);
    return p;
}

int lu_progress(const LU_State *u)
{
    int p;
    if (!u)
        return -1;
    SDL_LockMutex(u->lock);
    p = u->progress;
    SDL_UnlockMutex(u->lock);
    return p;
}

void lu_status(LU_State *u, char *buf, int len)
{
    if (!u) {
        snprintf(buf, (size_t)len, " ");
        return;
    }
    SDL_LockMutex(u->lock);
    snprintf(buf, (size_t)len, "%s", u->status);
    SDL_UnlockMutex(u->lock);
}

void lu_latest(LU_State *u, char *buf, int len)
{
    if (!u) {
        snprintf(buf, (size_t)len, "?");
        return;
    }
    SDL_LockMutex(u->lock);
    snprintf(buf, (size_t)len, "%s", u->latest[0] ? u->latest : "?");
    SDL_UnlockMutex(u->lock);
}

const char *lu_notes(LU_State *u)
{
    const char *n;
    if (!u)
        return NULL;
    SDL_LockMutex(u->lock);
    n = u->notes;
    SDL_UnlockMutex(u->lock);
    return n;
}

int lu_notes_changed(LU_State *u)
{
    int d;
    if (!u)
        return 0;
    SDL_LockMutex(u->lock);
    d = u->notes_dirty;
    u->notes_dirty = 0;
    SDL_UnlockMutex(u->lock);
    return d;
}

const char *lu_host_summary(void)
{
    return LU_SITE;
}

void lu_bytes(LU_State *u, long long *done, long long *total)
{
    if (!u) {
        *done = 0;
        *total = -1;
        return;
    }
    SDL_LockMutex(u->lock);
    *done = u->dl_done;
    *total = u->dl_total;
    SDL_UnlockMutex(u->lock);
}

void lu_download_name(LU_State *u, char *buf, int len)
{
    if (!u) {
        snprintf(buf, (size_t)len, "%s", "");
        return;
    }
    SDL_LockMutex(u->lock);
    snprintf(buf, (size_t)len, "%s", u->full.name);
    SDL_UnlockMutex(u->lock);
}

int lu_unreachable(LU_State *u)
{
    int r;
    if (!u)
        return 0;
    SDL_LockMutex(u->lock);
    r = u->unreachable;
    SDL_UnlockMutex(u->lock);
    return r;
}

void lu_cancel(LU_State *u)
{
    if (!u)
        return;
    SDL_LockMutex(u->lock);
    u->cancel = 1;
    SDL_UnlockMutex(u->lock);
}

/* ------------------------------------------------------------------------ *
 * Versions.
 *
 * "0.6.3" against "0.6.2". A build made off a release commit stamps itself
 * "0.6.2+3a1f2c-dirty" (tools/version.sh), so parsing stops at the first thing
 * that is not a digit or a dot and a dirty local build compares as its base
 * number rather than as garbage. The site's tags carry a leading v.
 * ------------------------------------------------------------------------ */

static void lu_parse_version(const char *s, int out[3])
{
    int i;
    out[0] = out[1] = out[2] = 0;
    if (!s)
        return;
    while (*s == 'v' || *s == 'V')
        s++;
    for (i = 0; i < 3 && *s; i++) {
        int n = 0, digits = 0;
        while (*s >= '0' && *s <= '9') {
            n = n * 10 + (*s - '0');
            s++;
            digits++;
        }
        if (!digits)
            break;
        out[i] = n;
        if (*s != '.')
            break;
        s++;
    }
}

/* >0 when `a` is newer than `b`. An installed version of "?" is older than
 * anything, which is the honest answer for a folder that predates the launcher:
 * it cannot prove it is current, so it is offered the update. */
static int lu_newer(const char *a, const char *b)
{
    int va[3], vb[3], i;
    if (!b || !*b || !strcmp(b, "?"))
        return 1;
    lu_parse_version(a, va);
    lu_parse_version(b, vb);
    for (i = 0; i < 3; i++)
        if (va[i] != vb[i])
            return va[i] - vb[i];
    return 0;
}

/* ------------------------------------------------------------------------ *
 * URLs.
 * ------------------------------------------------------------------------ */

static char *lu_api(const char *path, char *buf, int len)
{
    const char *base = LU_SITE;
    size_t n = strlen(base);
    while (n && base[n - 1] == '/')
        n--;
    snprintf(buf, (size_t)len, "%.*s%s", (int)n, base, path);
    return buf;
}

static char *lu_asset_url(long long id, char *buf, int len)
{
    char path[128];
    snprintf(path, sizeof path, "/api/download?asset=%lld", id);
    return lu_api(path, buf, len);
}

/* ------------------------------------------------------------------------ *
 * /api/builds
 * ------------------------------------------------------------------------ */

static void lu_take_asset(LU_Asset *a, const LJ_Value *item)
{
    const char *name = lj_str(item, "name");
    a->id = lj_num(item, "id", -1);
    a->size = lj_num(item, "size", -1);
    a->sha[0] = '\0';
    snprintf(a->name, sizeof a->name, "%s", name ? name : "");
}

static int lu_release_has_full(const LJ_Value *release, const char *platform)
{
    const LJ_Value *item;
    const char *tag = lj_str(release, "tag");
    char expected[256];
    if (!tag || !*tag)
        return 0;
    snprintf(expected, sizeof expected, "OpenCNC3D-%s-v%s.zip", platform,
             tag[0] == 'v' ? tag + 1 : tag);
    for (item = lj_first(lj_get(release, "assets")); item; item = lj_next(item)) {
        const char *name = lj_str(item, "name");
        if (name && !strcmp(name, expected) && lj_num(item, "id", -1) > 0)
            return 1;
    }
    return 0;
}

/* The approved feed can lead with a preview for only one platform. Choose from
 * that same feed, using the exact full-ZIP identity rather than its classifier. */
static const LJ_Value *lu_platform_release(const LJ_Value *root, const char *platform)
{
    const LJ_Value *item, *best = lj_get(root, "latest");
    if (!lu_release_has_full(best, platform))
        best = NULL;
    for (item = lj_first(lj_get(root, "releases")); item; item = lj_next(item)) {
        if (lu_release_has_full(item, platform) &&
            (!best || lu_newer(lj_str(item, "tag"), lj_str(best, "tag")) > 0))
            best = item;
    }
    return best;
}

static int lu_read_builds(LU_State *u, const char *json, const char *platform, char *err, int errlen)
{
    LJ_Value *root;
    const LJ_Value *latest, *assets, *item;
    const char *tag;
    char jerr[256];
    char full_name[256], bins_name[256], legacy_bins_name[256], manifest_name[256];
    int found_full;

    root = lj_parse(json, jerr, sizeof jerr);
    if (!root) {
        snprintf(err, (size_t)errlen, "the site's build list could not be read: %.180s", jerr);
        return 0;
    }
    if (!lj_bool(root, "ok", 1)) {
        snprintf(err, (size_t)errlen, "opencnc3d.com reported a problem with its builds");
        lj_free(root);
        return 0;
    }
    latest = lu_platform_release(root, platform);
    if (!latest)
        latest = lj_get(root, "latest");
    /* A PINNED BUILD IS TAKEN FROM THE LIST, never from `latest`. Setup of one version
     * installs that version: handed the newest instead, a setup cut before the site lists
     * it would install an OLDER game than itself, and one cut after a newer release would
     * install a game its own launcher was never built against. */
    if (u->want[0]) {
        const LJ_Value *rel;
        latest = NULL;
        for (rel = lj_first(lj_get(root, "releases")); rel; rel = lj_next(rel)) {
            const char *t = lj_str(rel, "tag");
            if (t && !strcmp(t[0] == 'v' ? t + 1 : t, u->want)) {
                latest = rel;
                break;
            }
        }
        if (!latest) {
            snprintf(err, (size_t)errlen,
                     "opencnc3d.com does not list v%s yet, so it cannot be installed; "
                     "try again later", u->want);
            lj_free(root);
            return 0;
        }
    }
    tag = lj_str(latest, "tag");
    if (!tag || !*tag) {
        /* An empty build list is a real state on a fresh deployment, and it is
         * not an error the player can act on. Said as itself. */
        snprintf(err, (size_t)errlen, "opencnc3d.com is not listing any build yet");
        lj_free(root);
        return 0;
    }

    SDL_LockMutex(u->lock);
    snprintf(u->latest, sizeof u->latest, "%s", tag[0] == 'v' ? tag + 1 : tag);
    memset(&u->full, 0, sizeof u->full);
    memset(&u->bins, 0, sizeof u->bins);
    memset(&u->manifest, 0, sizeof u->manifest);
    u->full.id = u->bins.id = u->manifest.id = -1;
    u->latest_data[0] = '\0';
    snprintf(full_name, sizeof full_name, "OpenCNC3D-%s-v%s.zip", platform, u->latest);
    snprintf(bins_name, sizeof bins_name, "OpenCNC3DBinaries-%s-v%s.zip", platform, u->latest);
    snprintf(legacy_bins_name, sizeof legacy_bins_name, "OpenCNC3D-%s-v%s-bins.zip", platform, u->latest);
    snprintf(manifest_name, sizeof manifest_name, "OpenCNC3D-v%s-manifest.txt", u->latest);

    assets = lj_get(latest, "assets");
    for (item = lj_first(assets); item; item = lj_next(item)) {
        const char *name = lj_str(item, "name");

        /* Independently installed modules are not whole-install updates. The
         * website's older classifier may call their platform ZIP a full build;
         * never let its ordering replace Dawn's update with an RA module. */
        if (name && (strstr(name, "-module-") || strstr(name, "-modules.") ||
                     !strncmp(name, "RA3D", 4)))
            continue;

        /* Match this release's exact whole-install manifest; module catalogs
         * and other text assets can never replace its checksums. */
        if (name && !strcmp(name, manifest_name)) {
            lu_take_asset(&u->manifest, item);
            continue;
        }
        if (!name)
            continue;
        /* The stable filename contract also protects old website classifiers:
         * a .pkg/.exe Complete installer is never an extractable full update,
         * and a new TD binary ZIP must remain a binary update even if the site
         * labels every platform ZIP "full". Prefer the new binary name when
         * a legacy compatibility alias is listed too. */
        if (!strcmp(name, full_name))
            lu_take_asset(&u->full, item);
        else if (!strcmp(name, bins_name) ||
                 (!strcmp(name, legacy_bins_name) && u->bins.id <= 0))
            lu_take_asset(&u->bins, item);
    }
    /* An ordinary check of a current/newer installation needs no download.
     * Pinned and fresh installs still require an actual matching full package. */
    found_full = u->full.id > 0 ||
                 (!u->fresh && !u->want[0] && lu_newer(u->latest, u->installed) <= 0);
    SDL_UnlockMutex(u->lock);

    lj_free(root);
    if (!found_full) {
        snprintf(err, (size_t)errlen,
                 "the build on the site has no %s package", platform);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------ *
 * The manifest asset: a SHA-256 per zip, and the data fingerprint per platform.
 * Optional, and its absence costs the small update and the checksum, nothing
 * else.
 * ------------------------------------------------------------------------ */

static void lu_read_manifest(LU_State *u, const char *text)
{
    char line[1024];
    const char *p = text;

    SDL_LockMutex(u->lock);
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        char key[64], name[256], size[64], sha[80];

        if (n >= sizeof line)
            n = sizeof line - 1;
        memcpy(line, p, n);
        line[n] = '\0';
        p = nl ? nl + 1 : p + strlen(p);
        if (!line[0] || line[0] == '#')
            continue;

        if (sscanf(line, "%63s %255s %63s %79s", key, name, size, sha) == 4
            && strlen(sha) == 64) {
            /* Matched by NAME, not by the manifest's own platform key: the asset
             * ids came from the site and the filenames are what the two lists
             * share. A manifest that named a file the site is not serving would
             * otherwise attach a hash to the wrong download. */
            if (u->full.name[0] && !strcmp(name, u->full.name))
                snprintf(u->full.sha, sizeof u->full.sha, "%s", sha);
            else if (u->bins.name[0] && !strcmp(name, u->bins.name))
                snprintf(u->bins.sha, sizeof u->bins.sha, "%s", sha);
            continue;
        }
        if (sscanf(line, "%63s %79s", key, sha) == 2
            && !strcmp(key, LU_PLATFORM "_data_id"))
            snprintf(u->latest_data, sizeof u->latest_data, "%s", sha);
    }
    SDL_UnlockMutex(u->lock);
}

/* ------------------------------------------------------------------------ *
 * /api/changelog -> the panel's text.
 *
 * Rendered back into the markdown lui_text_build already reads, rather than
 * teaching the panel a second format. The site hands over the pieces (title,
 * date, body); this puts the heading back on the front of each one, in the shape
 * docs/CHANGELOG.md uses, so the online panel and the offline one look identical.
 * ------------------------------------------------------------------------ */

static char *lu_read_changelog(const char *json, char *err, int errlen)
{
    LJ_Value *root;
    const LJ_Value *entries, *e;
    char *out;
    size_t cap = 64 * 1024, len = 0;
    char jerr[256];

    root = lj_parse(json, jerr, sizeof jerr);
    if (!root) {
        snprintf(err, (size_t)errlen, "the site's changelog could not be read: %.180s", jerr);
        return NULL;
    }
    out = (char *)malloc(cap);
    if (!out) {
        lj_free(root);
        snprintf(err, (size_t)errlen, "out of memory");
        return NULL;
    }
    out[0] = '\0';

    entries = lj_get(root, "entries");
    for (e = lj_first(entries); e; e = lj_next(e)) {
        const char *title = lj_str(e, "title");
        const char *date = lj_str(e, "date");
        const char *body = lj_str(e, "body");
        size_t need;

        if (!title)
            continue;
        need = strlen(title) + (date ? strlen(date) : 0) + (body ? strlen(body) : 0) + 16;
        if (len + need + 1 > cap) {
            char *grown;
            while (len + need + 1 > cap)
                cap *= 2;
            grown = (char *)realloc(out, cap);
            if (!grown) {
                free(out);
                lj_free(root);
                snprintf(err, (size_t)errlen, "out of memory");
                return NULL;
            }
            out = grown;
        }
        len += (size_t)snprintf(out + len, cap - len, "## %s%s%s%s\n\n%s\n\n", title,
                                date ? " (" : "", date ? date : "", date ? ")" : "",
                                body ? body : "");
    }
    lj_free(root);
    if (!len) {
        free(out);
        snprintf(err, (size_t)errlen, "the site's changelog is empty");
        return NULL;
    }
    return out;
}

/* ------------------------------------------------------------------------ *
 * opencnc3d-install.txt: what this folder holds. Written by the release packager and
 * rewritten by every update, as the update's own last step, so the next check has
 * something true to compare.
 * ------------------------------------------------------------------------ */

static void lu_trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' '))
        s[--n] = '\0';
}

static void lu_read_install(LU_State *u)
{
    char path[1200], line[512];
    FILE *f;
    snprintf(path, sizeof path, "%s/opencnc3d-install.txt", u->dir);
    f = fopen(path, "rb");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        lu_trim(line);
        if (!strncmp(line, "data_id ", 8)) {
            u->installed_data[0] = '\0';
            sscanf(line + 8, "%79s", u->installed_data);
        }
        /* Only a fresh install takes the version from here: lu_create's caller
         * passes the one it read itself. */
        if (u->fresh && !strncmp(line, "version ", 8) && line[8])
            snprintf(u->installed, sizeof u->installed, "%.60s", line + 8);
    }
    fclose(f);
}

/* The record an update leaves, as text. It is not written here: lz_extract writes
 * it as the last file of the update, inside the update's journal, so a kill or a
 * full disk while it is being written is undone with everything else instead of
 * leaving an empty record over a finished install. The caller holds u->lock. */
static void lu_install_record(const LU_State *u, char *out, size_t outlen)
{
    snprintf(out, outlen,
             "# written by the OpenCNC3D launcher after an update\nversion %s\ndata_id %s\n",
             u->latest, u->latest_data[0] ? u->latest_data : "unknown");
}

/* ------------------------------------------------------------------------ *
 * Unpacking over the install.
 *
 * The update zips carry every binary in the folder, and on Windows the launcher's
 * own .exe is in use by this very process (and, for a 32-bit launcher up to
 * v0.9.2, the SDL2.dll it loaded from the folder). A file in use cannot be opened
 * for writing. lz_extract treats both, and
 * every other file, the same way (the extractor's header in lzip.c has the
 * argument): an identical file is left alone, a changed one is renamed aside and
 * replaced, every step is journalled first, a failure puts every replaced file
 * back, and whatever could not be removed, or an update killed part way, is
 * finished by lz_settle when the launcher next starts.
 *
 * ONLY ONE LAUNCHER PER FOLDER RECOVERS OR UPDATES. The installer's finish page
 * starts one and a player can double-click a second; the second one's recovery
 * would put back or remove copies the first one's update still needs to undo
 * itself, and both would download into the same opencnc3d-update.zip. lu_own_install
 * takes lz_lock on the install and holds it until lu_destroy. A launcher that
 * cannot take it still checks for updates and still plays, but neither recovers
 * nor installs until the other one has gone.
 *
 * AND ONLY IN AN INSTALL. lz_lock refuses a folder with no install record, and
 * every step below that changes the disk (the recovery, the download, the
 * extraction) needs the lock it hands out, so a launcher started from a folder
 * that is not a game folder reads what it can and changes nothing.
 *
 * THIS FILE USED TO STEP ASIDE FOR ITS OWN .exe ONLY, and that is the defect the
 * general rule replaced: the launcher got out of its own way and then stopped on
 * the DLL it had loaded, with every entry before that one written and every
 * entry after it not. The special case had an earlier defect of its own, which
 * the extractor cannot repeat: it stepped aside unconditionally, so a zip that
 * carried no launcher left the folder with none and reported success. The
 * extractor only ever steps aside a file it is about to write.
 *
 * THE COMMIT MARKERS, which lz_extract writes after every other entry and never
 * from an extraction that failed. opencnc3d-install.txt is the file the launcher
 * reads the installed version from; BUILD-ID.txt is the one a person reads.
 * Either one written early, by a zip that happens to list it early, would let a
 * half-updated folder claim the new version. The zip's own opencnc3d-install.txt is
 * not used at all: the launcher's record, and the site's changelog as
 * CHANGELOG.txt, are handed to lz_extract as its final files, so a binary-only zip
 * that carries no record still gets one inside the journal.
 * ------------------------------------------------------------------------ */
static const char *const lu_markers[] = {"opencnc3d-install.txt", "BUILD-ID.txt", NULL};

/* Take the install lock if this launcher does not hold it yet, and on first
 * taking it finish whatever an earlier update left behind. Returns lz_lock's
 * answer: 1 held, 0 another process holds it, -1 it could not be taken, -2 the
 * folder is not an install and nothing was done to it. Called from lu_create and
 * from the worker, never from both at once: lu_start waits for the previous
 * worker, and lu_create runs before there is one. */
/* Where a fresh install's package arrives, kept between attempts so the next one
 * resumes it (the ending is lzip's LZ_PART, a name no update may carry).
 *
 * BESIDE IT, WHICH PACKAGE IT IS A PIECE OF: the asset's id, name and size, written
 * before the first byte arrives. A new build published between a Stop and a
 * Resume is a different file at a different address; resumed onto the old one's bytes it
 * would fail its checksum only once the whole of it had come down, gigabytes later. So a
 * part whose tag does not name the asset about to be fetched is thrown away and the
 * download starts again from its first byte. A part with no tag at all cannot prove
 * what it is, and is thrown away too. The tag ends in LZ_PART as well, so it is a name
 * no update carries and no package fingerprint counts. */
#define LU_FRESH_PART "opencnc3d-update.zip" LZ_PART
#define LU_FRESH_TAG "opencnc3d-update.id" LZ_PART

static int lu_own_install(LU_State *u)
{
    int rc;
    if (u->locked)
        return 1;
    /* THE FRESH INSTALL IS THE ONE STATE THAT LOCKS A FOLDER WITH NO RECORD (see
     * lupdate.h). Every other state goes through lz_lock, which refuses one. */
    rc = u->fresh ? lz_lock_new(u->dir, &u->lk) : lz_lock(u->dir, &u->lk);
    if (rc == 1) {
        char path[1300];
        u->locked = 1;
        lz_settle(&u->lk);
        /* A download or an install killed part way leaves the zip, up to 560 MB of
         * it, or the part of it that arrived, and with the lock held nothing else
         * can be writing either. The folder is the lock's, which only an install
         * gets. A fresh install keeps its own part file, which is how it resumes;
         * an ordinary start removes that too, since only a fresh install resumes
         * one. */
        snprintf(path, sizeof path, "%s/opencnc3d-update.zip", u->lk.dir);
        remove(path);
        snprintf(path, sizeof path, "%s/opencnc3d-update.zip.part", u->lk.dir);
        remove(path);
        /* A FRESH INSTALL'S PART IS KEPT BY EVERY START, this one included. Setup run
         * over an older install can stop part way and still leave a game to play, and a
         * player who starts that game's launcher before pressing Setup's Retry must not
         * cost the next attempt the gigabytes that already arrived. Its tag says which
         * package it is, so the next fresh install either resumes it or throws it away
         * (lu_part_claim), and any update that completes removes both
         * (lu_part_forget). */
    }
    return rc;
}

/* The tag a fresh install's part carries: see LU_FRESH_TAG. The site's asset id is
 * the release host's own, given to one upload and never to another, so with the name
 * and the size beside it nothing else is needed. The checksum is left out on purpose:
 * it comes from a separate small download that can fail on its own, and a tag that
 * changed with it would throw a good part away. */
static void lu_part_tag(const LU_Asset *a, char *out, size_t outlen)
{
    snprintf(out, outlen,
             "# the package opencnc3d-update.zip.ocpart is a piece of\n"
             "asset %lld\nname %s\nsize %lld\n",
             a->id, a->name, a->size);
}

/* Before any byte of `a` is fetched into the part: 1 with the part kept when its tag
 * names `a`, or with the part thrown away and a tag for `a` written in its place. 0 when
 * the tag cannot be written, and then nothing is downloaded, because bytes nobody can
 * vouch for are worse than none. */
static int lu_part_claim(LU_State *u, const LU_Asset *a, char *err, int errlen)
{
    char part[1300], tagp[1300], want[600], have[600];
    FILE *f;
    size_t n = 0;
    int tagged = 0;

    snprintf(part, sizeof part, "%s/" LU_FRESH_PART, u->lk.dir);
    snprintf(tagp, sizeof tagp, "%s/" LU_FRESH_TAG, u->lk.dir);
    lu_part_tag(a, want, sizeof want);
    have[0] = '\0';
    f = fopen(tagp, "rb");
    if (f) {
        n = fread(have, 1, sizeof have - 1, f);
        have[n] = '\0';
        fclose(f);
        tagged = 1;
    }
    if (tagged && !strcmp(have, want))
        return 1;
    remove(part);
    remove(tagp);
    f = fopen(tagp, "wb");
    if (!f || fputs(want, f) < 0 || fflush(f) != 0) {
        if (f)
            fclose(f);
        remove(tagp);
        snprintf(err, (size_t)errlen, "could not write in the game folder (%.300s)", u->dir);
        return 0;
    }
    if (fclose(f) != 0) {
        remove(tagp);
        snprintf(err, (size_t)errlen, "could not write in the game folder (%.300s)", u->dir);
        return 0;
    }
    return 1;
}

/* Once the folder holds the newest build, a fresh install's part and its tag have
 * nothing left to resume. */
static void lu_part_forget(LU_State *u)
{
    char path[1300];
    snprintf(path, sizeof path, "%s/" LU_FRESH_PART, u->lk.dir);
    remove(path);
    snprintf(path, sizeof path, "%s/" LU_FRESH_TAG, u->lk.dir);
    remove(path);
}

/* ------------------------------------------------------------------------ *
 * The worker.
 * ------------------------------------------------------------------------ */

static int lu_dl_progress(void *user, long long done, long long total)
{
    LU_State *u = (LU_State *)user;
    int cancel;
    SDL_LockMutex(u->lock);
    u->progress = (total > 0) ? (int)((done * 1000) / total) : -1;
    u->dl_done = done;
    u->dl_total = total;
    cancel = u->cancel;
    SDL_UnlockMutex(u->lock);
    return !cancel;
}

static int lu_zip_progress(void *user, int done, int total)
{
    LU_State *u = (LU_State *)user;
    int cancel;
    SDL_LockMutex(u->lock);
    u->progress = total > 0 ? (done * 1000) / total : -1;
    cancel = u->cancel;
    SDL_UnlockMutex(u->lock);
    return !cancel;
}

static int lu_do_check(LU_State *u, const char *platform, char *err, int errlen)
{
    char url[1400];
    char *text;

    lu_set(u, LU_CHECKING, "Asking opencnc3d.com for the newest build...");
    {
        int unreached = 0;
        text = ln_get_text_reach(lu_api("/api/builds", url, sizeof url), LCFG_KEY, LU_API_CAP,
                                 &unreached, err, errlen);
        SDL_LockMutex(u->lock);
        u->unreachable = !text && unreached;
        SDL_UnlockMutex(u->lock);
    }
    if (!text)
        return 0;
    {
        int ok = lu_read_builds(u, text, platform, err, errlen);
        free(text);
        if (!ok)
            return 0;
    }

    /* The manifest asset, when the release carries one. */
    if (u->manifest.id > 0) {
        char merr[256];
        char *m = ln_get_text(lu_asset_url(u->manifest.id, url, sizeof url), LCFG_KEY,
                              LU_API_CAP, merr, sizeof merr);
        if (m) {
            lu_read_manifest(u, m);
            free(m);
        }
    }

    /* Keep the local notes for an explicit private source build or an install
     * newer than the approved feed. Otherwise show what the public update offers.
     * A changelog that will not load is not a failed check; the version numbers
     * are the answer and the notes are the courtesy. */
    if (!lz_is_private_developer(u->dir) && lu_newer(u->installed, u->latest) <= 0) {
        char cerr[256];
        text = ln_get_text(lu_api("/api/changelog", url, sizeof url), LCFG_KEY,
                           LU_API_CAP, cerr, sizeof cerr);
        if (text) {
            char *notes = lu_read_changelog(text, cerr, sizeof cerr);
            free(text);
            if (notes) {
                SDL_LockMutex(u->lock);
                free(u->notes);
                u->notes = notes;
                u->notes_dirty = 1;
                SDL_UnlockMutex(u->lock);
            }
        }
    }
    return 1;
}

/* A FRESH INSTALL'S PACKAGE, RESUMED. The full package is gigabytes, and the web
 * installer that asks for it can be stopped, retried, or lose its network, so it is
 * fetched by Range into LU_FRESH_PART and kept between attempts. Each attempt asks
 * /api/download again, because the address it redirects to is signed and expires.
 * Three attempts, two and then eight seconds apart; a host that does not answer Range
 * at all on a fresh start is asked for the whole file the ordinary way instead.
 * Returns 1 with the package at `zip`. */
static int lu_fetch_resumable(LU_State *u, const LU_Asset *a, const char *zip, char *err,
                              int errlen)
{
    char url[1400], part[1300];
    int attempt, rc = LN_RANGE_BROKEN;

    snprintf(part, sizeof part, "%s/" LU_FRESH_PART, u->lk.dir);
    if (!lu_part_claim(u, a, err, errlen))
        return 0;
    for (attempt = 1; attempt <= 3; attempt++) {
        long status = 0;
        int wait;
        rc = ln_get_range(lu_asset_url(a->id, url, sizeof url), LCFG_KEY, part, 0, a->size, 30,
                          (volatile int *)&u->cancel, lu_dl_progress, u, &status, err, errlen);
        if (rc == LN_RANGE_OK)
            break;
        if (rc == LN_RANGE_CANCEL || rc == LN_RANGE_DISK)
            return 0;
        if (rc == LN_RANGE_NORANGE && ln_file_size(part) <= 0) {
            lu_part_forget(u);
            return ln_get_file(url, LCFG_KEY, zip, lu_dl_progress, u, err, errlen);
        }
        if (rc == LN_RANGE_NORANGE || (rc == LN_RANGE_HTTP && status < 500 && status != 408
                                       && status != 429))
            return 0;
        for (wait = 0; attempt < 3 && wait < (attempt == 1 ? 20 : 80); wait++) {
            int stop;
            SDL_LockMutex(u->lock);
            stop = u->cancel;
            SDL_UnlockMutex(u->lock);
            if (stop) {
                snprintf(err, (size_t)errlen, "cancelled");
                return 0;
            }
            SDL_Delay(100);
        }
    }
    if (rc != LN_RANGE_OK)
        return 0;
    remove(zip);
    if (rename(part, zip) != 0) {
        snprintf(err, (size_t)errlen, "could not put the download in place");
        return 0;
    }
    lu_part_forget(u); /* the part is the zip now; only its tag is left */
    return 1;
}

static int lu_do_apply(LU_State *u, char *err, int errlen)
{
    char url[1400], zip[1300], hex[80];
    LU_Asset *a;
    int strip, small;
    char msg[256];

    if (lz_is_private_developer(u->dir)) {
        snprintf(err, (size_t)errlen,
                 "This private source build is updated from its source checkout, not public game packages.");
        return 0;
    }

    /* The legacy full and binary archives both contain Dawn's executable and
     * brain. Applying either to an empty/RA-only folder would choose a game
     * the player never selected, even when an old TD data_id still matches.
     * Refuse before taking/settling a lock or touching a download name. Explicit
     * fresh TD installation and existing TD updates keep their original policy. */
    if (!u->fresh && !lmod_td_present(u->dir)) {
        snprintf(err, (size_t)errlen,
                 "Tiberian Dawn is not installed here. Upgrade the launcher with the newer "
                 "OpenCNC3D Installer; choose games in Add Game.");
        return 0;
    }

    /* Before a byte is downloaded into the folder: see lu_own_install. */
    switch (lu_own_install(u)) {
    case 1:
        break;
    case 0:
        snprintf(err, (size_t)errlen,
                 "another OpenCNC3D launcher is using this game folder. Close it and press "
                 "Update again.");
        return 0;
    case -2: {
        /* lz_is_install refused the folder: its record is missing, or what holds the
         * record's name is not a plain file. Asked only to say which. A fresh install
         * is refused only a folder that is a link or not a folder at all. */
        char rec[1300];
        struct stat st;
        if (u->fresh) {
            snprintf(err, (size_t)errlen,
                     "%.300s is not a folder the game can be installed into (it is missing, a "
                     "file, or a link to somewhere else)",
                     u->dir);
            return 0;
        }
        snprintf(rec, sizeof rec, "%s/opencnc3d-install.txt", u->dir);
        if (stat(rec, &st) == 0)
            snprintf(err, (size_t)errlen,
                     "opencnc3d-install.txt in this folder is not a plain file (it is a link or a "
                     "folder), so the folder is not updated. Download the game again to get a "
                     "folder that can be.");
        else
            snprintf(err, (size_t)errlen,
                     "this folder has no opencnc3d-install.txt, so it is not updated. Download the "
                     "game again to get a folder that can be.");
        return 0;
    }
    default:
        snprintf(err, (size_t)errlen, "could not lock the game folder for the update (%.300s)",
                 u->dir);
        return 0;
    }

    lu_read_install(u);

    /* The small update when the data provably matches, the whole package when it
     * does not or when the release published nothing to check it against. */
    SDL_LockMutex(u->lock);
    small = !u->fresh && u->bins.id > 0 && u->latest_data[0] && u->installed_data[0]
            && !strcmp(u->latest_data, u->installed_data);
    a = small ? &u->bins : &u->full;
    SDL_UnlockMutex(u->lock);

    snprintf(msg, sizeof msg, "Downloading %.180s (%lld MB)...", a->name,
             (a->size + 524288) / 1048576);
    SDL_LockMutex(u->lock);
    u->progress = 0;
    u->dl_done = 0;
    u->dl_total = a->size;
    SDL_UnlockMutex(u->lock);
    lu_set(u, LU_DOWNLOADING, msg);

    /* Into the locked install, and onto names removed first, so the download is
     * never written through whatever a link on either name points at. */
    snprintf(zip, sizeof zip, "%s/opencnc3d-update.zip.part", u->lk.dir);
    remove(zip);
    snprintf(zip, sizeof zip, "%s/opencnc3d-update.zip", u->lk.dir);
    remove(zip);
    if (u->fresh && a->size > 0) {
        if (!lu_fetch_resumable(u, a, zip, err, errlen))
            return 0;
    } else if (!ln_get_file(lu_asset_url(a->id, url, sizeof url), LCFG_KEY, zip, lu_dl_progress,
                            u, err, errlen)) {
        return 0;
    }

    lu_set(u, LU_APPLYING, "Checking the download...");
    SDL_LockMutex(u->lock);
    u->progress = -1;
    SDL_UnlockMutex(u->lock);

    if (a->sha[0]) {
        if (!lz_sha256_file(zip, hex, err, errlen)) {
            remove(zip);
            return 0;
        }
        if (strcmp(hex, a->sha) != 0) {
            /* Refuse, and say what it means. A hash mismatch is almost always an
             * interrupted or proxied download rather than an attack, and telling
             * a player to try again is more useful than telling them about
             * SHA-256. */
            snprintf(err, (size_t)errlen,
                     "the download did not arrive intact. Try Update again.");
            remove(zip);
            return 0;
        }
    } else if (a->size > 0) {
        /* NO CHECKSUM WAS PUBLISHED WITH THIS BUILD, so the length is all there
         * is. It catches a transfer that stopped early, which is the common
         * failure, and it catches nothing subtle. Better than nothing and worse
         * than a hash; the release only has to carry one small file to make it a
         * hash. See the header. */
        /* 64-bit on every platform: on Windows ftell returns a 32-bit `long` at
         * either program width and stops at 2 GiB, which a full package can pass. */
        long long got = ln_file_size(zip);
        if (got != a->size) {
            snprintf(err, (size_t)errlen,
                     "the download stopped early (%lld of %lld bytes). Try again.", got,
                     a->size);
            remove(zip);
            return 0;
        }
    }

    /* THE WRAPPER FOLDER IS READ OFF THE ARCHIVE, not assumed per kind. The full
     * packages wrap everything in OpenCNC3D-<platform>-vX.Y.Z/ on both platforms; the
     * binary-only zip is flat on macOS and wrapped on Windows. Assuming "the bins
     * zip is flat" unpacks a wrapped one into a subfolder named after the zip,
     * leaves the install's own binaries untouched, and reports success. */
    strip = lz_wrapped(zip);

    lu_set(u, LU_APPLYING, "Installing...");
    {
        /* The files the launcher itself writes, last, inside the journal: the
         * offline changelog, so the next start shows the notes for what is now
         * installed even with no network, and then the install record. The notes
         * are only ever replaced by a check, which runs on this same worker, so
         * the pointer stays good for the length of the extraction. */
        char record[256];
        LZ_File extra[3];
        int k = 0, ok;

        SDL_LockMutex(u->lock);
        lu_install_record(u, record, sizeof record);
        if (u->notes) {
            extra[k].name = "CHANGELOG.txt";
            extra[k].bytes = u->notes;
            extra[k].len = strlen(u->notes);
            k++;
        }
        SDL_UnlockMutex(u->lock);
        extra[k].name = "opencnc3d-install.txt";
        extra[k].bytes = record;
        extra[k].len = strlen(record);
        k++;
        extra[k].name = NULL;

        ok = lz_extract(&u->lk, zip, strip, lu_markers, extra, lu_zip_progress, u, err, errlen);
        remove(zip);
        if (!ok)
            return 0;
    }

    SDL_LockMutex(u->lock);
    snprintf(u->installed, sizeof u->installed, "%s", u->latest);
    SDL_UnlockMutex(u->lock);
    lu_part_forget(u);
    return 1;
}

static int lu_thread(void *user)
{
    LU_State *u = (LU_State *)user;
    char err[512];
    LU_Phase want;

    SDL_LockMutex(u->lock);
    want = u->phase;
    SDL_UnlockMutex(u->lock);

    err[0] = '\0';
    if (want == LU_CHECKING) {
        if (!lu_do_check(u, LU_PLATFORM, err, sizeof err)) {
            lu_set(u, LU_FAILED, err);
            return 0;
        }
        SDL_LockMutex(u->lock);
        {
            int newer = lu_newer(u->latest, u->installed);
            char line[256];
            if (newer > 0 && !u->fresh && !lmod_td_present(u->dir))
                snprintf(line, sizeof line, "v%s is available. Run OpenCNC3D Installer to upgrade the launcher.", u->latest);
            else if (newer > 0)
                snprintf(line, sizeof line, "v%s is available. Press Update.", u->latest);
            else
                snprintf(line, sizeof line, "This is the newest build.");
            u->phase = (newer > 0) ? LU_AVAILABLE : LU_UPTODATE;
            snprintf(u->status, sizeof u->status, "%s", line);
        }
        SDL_UnlockMutex(u->lock);
        return 0;
    }

    if (want == LU_DOWNLOADING) {
        if (!lu_do_apply(u, err, sizeof err)) {
            lu_set(u, LU_FAILED, err);
            return 0;
        }
        lu_set(u, LU_DONE, "Updated. Press Play.");
        return 0;
    }
    return 0;
}

static void lu_start(LU_State *u, LU_Phase phase, const char *status)
{
    LU_Phase now = lu_phase(u);
    if (now == LU_CHECKING || now == LU_DOWNLOADING || now == LU_APPLYING)
        return; /* one at a time; a second press is not a second download */
    if (u->worker) {
        SDL_WaitThread(u->worker, NULL);
        u->worker = NULL;
    }
    lu_set(u, phase, status);
    u->worker = SDL_CreateThread(lu_thread, "opencnc3d-update", u);
    if (!u->worker)
        lu_set(u, LU_FAILED, "could not start the update worker");
}

void lu_check(LU_State *u)
{
    if (!u)
        return;
#if defined(__linux__)
    /* The site publishes program zips for Windows and macOS only. Applying
       either one would replace this Linux build. Module packages are fetched
       on their own path and are not affected. */
    lu_set(u, LU_UPTODATE, "This Linux build is not updated from the site.");
    return;
#endif
    lu_start(u, LU_CHECKING, "Checking opencnc3d.com for a newer build...");
}

void lu_apply(LU_State *u)
{
    if (!u)
        return;
#if defined(__linux__)
    lu_set(u, LU_FAILED, "This Linux build is not updated from the site.");
    return;
#endif
    /* LU_DOWNLOADING is the worker's instruction as well as its report; the
     * thread reads the phase it was started in to know which job it has. */
    lu_start(u, LU_DOWNLOADING, "Starting the download...");
}

/* ------------------------------------------------------------------------ *
 * Life cycle.
 * ------------------------------------------------------------------------ */

LU_State *lu_create(const char *dir, const char *version)
{
    LU_State *u = (LU_State *)calloc(1, sizeof *u);
    if (!u)
        return NULL;
    u->lock = SDL_CreateMutex();
    u->progress = -1;
    u->full.id = u->bins.id = u->manifest.id = -1;
    snprintf(u->dir, sizeof u->dir, "%s", dir ? dir : ".");
    snprintf(u->installed, sizeof u->installed, "%s", version ? version : "?");
    /* The lock, and with it whatever the last update stepped aside and could not
     * remove at the time, because the launcher that ran it still had it loaded, or
     * left unfinished because it was killed. FIRST, before this or the caller reads
     * anything out of the folder: see lupdate.h. Not taking it is not an error
     * here: a launcher beside another one still checks and still plays. */
    lu_own_install(u);
    lu_read_install(u);

    /* There is always a site to ask, so LU_NOTCONFIGURED is no longer a state the
     * launcher can start in. The enum keeps the value because lu_phase returns it
     * for a NULL state, which is what a caller gets if the allocation failed. */
    u->phase = LU_IDLE;
    snprintf(u->status, sizeof u->status, " ");
    return u;
}

void lu_want(LU_State *u, const char *version)
{
    if (!u)
        return;
    SDL_LockMutex(u->lock);
    snprintf(u->want, sizeof u->want, "%s",
             version ? (version[0] == 'v' ? version + 1 : version) : "");
    SDL_UnlockMutex(u->lock);
}

LU_State *lu_create_fresh(const char *dir)
{
    LU_State *u = (LU_State *)calloc(1, sizeof *u);
    if (!u)
        return NULL;
    u->lock = SDL_CreateMutex();
    u->progress = -1;
    u->dl_total = -1;
    u->fresh = 1;
    u->full.id = u->bins.id = u->manifest.id = -1;
    snprintf(u->dir, sizeof u->dir, "%s", dir ? dir : ".");
    snprintf(u->installed, sizeof u->installed, "?");
    /* The lock first, as lu_create does, and then what the folder says it holds: a
     * folder reinstalled over may hold the newest build already. */
    lu_own_install(u);
    lu_read_install(u);
    u->phase = LU_IDLE;
    snprintf(u->status, sizeof u->status, " ");
    return u;
}

void lu_set_installed(LU_State *u, const char *version)
{
    if (!u)
        return;
    SDL_LockMutex(u->lock);
    snprintf(u->installed, sizeof u->installed, "%s", version && *version ? version : "?");
    SDL_UnlockMutex(u->lock);
}

void lu_destroy(LU_State *u)
{
    if (!u)
        return;
    SDL_LockMutex(u->lock);
    u->cancel = 1;
    SDL_UnlockMutex(u->lock);
    if (u->worker)
        SDL_WaitThread(u->worker, NULL);
    if (u->locked)
        lz_unlock(&u->lk); /* before the game starts, so it does not hold the folder */
    free(u->notes);
    SDL_DestroyMutex(u->lock);
    free(u);
}

long long lu_package_size(LU_State *u)
{
    long long n;
    if (!u)
        return -1;
    SDL_LockMutex(u->lock);
    n = u->full.id > 0 ? u->full.size : -1;
    SDL_UnlockMutex(u->lock);
    return n;
}

/* ------------------------------------------------------------------------ *
 * The menu art alone: see lupdate.h.
 *
 * Through the same pieces as an install: the site's build list, the binary-only
 * package's own checksum or length, and an extractor that writes one name through a
 * part file and renames it in only once it is whole. The folder is locked the way a
 * first install locks it, and only the one name that was empty changes in it.
 * ------------------------------------------------------------------------ */

int lu_fetch_pack(const char *dir, int (*cb)(void *user, long long done, long long total),
                  void *user, int *unreachable, char *err, int errlen)
{
    char path[1300], url[1400], hex[80];
    LU_State *u;
    LU_Asset a;
    int ok;

    if (unreachable)
        *unreachable = 0;
    snprintf(path, sizeof path, "%s/dosmenu.pack", dir ? dir : ".");
    if (ln_file_size(path) > 0)
        return 1;
    u = lu_create_fresh(dir);
    if (!u) {
        snprintf(err, (size_t)errlen, "out of memory");
        return 0;
    }
    if (!u->locked) {
        snprintf(err, (size_t)errlen,
                 "the game folder could not be locked; another OpenCNC3D launcher may be using it");
        lu_destroy(u);
        return 0;
    }
    /* The macOS binary zip is an application bundle and does not carry
       dosmenu.pack. The Windows binary zip is flat and does. Only that file
       is taken out of it. */
#if defined(__linux__)
    if (!lu_do_check(u, "windows", err, errlen)) {
#else
    if (!lu_do_check(u, LU_PLATFORM, err, errlen)) {
#endif
        if (unreachable)
            *unreachable = lu_unreachable(u);
        lu_destroy(u);
        return 0;
    }
    SDL_LockMutex(u->lock);
    a = u->bins;
    SDL_UnlockMutex(u->lock);
    if (a.id <= 0) {
        snprintf(err, (size_t)errlen,
                 "the newest build on the site has no small package to take the menu art from");
        lu_destroy(u);
        return 0;
    }

    snprintf(path, sizeof path, "%s/opencnc3d-update.zip", u->lk.dir);
    remove(path);
    ok = ln_get_file(lu_asset_url(a.id, url, sizeof url), LCFG_KEY, path, cb, user, err, errlen);
    if (ok && a.sha[0]) {
        ok = lz_sha256_file(path, hex, err, errlen);
        if (ok && strcmp(hex, a.sha) != 0) {
            snprintf(err, (size_t)errlen, "the menu art did not arrive intact. Try again.");
            ok = 0;
        }
    } else if (ok && a.size > 0 && ln_file_size(path) != a.size) {
        snprintf(err, (size_t)errlen, "the menu art's download stopped early. Try again.");
        ok = 0;
    }
    if (ok)
        ok = lz_extract_one(&u->lk, path, lz_wrapped(path), "dosmenu.pack", err, errlen);
    remove(path);
    lu_destroy(u);
    return ok;
}
