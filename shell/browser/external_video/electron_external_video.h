// Copyright (c) 2026. All rights reserved.
//
// External video source API (custom extension for Electron, not part of upstream Electron).
//
// Lets the host application push decoded video frames into Chromium — either as
// CPU YUV 4:2:0 planes (YV12 / I420) or directly as OS-shared GPU surfaces
// (Windows D3D11 shared textures, Linux DMA-BUF fds, macOS IOSurfaces). Each
// source is registered as a virtual video capture device, so a page can show it
// with:
//
//   const d = (await navigator.mediaDevices.enumerateDevices())
//                 .find(x => x.kind === 'videoinput' && x.label === label);
//   video.srcObject = await navigator.mediaDevices.getUserMedia(
//       {video: {deviceId: {exact: d.deviceId}}, audio: false});
//
// Chromium 156+ requires virtual capture device IDs to start with
// "virtual-chromium-" and non-empty labels to start with "Virtual Chromium ".
// Pass prefixed values directly (recommended); if omitted, Electron prepends
// those prefixes automatically when registering the device.
//
// Rendering then goes through the regular <video> / compositor path, so all
// CSS (transform, object-fit, border-radius, filter, ...) applies.
//
// Usage notes:
// - Call only after Electron's browser process is ready (e.g. app 'ready'
//   event) and before app quit. Destroy every source before exiting.
// - All functions may be called from any thread.
// - The page must be allowed to use the camera: either pass the
//   "--enable-media-stream" command-line switch or implement
//   session.setPermissionRequestHandler().
// - The page must be a secure context (file:// or a scheme registered as
//   secure).
// - This is a live-stream path: the newest frame is shown as soon as it
//   arrives. Frames pushed faster than they can be delivered are dropped.

#ifndef ELECTRON_SHELL_BROWSER_EXTERNAL_VIDEO_ELECTRON_EXTERNAL_VIDEO_H_
#define ELECTRON_SHELL_BROWSER_EXTERNAL_VIDEO_ELECTRON_EXTERNAL_VIDEO_H_
#pragma once

#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
#if defined(ELECTRON_EXTERNAL_VIDEO_IMPLEMENTATION)
#define ELECTRON_EXTERNAL_VIDEO_EXPORT __declspec(dllexport)
#else
#define ELECTRON_EXTERNAL_VIDEO_EXPORT __declspec(dllimport)
#endif
#else
#define ELECTRON_EXTERNAL_VIDEO_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

///
/// Opaque handle to an external video source.
///
typedef struct _electron_external_video_t electron_external_video_t;

// ---------------------------------------------------------------------------
// Color description
// ---------------------------------------------------------------------------
//
// YUV numbers only become colors once you know how they were encoded. That is
// described by four independent parameters (see electron_external_video_color_t):
//
//   matrix     YUV <-> RGB conversion coefficients. Wrong value: slight hue
//              shift (reds/greens/skin tones).
//   range      Limited (Y 16..235) or full (Y 0..255). Wrong value: very
//              visible (washed-out grey, or crushed blacks / blown highlights).
//   primaries  Which red/green/blue the RGB values refer to (color gamut).
//              Wrong value: colors too dull or too saturated.
//   transfer   Brightness curve (gamma). Wrong value: brightness/contrast off.
//
// The numeric values of primaries / transfer / matrix are the code points of
// ITU-T H.273 (ISO/IEC 23091-2). They are the same numbers that are carried
// in the bitstream and exposed by most decoders, so they can usually be passed
// through unchanged:
//
//   H.264 / H.265 VUI (SPS):
//       colour_primaries          -> primaries
//       transfer_characteristics  -> transfer
//       matrix_coefficients       -> matrix
//       video_full_range_flag     -> range (0 -> LIMITED, 1 -> FULL)
//     If video_signal_type_present_flag or colour_description_present_flag is
//     0, the stream says nothing: use UNSPECIFIED (2) for the missing fields
//     (and range UNSPECIFIED if video_signal_type_present_flag is 0).
//   AV1 sequence header color_config: color_primaries, transfer_characteristics,
//     matrix_coefficients, color_range (0 -> LIMITED, 1 -> FULL).
//   FFmpeg: AVFrame::color_primaries, color_trc, colorspace, color_range. All
//     four use exactly the numbers below (AVColorRange: 0 unspecified,
//     1 MPEG = limited, 2 JPEG = full); cast directly. Note that the
//     "yuvj420p" pixel format also means full range.
//   Intel oneVPL / Media SDK (mfxExtVideoSignalInfo): ColourPrimaries,
//     TransferCharacteristics, MatrixCoefficients (H.273 numbers),
//     VideoFullRange (0 -> LIMITED, 1 -> FULL).
//   NVIDIA Video Codec SDK (CUVIDEOFORMAT::video_signal_description):
//     color_primaries, transfer_characteristics, matrix_coefficients (H.273
//     numbers), video_full_range_flag (0 -> LIMITED, 1 -> FULL).
//   Windows Media Foundation (MF_MT_VIDEO_PRIMARIES, MF_MT_TRANSFER_FUNCTION,
//     MF_MT_YUV_MATRIX, MF_MT_VIDEO_NOMINAL_RANGE) and DXGI_COLOR_SPACE_TYPE
//     use their OWN numbering: convert by name (e.g. MFVideoTransferMatrix_BT709
//     -> MATRIX_BT709, MFVideoTransferMatrix_BT601 -> MATRIX_SMPTE170M,
//     MFNominalRange_16_235 -> RANGE_LIMITED, MFNominalRange_0_255 ->
//     RANGE_FULL); do NOT cast the numbers.
//   libvpx (VP9) vpx_image_t::cs also uses its own enum: VPX_CS_BT_601 ->
//     MATRIX_SMPTE170M, VPX_CS_BT_709 -> MATRIX_BT709, VPX_CS_SMPTE_170 ->
//     MATRIX_SMPTE170M, VPX_CS_SMPTE_240 -> MATRIX_SMPTE240M, VPX_CS_BT_2020 ->
//     MATRIX_BT2020_NCL; vpx_image_t::range: VPX_CR_STUDIO_RANGE -> LIMITED,
//     VPX_CR_FULL_RANGE -> FULL. Primaries/transfer: UNSPECIFIED.
//   Decoders that give you only pixels (e.g. many camera vendor playback SDKs
//     that call back with YV12): you know nothing, use UNSPECIFIED for all
//     four and verify the range visually (see below).
//
// Unknown / unspecified handling: values not listed below (0, 3, reserved
// numbers, ...) are treated as UNSPECIFIED. Unspecified fields are guessed
// from the specified ones. If primaries, transfer and matrix are all
// unspecified, the frame size decides: height >= 720 -> BT.709, otherwise
// BT.601 (SMPTE 170M), which is what FFmpeg and most players do. Unspecified
// range means LIMITED. For BGRA8 / RGBA8 GPU textures where |color| is NULL,
// full-range sRGB is used by default.
//
// Practical advice when nothing is signaled:
// - HD (720p and up) content: BT.709 + LIMITED is by far the most common.
// - SD content: BT.601 (SMPTE170M) + LIMITED.
// - Many IP / surveillance cameras encode FULL range ("yuvj420p" in FFmpeg).
//   If the picture looks too contrasty with black areas crushed, it is full
//   range shown as limited; if it looks grey and washed out, it is limited
//   range shown as full.
// - Do NOT label everything BT.2020 "to be safe": the label must describe how
//   the pixels were actually encoded. BT.709 content labeled BT.2020 is shown
//   with shifted hues and oversaturated colors.

///
/// Color primaries (ITU-T H.273 Table 2, "ColourPrimaries").
///
typedef enum {
  /// BT.709 / sRGB / sYCC / IEC 61966-2-1. HD video, most cameras, the web.
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_BT709 = 1,
  /// Unknown: guessed (see above).
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_UNSPECIFIED = 2,
  /// BT.470 System M (1953 NTSC), FCC Title 47.
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_BT470M = 4,
  /// BT.470 System B/G, BT.601 625-line (PAL/SECAM SD), BT.1700 625 PAL.
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_BT470BG = 5,
  /// SMPTE 170M, BT.601 525-line (NTSC SD), BT.1700 NTSC.
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_SMPTE170M = 6,
  /// SMPTE 240M (same primaries as SMPTE 170M).
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_SMPTE240M = 7,
  /// Generic film (color filters using Illuminant C).
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_FILM = 8,
  /// BT.2020 / BT.2100. UHD wide color gamut (normally 10-bit HDR).
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_BT2020 = 9,
  /// SMPTE ST 428-1 (CIE 1931 XYZ, digital cinema).
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_SMPTEST428_1 = 10,
  /// SMPTE RP 431-2 (DCI-P3, DCI white point).
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_SMPTEST431_2 = 11,
  /// SMPTE EG 432-1 (Display P3, D65 white point).
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_SMPTEST432_1 = 12,
  /// EBU Tech 3213-E (JEDEC P22 phosphors).
  ELECTRON_EXTERNAL_VIDEO_PRIMARIES_EBU3213E = 22,
} electron_external_video_primaries_t;

///
/// Transfer characteristics (ITU-T H.273 Table 3,
/// "TransferCharacteristics").
///
typedef enum {
  /// BT.709. Also the curve used by BT.601 and SDR BT.2020 content.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_BT709 = 1,
  /// Unknown: guessed (see above).
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_UNSPECIFIED = 2,
  /// Assumed display gamma 2.2 (BT.470 System M).
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_GAMMA22 = 4,
  /// Assumed display gamma 2.8 (BT.470 System B/G).
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_GAMMA28 = 5,
  /// SMPTE 170M / BT.601 (functionally the same curve as BT709 = 1).
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_SMPTE170M = 6,
  /// SMPTE 240M.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_SMPTE240M = 7,
  /// Linear light.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_LINEAR = 8,
  /// Logarithmic, 100:1 range.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_LOG = 9,
  /// Logarithmic, 100 * sqrt(10) : 1 range.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_LOG_SQRT = 10,
  /// IEC 61966-2-4 (xvYCC).
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_IEC61966_2_4 = 11,
  /// BT.1361 extended color gamut.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_BT1361_ECG = 12,
  /// IEC 61966-2-1 (sRGB / sYCC). Typical for JPEG-like full range sources.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_IEC61966_2_1 = 13,
  /// BT.2020 10-bit (same curve as BT709 = 1).
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_BT2020_10 = 14,
  /// BT.2020 12-bit (same curve as BT709 = 1).
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_BT2020_12 = 15,
  /// SMPTE ST 2084 / BT.2100 PQ (HDR10).
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_SMPTEST2084 = 16,
  /// SMPTE ST 428-1.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_SMPTEST428_1 = 17,
  /// ARIB STD-B67 / BT.2100 HLG.
  ELECTRON_EXTERNAL_VIDEO_TRANSFER_ARIB_STD_B67 = 18,
} electron_external_video_transfer_t;

///
/// Matrix coefficients (ITU-T H.273 Table 4, "MatrixCoefficients").
/// Values 0 (identity / RGB), 12, 13 and 14 are not usable for YUV 4:2:0 input
/// in this Chromium version and are treated as UNSPECIFIED.
///
typedef enum {
  /// BT.709. HD video, most cameras.
  ELECTRON_EXTERNAL_VIDEO_MATRIX_BT709 = 1,
  /// Unknown: guessed (see above).
  ELECTRON_EXTERNAL_VIDEO_MATRIX_UNSPECIFIED = 2,
  /// FCC Title 47 (old NTSC).
  ELECTRON_EXTERNAL_VIDEO_MATRIX_FCC = 4,
  /// BT.470 System B/G, BT.601 625-line (same coefficients as SMPTE170M = 6).
  ELECTRON_EXTERNAL_VIDEO_MATRIX_BT470BG = 5,
  /// SMPTE 170M, BT.601 525-line. "BT.601" in most libraries means this.
  ELECTRON_EXTERNAL_VIDEO_MATRIX_SMPTE170M = 6,
  /// SMPTE 240M.
  ELECTRON_EXTERNAL_VIDEO_MATRIX_SMPTE240M = 7,
  /// YCgCo.
  ELECTRON_EXTERNAL_VIDEO_MATRIX_YCOCG = 8,
  /// BT.2020 non-constant luminance (the common BT.2020 / BT.2100 YCbCr).
  ELECTRON_EXTERNAL_VIDEO_MATRIX_BT2020_NCL = 9,
  /// BT.2020 constant luminance (rare).
  ELECTRON_EXTERNAL_VIDEO_MATRIX_BT2020_CL = 10,
  /// SMPTE ST 2085 (Y'D'zD'x, rare).
  ELECTRON_EXTERNAL_VIDEO_MATRIX_YDZDX = 11,
} electron_external_video_matrix_t;

///
/// Value range. NOTE: this is not an H.273 code point; convert from
/// video_full_range_flag as 0 -> LIMITED, 1 -> FULL. The numbers do match
/// FFmpeg's AVColorRange.
///
typedef enum {
  /// Unknown: treated as LIMITED for YUV, FULL for BGRA8/RGBA8.
  ELECTRON_EXTERNAL_VIDEO_RANGE_UNSPECIFIED = 0,
  /// Limited / "TV" / "MPEG" / studio range: Y 16..235, U/V 16..240.
  /// Used by almost all broadcast and internet video.
  ELECTRON_EXTERNAL_VIDEO_RANGE_LIMITED = 1,
  /// Full / "PC" / "JPEG" range: Y, U, V 0..255. Used by JPEG/MJPEG and many
  /// IP / surveillance cameras ("yuvj420p").
  ELECTRON_EXTERNAL_VIDEO_RANGE_FULL = 2,
} electron_external_video_range_t;

///
/// Color description of a frame. Each field takes a value of the enum named
/// in its comment; plain ints are used so values coming from other libraries
/// can be assigned without casts.
///
typedef struct _electron_external_video_color_t {
  /// electron_external_video_primaries_t (H.273 ColourPrimaries).
  int primaries;
  /// electron_external_video_transfer_t (H.273 TransferCharacteristics).
  int transfer;
  /// electron_external_video_matrix_t (H.273 MatrixCoefficients).
  int matrix;
  /// electron_external_video_range_t.
  int range;
} electron_external_video_color_t;

///
/// Defaults used by electron_external_video_create() when 0 is passed.
/// 8192 x 8192 covers 4K, 8K UHD (7680x4320), DCI 8K (8192x4320) and their
/// portrait variants, matches the largest picture common hardware decoders
/// accept, and stays within the 8192 texture limit of Direct3D 10 class GPUs.
///
#define ELECTRON_EXTERNAL_VIDEO_DEFAULT_MAX_WIDTH 8192
#define ELECTRON_EXTERNAL_VIDEO_DEFAULT_MAX_HEIGHT 8192
#define ELECTRON_EXTERNAL_VIDEO_DEFAULT_MAX_FPS 30.0f

///
/// Creates a source and registers it as a virtual video capture device.
///
/// |device_id| must be unique among all sources (UTF-8). |label| is the
/// device label the page sees in enumerateDevices() (UTF-8); it is the value
/// the page should match on, because the deviceId seen by the page is hashed
/// per origin.
///
/// |max_width| x |max_height| @ |max_fps| is registered as the device's only
/// supported format. Pass 0 for any of them to use the defaults above. What
/// they affect:
/// - Upper bound of the frame size: electron_external_video_push_frame() and
///   electron_external_video_push_gpu_frame() reject larger frames. Smaller frames
///   are shown unchanged (never upscaled), so a large value costs nothing;
///   buffers are sized per actual frame.
/// - getUserMedia() constraints are checked against this format (e.g. asking
///   for {width: {min: 3840}} fails if max_width is 1920), and
///   track.getSettings() reports it as width/height. Use video.videoWidth /
///   video.videoHeight in the page for the real frame size.
/// - |max_fps| sets the "no signal" timeout: when no frame arrives for
///   25 / max_fps seconds (100 / max_fps before the first frame) the track
///   becomes muted (track.onmute), and unmuted again with the next frame. The
///   last frame stays on screen. Use the stream's nominal frame rate.
///
/// Returns NULL if the arguments are invalid (negative values, a size above
/// 32767 per side or 16384 x 16384 pixels in total, max_fps above 1000) or
/// Electron is not initialized.
///
ELECTRON_EXTERNAL_VIDEO_EXPORT electron_external_video_t* electron_external_video_create(
    const char* device_id,
    const char* label,
    int max_width,
    int max_height,
    float max_fps);

///
/// Pushes one YUV 4:2:0 planar 8-bit frame. The planes are given explicitly,
/// so the same call works for YV12 (plane order Y, V, U in memory) and I420
/// (Y, U, V): just pass the right pointers. Chroma planes are
/// ((width + 1) / 2) x ((height + 1) / 2).
///
/// |color| describes how this frame was encoded and may differ from frame to
/// frame (normally it only changes when the stream's SPS changes, but passing
/// the same value with every frame is cheap). NULL means "all unspecified".
///
/// The data is copied before this function returns. |timestamp_us| is the
/// presentation timestamp in microseconds and should increase monotonically.
/// |width| and |height| may change between calls but must not exceed the
/// maximum given to electron_external_video_create().
///
/// Returns 1 if the frame was accepted, 0 if it was rejected (invalid
/// arguments, the source is being destroyed, or the connection to the video
/// capture service was lost; in the last case destroy the source and create a
/// new one). An accepted frame may still be dropped later in favour of a newer
/// one. Do not call this concurrently with electron_external_video_destroy() on the
/// same source.
///
ELECTRON_EXTERNAL_VIDEO_EXPORT int electron_external_video_push_frame(
    electron_external_video_t* source,
    const uint8_t* y,
    int y_stride,
    const uint8_t* u,
    int u_stride,
    const uint8_t* v,
    int v_stride,
    int width,
    int height,
    int64_t timestamp_us,
    const electron_external_video_color_t* color);

// ---------------------------------------------------------------------------
// Cross-platform GPU surface / hardware-decoded texture input
// ---------------------------------------------------------------------------

///
/// Pixel format of a GPU-backed video frame.
/// On Windows (D3D11) and macOS (IOSurface), passing ELECTRON_EXT_GPU_FORMAT_AUTO
/// (0) inspects the native surface descriptor automatically.
///
typedef enum {
  ELECTRON_EXT_GPU_FORMAT_AUTO = 0,
  ELECTRON_EXT_GPU_FORMAT_NV12 = 1,
  ELECTRON_EXT_GPU_FORMAT_P010 = 2,
  ELECTRON_EXT_GPU_FORMAT_BGRA8 = 3,
  ELECTRON_EXT_GPU_FORMAT_RGBA8 = 4,
} electron_external_video_gpu_format_t;

///
/// OS-native shared GPU surface handle type.
///
typedef enum {
  /// Windows Direct3D 11 shared 2D texture handle (supports both legacy
  /// D3D11_RESOURCE_MISC_SHARED GetSharedHandle and MISC_SHARED_NTHANDLE).
  ELECTRON_EXT_GPU_HANDLE_WIN_D3D11 = 1,
  /// Linux DMA-BUF file descriptor(s) + DRM format modifier.
  ELECTRON_EXT_GPU_HANDLE_LINUX_DMABUF = 2,
  /// macOS IOSurfaceRef or global IOSurfaceID.
  ELECTRON_EXT_GPU_HANDLE_MAC_IOSURFACE = 3,
} electron_external_video_gpu_handle_type_t;

///
/// Optional callback invoked when Electron's GPU compositor finishes reading a
/// zero-copy borrowed GPU surface (only used when |release_callback| != NULL).
///
typedef void (*electron_external_video_release_cb)(void* release_ctx);

///
/// Cross-platform GPU video frame descriptor for
/// electron_external_video_push_gpu_frame().
///
typedef struct _electron_external_video_gpu_frame_t {
  /// Must be set to sizeof(electron_external_video_gpu_frame_t).
  uint32_t struct_size;
  electron_external_video_gpu_handle_type_t handle_type;
  electron_external_video_gpu_format_t format;

  /// Coded dimensions of the GPU surface. On Windows and macOS, pass 0 for
  /// both |coded_width| and |coded_height| to query them from the surface;
  /// on Linux DMA-BUF they must be specified explicitly.
  int coded_width;
  int coded_height;

  /// Visible crop rectangle inside [0..coded_width] x [0..coded_height] (e.g.
  /// coded 1920x1088 cropped to visible 1920x1080). Leave |visible_width| /
  /// |visible_height| as 0 to display from (visible_x, visible_y) to the full
  /// coded extent.
  int visible_x;
  int visible_y;
  int visible_width;
  int visible_height;

  int64_t timestamp_us;
  const electron_external_video_color_t* color;

  /// Optional stable identifier for a pooled decoder surface so Electron can cache
  /// imported SharedImages across frames in zero-copy mode. When 0, Windows and
  /// macOS derive a key from the handle / IOSurfaceID automatically.
  uint64_t surface_key;

  union {
    struct {
      /// Shared HANDLE from IDXGIResource::GetSharedHandle or
      /// IDXGIResource1::CreateSharedHandle (e.g. PlayM4 hTexture).
      void* shared_handle;
      /// 0 = auto-detect (tries legacy OpenSharedResource first, then
      /// OpenSharedResource1); 1 = force NT handle (OpenSharedResource1).
      int32_t is_nt_handle;
      /// Key values for IDXGIKeyedMutex::AcquireSync / ReleaseSync if the
      /// texture was created with D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX
      /// (default 0). Ignored when the texture has no IDXGIKeyedMutex.
      uint64_t keyed_mutex_acq;
      uint64_t keyed_mutex_rel;
    } win_d3d11;

    struct {
      int plane_count;
      int fds[4];
      uint32_t strides[4];
      uint32_t offsets[4];
      /// DRM_FORMAT_MOD_* (0 = DRM_FORMAT_MOD_LINEAR; 0x00ffffffffffffffULL =
      /// DRM_FORMAT_MOD_INVALID / implicit driver layout).
      uint64_t drm_modifier;
      /// Optional explicit sync_file fd (-1 if using implicit DMA-BUF sync).
      int sync_fence_fd;
    } linux_dmabuf;

    struct {
      /// IOSurfaceRef in the current process, or NULL to look up |io_surface_id|.
      void* io_surface_ref;
      uint32_t io_surface_id;
    } mac_iosurface;
  } handle;

  /// Lifetime mode:
  /// - NULL (default, copy-on-push in VRAM): Electron copies the surface into its
  ///   own GPU texture pool before returning, so the caller's surface may be
  ///   overwritten or destroyed immediately after this call returns.
  /// - Non-NULL (zero-copy borrow): Electron imports the caller's surface directly
  ///   when supported. If electron_external_video_push_gpu_frame() returns 1, Electron
  ///   guarantees |release_callback(release_ctx)| will be invoked exactly once
  ///   when the frame is no longer in use (or if dropped asynchronously). If it
  ///   returns 0, Electron did not take ownership and |release_callback| is NOT
  ///   called.
  electron_external_video_release_cb release_callback;
  void* release_ctx;
} electron_external_video_gpu_frame_t;

///
/// Pushes one GPU-backed frame into |source|.
///
/// Returns 1 if accepted (including when dropped due to downstream backpressure
/// while keeping the stream healthy), or 0 if rejected (invalid arguments, GPU
/// backend unavailable/mismatched adapter, or |source| is shutting down).
///
ELECTRON_EXTERNAL_VIDEO_EXPORT int electron_external_video_push_gpu_frame(
    electron_external_video_t* source,
    const electron_external_video_gpu_frame_t* frame);

///
/// Unregisters the device and frees the source. Pages that are showing it see
/// the track end. |source| must not be used afterwards.
///
ELECTRON_EXTERNAL_VIDEO_EXPORT void electron_external_video_destroy(electron_external_video_t* source);

///
/// Convenience helper for a contiguous YV12 buffer: Y plane (stride |y_stride|)
/// followed by the V plane and then the U plane (both with stride
/// |y_stride| / 2), with no padding rows.
///
static inline int electron_external_video_push_yv12(
    electron_external_video_t* source,
    const uint8_t* buffer,
    int y_stride,
    int width,
    int height,
    int64_t timestamp_us,
    const electron_external_video_color_t* color) {
  const int c_stride = y_stride / 2;
  const int c_height = (height + 1) / 2;
  const uint8_t* y = buffer;
#if defined(__clang__) && defined(UNSAFE_BUFFERS_BUILD)
#pragma clang unsafe_buffer_usage begin
#endif
  const uint8_t* v = y + (int64_t)y_stride * height;
  const uint8_t* u = v + (int64_t)c_stride * c_height;
#if defined(__clang__) && defined(UNSAFE_BUFFERS_BUILD)
#pragma clang unsafe_buffer_usage end
#endif
  return electron_external_video_push_frame(source, y, y_stride, u, c_stride, v,
                                       c_stride, width, height, timestamp_us,
                                       color);
}

///
/// Convenience helper for synchronous D3D11 shared-texture render callbacks
/// (such as PlayM4_RegisterTextureDrawFun) where dimensions and pixel format
/// are read automatically from |hTexture| and copied in VRAM before returning.
///
static inline int electron_external_video_push_d3d11_texture(
    electron_external_video_t* source,
    void* hTexture,
    int64_t timestamp_us) {
  electron_external_video_gpu_frame_t f;
  memset(&f, 0, sizeof(f));
  f.struct_size = (uint32_t)sizeof(f);
  f.handle_type = ELECTRON_EXT_GPU_HANDLE_WIN_D3D11;
  f.format = ELECTRON_EXT_GPU_FORMAT_AUTO;
  f.timestamp_us = timestamp_us;
  f.handle.win_d3d11.shared_handle = hTexture;
  return electron_external_video_push_gpu_frame(source, &f);
}

///
/// Function table for dynamic runtime loading from native Node.js (.node)
/// addons running inside Electron's main process without linking electron.lib.
///
/// Define ELECTRON_EXTERNAL_VIDEO_ENABLE_LOADER before including this header
/// in your native addon, then call electron_external_video_load_api(&api).
///
typedef electron_external_video_t* (*electron_external_video_create_fn)(
    const char* device_id,
    const char* label,
    int max_width,
    int max_height,
    float max_fps);
typedef int (*electron_external_video_push_frame_fn)(
    electron_external_video_t* source,
    const uint8_t* y,
    int y_stride,
    const uint8_t* u,
    int u_stride,
    const uint8_t* v,
    int v_stride,
    int width,
    int height,
    int64_t timestamp_us,
    const electron_external_video_color_t* color);
typedef int (*electron_external_video_push_gpu_frame_fn)(
    electron_external_video_t* source,
    const electron_external_video_gpu_frame_t* frame);
typedef void (*electron_external_video_destroy_fn)(
    electron_external_video_t* source);

typedef struct _electron_external_video_api_t {
  electron_external_video_create_fn create;
  electron_external_video_push_frame_fn push_frame;
  electron_external_video_push_gpu_frame_fn push_gpu_frame;
  electron_external_video_destroy_fn destroy;
} electron_external_video_api_t;

#if defined(ELECTRON_EXTERNAL_VIDEO_ENABLE_LOADER) && \
    !defined(ELECTRON_EXTERNAL_VIDEO_IMPLEMENTATION)
#if defined(_WIN32)
#include <windows.h>
static inline int electron_external_video_load_api(
    electron_external_video_api_t* api) {
  HMODULE mod;
  if (!api)
    return 0;
  memset(api, 0, sizeof(*api));
  mod = GetModuleHandleW(NULL);
  if (!mod)
    return 0;
  api->create = (electron_external_video_create_fn)GetProcAddress(
      mod, "electron_external_video_create");
  api->push_frame = (electron_external_video_push_frame_fn)GetProcAddress(
      mod, "electron_external_video_push_frame");
  api->push_gpu_frame =
      (electron_external_video_push_gpu_frame_fn)GetProcAddress(
          mod, "electron_external_video_push_gpu_frame");
  api->destroy = (electron_external_video_destroy_fn)GetProcAddress(
      mod, "electron_external_video_destroy");
  return (api->create && api->push_frame && api->push_gpu_frame &&
          api->destroy)
             ? 1
             : 0;
}
#else
#include <dlfcn.h>
static inline int electron_external_video_load_api(
    electron_external_video_api_t* api) {
  if (!api)
    return 0;
  memset(api, 0, sizeof(*api));
  api->create = (electron_external_video_create_fn)dlsym(
      RTLD_DEFAULT, "electron_external_video_create");
  api->push_frame = (electron_external_video_push_frame_fn)dlsym(
      RTLD_DEFAULT, "electron_external_video_push_frame");
  api->push_gpu_frame = (electron_external_video_push_gpu_frame_fn)dlsym(
      RTLD_DEFAULT, "electron_external_video_push_gpu_frame");
  api->destroy = (electron_external_video_destroy_fn)dlsym(
      RTLD_DEFAULT, "electron_external_video_destroy");
  return (api->create && api->push_frame && api->push_gpu_frame &&
          api->destroy)
             ? 1
             : 0;
}
#endif
#endif

#ifdef __cplusplus
}
#endif

#endif  // ELECTRON_SHELL_BROWSER_EXTERNAL_VIDEO_ELECTRON_EXTERNAL_VIDEO_H_
