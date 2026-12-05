# Optional HD video playback on macOS

The macOS application can play external MP4 replacements for VQA cinematics.
No videos, original game assets, trained models or external player are included.
Windows and Linux continue to use the existing VQA decoder; their menus do not
show the new Videos tab.

## Use

1. Build the macOS application with `sh app/build.sh` as usual.
2. Put replacement MP4s in a separate folder. Preserve the original basename:
   `LOGO.VQA` becomes `LOGO.mp4`, `INTRO2.VQA` becomes `INTRO2.mp4`.
3. Choose that folder from the macOS **Videos > Choose HD folder…** menu.
4. Enable **Settings > Videos > High quality videos**, or **Videos > Prefer HD videos**.

HD is off by default. Changes apply when the next movie starts. The selected
folder is checked first, followed by an MP4 beside the requested VQA. A missing
MP4, or one rejected when opening the native decoder, falls back to the original
VQA. A decoding error after playback starts ends playback with `MOV_ERROR`;
it does not restart the movie in original quality.

Preferences live in `hd-videos.json` inside the normal SDL application preference
directory (on macOS, Application Support/OpenCNC3D). Existing saves and application
identity are unchanged. The availability count counts MP4 filenames in the selected
folder; it does not prevalidate their codecs or guarantee coverage of every scene.

## Implementation and limits

AVFoundation streams packed RGBA frames and 22050 Hz mono signed 16-bit PCM into
the existing movie player. HD uses linear texture filtering and fits the drawable;
original VQA playback retains nearest-neighbour integer scaling. The DOS virtual
plate remains proportionate for letterboxed campaign footage.

The adapter accepts unrotated video with integer frame rates from 1 to 60 fps,
dimensions up to 4096 by 4096, and a duration up to one hour. Replacements should
preserve the source frame rate, timing and aspect ratio. Variable-rate, rotated,
HDR and arbitrary user media are not supported workflows. This is a macOS-only
implementation, not a cross-platform video backend.

## Validation

The changed decoder and player compile as C, the adapter as Objective-C, and the
menu was syntax-checked both with and without `OPENCNC3D_MP4`. Decoder regression
checks cover HD LOGO (418 frames), INTRO2 (1934 frames), TBRINFO1 (2387 frames),
HD disabled, a missing replacement, and an invalid MP4 falling back to VQA.
The original local prototype additionally played LOGO through the SDL/OpenGL
player with 418 frames presented and zero dropped. The cleaned contribution has
not undergone a complete campaign playthrough or a packaged universal-app build.

The asset-free regression harness is `tests/hdvideo_scan.c`. Compile it together
with `vqaplay.c` (with `OPENCNC3D_MP4`), `hdvideo_macos.m`, SDL2, AVFoundation,
CoreMedia, CoreVideo, CoreGraphics, AppKit and Foundation. Set
`HDVIDEO_TEST_PREF_DIR` to an isolated temporary directory containing
`hd-videos.json`, then run:

```
hdvideo_scan /path/to/LOGO.VQA 1 418 1
```

Arguments are the VQA path, expected RGBA flag, expected decoded frame count and
HD preference. The harness must be linked only into tests: it replaces
`SDL_GetPrefPath` to isolate test settings. Supply your own test media separately.
