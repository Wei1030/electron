# Custom Electron v45.6.1 Build

Based on upstream Electron `v45.6.1` (Chromium `156.0.8078.129`, Node `v24.23.0`).

## Included Customizations

Zero Chromium/FFmpeg patches — only the cross-platform External Video Source API built into the Electron browser process:

- `shell/browser/external_video/electron_external_video.h` (also packaged into every release zip)
- `shell/browser/external_video/external_video_source.{h,cc}` (Chromium 156 `ClientSharedImage` + `MultiPlaneFormat` + `ExportedSharedImage` backend, with automatic `SharedMemoryVirtualDevice` fallback)
- Exported C symbols from the Electron host process (`electron.exe` on Windows, `electron` on Linux, `Electron Framework` on macOS):
  - `electron_external_video_create`
  - `electron_external_video_push_frame`
  - `electron_external_video_push_gpu_frame` (Windows D3D11 shared texture legacy/NT handle, Linux DMA-BUF, macOS IOSurface)
  - `electron_external_video_destroy`
- Virtual device naming: Chromium 156 requires `device_id` to start with `"virtual-chromium-"` and non-empty `label` to start with `"Virtual Chromium "`. Callers should pass prefixed names directly; if omitted, `ExternalVideoSource::Create` automatically prepends the required prefix.

## Triggering GitHub Actions Build

```bash
gh workflow run build.yml --repo Wei1030/electron --ref custom-v45.6.1
```

Builds use `sccache` backed by GitHub Actions Cache and automatically continue timed-out jobs up to 3 times (`MAX_RUNS=4`).
