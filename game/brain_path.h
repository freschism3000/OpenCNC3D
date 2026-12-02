/* game/brain_path.h -- WHERE THE BRAIN IS, ANSWERED IN ONE PLACE.
 *
 * There used to be two answers to this question and they did not agree, which is a
 * whole class of bug rather than one bug. The renderer's answer (cnc_eyes.cpp) knew
 * about Windows, about the shipped layout where the library sits beside the
 * executable, and about SDL_GetBasePath. The LOBBY's answer (app/opencnc3d.cpp,
 * mp_brain_abi) knew none of those: it probed three hardcoded ".dylib" names with
 * fopen and gave up.
 *
 * WHAT THAT COST, and it is worth writing down because nothing in the code said it.
 * The lobby's probe reads OpenCNC3D_Event_ABI out of the brain and sends it in the HELLO;
 * the host refuses any joiner whose value differs (netmatch.c, reason 2, "order-wire
 * layout"). On Windows all three fopen candidates missed, so the probe returned 0 and
 * the joiner announced 0. Against a Mac host holding a real value that is a mismatch,
 * so a WINDOWS PLAYER COULD NOT JOIN A MAC HOST AT ALL, and was told it was an
 * engine-compatibility problem -- when the two brains are in fact identical, proven
 * over twenty thousand ticks. Windows against Windows was the mirror of it: both sides
 * 0, so they matched, and the check that exists to stop two different builds playing
 * together was switched off precisely where nobody could see it.
 *
 * So the list lives here now and both callers include it. A third caller cannot drift
 * from the other two, because there is nothing left to drift from.
 *
 * ORDER DEPENDS ON THE EXECUTABLE'S LAYOUT. A developer running app/ or game/ still
 * wants the freshly built brain/vanilla engine ahead of a staged copy. An installed
 * executable must instead use its own engine: a playable/ inside a checkout used to
 * pick ../brain/vanilla first and silently run an older engine after an update. Source
 * files beside the executable identify the developer layout; a sibling source tree
 * does not turn an installation into a developer binary. Both searches are anchored
 * to the executable rather than to an unrelated working directory.
 *
 * SDL_GetBasePath rather than the bare filename, because it answers "beside the
 * executable" even when the working directory is somewhere else -- which is what
 * happens when a build is started from a shortcut rather than from its own folder. The
 * bare name is tried too, for the case where the base path cannot be determined.
 *
 * The working-directory candidate is "./name", not the bare name. access() finds a
 * bare name in the current directory, but dlopen of a name with no slash searches
 * the linker path and not that directory, so a brain sitting next to the executable
 * was reported missing whenever the process was started from its own folder.
 */
#ifndef OPENCNC3D_BRAIN_PATH_H
#define OPENCNC3D_BRAIN_PATH_H

#include <SDL.h>
#include <stdio.h>
#include <unistd.h>

/* The platform's own name for the brain. Everything that is not an explicit --dylib is
   derived from this, so a shipped build never has to be told where its own brain is. */
#if defined(_WIN32)
#  define OPENCNC3D_BRAIN_LIB "TiberianDawn.dll"
#elif defined(__linux__)
#  define OPENCNC3D_BRAIN_LIB "TiberianDawn.so"
#else
#  define OPENCNC3D_BRAIN_LIB "TiberianDawn.dylib"
#endif

/* The brain lives in one place in the working tree, another in the installed
   share/OpenCNC3D tree, and a third beside the binary in a shipped build. Probe all of
   them rather than making the caller care.

   NEVER RETURNS NULL. With nothing found it names the platform's own library, so the
   error a player sees is about a file that could plausibly have existed rather than
   about "(none)". */
static int opencnc3d_brain_path(char* path, size_t capacity,
                               const char* base, const char* relative)
{
    const int n = snprintf(path, capacity, "%s%s", base, relative);
    return n >= 0 && (size_t)n < capacity && access(path, R_OK) == 0;
}

static const char* opencnc3d_find_brain(const char* explicitPath)
{
    static const char* candidates[] = {
        "../brain/lib/" OPENCNC3D_BRAIN_LIB,
        "../brain/vanilla/build-native/tiberiandawn/" OPENCNC3D_BRAIN_LIB,
        "./" OPENCNC3D_BRAIN_LIB,
        NULL
    };
    static char resolved[1024];
    int i;

    if (explicitPath && *explicitPath)
        return explicitPath;

    {
        char* base = SDL_GetBasePath();
        if (base) {
            /* Only app/ and game/ contain these source markers. In particular, do
               not use ../game as a marker: installed playable/ has that sibling
               in a developer checkout too. */
            const int developer =
                opencnc3d_brain_path(resolved, sizeof resolved, base, "opencnc3d.cpp") ||
                opencnc3d_brain_path(resolved, sizeof resolved, base, "cnc_eyes.cpp");
            if (developer) {
                for (i = 0; candidates[i]; i++) {
                    if (opencnc3d_brain_path(resolved, sizeof resolved, base, candidates[i])) {
                        SDL_free(base);
                        return resolved;
                    }
                }
            } else if (opencnc3d_brain_path(resolved, sizeof resolved, base,
                                           OPENCNC3D_BRAIN_LIB)) {
                SDL_free(base);
                return resolved;
            }
            SDL_free(base);
        }
    }

    /* Retain the historical fallback for tools without an executable base path,
       or installations missing their adjacent engine. An installed engine found
       above always wins over another checkout in the current working directory. */
    for (i = 0; candidates[i]; i++)
        if (access(candidates[i], R_OK) == 0)
            return candidates[i];

    return OPENCNC3D_BRAIN_LIB;
}

#if defined(__linux__)
/* Red Alert's library. Same order as Tiberian Dawn where it applies: the
   working directory, then beside the executable. A menu start whose working
   directory is the data folder still loads the library that was installed
   next to opencnc3d. The Windows module's ra3d/RedAlert.dll is not this file. */
static const char* opencnc3d_find_ra_brain(void)
{
    static const char* candidates[] = {
        "../brain/vanilla/build-native/redalert/RedAlert.so",
        "./RedAlert.so",
        NULL
    };
    static char beside[1024];
    int i;

    for (i = 0; candidates[i]; i++)
        if (access(candidates[i], R_OK) == 0)
            return candidates[i];

    {
        char* base = SDL_GetBasePath();
        if (base) {
            snprintf(beside, sizeof beside, "%sRedAlert.so", base);
            SDL_free(base);
            if (access(beside, R_OK) == 0)
                return beside;
        }
    }

    return "./RedAlert.so";
}
#endif

#endif /* OPENCNC3D_BRAIN_PATH_H */
