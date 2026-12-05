#ifndef HDVIDEO_MACOS_H
#define HDVIDEO_MACOS_H
/* Optional native decoder. Frames are packed RGBA; sound is 22050 Hz mono S16. */
typedef struct HDVideo HDVideo;
int hdvideo_prefer_hd(void);
void hdvideo_set_prefer_hd(int enabled);
int hdvideo_available_count(void);
int hdvideo_override_path(const char *vqa, char *path, int capacity);
HDVideo *hdvideo_open(const char *path, char *error, int capacity);
void hdvideo_close(HDVideo *video);
int hdvideo_width(HDVideo *video);
int hdvideo_height(HDVideo *video);
int hdvideo_frames(HDVideo *video);
int hdvideo_fps(HDVideo *video);
int hdvideo_next(HDVideo *video);
const unsigned char *hdvideo_pixels(HDVideo *video);
int hdvideo_audio_pending(HDVideo *video);
int hdvideo_take_audio(HDVideo *video, void *dst, int capacity);
#endif
