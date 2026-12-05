/* Decode regression harness. Test assets are supplied separately, never committed. */
#include "vqaplay.h"
#include "hdvideo_macos.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>

/* Keep test preferences isolated from the real game. */
char *SDL_GetPrefPath(const char *org, const char *app)
{
    const char *dir = getenv("HDVIDEO_TEST_PREF_DIR");
    (void)org; (void)app;
    return dir ? SDL_strdup(dir) : NULL;
}
int main(int argc, char **argv)
{
    char error[256];
    unsigned char audio[32768];
    int frames = 0, result, bytes;
    long total = 0;
    VQ_Movie *movie;
    if (argc != 5 || !getenv("HDVIDEO_TEST_PREF_DIR")) return 64;
    hdvideo_set_prefer_hd(atoi(argv[4]));
    movie = vq_open(argv[1], error, sizeof error);
    if (!movie) { fprintf(stderr, "%s\n", error); return 1; }
    if (vq_is_rgba(movie) != atoi(argv[2])) return 2;
    while ((result = vq_next_frame(movie)) == 1) {
        ++frames;
        while ((bytes = vq_take_audio(movie, audio, sizeof audio)) > 0) total += bytes;
    }
    printf("rgba=%d frames=%d audio_bytes=%ld status=%d\n",
           vq_is_rgba(movie), frames, total, result);
    vq_close(movie);
    return result == 0 && frames == atoi(argv[3]) && total > 0 ? 0 : 3;
}
