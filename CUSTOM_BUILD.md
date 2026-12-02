# Custom Electron v22.3.27 Build

Based on upstream Electron `v22.3.27` (Chromium `108.0.5359.215`, Node `v16.17.1`).

## Included Customizations

1. **HEVC (H.265) Software Decoding & Profile Unlock**
   - `patches/ffmpeg/add_hevc_ffmpeg_decoder_parser.patch`: enables FFmpeg HEVC decoder & parser across Windows, Linux, and macOS builds.
   - `patches/chromium/remove_hevc_main_main10_profile_limit.patch`: unlocks HEVC Main/Main10 profile limits and registers HEVC as a built-in FFmpeg video codec.
2. **WebUI Mojo JS Module Path Fix**
   - `patches/chromium/fix_webui_module_path.patch`: restores relative module path imports in `mojom_js_generator.py`.
3. **Visual Studio 2026 & Newer Windows SDK Toolchain Support**
   - `patches/chromium/support_vs2026_toolchain.patch`: supports VS 2026 (`18.0` / VC145), newer Windows SDKs (`10.0.26100+`), relaxed MIDL diff checks, and optional debugger DLLs.
4. **Blink MediaStream Pause-Frame OOM & Detached `<video>` GC Fix**
   - `patches/chromium/fix_mediastream_pause_frame_oom.patch`: prevents pause-frame buffer retention / OOM and detached `<video>` MediaStream compositor leaks.
5. **Cross-Platform External Video Source API (GPU Texture Zero-Copy / Copy-on-Push + YUV)**
   - `shell/browser/external_video/electron_external_video.h` (also packaged into every release zip!)
   - `shell/browser/external_video/external_video_source.{h,cc}`
   - Exported C symbols from the Electron host process (`electron.exe` on Windows, `electron` on Linux, `Electron Framework` on macOS):
     - `electron_external_video_create`
     - `electron_external_video_push_frame`
     - `electron_external_video_push_gpu_frame` (Windows D3D11 shared texture legacy/NT handle, Linux DMA-BUF, macOS IOSurface)
     - `electron_external_video_destroy`
   - Supports dynamic lookup from native Node.js (`.node`) addons without linking `electron.lib` by defining `ELECTRON_EXTERNAL_VIDEO_ENABLE_LOADER` before `#include "electron_external_video.h"` and calling `electron_external_video_load_api(&api)`.

## Triggering GitHub Actions Build

```bash
gh workflow run build.yml --repo Wei1030/electron --ref custom-v22.3.27
```

Builds use `sccache` backed by GitHub Actions Cache and automatically continue in follow-up runs if a runner hits the 6-hour limit.
