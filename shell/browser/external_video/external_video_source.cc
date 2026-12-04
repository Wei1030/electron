// Copyright (c) 2026. All rights reserved.

#define ELECTRON_EXTERNAL_VIDEO_IMPLEMENTATION
#include "shell/browser/external_video/external_video_source.h"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <utility>
#include <vector>

#include "shell/browser/external_video/electron_external_video.h"

#include "base/bind.h"
#include "base/callback_helpers.h"
#include "base/cpu.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/synchronization/condition_variable.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "build/build_config.h"
#include "content/public/browser/gpu_data_manager.h"
#include "content/public/browser/gpu_utils.h"
#include "content/public/browser/browser_task_traits.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/video_capture_service.h"
#include "gpu/command_buffer/client/gpu_memory_buffer_manager.h"
#include "gpu/command_buffer/common/gpu_memory_buffer_support.h"
#include "gpu/command_buffer/common/mailbox_holder.h"
#include "gpu/command_buffer/common/shared_image_usage.h"
#include "gpu/command_buffer/common/sync_token.h"
#include "gpu/config/gpu_info.h"
#include "gpu/ipc/client/client_shared_image_interface.h"
#include "gpu/ipc/client/gpu_channel_host.h"
#include "gpu/ipc/common/gpu_memory_buffer_impl.h"
#include "gpu/ipc/common/surface_handle.h"
#include "media/base/video_color_space.h"
#include "media/capture/mojom/video_capture_buffer.mojom.h"
#include "media/capture/video/video_capture_device_descriptor.h"
#include "media/capture/video_capture_types.h"
#include "services/video_capture/public/mojom/constants.mojom.h"
#include "services/video_capture/public/mojom/video_capture_service.mojom.h"
#include "third_party/libyuv/include/libyuv/convert.h"
#include "third_party/libyuv/include/libyuv/scale.h"
#include "third_party/skia/include/core/SkImageInfo.h"
#include "third_party/skia/include/gpu/GrTypes.h"
#include "ui/gfx/buffer_types.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/gpu_fence.h"
#include "ui/gfx/gpu_fence_handle.h"
#include "ui/gfx/gpu_memory_buffer.h"

#if BUILDFLAG(IS_WIN)
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <thread>
#include <wrl/client.h>
#ifdef ERROR
#undef ERROR
#endif
#include "base/win/scoped_handle.h"
#include "gpu/ipc/common/gpu_memory_buffer_impl_dxgi.h"
#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
#include <sys/mman.h>
#include <unistd.h>
#include "base/files/scoped_file.h"
#include "base/posix/eintr_wrapper.h"
#include "ui/gfx/native_pixmap_handle.h"
#elif BUILDFLAG(IS_MAC)
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include "base/mac/scoped_cftyperef.h"
#include "gpu/ipc/common/gpu_memory_buffer_impl_io_surface.h"
#include "ui/gfx/mac/io_surface.h"
#endif

#if defined(ARCH_CPU_X86_FAMILY) && !BUILDFLAG(IS_NACL)
#include <immintrin.h>
#if defined(_MSC_VER)
// Under clang-cl (_MSC_VER) without /arch:AVX2, <immintrin.h> omits AVX/AVX2
// headers, whereas on Linux/macOS <immintrin.h> includes them automatically and
// forbids direct inclusion before <immintrin.h>.
#include <avxintrin.h>
#include <avx2intrin.h>
#endif
#elif defined(ARCH_CPU_ARM64)
#include <arm_neon.h>
#endif

namespace electron_external_video {

// ---------------------------------------------------------------------------
// RAII Release Callback Guard
// ---------------------------------------------------------------------------

class ExternalVideoSource::ScopedGpuReleaseRunner {
 public:
  ScopedGpuReleaseRunner() = default;
  ScopedGpuReleaseRunner(electron_external_video_release_cb cb, void* ctx)
      : cb_(cb), ctx_(ctx) {}

  ScopedGpuReleaseRunner(ScopedGpuReleaseRunner&& other) noexcept
      : cb_(other.cb_), ctx_(other.ctx_) {
    other.cb_ = nullptr;
    other.ctx_ = nullptr;
  }

  ScopedGpuReleaseRunner& operator=(ScopedGpuReleaseRunner&& other) noexcept {
    if (this != &other) {
      RunNow();
      cb_ = other.cb_;
      ctx_ = other.ctx_;
      other.cb_ = nullptr;
      other.ctx_ = nullptr;
    }
    return *this;
  }

  ScopedGpuReleaseRunner(const ScopedGpuReleaseRunner&) = delete;
  ScopedGpuReleaseRunner& operator=(const ScopedGpuReleaseRunner&) = delete;

  ~ScopedGpuReleaseRunner() { RunNow(); }

  bool HasCallback() const { return cb_ != nullptr; }

  void RunNow() {
    if (cb_) {
      electron_external_video_release_cb fn = cb_;
      void* arg = ctx_;
      cb_ = nullptr;
      ctx_ = nullptr;
      fn(arg);
    }
  }

  void Disarm() {
    cb_ = nullptr;
    ctx_ = nullptr;
  }

 private:
  electron_external_video_release_cb cb_ = nullptr;
  void* ctx_ = nullptr;
};

namespace {

constexpr size_t kTexturePoolSlots = 3;
constexpr size_t kMaxImportedLruSlots = 16;
constexpr size_t kTargetReservedShmemSlots = 2;
constexpr int kMaxEmptyReserveRetries = 6;
constexpr base::TimeDelta kEmptyReserveRetryDelay = base::Milliseconds(2);
constexpr base::TimeDelta kStaleTextureSlotTimeout = base::Milliseconds(1200);
constexpr int kMaxHardwareTextureDimension = 16384;

std::atomic<int32_t> g_next_gmb_id{1};

gfx::GpuMemoryBufferId NextGpuMemoryBufferId() {
  return gfx::GpuMemoryBufferId(
      g_next_gmb_id.fetch_add(1, std::memory_order_relaxed));
}

#if BUILDFLAG(IS_WIN) || BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS) || \
    BUILDFLAG(IS_MAC)
std::atomic<bool> g_logged_texture_active{false};

void LogTextureBackendActivatedOnce(const char* detail) {
  bool expected = false;
  if (g_logged_texture_active.compare_exchange_strong(
          expected, true, std::memory_order_relaxed)) {
    LOG(INFO) << "electron_external_video: activated hardware GPU texture backend ("
              << detail << ")";
  }
}

bool IsHardwareGpuInfoUsable(const gpu::GPUInfo& gpu_info) {
  if (gpu_info.software_rendering || gpu_info.UsesSwiftShader() ||
      gpu_info.active_gpu().IsSoftwareRenderer()) {
    return false;
  }
  if (gpu_info.gl_renderer.find("SwiftShader") != std::string::npos ||
      gpu_info.gl_renderer.find("Basic Render") != std::string::npos ||
      gpu_info.gl_renderer.find("llvmpipe") != std::string::npos ||
      gpu_info.gl_renderer.find("softpipe") != std::string::npos) {
    return false;
  }
#if BUILDFLAG(IS_WIN)
  // D3DImageBackingFactory in the GPU process requires ANGLE D3D11.
  if (gpu_info.gl_renderer.find("Direct3D11") == std::string::npos) {
    return false;
  }
#endif
  return true;
}
#endif

#if BUILDFLAG(IS_MAC)
constexpr uint32_t MakeFourCC(char a, char b, char c, char d) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(d));
}
#endif

#if BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
// Lightweight GpuMemoryBufferImpl wrapper for imported DMA-BUF handles
// (including tiled hardware-decoder DRM modifiers that cannot be CPU-mmapped by
// ClientNativePixmapFactory). SharedImageInterfaceProxy only invokes
// GetType(), GetSize(), GetFormat(), and CloneHandle().
class ExternalNativePixmapGmbImpl : public gpu::GpuMemoryBufferImpl {
 public:
  ExternalNativePixmapGmbImpl(gfx::GpuMemoryBufferId id,
                              const gfx::Size& size,
                              gfx::BufferFormat format,
                              gfx::NativePixmapHandle pixmap_handle)
      : gpu::GpuMemoryBufferImpl(id, size, format, base::DoNothing()),
        pixmap_handle_(std::move(pixmap_handle)) {}

  ~ExternalNativePixmapGmbImpl() override = default;

  bool Map() override { return false; }
  void* memory(size_t plane) override { return nullptr; }
  void Unmap() override {}
  int stride(size_t plane) const override {
    return plane < pixmap_handle_.planes.size()
               ? static_cast<int>(pixmap_handle_.planes[plane].stride)
               : 0;
  }
  gfx::GpuMemoryBufferType GetType() const override {
    return gfx::NATIVE_PIXMAP;
  }
  gfx::GpuMemoryBufferHandle CloneHandle() const override {
    gfx::GpuMemoryBufferHandle h;
    h.type = gfx::NATIVE_PIXMAP;
    h.id = id_;
    h.native_pixmap_handle = gfx::CloneHandleForIPC(pixmap_handle_);
    return h;
  }

 private:
  gfx::NativePixmapHandle pixmap_handle_;
};
#endif  // BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)

// ---------------------------------------------------------------------------
// Cross-platform non-temporal streaming plane copy & UV interleaving
// (x86 AVX2 / SSE2 + ARM64 NEON STNP + generic scalar fallback).
// ---------------------------------------------------------------------------

#if defined(ARCH_CPU_X86_FAMILY) && !BUILDFLAG(IS_NACL)

__attribute__((target("avx2"))) void StreamCopyBytes_AVX2(const uint8_t* src,
                                                          uint8_t* dst,
                                                          size_t count) {
  if (count < 64) {
    std::memcpy(dst, src, count);
    return;
  }

  const uintptr_t misalign = reinterpret_cast<uintptr_t>(dst) & 31u;
  if (misalign != 0) {
    const size_t peel = 32u - misalign;
    std::memcpy(dst, src, peel);
    src += peel;
    dst += peel;
    count -= peel;
  }

  while (count >= 64) {
    const __m256i v0 =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
    const __m256i v1 =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + 32));
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst), v0);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + 32), v1);
    src += 64;
    dst += 64;
    count -= 64;
  }

  if (count > 0) {
    std::memcpy(dst, src, count);
  }
}

void StreamCopyBytes_SSE2(const uint8_t* src, uint8_t* dst, size_t count) {
  if (count < 64) {
    std::memcpy(dst, src, count);
    return;
  }

  const uintptr_t misalign = reinterpret_cast<uintptr_t>(dst) & 15u;
  if (misalign != 0) {
    const size_t peel = 16u - misalign;
    std::memcpy(dst, src, peel);
    src += peel;
    dst += peel;
    count -= peel;
  }

  while (count >= 64) {
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
    const __m128i v1 =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 16));
    const __m128i v2 =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 32));
    const __m128i v3 =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 48));
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst), v0);
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst + 16), v1);
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst + 32), v2);
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst + 48), v3);
    src += 64;
    dst += 64;
    count -= 64;
  }

  if (count > 0) {
    std::memcpy(dst, src, count);
  }
}

[[maybe_unused]] __attribute__((target("avx2"))) void
StreamInterleaveUVPairs_AVX2(const uint8_t* u,
                             const uint8_t* v,
                             uint8_t* dst_uv,
                             size_t uv_pairs) {
  const uintptr_t addr = reinterpret_cast<uintptr_t>(dst_uv);
  if (uv_pairs < 32 || (addr & 1u) != 0) {
    for (size_t i = 0; i < uv_pairs; ++i) {
      dst_uv[2 * i] = u[i];
      dst_uv[2 * i + 1] = v[i];
    }
    return;
  }

  const size_t misalign = addr & 31u;
  if (misalign != 0) {
    const size_t peel_pairs = (32u - misalign) / 2u;
    for (size_t i = 0; i < peel_pairs; ++i) {
      dst_uv[2 * i] = u[i];
      dst_uv[2 * i + 1] = v[i];
    }
    u += peel_pairs;
    v += peel_pairs;
    dst_uv += peel_pairs * 2u;
    uv_pairs -= peel_pairs;
  }

  while (uv_pairs >= 32) {
    const __m256i u_vec =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(u));
    const __m256i v_vec =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(v));
    const __m256i lo = _mm256_unpacklo_epi8(u_vec, v_vec);
    const __m256i hi = _mm256_unpackhi_epi8(u_vec, v_vec);
    const __m256i out0 = _mm256_permute2x128_si256(lo, hi, 0x20);
    const __m256i out1 = _mm256_permute2x128_si256(lo, hi, 0x31);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst_uv), out0);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst_uv + 32), out1);
    u += 32;
    v += 32;
    dst_uv += 64;
    uv_pairs -= 32;
  }

  for (size_t i = 0; i < uv_pairs; ++i) {
    dst_uv[2 * i] = u[i];
    dst_uv[2 * i + 1] = v[i];
  }
}

[[maybe_unused]] void StreamInterleaveUVPairs_SSE2(const uint8_t* u,
                                                   const uint8_t* v,
                                                   uint8_t* dst_uv,
                                                   size_t uv_pairs) {
  const uintptr_t addr = reinterpret_cast<uintptr_t>(dst_uv);
  if (uv_pairs < 16 || (addr & 1u) != 0) {
    for (size_t i = 0; i < uv_pairs; ++i) {
      dst_uv[2 * i] = u[i];
      dst_uv[2 * i + 1] = v[i];
    }
    return;
  }

  const size_t misalign = addr & 15u;
  if (misalign != 0) {
    const size_t peel_pairs = (16u - misalign) / 2u;
    for (size_t i = 0; i < peel_pairs; ++i) {
      dst_uv[2 * i] = u[i];
      dst_uv[2 * i + 1] = v[i];
    }
    u += peel_pairs;
    v += peel_pairs;
    dst_uv += peel_pairs * 2u;
    uv_pairs -= peel_pairs;
  }

  while (uv_pairs >= 16) {
    const __m128i u_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(u));
    const __m128i v_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(v));
    const __m128i out0 = _mm_unpacklo_epi8(u_vec, v_vec);
    const __m128i out1 = _mm_unpackhi_epi8(u_vec, v_vec);
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst_uv), out0);
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst_uv + 16), out1);
    u += 16;
    v += 16;
    dst_uv += 32;
    uv_pairs -= 16;
  }

  for (size_t i = 0; i < uv_pairs; ++i) {
    dst_uv[2 * i] = u[i];
    dst_uv[2 * i + 1] = v[i];
  }
}

inline bool CpuHasAvx2() {
  static const bool kHasAvx2 =
      base::CPU::GetInstanceNoAllocation().has_avx2();
  return kHasAvx2;
}

inline void StreamCopyBytes(const uint8_t* src, uint8_t* dst, size_t count) {
  if (CpuHasAvx2()) {
    StreamCopyBytes_AVX2(src, dst, count);
  } else {
    StreamCopyBytes_SSE2(src, dst, count);
  }
}

[[maybe_unused]] inline void StreamInterleaveUVPairs(const uint8_t* u,
                                                     const uint8_t* v,
                                                     uint8_t* dst_uv,
                                                     size_t uv_pairs) {
  if (CpuHasAvx2()) {
    StreamInterleaveUVPairs_AVX2(u, v, dst_uv, uv_pairs);
  } else {
    StreamInterleaveUVPairs_SSE2(u, v, dst_uv, uv_pairs);
  }
}

inline void StreamStoreFence() {
  _mm_sfence();
}

#elif defined(ARCH_CPU_ARM64)

void StreamCopyBytes(const uint8_t* src, uint8_t* dst, size_t count) {
  if (count < 64) {
    std::memcpy(dst, src, count);
    return;
  }

  const uintptr_t misalign = reinterpret_cast<uintptr_t>(dst) & 15u;
  if (misalign != 0) {
    const size_t peel = 16u - misalign;
    std::memcpy(dst, src, peel);
    src += peel;
    dst += peel;
    count -= peel;
  }

  using Vec16B = uint64_t __attribute__((vector_size(16)));
  while (count >= 64) {
    Vec16B v0, v1, v2, v3;
    std::memcpy(&v0, src, 16);
    std::memcpy(&v1, src + 16, 16);
    std::memcpy(&v2, src + 32, 16);
    std::memcpy(&v3, src + 48, 16);
    auto* d = reinterpret_cast<Vec16B*>(dst);
    __builtin_nontemporal_store(v0, d);
    __builtin_nontemporal_store(v1, d + 1);
    __builtin_nontemporal_store(v2, d + 2);
    __builtin_nontemporal_store(v3, d + 3);
    src += 64;
    dst += 64;
    count -= 64;
  }

  if (count > 0) {
    std::memcpy(dst, src, count);
  }
}

[[maybe_unused]] void StreamInterleaveUVPairs(const uint8_t* u,
                                              const uint8_t* v,
                                              uint8_t* dst_uv,
                                              size_t uv_pairs) {
  const uintptr_t addr = reinterpret_cast<uintptr_t>(dst_uv);
  if (uv_pairs < 16 || (addr & 1u) != 0) {
    for (size_t i = 0; i < uv_pairs; ++i) {
      dst_uv[2 * i] = u[i];
      dst_uv[2 * i + 1] = v[i];
    }
    return;
  }

  const size_t misalign = addr & 15u;
  if (misalign != 0) {
    const size_t peel_pairs = (16u - misalign) / 2u;
    for (size_t i = 0; i < peel_pairs; ++i) {
      dst_uv[2 * i] = u[i];
      dst_uv[2 * i + 1] = v[i];
    }
    u += peel_pairs;
    v += peel_pairs;
    dst_uv += peel_pairs * 2u;
    uv_pairs -= peel_pairs;
  }

  using Vec16B = uint64_t __attribute__((vector_size(16)));
  while (uv_pairs >= 16) {
    const uint8x16_t u_vec = vld1q_u8(u);
    const uint8x16_t v_vec = vld1q_u8(v);
    const uint8x16x2_t zipped = vzipq_u8(u_vec, v_vec);
    Vec16B out0, out1;
    std::memcpy(&out0, &zipped.val[0], 16);
    std::memcpy(&out1, &zipped.val[1], 16);
    auto* d = reinterpret_cast<Vec16B*>(dst_uv);
    __builtin_nontemporal_store(out0, d);
    __builtin_nontemporal_store(out1, d + 1);
    u += 16;
    v += 16;
    dst_uv += 32;
    uv_pairs -= 16;
  }

  for (size_t i = 0; i < uv_pairs; ++i) {
    dst_uv[2 * i] = u[i];
    dst_uv[2 * i + 1] = v[i];
  }
}

inline void StreamStoreFence() {
  __asm__ __volatile__("dmb ishst" ::: "memory");
}

#else

inline void StreamCopyBytes(const uint8_t* src, uint8_t* dst, size_t count) {
  std::memcpy(dst, src, count);
}

[[maybe_unused]] inline void StreamInterleaveUVPairs(const uint8_t* u,
                                                     const uint8_t* v,
                                                     uint8_t* dst_uv,
                                                     size_t uv_pairs) {
  for (size_t i = 0; i < uv_pairs; ++i) {
    dst_uv[2 * i] = u[i];
    dst_uv[2 * i + 1] = v[i];
  }
}

inline void StreamStoreFence() {}

#endif

void StreamCopyPlane(const uint8_t* src,
                     int src_stride,
                     uint8_t* dst,
                     int dst_stride,
                     int visible_width,
                     int visible_height,
                     int coded_width,
                     int coded_height) {
  if (visible_width <= 0 || visible_height <= 0) {
    return;
  }

  if (src_stride == coded_width && dst_stride == coded_width &&
      visible_width == coded_width) {
    StreamCopyBytes(src, dst,
                    static_cast<size_t>(coded_width) * visible_height);
  } else {
    for (int row = 0; row < visible_height; ++row) {
      const uint8_t* src_row = src + static_cast<size_t>(row) * src_stride;
      uint8_t* dst_row = dst + static_cast<size_t>(row) * dst_stride;
      StreamCopyBytes(src_row, dst_row, static_cast<size_t>(visible_width));
      if (coded_width > visible_width) {
        std::memset(dst_row + visible_width, src_row[visible_width - 1],
                    static_cast<size_t>(coded_width - visible_width));
      }
    }
  }

  if (coded_height > visible_height) {
    const uint8_t* last_src_row =
        src + static_cast<size_t>(visible_height - 1) * src_stride;
    for (int row = visible_height; row < coded_height; ++row) {
      uint8_t* dst_row = dst + static_cast<size_t>(row) * dst_stride;
      StreamCopyBytes(last_src_row, dst_row,
                      static_cast<size_t>(visible_width));
      if (coded_width > visible_width) {
        std::memset(dst_row + visible_width, last_src_row[visible_width - 1],
                    static_cast<size_t>(coded_width - visible_width));
      }
    }
  }
}

[[maybe_unused]] void StreamCopyRawRows(const uint8_t* src,
                                        int src_stride,
                                        uint8_t* dst,
                                        int dst_stride,
                                        size_t row_bytes,
                                        int rows) {
  if (rows <= 0 || row_bytes == 0) {
    return;
  }
  if (static_cast<size_t>(src_stride) == row_bytes &&
      static_cast<size_t>(dst_stride) == row_bytes) {
    StreamCopyBytes(src, dst, row_bytes * static_cast<size_t>(rows));
  } else {
    for (int r = 0; r < rows; ++r) {
      StreamCopyBytes(src + static_cast<size_t>(r) * src_stride,
                      dst + static_cast<size_t>(r) * dst_stride, row_bytes);
    }
  }
}

void StreamInterleaveUVPlane(const uint8_t* u,
                             int u_stride,
                             const uint8_t* v,
                             int v_stride,
                             uint8_t* dst_uv,
                             int dst_uv_stride,
                             int chroma_vis_w,
                             int chroma_vis_h,
                             int chroma_coded_w,
                             int chroma_coded_h) {
  if (chroma_vis_w <= 0 || chroma_vis_h <= 0) {
    return;
  }

  if (u_stride == chroma_coded_w && v_stride == chroma_coded_w &&
      dst_uv_stride == chroma_coded_w * 2 && chroma_vis_w == chroma_coded_w) {
    StreamInterleaveUVPairs(
        u, v, dst_uv, static_cast<size_t>(chroma_coded_w) * chroma_vis_h);
  } else {
    for (int row = 0; row < chroma_vis_h; ++row) {
      const uint8_t* u_row = u + static_cast<size_t>(row) * u_stride;
      const uint8_t* v_row = v + static_cast<size_t>(row) * v_stride;
      uint8_t* dst_row = dst_uv + static_cast<size_t>(row) * dst_uv_stride;
      StreamInterleaveUVPairs(u_row, v_row, dst_row,
                              static_cast<size_t>(chroma_vis_w));
      for (int col = chroma_vis_w; col < chroma_coded_w; ++col) {
        dst_row[2 * col] = u_row[chroma_vis_w - 1];
        dst_row[2 * col + 1] = v_row[chroma_vis_w - 1];
      }
    }
  }

  if (chroma_coded_h > chroma_vis_h) {
    const uint8_t* last_u =
        u + static_cast<size_t>(chroma_vis_h - 1) * u_stride;
    const uint8_t* last_v =
        v + static_cast<size_t>(chroma_vis_h - 1) * v_stride;
    for (int row = chroma_vis_h; row < chroma_coded_h; ++row) {
      uint8_t* dst_row = dst_uv + static_cast<size_t>(row) * dst_uv_stride;
      StreamInterleaveUVPairs(last_u, last_v, dst_row,
                              static_cast<size_t>(chroma_vis_w));
      for (int col = chroma_vis_w; col < chroma_coded_w; ++col) {
        dst_row[2 * col] = last_u[chroma_vis_w - 1];
        dst_row[2 * col + 1] = last_v[chroma_vis_w - 1];
      }
    }
  }
}

void StreamCopyI420ToNV12Planes(const uint8_t* y,
                                int y_stride,
                                const uint8_t* u,
                                int u_stride,
                                const uint8_t* v,
                                int v_stride,
                                int width,
                                int height,
                                const gfx::Size& coded_size,
                                uint8_t* dst_y,
                                int dst_y_stride,
                                uint8_t* dst_uv,
                                int dst_uv_stride) {
  const int cw = coded_size.width();
  const int ch = coded_size.height();
  const int chroma_vis_w = (width + 1) / 2;
  const int chroma_vis_h = (height + 1) / 2;
  const int chroma_coded_w = cw / 2;
  const int chroma_coded_h = ch / 2;

  StreamCopyPlane(y, y_stride, dst_y, dst_y_stride, width, height, cw, ch);
  StreamInterleaveUVPlane(u, u_stride, v, v_stride, dst_uv, dst_uv_stride,
                          chroma_vis_w, chroma_vis_h, chroma_coded_w,
                          chroma_coded_h);
  StreamStoreFence();
}

void StreamCopyI420ToMapping(const uint8_t* y,
                             int y_stride,
                             const uint8_t* u,
                             int u_stride,
                             const uint8_t* v,
                             int v_stride,
                             int width,
                             int height,
                             const gfx::Size& coded_size,
                             uint8_t* dst_base) {
  const int cw = coded_size.width();
  const int ch = coded_size.height();
  const int half_coded_w = cw / 2;
  const int half_coded_h = ch / 2;
  const int chroma_vis_w = (width + 1) / 2;
  const int chroma_vis_h = (height + 1) / 2;

  uint8_t* dst_y = dst_base;
  uint8_t* dst_u = dst_y + static_cast<size_t>(cw) * ch;
  uint8_t* dst_v = dst_u + static_cast<size_t>(half_coded_w) * half_coded_h;

  StreamCopyPlane(y, y_stride, dst_y, cw, width, height, cw, ch);
  StreamCopyPlane(u, u_stride, dst_u, half_coded_w, chroma_vis_w, chroma_vis_h,
                  half_coded_w, half_coded_h);
  StreamCopyPlane(v, v_stride, dst_v, half_coded_w, chroma_vis_w, chroma_vis_h,
                  half_coded_w, half_coded_h);
  StreamStoreFence();
}

#if BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
struct LinuxGmbProbeCache {
  base::Lock lock;
  int channel_id GUARDED_BY(lock) = -1;
  // 0 = untested, 1 = SCANOUT_CPU_READ_WRITE, 2 = GPU_READ_CPU_READ_WRITE,
  // -1 = unsupported.
  int mode GUARDED_BY(lock) = 0;
};

int ProbeLinuxNativePixmapNV12(int channel_id,
                               gpu::GpuMemoryBufferManager* gmb_manager) {
  if (!gmb_manager) {
    return -1;
  }
  static base::NoDestructor<LinuxGmbProbeCache> g_cache;
  {
    base::AutoLock lock(g_cache->lock);
    if (g_cache->channel_id == channel_id && g_cache->mode != 0) {
      return g_cache->mode;
    }
  }

  const gfx::Size probe_size(64, 64);
  int detected_mode = -1;
  const gfx::BufferUsage candidates[] = {
      gfx::BufferUsage::SCANOUT_CPU_READ_WRITE,
      gfx::BufferUsage::GPU_READ_CPU_READ_WRITE,
  };
  for (size_t i = 0; i < std::size(candidates); ++i) {
    auto gmb = gmb_manager->CreateGpuMemoryBuffer(
        probe_size, gfx::BufferFormat::YUV_420_BIPLANAR, candidates[i],
        gpu::kNullSurfaceHandle, nullptr);
    if (gmb && gmb->GetType() == gfx::NATIVE_PIXMAP && gmb->Map()) {
      const bool valid_planes =
          gmb->memory(0) != nullptr && gmb->memory(1) != nullptr &&
          gmb->stride(0) >= probe_size.width() &&
          gmb->stride(1) >= probe_size.width();
      gmb->Unmap();
      if (valid_planes) {
        detected_mode = (i == 0) ? 1 : 2;
        break;
      }
    }
  }

  {
    base::AutoLock lock(g_cache->lock);
    g_cache->channel_id = channel_id;
    g_cache->mode = detected_mode;
  }
  return detected_mode;
}
#endif  // BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)

}  // namespace

// ---------------------------------------------------------------------------
// Format helpers
// ---------------------------------------------------------------------------

namespace {

using SlotPixelFormat = ExternalVideoSource::SlotPixelFormat;

bool IsBiplanarSlotFormat(SlotPixelFormat fmt) {
  return fmt == SlotPixelFormat::kNV12 || fmt == SlotPixelFormat::kP010;
}

gfx::BufferFormat ToGfxBufferFormat(SlotPixelFormat fmt) {
  switch (fmt) {
    case SlotPixelFormat::kNV12:
      return gfx::BufferFormat::YUV_420_BIPLANAR;
    case SlotPixelFormat::kP010:
      return gfx::BufferFormat::P010;
    case SlotPixelFormat::kBGRA8:
      return gfx::BufferFormat::BGRA_8888;
    case SlotPixelFormat::kRGBA8:
      return gfx::BufferFormat::RGBA_8888;
  }
  return gfx::BufferFormat::YUV_420_BIPLANAR;
}

media::VideoPixelFormat ToMediaVideoPixelFormat(SlotPixelFormat fmt) {
  switch (fmt) {
    case SlotPixelFormat::kNV12:
      return media::PIXEL_FORMAT_NV12;
    case SlotPixelFormat::kP010:
      return media::PIXEL_FORMAT_P016LE;
    case SlotPixelFormat::kBGRA8:
      // VideoResourceUpdater maps PIXEL_FORMAT_XRGB -> BGRA_8888 + opaque RGB,
      // avoiding unwanted transparency if a video SDK leaves Alpha == 0.
      return media::PIXEL_FORMAT_XRGB;
    case SlotPixelFormat::kRGBA8:
      return media::PIXEL_FORMAT_XBGR;
  }
  return media::PIXEL_FORMAT_NV12;
}

bool FromExternalGpuFormat(electron_external_video_gpu_format_t fmt,
                      SlotPixelFormat* out) {
  switch (fmt) {
    case ELECTRON_EXT_GPU_FORMAT_NV12:
      *out = SlotPixelFormat::kNV12;
      return true;
    case ELECTRON_EXT_GPU_FORMAT_P010:
      *out = SlotPixelFormat::kP010;
      return true;
    case ELECTRON_EXT_GPU_FORMAT_BGRA8:
      *out = SlotPixelFormat::kBGRA8;
      return true;
    case ELECTRON_EXT_GPU_FORMAT_RGBA8:
      *out = SlotPixelFormat::kRGBA8;
      return true;
    default:
      return false;
  }
}

gfx::ColorSpace ResolveGpuFrameColorSpace(
    const electron_external_video_color_t* color,
    int height,
    SlotPixelFormat fmt) {
  if (!IsBiplanarSlotFormat(fmt)) {
    if (!color) {
      return gfx::ColorSpace::CreateSRGB();
    }
    gfx::ColorSpace cs = ToGfxColorSpace(color, height).GetAsFullRangeRGB();
    return cs.IsValid() ? cs : gfx::ColorSpace::CreateSRGB();
  }
  return ToGfxColorSpace(color, height);
}

bool ComputeAndValidateVisibleRect(const electron_external_video_gpu_frame_t& frame,
                                   const gfx::Size& coded_size,
                                   const gfx::Size& max_size,
                                   SlotPixelFormat fmt,
                                   gfx::Rect* out_visible_rect) {
  if (coded_size.width() <= 0 || coded_size.height() <= 0 ||
      coded_size.width() > max_size.width() ||
      coded_size.height() > max_size.height() ||
      coded_size.width() > kMaxHardwareTextureDimension ||
      coded_size.height() > kMaxHardwareTextureDimension) {
    return false;
  }
  if (!gpu::IsImageSizeValidForGpuMemoryBufferFormat(coded_size,
                                                     ToGfxBufferFormat(fmt))) {
    return false;
  }

  const int vx = frame.visible_x;
  const int vy = frame.visible_y;
  if (vx < 0 || vy < 0 || vx >= coded_size.width() ||
      vy >= coded_size.height()) {
    return false;
  }
  const int vw =
      (frame.visible_width == 0) ? (coded_size.width() - vx) : frame.visible_width;
  const int vh = (frame.visible_height == 0) ? (coded_size.height() - vy)
                                             : frame.visible_height;
  if (vw <= 0 || vh <= 0 || vx + vw > coded_size.width() ||
      vy + vh > coded_size.height()) {
    return false;
  }
  if (IsBiplanarSlotFormat(fmt) && ((vx & 1) != 0 || (vy & 1) != 0)) {
    return false;
  }

  const gfx::Rect vis(vx, vy, vw, vh);
  if (!media::VideoFrame::IsValidConfig(ToMediaVideoPixelFormat(fmt),
                                        media::VideoFrame::STORAGE_OPAQUE,
                                        coded_size, vis, vis.size())) {
    return false;
  }
  *out_visible_rect = vis;
  return true;
}

#if BUILDFLAG(IS_WIN)
CHROME_LUID QueryCurrentActiveGpuLuid() {
  if (content::GpuDataManager::Initialized()) {
    auto* mgr = content::GpuDataManager::GetInstance();
    if (mgr) {
      return mgr->GetGPUInfo().active_gpu().luid;
    }
  }
  return CHROME_LUID{0, 0};
}
#endif

}  // namespace

// ---------------------------------------------------------------------------
// Windows D3D11 + D3D12 Async Hardware DMA & VRAM Texture Copier
// ---------------------------------------------------------------------------

#if BUILDFLAG(IS_WIN)
class ExternalVideoSource::SharedD3D12CopyUploader
    : public base::RefCountedThreadSafe<
          ExternalVideoSource::SharedD3D12CopyUploader> {
 public:
  enum class UploadStatus {
    kSubmitted,
    kTransientDrop,
    kFatalError,
  };

  using CompletionCallback = base::OnceCallback<void(bool success)>;

  static scoped_refptr<SharedD3D12CopyUploader> GetOrCreate(
      const CHROME_LUID& target_luid) {
    struct SingletonHolder {
      base::Lock lock;
      scoped_refptr<SharedD3D12CopyUploader> instance GUARDED_BY(lock);
    };
    static base::NoDestructor<SingletonHolder> g_holder;

    base::AutoLock lock(g_holder->lock);
    if (g_holder->instance &&
        g_holder->instance->MatchesAndHealthy(target_luid)) {
      return g_holder->instance;
    }
    g_holder->instance = CreateInternal(target_luid);
    return g_holder->instance;
  }

  bool IsDeviceHealthy() const {
    return !device_failed_.load(std::memory_order_acquire) && d3d11_device_ &&
           d3d12_device_ &&
           SUCCEEDED(d3d11_device_->GetDeviceRemovedReason()) &&
           SUCCEEDED(d3d12_device_->GetDeviceRemovedReason());
  }

  static DXGI_FORMAT ToSlotDxgiFormat(SlotPixelFormat fmt) {
    switch (fmt) {
      case SlotPixelFormat::kNV12:
      case SlotPixelFormat::kP010:
        // Chromium 109's D3DImageBackingFactory supports NV12, BGRA8, RGBA8;
        // P010 inputs are converted on-GPU via ID3D11VideoProcessorBlt -> NV12.
        return DXGI_FORMAT_NV12;
      case SlotPixelFormat::kBGRA8:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
      case SlotPixelFormat::kRGBA8:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    return DXGI_FORMAT_NV12;
  }

  static bool ClassifyDxgiFormat(DXGI_FORMAT dxgi_fmt,
                                 SlotPixelFormat* out_slot_fmt,
                                 bool* out_direct_copy_ok) {
    switch (dxgi_fmt) {
      case DXGI_FORMAT_NV12:
        *out_slot_fmt = SlotPixelFormat::kNV12;
        *out_direct_copy_ok = true;
        return true;
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        *out_slot_fmt = SlotPixelFormat::kBGRA8;
        *out_direct_copy_ok = true;
        return true;
      case DXGI_FORMAT_B8G8R8X8_UNORM:
      case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        *out_slot_fmt = SlotPixelFormat::kBGRA8;
        *out_direct_copy_ok = false;  // VideoProcessorBlt converts BGRX -> BGRA
        return true;
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        *out_slot_fmt = SlotPixelFormat::kRGBA8;
        *out_direct_copy_ok = true;
        return true;
      case DXGI_FORMAT_P010:
      case DXGI_FORMAT_P016:
      case DXGI_FORMAT_YUY2:
      case DXGI_FORMAT_AYUV:
        *out_slot_fmt = SlotPixelFormat::kNV12;
        *out_direct_copy_ok = false;  // VideoProcessorBlt converts -> NV12
        return true;
      default:
        return false;
    }
  }

  bool OpenExternalSharedTexture(
      HANDLE raw_handle,
      int32_t is_nt_handle,
      Microsoft::WRL::ComPtr<ID3D11Texture2D>* out_tex,
      D3D11_TEXTURE2D_DESC* out_desc,
      bool* out_opened_as_nt) {
    if (!raw_handle || !IsDeviceHealthy()) {
      return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    bool opened_nt = false;
    if (is_nt_handle > 0) {
      Microsoft::WRL::ComPtr<ID3D11Device1> dev1;
      if (FAILED(d3d11_device_.As(&dev1)) || !dev1 ||
          FAILED(dev1->OpenSharedResource1(raw_handle, IID_PPV_ARGS(&tex))) ||
          !tex) {
        return false;
      }
      opened_nt = true;
    } else {
      // Try legacy D3D11_RESOURCE_MISC_SHARED handle first (PlayM4 default),
      // then fall back to NT handle (MISC_SHARED_NTHANDLE).
      if (SUCCEEDED(
              d3d11_device_->OpenSharedResource(raw_handle, IID_PPV_ARGS(&tex))) &&
          tex) {
        opened_nt = false;
      } else {
        Microsoft::WRL::ComPtr<ID3D11Device1> dev1;
        if (FAILED(d3d11_device_.As(&dev1)) || !dev1 ||
            FAILED(dev1->OpenSharedResource1(raw_handle, IID_PPV_ARGS(&tex))) ||
            !tex) {
          return false;
        }
        opened_nt = true;
      }
    }

    D3D11_TEXTURE2D_DESC desc = {};
    tex->GetDesc(&desc);
    if (desc.Width == 0 || desc.Height == 0) {
      return false;
    }
    *out_tex = std::move(tex);
    *out_desc = desc;
    if (out_opened_as_nt) {
      *out_opened_as_nt = opened_nt;
    }
    return true;
  }

  bool CreateSharedSlotTexture(
      const gfx::Size& coded_size,
      SlotPixelFormat slot_format,
      Microsoft::WRL::ComPtr<ID3D11Texture2D>* out_d3d11_tex,
      Microsoft::WRL::ComPtr<ID3D12Resource>* out_d3d12_res,
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT out_footprints[2],
      UINT64* out_total_bytes,
      base::win::ScopedHandle* out_dxgi_handle) {
    if (!IsDeviceHealthy()) {
      return false;
    }

    const DXGI_FORMAT dxgi_fmt = ToSlotDxgiFormat(slot_format);
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(coded_size.width());
    desc.Height = static_cast<UINT>(coded_size.height());
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = dxgi_fmt;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags =
        D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex11;
    HRESULT hr = d3d11_device_->CreateTexture2D(&desc, nullptr, &tex11);
    if (FAILED(hr) || !tex11) {
      return false;
    }

    Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res;
    if (FAILED(tex11.As(&dxgi_res)) || !dxgi_res) {
      return false;
    }

    HANDLE raw_handle = nullptr;
    hr = dxgi_res->CreateSharedHandle(
        nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        nullptr, &raw_handle);
    if (FAILED(hr) || !raw_handle) {
      return false;
    }
    base::win::ScopedHandle scoped_handle(raw_handle);

    Microsoft::WRL::ComPtr<ID3D12Resource> tex12;
    UINT64 total_bytes = 0;
    if (dxgi_fmt == DXGI_FORMAT_NV12) {
      hr = d3d12_device_->OpenSharedHandle(scoped_handle.Get(),
                                           IID_PPV_ARGS(&tex12));
      if (FAILED(hr) || !tex12) {
        return false;
      }
      const D3D12_RESOURCE_DESC tex12_desc = tex12->GetDesc();
      UINT num_rows[2] = {};
      UINT64 row_sizes[2] = {};
      d3d12_device_->GetCopyableFootprints(&tex12_desc, 0, 2, 0, out_footprints,
                                           num_rows, row_sizes, &total_bytes);
      if (total_bytes == 0) {
        return false;
      }
    }

    *out_d3d11_tex = std::move(tex11);
    *out_d3d12_res = std::move(tex12);
    *out_total_bytes = total_bytes;
    *out_dxgi_handle = std::move(scoped_handle);
    return true;
  }

  bool CreateColdStartCopyInVram(
      ID3D11Texture2D* src_tex,
      const D3D11_TEXTURE2D_DESC& src_desc,
      SlotPixelFormat dst_slot_format,
      bool direct_copy_ok,
      uint64_t keyed_acq,
      uint64_t keyed_rel,
      Microsoft::WRL::ComPtr<ID3D11Texture2D>* out_temp_tex) {
    if (!src_tex || !IsDeviceHealthy()) {
      return false;
    }
    D3D11_TEXTURE2D_DESC dst_desc = {};
    dst_desc.Width = src_desc.Width;
    dst_desc.Height = src_desc.Height;
    dst_desc.MipLevels = 1;
    dst_desc.ArraySize = 1;
    dst_desc.Format = ToSlotDxgiFormat(dst_slot_format);
    dst_desc.SampleDesc.Count = 1;
    dst_desc.Usage = D3D11_USAGE_DEFAULT;
    dst_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> temp_tex;
    if (FAILED(d3d11_device_->CreateTexture2D(&dst_desc, nullptr, &temp_tex)) ||
        !temp_tex) {
      return false;
    }
    if (!ExecuteD3D11CopyOrBltSync(src_tex, src_desc, temp_tex.Get(), dst_desc,
                                   direct_copy_ok, keyed_acq, keyed_rel,
                                   /*wait_until_gpu_done=*/true,
                                   /*out_signaled_fence=*/nullptr)) {
      return false;
    }
    *out_temp_tex = std::move(temp_tex);
    return true;
  }

  UploadStatus SubmitGpuTextureCopy(
      ID3D11Texture2D* src_tex,
      const D3D11_TEXTURE2D_DESC& src_desc,
      Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_slot_tex,
      SlotPixelFormat dst_slot_format,
      bool direct_copy_ok,
      uint64_t keyed_acq,
      uint64_t keyed_rel,
      bool wait_until_gpu_done,
      CompletionCallback on_complete) {
    if (!src_tex || !dst_slot_tex || !IsDeviceHealthy()) {
      return UploadStatus::kFatalError;
    }
    D3D11_TEXTURE2D_DESC dst_desc = {};
    dst_slot_tex->GetDesc(&dst_desc);
    if (dst_desc.Format != ToSlotDxgiFormat(dst_slot_format)) {
      return UploadStatus::kFatalError;
    }

    uint64_t signaled_fv = 0;
    if (!ExecuteD3D11CopyOrBltSync(src_tex, src_desc, dst_slot_tex.Get(),
                                   dst_desc, direct_copy_ok, keyed_acq,
                                   keyed_rel, wait_until_gpu_done,
                                   &signaled_fv)) {
      return IsDeviceHealthy() ? UploadStatus::kTransientDrop
                               : UploadStatus::kFatalError;
    }

    if (signaled_fv == 0) {
      // Either wait_until_gpu_done already waited for GPU copy completion, or
      // D3D11->D3D12 shared fence is unavailable.
      std::move(on_complete).Run(true);
      return UploadStatus::kSubmitted;
    }

    {
      base::AutoLock q_lock(queue_lock_);
      if (device_failed_.load(std::memory_order_acquire)) {
        return UploadStatus::kFatalError;
      }
      Microsoft::WRL::ComPtr<IUnknown> keep_alive;
      dst_slot_tex.As(&keep_alive);
      pending_copies_.push_back({signaled_fv, kInvalidUploadSlot,
                                 std::move(keep_alive),
                                 std::move(on_complete)});
      queue_cv_.Signal();
    }
    return UploadStatus::kSubmitted;
  }

  UploadStatus SubmitAsyncUploadNV12(
      Microsoft::WRL::ComPtr<ID3D12Resource> dst_d3d12_res,
      const D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2],
      UINT64 total_upload_bytes,
      const gfx::Size& coded_size,
      const uint8_t* y,
      int y_stride,
      const uint8_t* u,
      int u_stride,
      const uint8_t* v,
      int v_stride,
      int width,
      int height,
      CompletionCallback on_complete) {
    if (!dst_d3d12_res || !IsDeviceHealthy()) {
      return UploadStatus::kFatalError;
    }

    size_t upload_idx = 0;
    if (!TryAcquireUploadSlotIndex(&upload_idx)) {
      return IsDeviceHealthy() ? UploadStatus::kTransientDrop
                               : UploadStatus::kFatalError;
    }
    UploadBufferSlot& up = upload_slots_[upload_idx];

    if (!EnsureUploadSlotCapacity(&up, total_upload_bytes)) {
      ReturnUploadSlotIndex(upload_idx);
      return IsDeviceHealthy() ? UploadStatus::kTransientDrop
                               : UploadStatus::kFatalError;
    }

    uint8_t* dst_y = up.cpu_ptr + footprints[0].Offset;
    uint8_t* dst_uv = up.cpu_ptr + footprints[1].Offset;
    StreamCopyI420ToNV12Planes(
        y, y_stride, u, u_stride, v, v_stride, width, height, coded_size, dst_y,
        static_cast<int>(footprints[0].Footprint.RowPitch), dst_uv,
        static_cast<int>(footprints[1].Footprint.RowPitch));

    if (FAILED(up.cmd_allocator->Reset()) ||
        FAILED(up.cmd_list->Reset(up.cmd_allocator.Get(), nullptr))) {
      ReturnUploadSlotIndex(upload_idx);
      return UploadStatus::kFatalError;
    }

    for (UINT plane = 0; plane < 2; ++plane) {
      D3D12_TEXTURE_COPY_LOCATION dst_loc = {};
      dst_loc.pResource = dst_d3d12_res.Get();
      dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst_loc.SubresourceIndex = plane;

      D3D12_TEXTURE_COPY_LOCATION src_loc = {};
      src_loc.pResource = up.upload_buffer.Get();
      src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      src_loc.PlacedFootprint = footprints[plane];

      up.cmd_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    }

    if (FAILED(up.cmd_list->Close())) {
      ReturnUploadSlotIndex(upload_idx);
      return UploadStatus::kFatalError;
    }

    {
      base::AutoLock lock(queue_lock_);
      if (device_failed_.load(std::memory_order_acquire)) {
        return UploadStatus::kFatalError;
      }
      ID3D12CommandList* cmd_lists[] = {up.cmd_list.Get()};
      copy_queue_->ExecuteCommandLists(1, cmd_lists);
      const uint64_t fv = AllocateFenceValue();
      if (FAILED(copy_queue_->Signal(fence_.Get(), fv))) {
        MarkDeviceFailed();
        return UploadStatus::kFatalError;
      }
      Microsoft::WRL::ComPtr<IUnknown> keep_alive;
      dst_d3d12_res.As(&keep_alive);
      pending_copies_.push_back(
          {fv, upload_idx, std::move(keep_alive), std::move(on_complete)});
      queue_cv_.Signal();
    }
    return UploadStatus::kSubmitted;
  }

 private:
  friend class base::RefCountedThreadSafe<SharedD3D12CopyUploader>;

  static constexpr size_t kMaxUploadSlots = (sizeof(void*) == 4) ? 12u : 32u;
  static constexpr size_t kInvalidUploadSlot = static_cast<size_t>(-1);

  struct UploadBufferSlot {
    UINT64 capacity_bytes = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> upload_buffer;
    uint8_t* cpu_ptr = nullptr;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> cmd_allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd_list;
  };

  struct PendingCopy {
    uint64_t fence_value;
    size_t upload_slot_idx;
    Microsoft::WRL::ComPtr<IUnknown> dst_keep_alive;
    CompletionCallback on_complete;
  };

  SharedD3D12CopyUploader(
      const CHROME_LUID& luid,
      Microsoft::WRL::ComPtr<ID3D11Device> d3d11_device,
      Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d11_context,
      Microsoft::WRL::ComPtr<ID3D11DeviceContext4> d3d11_context4,
      Microsoft::WRL::ComPtr<ID3D11Fence> d3d11_fence,
      Microsoft::WRL::ComPtr<ID3D11Fence> d3d11_sync_fence,
      base::win::ScopedHandle d3d11_sync_event,
      Microsoft::WRL::ComPtr<ID3D11Query> d3d11_sync_query,
      Microsoft::WRL::ComPtr<ID3D12Device> d3d12_device,
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> copy_queue,
      Microsoft::WRL::ComPtr<ID3D12Fence> fence,
      base::win::ScopedHandle fence_event)
      : luid_(luid),
        d3d11_device_(std::move(d3d11_device)),
        d3d11_context_(std::move(d3d11_context)),
        d3d11_context4_(std::move(d3d11_context4)),
        d3d11_fence_(std::move(d3d11_fence)),
        d3d11_sync_fence_(std::move(d3d11_sync_fence)),
        d3d11_sync_event_(std::move(d3d11_sync_event)),
        d3d11_sync_query_(std::move(d3d11_sync_query)),
        d3d12_device_(std::move(d3d12_device)),
        copy_queue_(std::move(copy_queue)),
        fence_(std::move(fence)),
        fence_event_(std::move(fence_event)),
        queue_cv_(&queue_lock_) {
    for (size_t i = 0; i < kMaxUploadSlots; ++i) {
      free_upload_indices_.push_back(i);
    }
  }

  ~SharedD3D12CopyUploader() {
    for (auto& slot : upload_slots_) {
      if (slot.upload_buffer && slot.cpu_ptr) {
        slot.upload_buffer->Unmap(0, nullptr);
        slot.cpu_ptr = nullptr;
      }
    }
  }

  uint64_t AllocateFenceValue() {
    return next_fence_value_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  bool ExecuteD3D11CopyOrBltSync(ID3D11Texture2D* src_tex,
                                 const D3D11_TEXTURE2D_DESC& src_desc,
                                 ID3D11Texture2D* dst_tex,
                                 const D3D11_TEXTURE2D_DESC& dst_desc,
                                 bool direct_copy_ok,
                                 uint64_t keyed_acq,
                                 uint64_t keyed_rel,
                                 bool wait_until_gpu_done,
                                 uint64_t* out_signaled_fence) {
    if (out_signaled_fence) {
      *out_signaled_fence = 0;
    }

    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
    const bool has_keyed_mutex =
        (src_desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0 &&
        SUCCEEDED(src_tex->QueryInterface(IID_PPV_ARGS(&keyed_mutex))) &&
        keyed_mutex;

    // On WDDM 2.7+ Hardware-Accelerated GPU Scheduling, separate D3D11 devices
    // sharing a keyless D3D11_RESOURCE_MISC_SHARED texture execute on
    // independent GPU rings without implicit cross-device ordering. When the
    // caller relies on copy-on-push (no release_callback and no KeyedMutex),
    // wait for our VRAM copy to complete (~0.05 ms) before returning so the
    // caller can safely overwrite or destroy its texture immediately.
    const bool need_sync_gpu_wait = wait_until_gpu_done && !has_keyed_mutex;
    uint64_t sync_fv = 0;

    {
      base::AutoLock ctx_lock(d3d11_ctx_lock_);
      if (!d3d11_context_ || !IsDeviceHealthy()) {
        return false;
      }

      if (has_keyed_mutex) {
        const HRESULT acq_hr = keyed_mutex->AcquireSync(keyed_acq, 100);
        if (acq_hr != S_OK) {
          LOG(WARNING) << "electron_external_video: IDXGIKeyedMutex::AcquireSync("
                       << keyed_acq << ") failed/timed out: 0x" << std::hex
                       << acq_hr;
          return false;
        }
      }

      bool copy_ok = false;
      if (direct_copy_ok && src_desc.ArraySize == 1 &&
          src_desc.Width == dst_desc.Width &&
          src_desc.Height == dst_desc.Height) {
        d3d11_context_->CopyResource(dst_tex, src_tex);
        copy_ok = true;
      } else {
        copy_ok =
            RunVideoProcessorBltLocked(src_tex, src_desc, dst_tex, dst_desc);
      }

      if (has_keyed_mutex) {
        keyed_mutex->ReleaseSync(keyed_rel);
      }

      if (!copy_ok) {
        return false;
      }

      // Many Windows video SDKs (e.g. PlayM4) output BGRA8/RGBA8 textures with
      // Alpha == 0. Force Alpha = 1.0 (write-masked to the A channel only, so
      // RGB bits remain untouched) so both Viz DirectComposition and Canvas2D
      // drawImage() always treat the video frame as opaque.
      if (dst_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
          dst_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
        ForceOpaqueAlphaLocked(dst_tex, dst_desc);
      }

      if (need_sync_gpu_wait) {
        if (d3d11_context4_ && d3d11_sync_fence_ &&
            d3d11_sync_event_.IsValid()) {
          const uint64_t candidate_fv = ++next_d3d11_sync_fv_;
          if (SUCCEEDED(d3d11_context4_->Signal(d3d11_sync_fence_.Get(),
                                                candidate_fv))) {
            sync_fv = candidate_fv;
          }
          d3d11_context_->Flush();
        } else if (d3d11_sync_query_) {
          d3d11_context_->End(d3d11_sync_query_.Get());
          d3d11_context_->Flush();
          BOOL query_done = FALSE;
          const auto deadline = base::TimeTicks::Now() + base::Milliseconds(200);
          while (d3d11_context_->GetData(d3d11_sync_query_.Get(), &query_done,
                                         sizeof(query_done), 0) == S_FALSE) {
            if (base::TimeTicks::Now() >= deadline || !IsDeviceHealthy()) {
              break;
            }
            ::SwitchToThread();
          }
        } else {
          d3d11_context_->Flush();
        }
      } else {
        if (out_signaled_fence && d3d11_context4_ && d3d11_fence_) {
          const uint64_t fv = AllocateFenceValue();
          if (SUCCEEDED(d3d11_context4_->Signal(d3d11_fence_.Get(), fv))) {
            *out_signaled_fence = fv;
          }
        }
        d3d11_context_->Flush();
      }
    }

    if (sync_fv > 0) {
      base::AutoLock wait_lock(d3d11_sync_wait_lock_);
      while (!device_failed_.load(std::memory_order_acquire)) {
        const UINT64 done_val = d3d11_sync_fence_->GetCompletedValue();
        if (done_val == UINT64_MAX) {
          MarkDeviceFailed();
          return false;
        }
        if (done_val >= sync_fv) {
          break;
        }
        if (!IsDeviceHealthy() ||
            FAILED(d3d11_sync_fence_->SetEventOnCompletion(
                sync_fv, d3d11_sync_event_.Get()))) {
          MarkDeviceFailed();
          return false;
        }
        ::WaitForSingleObject(d3d11_sync_event_.Get(), 200);
      }
    }
    return IsDeviceHealthy();
  }

  bool RunVideoProcessorBltLocked(ID3D11Texture2D* src_tex,
                                  const D3D11_TEXTURE2D_DESC& src_desc,
                                  ID3D11Texture2D* dst_tex,
                                  const D3D11_TEXTURE2D_DESC& dst_desc)
      EXCLUSIVE_LOCKS_REQUIRED(d3d11_ctx_lock_) {
    if (!video_device_ || !video_context_) {
      if (FAILED(d3d11_device_.As(&video_device_)) ||
          FAILED(d3d11_context_.As(&video_context_)) || !video_device_ ||
          !video_context_) {
        return false;
      }
    }

    if (!vp_enum_ || !video_processor_ || vp_in_w_ != src_desc.Width ||
        vp_in_h_ != src_desc.Height || vp_out_w_ != dst_desc.Width ||
        vp_out_h_ != dst_desc.Height) {
      video_processor_.Reset();
      vp_enum_.Reset();

      D3D11_VIDEO_PROCESSOR_CONTENT_DESC content_desc = {};
      content_desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
      content_desc.InputWidth = src_desc.Width;
      content_desc.InputHeight = src_desc.Height;
      content_desc.OutputWidth = dst_desc.Width;
      content_desc.OutputHeight = dst_desc.Height;
      content_desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

      if (FAILED(video_device_->CreateVideoProcessorEnumerator(&content_desc,
                                                               &vp_enum_)) ||
          !vp_enum_ ||
          FAILED(video_device_->CreateVideoProcessor(vp_enum_.Get(), 0,
                                                     &video_processor_)) ||
          !video_processor_) {
        vp_enum_.Reset();
        video_processor_.Reset();
        return false;
      }
      vp_in_w_ = src_desc.Width;
      vp_in_h_ = src_desc.Height;
      vp_out_w_ = dst_desc.Width;
      vp_out_h_ = dst_desc.Height;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in_view_desc = {};
    in_view_desc.FourCC = 0;
    in_view_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    in_view_desc.Texture2D.MipSlice = 0;
    in_view_desc.Texture2D.ArraySlice = 0;

    Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> in_view;
    if (FAILED(video_device_->CreateVideoProcessorInputView(
            src_tex, vp_enum_.Get(), &in_view_desc, &in_view)) ||
        !in_view) {
      return false;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_view_desc = {};
    out_view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    out_view_desc.Texture2D.MipSlice = 0;

    Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> out_view;
    if (FAILED(video_device_->CreateVideoProcessorOutputView(
            dst_tex, vp_enum_.Get(), &out_view_desc, &out_view)) ||
        !out_view) {
      return false;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.pInputSurface = in_view.Get();
    return SUCCEEDED(video_context_->VideoProcessorBlt(
        video_processor_.Get(), out_view.Get(), 0, 1, &stream));
  }

  void ForceOpaqueAlphaLocked(ID3D11Texture2D* dst_tex,
                              const D3D11_TEXTURE2D_DESC& dst_desc)
      EXCLUSIVE_LOCKS_REQUIRED(d3d11_ctx_lock_) {
    // Precompiled stripped vs_4_0 / ps_4_0 fullscreen triangle outputting
    // float4(0, 0, 0, 1) with RenderTargetWriteMask = COLOR_WRITE_ENABLE_ALPHA.
    alignas(4) static const uint8_t kAlphaFillVS[404] = {
        68,  88,  66,  67,  204, 26,  106, 34,  49,  3,   239, 240, 157, 159,
        136, 15,  14,  95,  234, 211, 1,   0,   0,   0,   148, 1,   0,   0,
        3,   0,   0,   0,   44,  0,   0,   0,   96,  0,   0,   0,   148, 0,
        0,   0,   73,  83,  71,  78,  44,  0,   0,   0,   1,   0,   0,   0,
        8,   0,   0,   0,   32,  0,   0,   0,   0,   0,   0,   0,   6,   0,
        0,   0,   1,   0,   0,   0,   0,   0,   0,   0,   1,   1,   0,   0,
        83,  86,  95,  86,  101, 114, 116, 101, 120, 73,  68,  0,   79,  83,
        71,  78,  44,  0,   0,   0,   1,   0,   0,   0,   8,   0,   0,   0,
        32,  0,   0,   0,   0,   0,   0,   0,   1,   0,   0,   0,   3,   0,
        0,   0,   0,   0,   0,   0,   15,  0,   0,   0,   83,  86,  95,  80,
        111, 115, 105, 116, 105, 111, 110, 0,   83,  72,  68,  82,  248, 0,
        0,   0,   64,  0,   1,   0,   62,  0,   0,   0,   96,  0,   0,   4,
        18,  16,  16,  0,   0,   0,   0,   0,   6,   0,   0,   0,   103, 0,
        0,   4,   242, 32,  16,  0,   0,   0,   0,   0,   1,   0,   0,   0,
        104, 0,   0,   2,   1,   0,   0,   0,   41,  0,   0,   7,   18,  0,
        16,  0,   0,   0,   0,   0,   10,  16,  16,  0,   0,   0,   0,   0,
        1,   64,  0,   0,   1,   0,   0,   0,   1,   0,   0,   7,   18,  0,
        16,  0,   0,   0,   0,   0,   10,  0,   16,  0,   0,   0,   0,   0,
        1,   64,  0,   0,   2,   0,   0,   0,   1,   0,   0,   7,   66,  0,
        16,  0,   0,   0,   0,   0,   10,  16,  16,  0,   0,   0,   0,   0,
        1,   64,  0,   0,   2,   0,   0,   0,   86,  0,   0,   5,   50,  0,
        16,  0,   0,   0,   0,   0,   134, 0,   16,  0,   0,   0,   0,   0,
        50,  0,   0,   15,  50,  32,  16,  0,   0,   0,   0,   0,   70,  0,
        16,  0,   0,   0,   0,   0,   2,   64,  0,   0,   0,   0,   0,   64,
        0,   0,   0,   192, 0,   0,   0,   0,   0,   0,   0,   0,   2,   64,
        0,   0,   0,   0,   128, 191, 0,   0,   128, 63,  0,   0,   0,   0,
        0,   0,   0,   0,   54,  0,   0,   8,   194, 32,  16,  0,   0,   0,
        0,   0,   2,   64,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   128, 63,  62,  0,   0,   1};
    alignas(4) static const uint8_t kAlphaFillPS[176] = {
        68,  88,  66,  67,  201, 62,  226, 70,  6,   89,  205, 57,  52,  196,
        92,  178, 74,  173, 220, 224, 1,   0,   0,   0,   176, 0,   0,   0,
        3,   0,   0,   0,   44,  0,   0,   0,   60,  0,   0,   0,   112, 0,
        0,   0,   73,  83,  71,  78,  8,   0,   0,   0,   0,   0,   0,   0,
        8,   0,   0,   0,   79,  83,  71,  78,  44,  0,   0,   0,   1,   0,
        0,   0,   8,   0,   0,   0,   32,  0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   3,   0,   0,   0,   0,   0,   0,   0,   15,  0,
        0,   0,   83,  86,  95,  84,  97,  114, 103, 101, 116, 0,   171, 171,
        83,  72,  68,  82,  56,  0,   0,   0,   64,  0,   0,   0,   14,  0,
        0,   0,   101, 0,   0,   3,   242, 32,  16,  0,   0,   0,   0,   0,
        54,  0,   0,   8,   242, 32,  16,  0,   0,   0,   0,   0,   2,   64,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   128, 63,  62,  0,   0,   1};

    if (!alpha_vs_ || !alpha_ps_ || !alpha_blend_state_ || !alpha_rast_state_) {
      if (FAILED(d3d11_device_->CreateVertexShader(
              kAlphaFillVS, sizeof(kAlphaFillVS), nullptr, &alpha_vs_)) ||
          FAILED(d3d11_device_->CreatePixelShader(
              kAlphaFillPS, sizeof(kAlphaFillPS), nullptr, &alpha_ps_))) {
        return;
      }
      CD3D11_BLEND_DESC bd(D3D11_DEFAULT);
      bd.RenderTarget[0].BlendEnable = FALSE;
      bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
      if (FAILED(d3d11_device_->CreateBlendState(&bd, &alpha_blend_state_))) {
        return;
      }
      CD3D11_RASTERIZER_DESC rd(D3D11_DEFAULT);
      rd.CullMode = D3D11_CULL_NONE;
      if (FAILED(
              d3d11_device_->CreateRasterizerState(&rd, &alpha_rast_state_))) {
        return;
      }
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
    rtv_desc.Format = dst_desc.Format;
    rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtv_desc.Texture2D.MipSlice = 0;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(d3d11_device_->CreateRenderTargetView(dst_tex, &rtv_desc,
                                                     &rtv)) ||
        !rtv) {
      return;
    }

    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<FLOAT>(dst_desc.Width);
    vp.Height = static_cast<FLOAT>(dst_desc.Height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    ID3D11RenderTargetView* rtv_ptr = rtv.Get();
    d3d11_context_->OMSetRenderTargets(1, &rtv_ptr, nullptr);
    d3d11_context_->OMSetBlendState(alpha_blend_state_.Get(), nullptr,
                                    0xffffffffu);
    d3d11_context_->RSSetState(alpha_rast_state_.Get());
    d3d11_context_->RSSetViewports(1, &vp);
    d3d11_context_->IASetInputLayout(nullptr);
    d3d11_context_->IASetPrimitiveTopology(
        D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3d11_context_->VSSetShader(alpha_vs_.Get(), nullptr, 0);
    d3d11_context_->PSSetShader(alpha_ps_.Get(), nullptr, 0);
    d3d11_context_->Draw(3, 0);

    ID3D11RenderTargetView* null_rtv = nullptr;
    d3d11_context_->OMSetRenderTargets(1, &null_rtv, nullptr);
  }

  void StartWaiterThread() {
    AddRef();
    std::thread(&SharedD3D12CopyUploader::WaiterThreadMain, this).detach();
  }

  void MarkDeviceFailed() {
    device_failed_.store(true, std::memory_order_release);
    base::AutoLock lock(queue_lock_);
    queue_cv_.Broadcast();
  }

  void WaiterThreadMain() {
    for (;;) {
      PendingCopy item;
      {
        base::AutoLock lock(queue_lock_);
        while (pending_copies_.empty() &&
               !device_failed_.load(std::memory_order_acquire)) {
          queue_cv_.Wait();
        }
        if (pending_copies_.empty() &&
            device_failed_.load(std::memory_order_acquire)) {
          break;
        }
        item = std::move(pending_copies_.front());
        pending_copies_.pop_front();
      }

      bool completed = false;
      while (!device_failed_.load(std::memory_order_acquire)) {
        const UINT64 done_val = fence_->GetCompletedValue();
        if (done_val == UINT64_MAX) {
          MarkDeviceFailed();
          break;
        }
        if (done_val >= item.fence_value) {
          completed = IsDeviceHealthy();
          if (!completed) {
            MarkDeviceFailed();
          }
          break;
        }
        if (!IsDeviceHealthy() ||
            FAILED(fence_->SetEventOnCompletion(item.fence_value,
                                                fence_event_.Get()))) {
          MarkDeviceFailed();
          break;
        }
        ::WaitForSingleObject(fence_event_.Get(), 500);
      }

      if (completed && item.upload_slot_idx != kInvalidUploadSlot) {
        ReturnUploadSlotIndex(item.upload_slot_idx);
      }
      item.dst_keep_alive.Reset();
      if (item.on_complete) {
        std::move(item.on_complete).Run(completed);
      }
    }

    for (auto& slot : upload_slots_) {
      if (slot.upload_buffer && slot.cpu_ptr) {
        slot.upload_buffer->Unmap(0, nullptr);
        slot.cpu_ptr = nullptr;
      }
      slot.upload_buffer.Reset();
      slot.cmd_list.Reset();
      slot.cmd_allocator.Reset();
      slot.capacity_bytes = 0;
    }
    {
      base::AutoLock ctx_lock(d3d11_ctx_lock_);
      alpha_rast_state_.Reset();
      alpha_blend_state_.Reset();
      alpha_ps_.Reset();
      alpha_vs_.Reset();
      video_processor_.Reset();
      vp_enum_.Reset();
      video_context_.Reset();
      video_device_.Reset();
      d3d11_sync_query_.Reset();
      d3d11_sync_fence_.Reset();
      d3d11_fence_.Reset();
      d3d11_context4_.Reset();
      d3d11_context_.Reset();
    }
    fence_.Reset();
    copy_queue_.Reset();
    d3d12_device_.Reset();
    d3d11_device_.Reset();
    Release();
  }

  bool TryAcquireUploadSlotIndex(size_t* out_idx) {
    base::AutoLock lock(pool_lock_);
    if (device_failed_.load(std::memory_order_acquire) ||
        free_upload_indices_.empty()) {
      return false;
    }
    *out_idx = free_upload_indices_.front();
    free_upload_indices_.pop_front();
    return true;
  }

  void ReturnUploadSlotIndex(size_t idx) {
    base::AutoLock lock(pool_lock_);
    free_upload_indices_.push_back(idx);
  }

  bool EnsureUploadSlotCapacity(UploadBufferSlot* slot, UINT64 needed_bytes) {
    if (!slot->cmd_allocator) {
      if (FAILED(d3d12_device_->CreateCommandAllocator(
              D3D12_COMMAND_LIST_TYPE_COPY,
              IID_PPV_ARGS(&slot->cmd_allocator))) ||
          FAILED(d3d12_device_->CreateCommandList(
              0, D3D12_COMMAND_LIST_TYPE_COPY, slot->cmd_allocator.Get(),
              nullptr, IID_PPV_ARGS(&slot->cmd_list))) ||
          FAILED(slot->cmd_list->Close())) {
        slot->cmd_list.Reset();
        slot->cmd_allocator.Reset();
        return false;
      }
    }

    if (slot->upload_buffer && slot->cpu_ptr &&
        slot->capacity_bytes >= needed_bytes) {
      return true;
    }

    if (slot->upload_buffer && slot->cpu_ptr) {
      slot->upload_buffer->Unmap(0, nullptr);
      slot->cpu_ptr = nullptr;
    }
    slot->upload_buffer.Reset();
    slot->capacity_bytes = 0;

    D3D12_HEAP_PROPERTIES heap_props = {};
    heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC buf_desc = {};
    buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf_desc.Width = needed_bytes;
    buf_desc.Height = 1;
    buf_desc.DepthOrArraySize = 1;
    buf_desc.MipLevels = 1;
    buf_desc.Format = DXGI_FORMAT_UNKNOWN;
    buf_desc.SampleDesc.Count = 1;
    buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    if (FAILED(d3d12_device_->CreateCommittedResource(
            &heap_props, D3D12_HEAP_FLAG_NONE, &buf_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buf)))) {
      return false;
    }

    void* mapped_ptr = nullptr;
    D3D12_RANGE read_range = {0, 0};
    if (FAILED(buf->Map(0, &read_range, &mapped_ptr)) || !mapped_ptr) {
      return false;
    }

    slot->upload_buffer = std::move(buf);
    slot->cpu_ptr = static_cast<uint8_t*>(mapped_ptr);
    slot->capacity_bytes = needed_bytes;
    return true;
  }

  bool MatchesAndHealthy(const CHROME_LUID& target_luid) const {
    if (!IsDeviceHealthy()) {
      return false;
    }
    if (target_luid.LowPart == 0 && target_luid.HighPart == 0) {
      return true;
    }
    return luid_.LowPart == target_luid.LowPart &&
           luid_.HighPart == target_luid.HighPart;
  }

  static scoped_refptr<SharedD3D12CopyUploader> CreateInternal(
      const CHROME_LUID& target_luid) {
    using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    static const CreateDXGIFactory1Fn kCreateDXGIFactory1 = []() {
      HMODULE dxgi = ::LoadLibraryExW(L"dxgi.dll", nullptr,
                                      LOAD_LIBRARY_SEARCH_SYSTEM32);
      return dxgi ? reinterpret_cast<CreateDXGIFactory1Fn>(
                        ::GetProcAddress(dxgi, "CreateDXGIFactory1"))
                  : nullptr;
    }();
    static const PFN_D3D11_CREATE_DEVICE kD3D11CreateDevice = []() {
      HMODULE d3d11 = ::LoadLibraryExW(L"d3d11.dll", nullptr,
                                       LOAD_LIBRARY_SEARCH_SYSTEM32);
      return d3d11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(
                         ::GetProcAddress(d3d11, "D3D11CreateDevice"))
                   : nullptr;
    }();
    static const PFN_D3D12_CREATE_DEVICE kD3D12CreateDevice = []() {
      HMODULE d3d12 = ::LoadLibraryExW(L"d3d12.dll", nullptr,
                                       LOAD_LIBRARY_SEARCH_SYSTEM32);
      return d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
                         ::GetProcAddress(d3d12, "D3D12CreateDevice"))
                   : nullptr;
    }();

    if (!kCreateDXGIFactory1 || !kD3D11CreateDevice || !kD3D12CreateDevice) {
      return nullptr;
    }

    Microsoft::WRL::ComPtr<IDXGIFactory1> dxgi_factory;
    if (FAILED(kCreateDXGIFactory1(IID_PPV_ARGS(&dxgi_factory))) ||
        !dxgi_factory) {
      return nullptr;
    }

    const bool has_target_luid =
        (target_luid.LowPart != 0 || target_luid.HighPart != 0);
    Microsoft::WRL::ComPtr<IDXGIAdapter1> chosen_adapter;
    DXGI_ADAPTER_DESC1 chosen_desc = {};

    for (UINT idx = 0;; ++idx) {
      Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
      if (dxgi_factory->EnumAdapters1(idx, &adapter) == DXGI_ERROR_NOT_FOUND) {
        break;
      }
      DXGI_ADAPTER_DESC1 desc = {};
      if (FAILED(adapter->GetDesc1(&desc))) {
        continue;
      }
      if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
          (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c)) {
        continue;
      }
      if (has_target_luid) {
        if (desc.AdapterLuid.LowPart == target_luid.LowPart &&
            desc.AdapterLuid.HighPart == target_luid.HighPart) {
          chosen_adapter = std::move(adapter);
          chosen_desc = desc;
          break;
        }
      } else {
        chosen_adapter = std::move(adapter);
        chosen_desc = desc;
        break;
      }
    }

    if (!chosen_adapter) {
      return nullptr;
    }

    const D3D_FEATURE_LEVEL fl11[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    Microsoft::WRL::ComPtr<ID3D11Device> d3d11_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d11_context;
    D3D_FEATURE_LEVEL actual_fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(kD3D11CreateDevice(
            chosen_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl11,
            static_cast<UINT>(std::size(fl11)), D3D11_SDK_VERSION,
            &d3d11_device, &actual_fl, &d3d11_context)) ||
        !d3d11_device || !d3d11_context) {
      return nullptr;
    }

    Microsoft::WRL::ComPtr<ID3D12Device> d3d12_device;
    if (FAILED(kD3D12CreateDevice(chosen_adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                  IID_PPV_ARGS(&d3d12_device))) ||
        !d3d12_device) {
      return nullptr;
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc = {};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> copy_queue;
    if (FAILED(d3d12_device->CreateCommandQueue(&queue_desc,
                                                IID_PPV_ARGS(&copy_queue))) ||
        !copy_queue) {
      return nullptr;
    }

    // Create a shared fence when supported so D3D11 VRAM texture copies can
    // signal the exact same fence monitored by WaiterThreadMain.
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> d3d11_context4;
    Microsoft::WRL::ComPtr<ID3D11Fence> d3d11_fence;
    Microsoft::WRL::ComPtr<ID3D11Fence> d3d11_sync_fence;
    Microsoft::WRL::ComPtr<ID3D11Device5> dev5;
    if (SUCCEEDED(d3d11_device.As(&dev5)) &&
        SUCCEEDED(d3d11_context.As(&d3d11_context4)) && dev5 &&
        d3d11_context4) {
      dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE,
                        IID_PPV_ARGS(&d3d11_sync_fence));
    }
    if (SUCCEEDED(d3d12_device->CreateFence(0, D3D12_FENCE_FLAG_SHARED,
                                            IID_PPV_ARGS(&fence))) &&
        fence && dev5 && d3d11_context4) {
      HANDLE raw_fence_handle = nullptr;
      if (SUCCEEDED(d3d12_device->CreateSharedHandle(
              fence.Get(), nullptr, GENERIC_ALL, nullptr, &raw_fence_handle)) &&
          raw_fence_handle) {
        base::win::ScopedHandle scoped_fence_handle(raw_fence_handle);
        if (FAILED(dev5->OpenSharedFence(scoped_fence_handle.Get(),
                                         IID_PPV_ARGS(&d3d11_fence)))) {
          d3d11_fence.Reset();
        }
      }
    }
    if (!fence) {
      if (FAILED(d3d12_device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                           IID_PPV_ARGS(&fence))) ||
          !fence) {
        return nullptr;
      }
    }

    base::win::ScopedHandle d3d11_sync_event(
        ::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    Microsoft::WRL::ComPtr<ID3D11Query> d3d11_sync_query;
    if (!d3d11_sync_fence || !d3d11_sync_event.IsValid()) {
      D3D11_QUERY_DESC qd = {};
      qd.Query = D3D11_QUERY_EVENT;
      d3d11_device->CreateQuery(&qd, &d3d11_sync_query);
    }

    base::win::ScopedHandle fence_event(
        ::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!fence_event.IsValid()) {
      return nullptr;
    }

    CHROME_LUID resolved_luid;
    resolved_luid.LowPart = chosen_desc.AdapterLuid.LowPart;
    resolved_luid.HighPart = chosen_desc.AdapterLuid.HighPart;

    scoped_refptr<SharedD3D12CopyUploader> uploader(new SharedD3D12CopyUploader(
        resolved_luid, std::move(d3d11_device), std::move(d3d11_context),
        std::move(d3d11_context4), std::move(d3d11_fence),
        std::move(d3d11_sync_fence), std::move(d3d11_sync_event),
        std::move(d3d11_sync_query), std::move(d3d12_device),
        std::move(copy_queue), std::move(fence), std::move(fence_event)));

    Microsoft::WRL::ComPtr<ID3D11Texture2D> probe11;
    Microsoft::WRL::ComPtr<ID3D12Resource> probe12;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT probe_fp[2] = {};
    UINT64 probe_bytes = 0;
    base::win::ScopedHandle probe_handle;
    if (!uploader->CreateSharedSlotTexture(
            gfx::Size(64, 64), SlotPixelFormat::kNV12, &probe11, &probe12,
            probe_fp, &probe_bytes, &probe_handle)) {
      return nullptr;
    }

    uploader->StartWaiterThread();
    return uploader;
  }

  const CHROME_LUID luid_;
  Microsoft::WRL::ComPtr<ID3D11Device> d3d11_device_;
  base::Lock d3d11_ctx_lock_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d11_context_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext4> d3d11_context4_;
  Microsoft::WRL::ComPtr<ID3D11Fence> d3d11_fence_;
  Microsoft::WRL::ComPtr<ID3D11Fence> d3d11_sync_fence_;
  base::Lock d3d11_sync_wait_lock_;
  base::win::ScopedHandle d3d11_sync_event_;
  Microsoft::WRL::ComPtr<ID3D11Query> d3d11_sync_query_
      GUARDED_BY(d3d11_ctx_lock_);
  uint64_t next_d3d11_sync_fv_ GUARDED_BY(d3d11_ctx_lock_) = 0;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_device_
      GUARDED_BY(d3d11_ctx_lock_);
  Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_
      GUARDED_BY(d3d11_ctx_lock_);
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_
      GUARDED_BY(d3d11_ctx_lock_);
  Microsoft::WRL::ComPtr<ID3D11VideoProcessor> video_processor_
      GUARDED_BY(d3d11_ctx_lock_);
  Microsoft::WRL::ComPtr<ID3D11VertexShader> alpha_vs_
      GUARDED_BY(d3d11_ctx_lock_);
  Microsoft::WRL::ComPtr<ID3D11PixelShader> alpha_ps_
      GUARDED_BY(d3d11_ctx_lock_);
  Microsoft::WRL::ComPtr<ID3D11BlendState> alpha_blend_state_
      GUARDED_BY(d3d11_ctx_lock_);
  Microsoft::WRL::ComPtr<ID3D11RasterizerState> alpha_rast_state_
      GUARDED_BY(d3d11_ctx_lock_);
  UINT vp_in_w_ GUARDED_BY(d3d11_ctx_lock_) = 0;
  UINT vp_in_h_ GUARDED_BY(d3d11_ctx_lock_) = 0;
  UINT vp_out_w_ GUARDED_BY(d3d11_ctx_lock_) = 0;
  UINT vp_out_h_ GUARDED_BY(d3d11_ctx_lock_) = 0;

  Microsoft::WRL::ComPtr<ID3D12Device> d3d12_device_;
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> copy_queue_;
  Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
  base::win::ScopedHandle fence_event_;

  std::atomic<bool> device_failed_{false};
  std::atomic<uint64_t> next_fence_value_{0};
  UploadBufferSlot upload_slots_[kMaxUploadSlots];
  base::Lock pool_lock_;
  std::deque<size_t> free_upload_indices_ GUARDED_BY(pool_lock_);

  base::Lock queue_lock_;
  base::ConditionVariable queue_cv_;
  std::deque<PendingCopy> pending_copies_ GUARDED_BY(queue_lock_);
};
#endif  // BUILDFLAG(IS_WIN)

// ---------------------------------------------------------------------------
// Slot & GPU payload structures
// ---------------------------------------------------------------------------

struct ExternalVideoSource::SharedBufferSlot
    : public base::RefCountedThreadSafe<ExternalVideoSource::SharedBufferSlot> {
  SharedBufferSlot(int32_t id, base::WritableSharedMemoryMapping map)
      : buffer_id(id), mapping(std::move(map)) {}

  const int32_t buffer_id;
  base::WritableSharedMemoryMapping mapping;

 private:
  friend class base::RefCountedThreadSafe<SharedBufferSlot>;
  ~SharedBufferSlot() = default;
};

struct ExternalVideoSource::ImportedCacheKey {
  uint64_t surface_key = 0;
  gfx::Size coded_size;
  SlotPixelFormat format = SlotPixelFormat::kNV12;

  bool operator==(const ImportedCacheKey& o) const {
    return surface_key == o.surface_key && coded_size == o.coded_size &&
           format == o.format;
  }
};

struct ExternalVideoSource::TextureSlot
    : public base::RefCountedThreadSafe<ExternalVideoSource::TextureSlot> {
  TextureSlot(int32_t id,
              const gfx::Size& size,
              SlotPixelFormat fmt,
              uint32_t target,
              bool overlay_capable,
              bool imported = false,
              bool lru_cached = false)
      : buffer_id(id),
        coded_size(size),
        slot_format(fmt),
        texture_target(target),
        allow_overlay(overlay_capable),
        is_imported(imported),
        cache_in_lru(lru_cached) {}

  const int32_t buffer_id;
  const gfx::Size coded_size;
  const SlotPixelFormat slot_format;
  const uint32_t texture_target;
  const bool allow_overlay;
  const bool is_imported;
  const bool cache_in_lru;

  ImportedCacheKey import_key;
  bool in_use_by_consumer = false;

  gpu::Mailbox mailbox_y;
  gpu::Mailbox mailbox_uv;

  // Guarded by ExternalVideoSource::lock_ while tracked in |in_flight_texture_slots_|.
  uint64_t submit_seq = 0;
  base::TimeTicks in_flight_since;
  bool dma_in_progress = false;
  ScopedGpuReleaseRunner release_runner;

#if BUILDFLAG(IS_WIN)
  scoped_refptr<SharedD3D12CopyUploader> uploader;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11_texture;
  Microsoft::WRL::ComPtr<ID3D12Resource> d3d12_resource;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2] = {};
  UINT64 upload_total_bytes = 0;
  std::unique_ptr<gpu::GpuMemoryBufferImplDXGI> gmb_dxgi;
#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
  std::unique_ptr<gfx::GpuMemoryBuffer> gmb;
#elif BUILDFLAG(IS_MAC)
  gfx::ScopedIOSurface io_surface;
  std::unique_ptr<gpu::GpuMemoryBufferImplIOSurface> gmb_iosurface;
#endif

 private:
  friend class base::RefCountedThreadSafe<TextureSlot>;
  ~TextureSlot() = default;
};

struct ExternalVideoSource::ImportedGpuPayload {
  SlotPixelFormat slot_format = SlotPixelFormat::kNV12;
  gfx::Size coded_size;
  gfx::Rect visible_rect;
  int64_t timestamp_us = 0;
  base::TimeTicks reference_time;
  gfx::ColorSpace color_space;
  uint64_t surface_key = 0;
  ScopedGpuReleaseRunner release_runner;

#if BUILDFLAG(IS_WIN)
  base::win::ScopedHandle dxgi_nt_handle;
#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
  gfx::NativePixmapHandle native_pixmap_handle;
  base::ScopedFD sync_fence_fd;
#elif BUILDFLAG(IS_MAC)
  gfx::ScopedIOSurface io_surface;
#endif
};

struct ExternalVideoSource::ColdStartGpuFrame {
  SlotPixelFormat slot_format = SlotPixelFormat::kNV12;
  gfx::Size coded_size;
  gfx::Rect visible_rect;
  int64_t timestamp_us = 0;
  base::TimeTicks reference_time;
  gfx::ColorSpace color_space;
  ScopedGpuReleaseRunner release_runner;
  std::unique_ptr<ImportedGpuPayload> imported_payload;

#if BUILDFLAG(IS_WIN)
  Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11_temp_tex;
  D3D11_TEXTURE2D_DESC d3d11_temp_desc = {};
#elif BUILDFLAG(IS_MAC)
  gfx::ScopedIOSurface io_surface_copy;
#endif
};

// ---------------------------------------------------------------------------
// Color space helper
// ---------------------------------------------------------------------------

gfx::ColorSpace ToGfxColorSpace(const electron_external_video_color_t* color,
                                int height) {
  using VCS = media::VideoColorSpace;
  VCS::PrimaryID primaries = VCS::PrimaryID::UNSPECIFIED;
  VCS::TransferID transfer = VCS::TransferID::UNSPECIFIED;
  VCS::MatrixID matrix = VCS::MatrixID::UNSPECIFIED;
  gfx::ColorSpace::RangeID range = gfx::ColorSpace::RangeID::LIMITED;

  if (color) {
    primaries = VCS::GetPrimaryID(color->primaries);
    if (primaries == VCS::PrimaryID::INVALID)
      primaries = VCS::PrimaryID::UNSPECIFIED;
    transfer = VCS::GetTransferID(color->transfer);
    if (transfer == VCS::TransferID::INVALID)
      transfer = VCS::TransferID::UNSPECIFIED;
    matrix = VCS::GetMatrixID(color->matrix);
    if (matrix == VCS::MatrixID::INVALID || matrix == VCS::MatrixID::RGB)
      matrix = VCS::MatrixID::UNSPECIFIED;
    if (color->range == ELECTRON_EXTERNAL_VIDEO_RANGE_FULL)
      range = gfx::ColorSpace::RangeID::FULL;
  }

  const bool hd = height >= 720;
  if (primaries == VCS::PrimaryID::UNSPECIFIED &&
      transfer == VCS::TransferID::UNSPECIFIED &&
      matrix == VCS::MatrixID::UNSPECIFIED) {
    primaries = hd ? VCS::PrimaryID::BT709 : VCS::PrimaryID::SMPTE170M;
    transfer = hd ? VCS::TransferID::BT709 : VCS::TransferID::SMPTE170M;
    matrix = hd ? VCS::MatrixID::BT709 : VCS::MatrixID::SMPTE170M;
  }

  gfx::ColorSpace cs =
      VCS(primaries, transfer, matrix, range).ToGfxColorSpace();
  if (!cs.IsValid()) {
    cs = hd ? gfx::ColorSpace(gfx::ColorSpace::PrimaryID::BT709,
                              gfx::ColorSpace::TransferID::BT709,
                              gfx::ColorSpace::MatrixID::BT709, range)
            : gfx::ColorSpace(gfx::ColorSpace::PrimaryID::SMPTE170M,
                              gfx::ColorSpace::TransferID::SMPTE170M,
                              gfx::ColorSpace::MatrixID::SMPTE170M, range);
  }
  return cs;
}

// ---------------------------------------------------------------------------
// ExternalVideoSource implementation
// ---------------------------------------------------------------------------

// static
scoped_refptr<ExternalVideoSource> ExternalVideoSource::Create(
    const std::string& device_id,
    const std::string& label,
    const gfx::Size& max_size,
    float max_fps) {
  if (!content::BrowserThread::IsThreadInitialized(
          content::BrowserThread::UI)) {
    LOG(ERROR) << "electron_external_video: browser UI thread is not initialized";
    return nullptr;
  }
  const media::VideoCaptureFormat format(max_size, max_fps,
                                         media::PIXEL_FORMAT_I420);
  if (device_id.empty() || max_size.IsEmpty() || !(max_fps > 0.f) ||
      !format.IsValid()) {
    LOG(ERROR) << "electron_external_video: invalid arguments";
    return nullptr;
  }

  media::VideoCaptureDeviceInfo device_info(media::VideoCaptureDeviceDescriptor(
      label.empty() ? device_id : label, device_id,
      media::VideoCaptureApi::VIRTUAL_DEVICE));
  device_info.supported_formats.push_back(format);

  scoped_refptr<base::SequencedTaskRunner> task_runner =
      base::ThreadPool::CreateSequencedTaskRunner(
          {base::TaskPriority::USER_BLOCKING, base::WithBaseSyncPrimitives(),
           base::TaskShutdownBehavior::SKIP_ON_SHUTDOWN});

  scoped_refptr<ExternalVideoSource> source(
      new ExternalVideoSource(task_runner, device_info, max_fps));

  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE, base::BindOnce(&ExternalVideoSource::BootstrapOnUIThread,
                                source));
  return source;
}

ExternalVideoSource::ExternalVideoSource(
    scoped_refptr<base::SequencedTaskRunner> task_runner,
    const media::VideoCaptureDeviceInfo& device_info,
    float max_fps)
    : base::RefCountedDeleteOnSequence<ExternalVideoSource>(task_runner),
      task_runner_(std::move(task_runner)),
      device_info_(device_info),
      max_size_(device_info.supported_formats[0].frame_size),
      max_fps_(max_fps) {}

ExternalVideoSource::~ExternalVideoSource() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  ShutdownOnSequence();
}

// static
void ExternalVideoSource::BootstrapOnUIThread(
    scoped_refptr<ExternalVideoSource> source) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);

  mojo::PendingRemote<video_capture::mojom::VideoSourceProvider> provider;
  content::GetVideoCaptureService().ConnectToVideoSourceProvider(
      provider.InitWithNewPipeAndPassReceiver());

#if BUILDFLAG(IS_WIN) || BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS) || \
    BUILDFLAG(IS_MAC)
  auto* gpu_data_mgr = content::GpuDataManager::Initialized()
                           ? content::GpuDataManager::GetInstance()
                           : nullptr;
  auto* gpu_factory = content::GetGpuChannelEstablishFactory();
  if (gpu_data_mgr && gpu_factory &&
      gpu_data_mgr->HardwareAccelerationEnabled() &&
      gpu_data_mgr->GpuAccessAllowed(nullptr)) {
    gpu_factory->EstablishGpuChannel(base::BindOnce(
        &ExternalVideoSource::OnGpuChannelEstablishedOnUIThread,
        std::move(source), std::move(provider)));
    return;
  }
#endif

  source->task_runner_->PostTask(
      FROM_HERE,
      base::BindOnce(&ExternalVideoSource::InitOnSequence, source,
                     std::move(provider), nullptr, nullptr));
}

// static
void ExternalVideoSource::OnGpuChannelEstablishedOnUIThread(
    scoped_refptr<ExternalVideoSource> source,
    mojo::PendingRemote<video_capture::mojom::VideoSourceProvider> provider,
    scoped_refptr<gpu::GpuChannelHost> gpu_channel) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);

  auto* gpu_data_mgr = content::GpuDataManager::Initialized()
                           ? content::GpuDataManager::GetInstance()
                           : nullptr;
  auto* gpu_factory = content::GetGpuChannelEstablishFactory();
  gpu::GpuMemoryBufferManager* gmb_manager =
      gpu_factory ? gpu_factory->GetGpuMemoryBufferManager() : nullptr;

  if (!gpu_channel || gpu_channel->IsLost() || !gpu_data_mgr ||
      !gpu_data_mgr->HardwareAccelerationEnabled() ||
      !gpu_data_mgr->GpuAccessAllowed(nullptr)) {
    gpu_channel = nullptr;
    gmb_manager = nullptr;
  }

  source->task_runner_->PostTask(
      FROM_HERE,
      base::BindOnce(&ExternalVideoSource::InitOnSequence, source,
                     std::move(provider), std::move(gpu_channel), gmb_manager));
}

bool ExternalVideoSource::PushFrame(const uint8_t* y,
                                    int y_stride,
                                    const uint8_t* u,
                                    int u_stride,
                                    const uint8_t* v,
                                    int v_stride,
                                    int width,
                                    int height,
                                    int64_t timestamp_us,
                                    const gfx::ColorSpace& color_space) {
  const int chroma_width = (width + 1) / 2;
  if (!y || !u || !v || width <= 0 || height <= 0 ||
      width > max_size_.width() || height > max_size_.height() ||
      y_stride < width || u_stride < chroma_width ||
      v_stride < chroma_width) {
    return false;
  }

  const gfx::Size coded_size((width + 1) & ~1, (height + 1) & ~1);
  const base::TimeTicks now_ticks = base::TimeTicks::Now();
  scoped_refptr<TextureSlot> tex_slot;
  scoped_refptr<SharedBufferSlot> shmem_slot;
  gfx::Size shmem_slot_coded_size;
  bool need_cold_start_copy = false;
  bool post_texture_alloc = false;
  bool post_reclaim_stale = false;
  bool drop_after_lock = false;
  bool post_shmem_reserve = false;

  {
    base::AutoLock lock(lock_);
    if (shut_down_) {
      return false;
    }

    if (mode_ == BackendMode::kTexture &&
        (coded_size.width() > kMaxHardwareTextureDimension ||
         coded_size.height() > kMaxHardwareTextureDimension)) {
      return false;
    }

    desired_coded_size_ = coded_size;
    desired_pool_format_ = SlotPixelFormat::kNV12;
    desired_color_space_ = color_space;

    switch (mode_) {
      case BackendMode::kPendingInit: {
        if (!cold_start_frame_ ||
            cold_start_frame_->coded_size() != coded_size) {
          need_cold_start_copy = true;
        }
        break;
      }

      case BackendMode::kTexture: {
        if (texture_pool_coded_size_ == coded_size &&
            texture_pool_format_ == SlotPixelFormat::kNV12) {
          if (device_ready_ && !texture_alloc_in_flight_ &&
              !reclaim_in_flight_ && HasStaleInFlightSlotLocked(now_ticks)) {
            reclaim_in_flight_ = true;
            post_reclaim_stale = true;
          }
          if (!free_texture_slots_.empty()) {
            tex_slot = std::move(free_texture_slots_.front());
            free_texture_slots_.pop_front();
            tex_slot->submit_seq = ++next_submit_seq_;
            tex_slot->in_flight_since = now_ticks;
            tex_slot->dma_in_progress = true;
            in_flight_texture_slots_[tex_slot->buffer_id] = tex_slot;
          } else {
            drop_after_lock = true;
          }
        } else {
          if (!has_completed_initial_setup_ &&
              (!cold_start_frame_ ||
               cold_start_frame_->coded_size() != coded_size)) {
            need_cold_start_copy = true;
          }
          if (device_ready_ && !texture_alloc_in_flight_) {
            texture_alloc_in_flight_ = true;
            post_texture_alloc = true;
          }
          if (!need_cold_start_copy && !post_texture_alloc) {
            return true;
          }
        }
        break;
      }

      case BackendMode::kSharedMemory: {
        if (!reserved_slots_.empty()) {
          shmem_slot = std::move(reserved_slots_.front().first);
          shmem_slot_coded_size = reserved_slots_.front().second;
          reserved_slots_.pop_front();
          consecutive_empty_reserves_ = 0;
        } else if (!has_completed_initial_setup_) {
          if (!cold_start_frame_ ||
              cold_start_frame_->coded_size() != coded_size) {
            need_cold_start_copy = true;
          }
          if (device_ready_ && !reserve_in_flight_) {
            reserve_in_flight_ = true;
            post_shmem_reserve = true;
          }
        } else {
          if (device_ready_ && !reserve_in_flight_) {
            reserve_in_flight_ = true;
            consecutive_empty_reserves_ = 0;
            post_shmem_reserve = true;
          }
          if (!post_shmem_reserve) {
            return true;
          }
        }
        break;
      }
    }
  }

  if (post_reclaim_stale) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::ReclaimStaleTextureSlotsOnSequence,
                       base::WrapRefCounted(this)));
  }
  if (drop_after_lock) {
    return true;
  }

  if (tex_slot) {
    const gfx::Rect visible_rect(width, height);
#if BUILDFLAG(IS_WIN)
    const int32_t buf_id = tex_slot->buffer_id;
    const gfx::Size slot_size = tex_slot->coded_size;
    scoped_refptr<ExternalVideoSource> self = base::WrapRefCounted(this);
    auto on_dma_done = base::BindOnce(
        [](scoped_refptr<ExternalVideoSource> src, int32_t id, gfx::Size sz,
           gfx::Rect vis_rect, int64_t ts_us, base::TimeTicks rt,
           gfx::ColorSpace cs, bool ok) {
          if (ok) {
            src->task_runner_->PostTask(
                FROM_HERE,
                base::BindOnce(
                    &ExternalVideoSource::SubmitTextureFrameOnSequence, src, id,
                    SlotPixelFormat::kNV12, sz, vis_rect, ts_us, rt, cs));
          } else {
            src->task_runner_->PostTask(
                FROM_HERE,
                base::BindOnce(
                    &ExternalVideoSource::HandleTextureUploadFailureOnSequence,
                    src, id, "D3D12 copy queue fence failed"));
          }
        },
        self, buf_id, slot_size, visible_rect, timestamp_us, now_ticks,
        color_space);

    const auto status =
        tex_slot->uploader
            ? tex_slot->uploader->SubmitAsyncUploadNV12(
                  tex_slot->d3d12_resource, tex_slot->footprints,
                  tex_slot->upload_total_bytes, slot_size, y, y_stride, u,
                  u_stride, v, v_stride, width, height, std::move(on_dma_done))
            : SharedD3D12CopyUploader::UploadStatus::kFatalError;

    if (status == SharedD3D12CopyUploader::UploadStatus::kTransientDrop) {
      ReturnTransientDroppedSlot(buf_id);
    } else if (status == SharedD3D12CopyUploader::UploadStatus::kFatalError) {
      task_runner_->PostTask(
          FROM_HERE,
          base::BindOnce(
              &ExternalVideoSource::HandleTextureUploadFailureOnSequence,
              base::WrapRefCounted(this), buf_id,
              "D3D12 async NV12 upload device failure"));
    }
    return true;
#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
    bool ok = false;
    if (tex_slot->gmb && tex_slot->gmb->Map()) {
      uint8_t* dst_y = static_cast<uint8_t*>(tex_slot->gmb->memory(0));
      uint8_t* dst_uv = static_cast<uint8_t*>(tex_slot->gmb->memory(1));
      if (dst_y && dst_uv) {
        StreamCopyI420ToNV12Planes(
            y, y_stride, u, u_stride, v, v_stride, width, height,
            tex_slot->coded_size, dst_y, tex_slot->gmb->stride(0), dst_uv,
            tex_slot->gmb->stride(1));
        ok = true;
      }
      tex_slot->gmb->Unmap();
    }
    if (!ok) {
      task_runner_->PostTask(
          FROM_HERE,
          base::BindOnce(
              &ExternalVideoSource::HandleTextureUploadFailureOnSequence,
              base::WrapRefCounted(this), tex_slot->buffer_id,
              "Linux NativePixmap DMA-BUF Map failed"));
      return true;
    }
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::SubmitTextureFrameOnSequence,
                       base::WrapRefCounted(this), tex_slot->buffer_id,
                       SlotPixelFormat::kNV12, tex_slot->coded_size,
                       visible_rect, timestamp_us, now_ticks, color_space));
    return true;
#elif BUILDFLAG(IS_MAC)
    bool ok = false;
    if (tex_slot->io_surface &&
        IOSurfaceLock(tex_slot->io_surface, 0, nullptr) == kIOReturnSuccess) {
      uint8_t* dst_y = static_cast<uint8_t*>(
          IOSurfaceGetBaseAddressOfPlane(tex_slot->io_surface, 0));
      uint8_t* dst_uv = static_cast<uint8_t*>(
          IOSurfaceGetBaseAddressOfPlane(tex_slot->io_surface, 1));
      const int stride_y = static_cast<int>(
          IOSurfaceGetBytesPerRowOfPlane(tex_slot->io_surface, 0));
      const int stride_uv = static_cast<int>(
          IOSurfaceGetBytesPerRowOfPlane(tex_slot->io_surface, 1));
      if (dst_y && dst_uv && stride_y >= tex_slot->coded_size.width() &&
          stride_uv >= tex_slot->coded_size.width()) {
        StreamCopyI420ToNV12Planes(y, y_stride, u, u_stride, v, v_stride, width,
                                   height, tex_slot->coded_size, dst_y,
                                   stride_y, dst_uv, stride_uv);
        ok = true;
      }
      IOSurfaceUnlock(tex_slot->io_surface, 0, nullptr);
    }
    if (!ok) {
      task_runner_->PostTask(
          FROM_HERE,
          base::BindOnce(
              &ExternalVideoSource::HandleTextureUploadFailureOnSequence,
              base::WrapRefCounted(this), tex_slot->buffer_id,
              "macOS IOSurface Lock/copy failed"));
      return true;
    }
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::SubmitTextureFrameOnSequence,
                       base::WrapRefCounted(this), tex_slot->buffer_id,
                       SlotPixelFormat::kNV12, tex_slot->coded_size,
                       visible_rect, timestamp_us, now_ticks, color_space));
    return true;
#else
    return false;
#endif
  }

  if (shmem_slot) {
    if (!shmem_slot->mapping.IsValid()) {
      return false;
    }
    const size_t needed =
        media::VideoFrame::AllocationSize(media::PIXEL_FORMAT_I420, coded_size);
    gfx::Size submit_coded = coded_size;
    gfx::Rect submit_visible(width, height);

    if (shmem_slot->mapping.size() >= needed) {
      StreamCopyI420ToMapping(
          y, y_stride, u, u_stride, v, v_stride, width, height, coded_size,
          static_cast<uint8_t*>(shmem_slot->mapping.memory()));
    } else if (!shmem_slot_coded_size.IsEmpty() &&
               shmem_slot->mapping.size() >=
                   media::VideoFrame::AllocationSize(media::PIXEL_FORMAT_I420,
                                                     shmem_slot_coded_size)) {
      const int dw = shmem_slot_coded_size.width();
      const int dh = shmem_slot_coded_size.height();
      const int dcw = dw / 2;
      const int dch = dh / 2;
      uint8_t* dst_y = static_cast<uint8_t*>(shmem_slot->mapping.memory());
      uint8_t* dst_u = dst_y + static_cast<size_t>(dw) * dh;
      uint8_t* dst_v = dst_u + static_cast<size_t>(dcw) * dch;
      libyuv::I420Scale(y, y_stride, u, u_stride, v, v_stride, width, height,
                        dst_y, dw, dst_u, dcw, dst_v, dcw, dw, dh,
                        libyuv::kFilterBilinear);
      submit_coded = shmem_slot_coded_size;
      submit_visible = gfx::Rect(dw, dh);
    } else {
      return false;
    }

    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::SubmitShmemFrameOnSequence,
                       base::WrapRefCounted(this), shmem_slot->buffer_id,
                       submit_coded, submit_visible, timestamp_us, now_ticks,
                       color_space));
    return true;
  }

  if (need_cold_start_copy) {
    scoped_refptr<media::VideoFrame> frame = media::VideoFrame::CreateFrame(
        media::PIXEL_FORMAT_I420, coded_size, gfx::Rect(width, height),
        gfx::Size(width, height), base::Microseconds(timestamp_us));
    if (frame) {
      libyuv::I420Copy(y, y_stride, u, u_stride, v, v_stride,
                       frame->writable_data(media::VideoFrame::kYPlane),
                       frame->stride(media::VideoFrame::kYPlane),
                       frame->writable_data(media::VideoFrame::kUPlane),
                       frame->stride(media::VideoFrame::kUPlane),
                       frame->writable_data(media::VideoFrame::kVPlane),
                       frame->stride(media::VideoFrame::kVPlane), width, height);
      frame->metadata().reference_time = now_ticks;
      frame->set_color_space(color_space);

      base::AutoLock lock(lock_);
      if (shut_down_) {
        return false;
      }
      if (!has_completed_initial_setup_) {
        cold_start_frame_ = std::move(frame);
        cold_start_gpu_frame_.reset();
      }
      if (device_ready_) {
        if (mode_ == BackendMode::kTexture && !texture_alloc_in_flight_ &&
            (texture_pool_coded_size_ != desired_coded_size_ ||
             texture_pool_format_ != desired_pool_format_)) {
          texture_alloc_in_flight_ = true;
          post_texture_alloc = true;
        } else if (mode_ == BackendMode::kSharedMemory && !reserve_in_flight_ &&
                   reserved_slots_.size() < kTargetReservedShmemSlots) {
          reserve_in_flight_ = true;
          post_shmem_reserve = true;
        }
      }
    }
  }

  if (post_texture_alloc) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::EnsureTexturePoolOnSequence,
                       base::WrapRefCounted(this)));
  }
  if (post_shmem_reserve) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::ReserveBufferOnSequence,
                       base::WrapRefCounted(this)));
  }
  return true;
}

// ---------------------------------------------------------------------------
// Cross-platform GPU Surface Push (Windows D3D11 / Linux DMA-BUF / macOS IOSurface)
// ---------------------------------------------------------------------------

bool ExternalVideoSource::PushGpuFrame(
    const electron_external_video_gpu_frame_t& frame) {
  if (frame.struct_size < sizeof(electron_external_video_gpu_frame_t)) {
    return false;
  }

  const base::TimeTicks now_ticks = base::TimeTicks::Now();

  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ == BackendMode::kSharedMemory) {
      return false;
    }
  }

#if BUILDFLAG(IS_WIN)
  if (frame.handle_type != ELECTRON_EXT_GPU_HANDLE_WIN_D3D11 ||
      !frame.handle.win_d3d11.shared_handle) {
    return false;
  }

  scoped_refptr<SharedD3D12CopyUploader> uploader;
  {
    base::AutoLock lock(lock_);
    uploader = d3d12_uploader_shared_;
  }
  if (!uploader) {
    uploader = SharedD3D12CopyUploader::GetOrCreate(QueryCurrentActiveGpuLuid());
    if (!uploader) {
      return false;
    }
  }

  const HANDLE raw_handle =
      static_cast<HANDLE>(frame.handle.win_d3d11.shared_handle);
  Microsoft::WRL::ComPtr<ID3D11Texture2D> src_tex;
  D3D11_TEXTURE2D_DESC src_desc = {};
  bool opened_as_nt = false;
  if (!uploader->OpenExternalSharedTexture(raw_handle,
                                           frame.handle.win_d3d11.is_nt_handle,
                                           &src_tex, &src_desc, &opened_as_nt)) {
    return false;
  }

  SlotPixelFormat detected_slot_fmt = SlotPixelFormat::kNV12;
  bool direct_copy_ok = false;
  if (!SharedD3D12CopyUploader::ClassifyDxgiFormat(
          src_desc.Format, &detected_slot_fmt, &direct_copy_ok)) {
    return false;
  }

  SlotPixelFormat slot_fmt = detected_slot_fmt;
  if (frame.format != ELECTRON_EXT_GPU_FORMAT_AUTO) {
    SlotPixelFormat explicit_fmt = SlotPixelFormat::kNV12;
    if (!FromExternalGpuFormat(frame.format, &explicit_fmt)) {
      return false;
    }
    // On Windows Chromium 109, P010 converts on-GPU to NV12 slot.
    slot_fmt = (explicit_fmt == SlotPixelFormat::kP010) ? SlotPixelFormat::kNV12
                                                        : explicit_fmt;
    if (SharedD3D12CopyUploader::ToSlotDxgiFormat(slot_fmt) != src_desc.Format) {
      direct_copy_ok = false;
    }
  }

  const int coded_w = (frame.coded_width == 0)
                          ? static_cast<int>(src_desc.Width)
                          : frame.coded_width;
  const int coded_h = (frame.coded_height == 0)
                          ? static_cast<int>(src_desc.Height)
                          : frame.coded_height;
  if (coded_w != static_cast<int>(src_desc.Width) ||
      coded_h != static_cast<int>(src_desc.Height)) {
    return false;
  }
  const gfx::Size coded_size(coded_w, coded_h);
  gfx::Rect visible_rect;
  if (!ComputeAndValidateVisibleRect(frame, coded_size, max_size_, slot_fmt,
                                     &visible_rect)) {
    return false;
  }

  const gfx::ColorSpace color_space =
      ResolveGpuFrameColorSpace(frame.color, visible_rect.height(), slot_fmt);

  ScopedGpuReleaseRunner release_runner(frame.release_callback,
                                        frame.release_ctx);

  // Zero-copy borrow fast path when caller supplies a release callback and an
  // NT-handle single-slice texture without non-zero KeyedMutex keys.
  const bool can_zero_copy_nt =
      release_runner.HasCallback() && opened_as_nt && direct_copy_ok &&
      src_desc.ArraySize == 1 &&
      ((src_desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) == 0 ||
       (frame.handle.win_d3d11.keyed_mutex_acq == 0 &&
        frame.handle.win_d3d11.keyed_mutex_rel == 0));

  if (can_zero_copy_nt) {
    HANDLE dup_handle = nullptr;
    if (::DuplicateHandle(::GetCurrentProcess(), raw_handle,
                          ::GetCurrentProcess(), &dup_handle, 0, FALSE,
                          DUPLICATE_SAME_ACCESS) &&
        dup_handle) {
      auto payload = std::make_unique<ImportedGpuPayload>();
      payload->slot_format = slot_fmt;
      payload->coded_size = coded_size;
      payload->visible_rect = visible_rect;
      payload->timestamp_us = frame.timestamp_us;
      payload->reference_time = now_ticks;
      payload->color_space = color_space;
      payload->surface_key =
          frame.surface_key != 0
              ? frame.surface_key
              : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(raw_handle));
      payload->dxgi_nt_handle.Set(dup_handle);
      payload->release_runner = std::move(release_runner);

      {
        base::AutoLock lock(lock_);
        if (shut_down_ || mode_ == BackendMode::kSharedMemory) {
          payload->release_runner.Disarm();
          return false;
        }
        if (mode_ == BackendMode::kPendingInit) {
          auto cold = std::make_unique<ColdStartGpuFrame>();
          cold->imported_payload = std::move(payload);
          cold_start_gpu_frame_ = std::move(cold);
          cold_start_frame_ = nullptr;
          return true;
        }
      }

      task_runner_->PostTask(
          FROM_HERE,
          base::BindOnce(&ExternalVideoSource::SubmitImportedGpuFrameOnSequence,
                         base::WrapRefCounted(this), std::move(payload)));
      return true;
    }
  }

  // Copy-on-push in VRAM (default for PlayM4 & legacy MISC_SHARED handles).
  scoped_refptr<TextureSlot> tex_slot;
  bool need_cold_vram_copy = false;
  bool post_texture_alloc = false;
  bool post_reclaim_stale = false;
  bool drop_after_lock = false;

  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ == BackendMode::kSharedMemory) {
      release_runner.Disarm();
      return false;
    }

    desired_coded_size_ = coded_size;
    desired_pool_format_ = slot_fmt;
    desired_color_space_ = color_space;

    if (mode_ == BackendMode::kPendingInit) {
      need_cold_vram_copy = true;
    } else if (texture_pool_coded_size_ == coded_size &&
               texture_pool_format_ == slot_fmt) {
      if (device_ready_ && !texture_alloc_in_flight_ && !reclaim_in_flight_ &&
          HasStaleInFlightSlotLocked(now_ticks)) {
        reclaim_in_flight_ = true;
        post_reclaim_stale = true;
      }
      if (!free_texture_slots_.empty()) {
        tex_slot = std::move(free_texture_slots_.front());
        free_texture_slots_.pop_front();
        tex_slot->submit_seq = ++next_submit_seq_;
        tex_slot->in_flight_since = now_ticks;
        tex_slot->dma_in_progress = true;
        in_flight_texture_slots_[tex_slot->buffer_id] = tex_slot;
      } else {
        drop_after_lock = true;
      }
    } else {
      if (!has_completed_initial_setup_) {
        need_cold_vram_copy = true;
      }
      if (device_ready_ && !texture_alloc_in_flight_) {
        texture_alloc_in_flight_ = true;
        post_texture_alloc = true;
      }
    }
  }

  if (post_reclaim_stale) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::ReclaimStaleTextureSlotsOnSequence,
                       base::WrapRefCounted(this)));
  }

  if (drop_after_lock) {
    // Frame accepted & intentionally dropped due to downstream backpressure;
    // release_runner destructor runs release_callback (if any) right now.
    return true;
  }

  if (tex_slot) {
    const int32_t buf_id = tex_slot->buffer_id;
    const gfx::Size slot_size = tex_slot->coded_size;
    const bool wait_until_gpu_done = !release_runner.HasCallback();
    scoped_refptr<ExternalVideoSource> self = base::WrapRefCounted(this);
    auto on_copy_done = base::BindOnce(
        [](scoped_refptr<ExternalVideoSource> src, int32_t id,
           SlotPixelFormat sfmt, gfx::Size sz, gfx::Rect vis_rect,
           int64_t ts_us, base::TimeTicks rt, gfx::ColorSpace cs,
           ScopedGpuReleaseRunner rel, bool ok) mutable {
          // Source texture copy finished on GPU; release external reference now!
          rel.RunNow();
          if (ok) {
            src->task_runner_->PostTask(
                FROM_HERE,
                base::BindOnce(
                    &ExternalVideoSource::SubmitTextureFrameOnSequence, src, id,
                    sfmt, sz, vis_rect, ts_us, rt, cs));
          } else {
            src->ReturnTransientDroppedSlot(id);
          }
        },
        self, buf_id, slot_fmt, slot_size, visible_rect, frame.timestamp_us,
        now_ticks, color_space, std::move(release_runner));

    const auto status =
        tex_slot->uploader
            ? tex_slot->uploader->SubmitGpuTextureCopy(
                  src_tex.Get(), src_desc, tex_slot->d3d11_texture, slot_fmt,
                  direct_copy_ok, frame.handle.win_d3d11.keyed_mutex_acq,
                  frame.handle.win_d3d11.keyed_mutex_rel, wait_until_gpu_done,
                  std::move(on_copy_done))
            : SharedD3D12CopyUploader::UploadStatus::kFatalError;
    if (status != SharedD3D12CopyUploader::UploadStatus::kSubmitted) {
      ReturnTransientDroppedSlot(buf_id);
      return status == SharedD3D12CopyUploader::UploadStatus::kTransientDrop;
    }
    return true;
  }

  if (need_cold_vram_copy) {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> temp_tex;
    if (uploader->CreateColdStartCopyInVram(
            src_tex.Get(), src_desc, slot_fmt, direct_copy_ok,
            frame.handle.win_d3d11.keyed_mutex_acq,
            frame.handle.win_d3d11.keyed_mutex_rel, &temp_tex) &&
        temp_tex) {
      release_runner.RunNow();
      auto cold = std::make_unique<ColdStartGpuFrame>();
      cold->slot_format = slot_fmt;
      cold->coded_size = coded_size;
      cold->visible_rect = visible_rect;
      cold->timestamp_us = frame.timestamp_us;
      cold->reference_time = now_ticks;
      cold->color_space = color_space;
      cold->d3d11_temp_tex = std::move(temp_tex);
      cold->d3d11_temp_tex->GetDesc(&cold->d3d11_temp_desc);

      base::AutoLock lock(lock_);
      if (!shut_down_ && !has_completed_initial_setup_) {
        cold_start_gpu_frame_ = std::move(cold);
        cold_start_frame_ = nullptr;
      }
      if (device_ready_ && mode_ == BackendMode::kTexture &&
          !texture_alloc_in_flight_ &&
          (texture_pool_coded_size_ != desired_coded_size_ ||
           texture_pool_format_ != desired_pool_format_)) {
        texture_alloc_in_flight_ = true;
        post_texture_alloc = true;
      }
    }
  }

  if (post_texture_alloc) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::EnsureTexturePoolOnSequence,
                       base::WrapRefCounted(this)));
  }
  return true;

#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
  if (frame.handle_type != ELECTRON_EXT_GPU_HANDLE_LINUX_DMABUF) {
    return false;
  }
  SlotPixelFormat slot_fmt = SlotPixelFormat::kNV12;
  if (!FromExternalGpuFormat(frame.format, &slot_fmt)) {
    return false;
  }

  const int expected_planes = IsBiplanarSlotFormat(slot_fmt) ? 2 : 1;
  const int plane_count = frame.handle.linux_dmabuf.plane_count;
  if (plane_count < expected_planes || plane_count > 4 ||
      frame.handle.linux_dmabuf.fds[0] < 0) {
    return false;
  }

  const gfx::Size coded_size(frame.coded_width, frame.coded_height);
  gfx::Rect visible_rect;
  if (!ComputeAndValidateVisibleRect(frame, coded_size, max_size_, slot_fmt,
                                     &visible_rect)) {
    return false;
  }

  const gfx::ColorSpace color_space =
      ResolveGpuFrameColorSpace(frame.color, visible_rect.height(), slot_fmt);
  ScopedGpuReleaseRunner release_runner(frame.release_callback,
                                        frame.release_ctx);

  // Copy-on-push fast path for linear CPU-mappable DMA-BUF when no
  // release_callback is supplied and a matching pool slot is ready.
  const uint64_t mod = frame.handle.linux_dmabuf.drm_modifier;
  if (!release_runner.HasCallback() && mod == 0 &&
      slot_fmt != SlotPixelFormat::kP010) {
    scoped_refptr<TextureSlot> tex_slot;
    bool post_alloc = false;
    {
      base::AutoLock lock(lock_);
      if (shut_down_ || mode_ == BackendMode::kSharedMemory) {
        return false;
      }
      desired_coded_size_ = coded_size;
      desired_pool_format_ = slot_fmt;
      desired_color_space_ = color_space;
      if (mode_ == BackendMode::kTexture &&
          texture_pool_coded_size_ == coded_size &&
          texture_pool_format_ == slot_fmt && !free_texture_slots_.empty()) {
        tex_slot = std::move(free_texture_slots_.front());
        free_texture_slots_.pop_front();
        tex_slot->submit_seq = ++next_submit_seq_;
        tex_slot->in_flight_since = now_ticks;
        tex_slot->dma_in_progress = true;
        in_flight_texture_slots_[tex_slot->buffer_id] = tex_slot;
      } else if (device_ready_ && mode_ == BackendMode::kTexture &&
                 !texture_alloc_in_flight_ &&
                 (texture_pool_coded_size_ != coded_size ||
                  texture_pool_format_ != slot_fmt)) {
        texture_alloc_in_flight_ = true;
        post_alloc = true;
      }
    }
    if (post_alloc) {
      task_runner_->PostTask(
          FROM_HERE,
          base::BindOnce(&ExternalVideoSource::EnsureTexturePoolOnSequence,
                         base::WrapRefCounted(this)));
    }
    if (tex_slot) {
      bool copied = false;
      if (tex_slot->gmb && tex_slot->gmb->Map()) {
        copied = true;
        const long page_sz = sysconf(_SC_PAGESIZE);
        const size_t page_mask =
            page_sz > 0 ? static_cast<size_t>(page_sz - 1) : 4095u;
        for (int p = 0; p < expected_planes; ++p) {
          const int fd = frame.handle.linux_dmabuf.fds[p] >= 0
                             ? frame.handle.linux_dmabuf.fds[p]
                             : frame.handle.linux_dmabuf.fds[0];
          const int rows =
              (p == 0) ? coded_size.height() : (coded_size.height() / 2);
          const size_t row_bytes =
              IsBiplanarSlotFormat(slot_fmt)
                  ? static_cast<size_t>(coded_size.width())
                  : static_cast<size_t>(coded_size.width()) * 4u;
          const size_t src_stride = frame.handle.linux_dmabuf.strides[p];
          const size_t src_offset = frame.handle.linux_dmabuf.offsets[p];
          if (src_stride < row_bytes || rows <= 0) {
            copied = false;
            break;
          }
          const size_t need_len =
              src_stride * static_cast<size_t>(rows - 1) + row_bytes;
          const size_t aligned_off = src_offset & ~page_mask;
          const size_t delta = src_offset - aligned_off;
          void* map_ptr = mmap(nullptr, delta + need_len, PROT_READ, MAP_SHARED,
                               fd, static_cast<off_t>(aligned_off));
          if (map_ptr == MAP_FAILED) {
            copied = false;
            break;
          }
          uint8_t* dst_plane =
              static_cast<uint8_t*>(tex_slot->gmb->memory(static_cast<size_t>(p)));
          if (dst_plane) {
            StreamCopyRawRows(static_cast<const uint8_t*>(map_ptr) + delta,
                              static_cast<int>(src_stride), dst_plane,
                              tex_slot->gmb->stride(static_cast<size_t>(p)),
                              row_bytes, rows);
          } else {
            copied = false;
          }
          munmap(map_ptr, delta + need_len);
          if (!copied) {
            break;
          }
        }
        StreamStoreFence();
        tex_slot->gmb->Unmap();
      }
      if (copied) {
        task_runner_->PostTask(
            FROM_HERE,
            base::BindOnce(&ExternalVideoSource::SubmitTextureFrameOnSequence,
                           base::WrapRefCounted(this), tex_slot->buffer_id,
                           slot_fmt, coded_size, visible_rect,
                           frame.timestamp_us, now_ticks, color_space));
        return true;
      }
      ReturnTransientDroppedSlot(tex_slot->buffer_id);
    }
  }

  // Zero-copy DMA-BUF import path (supports arbitrary tiled DRM modifiers and
  // optional explicit sync_file fence).
  gfx::NativePixmapHandle pixmap;
  pixmap.modifier = mod;
  for (int p = 0; p < plane_count; ++p) {
    const int src_fd = frame.handle.linux_dmabuf.fds[p] >= 0
                           ? frame.handle.linux_dmabuf.fds[p]
                           : frame.handle.linux_dmabuf.fds[0];
    base::ScopedFD dup_fd(HANDLE_EINTR(dup(src_fd)));
    if (!dup_fd.is_valid()) {
      release_runner.Disarm();
      return false;
    }
    const uint32_t stride = frame.handle.linux_dmabuf.strides[p];
    const uint64_t offset = frame.handle.linux_dmabuf.offsets[p];
    const uint64_t rows =
        (p == 0) ? static_cast<uint64_t>(coded_size.height())
                 : static_cast<uint64_t>((coded_size.height() + 1) / 2);
    if (stride == 0) {
      release_runner.Disarm();
      return false;
    }
    pixmap.planes.emplace_back(static_cast<int>(stride),
                               static_cast<int>(offset), stride * rows,
                               std::move(dup_fd));
  }

  base::ScopedFD fence_dup;
  if (frame.handle.linux_dmabuf.sync_fence_fd >= 0) {
    fence_dup.reset(HANDLE_EINTR(dup(frame.handle.linux_dmabuf.sync_fence_fd)));
    if (!fence_dup.is_valid()) {
      release_runner.Disarm();
      return false;
    }
  }

  auto payload = std::make_unique<ImportedGpuPayload>();
  payload->slot_format = slot_fmt;
  payload->coded_size = coded_size;
  payload->visible_rect = visible_rect;
  payload->timestamp_us = frame.timestamp_us;
  payload->reference_time = now_ticks;
  payload->color_space = color_space;
  payload->surface_key = frame.surface_key;
  payload->native_pixmap_handle = std::move(pixmap);
  payload->sync_fence_fd = std::move(fence_dup);
  payload->release_runner = std::move(release_runner);

  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ == BackendMode::kSharedMemory) {
      payload->release_runner.Disarm();
      return false;
    }
    if (mode_ == BackendMode::kPendingInit) {
      auto cold = std::make_unique<ColdStartGpuFrame>();
      cold->imported_payload = std::move(payload);
      cold_start_gpu_frame_ = std::move(cold);
      cold_start_frame_ = nullptr;
      return true;
    }
  }

  task_runner_->PostTask(
      FROM_HERE,
      base::BindOnce(&ExternalVideoSource::SubmitImportedGpuFrameOnSequence,
                     base::WrapRefCounted(this), std::move(payload)));
  return true;

#elif BUILDFLAG(IS_MAC)
  if (frame.handle_type != ELECTRON_EXT_GPU_HANDLE_MAC_IOSURFACE) {
    return false;
  }

  gfx::ScopedIOSurface src_surface;
  if (frame.handle.mac_iosurface.io_surface_ref) {
    src_surface.reset(
        static_cast<IOSurfaceRef>(frame.handle.mac_iosurface.io_surface_ref),
        base::scoped_policy::RETAIN);
  } else if (frame.handle.mac_iosurface.io_surface_id != 0) {
    src_surface.reset(IOSurfaceLookup(frame.handle.mac_iosurface.io_surface_id),
                      base::scoped_policy::ASSUME);
  }
  if (!src_surface) {
    return false;
  }

  SlotPixelFormat slot_fmt = SlotPixelFormat::kNV12;
  if (frame.format != ELECTRON_EXT_GPU_FORMAT_AUTO) {
    if (!FromExternalGpuFormat(frame.format, &slot_fmt)) {
      return false;
    }
  } else {
    const uint32_t pf = IOSurfaceGetPixelFormat(src_surface);
    if (pf == MakeFourCC('4', '2', '0', 'v') ||
        pf == MakeFourCC('4', '2', '0', 'f')) {
      slot_fmt = SlotPixelFormat::kNV12;
    } else if (pf == MakeFourCC('x', '4', '2', '0') ||
               pf == MakeFourCC('x', 'f', '2', '0')) {
      slot_fmt = SlotPixelFormat::kP010;
    } else if (pf == MakeFourCC('B', 'G', 'R', 'A')) {
      slot_fmt = SlotPixelFormat::kBGRA8;
    } else if (pf == MakeFourCC('R', 'G', 'B', 'A')) {
      slot_fmt = SlotPixelFormat::kRGBA8;
    } else {
      return false;
    }
  }

  const int surf_w = static_cast<int>(IOSurfaceGetWidth(src_surface));
  const int surf_h = static_cast<int>(IOSurfaceGetHeight(src_surface));
  const int coded_w = (frame.coded_width == 0) ? surf_w : frame.coded_width;
  const int coded_h = (frame.coded_height == 0) ? surf_h : frame.coded_height;
  if (coded_w > surf_w || coded_h > surf_h) {
    return false;
  }
  const gfx::Size coded_size(coded_w, coded_h);
  gfx::Rect visible_rect;
  if (!ComputeAndValidateVisibleRect(frame, coded_size, max_size_, slot_fmt,
                                     &visible_rect)) {
    return false;
  }

  const gfx::ColorSpace color_space =
      ResolveGpuFrameColorSpace(frame.color, visible_rect.height(), slot_fmt);
  ScopedGpuReleaseRunner release_runner(frame.release_callback,
                                        frame.release_ctx);

  if (release_runner.HasCallback()) {
    auto payload = std::make_unique<ImportedGpuPayload>();
    payload->slot_format = slot_fmt;
    payload->coded_size = coded_size;
    payload->visible_rect = visible_rect;
    payload->timestamp_us = frame.timestamp_us;
    payload->reference_time = now_ticks;
    payload->color_space = color_space;
    payload->surface_key =
        frame.surface_key != 0
            ? frame.surface_key
            : static_cast<uint64_t>(IOSurfaceGetID(src_surface));
    payload->io_surface = std::move(src_surface);
    payload->release_runner = std::move(release_runner);

    {
      base::AutoLock lock(lock_);
      if (shut_down_ || mode_ == BackendMode::kSharedMemory) {
        payload->release_runner.Disarm();
        return false;
      }
      if (mode_ == BackendMode::kPendingInit) {
        auto cold = std::make_unique<ColdStartGpuFrame>();
        cold->imported_payload = std::move(payload);
        cold_start_gpu_frame_ = std::move(cold);
        cold_start_frame_ = nullptr;
        return true;
      }
    }

    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::SubmitImportedGpuFrameOnSequence,
                       base::WrapRefCounted(this), std::move(payload)));
    return true;
  }

  // Copy-on-push for macOS IOSurface when release_callback == NULL.
  auto copy_iosurface = [](IOSurfaceRef src, IOSurfaceRef dst,
                           const gfx::Size& sz, SlotPixelFormat fmt) -> bool {
    if (!src || !dst) {
      return false;
    }
    if (IOSurfaceLock(src, kIOSurfaceLockReadOnly, nullptr) !=
        kIOReturnSuccess) {
      return false;
    }
    if (IOSurfaceLock(dst, 0, nullptr) != kIOReturnSuccess) {
      IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, nullptr);
      return false;
    }
    bool ok = true;
    if (IsBiplanarSlotFormat(fmt)) {
      const size_t bpp = (fmt == SlotPixelFormat::kP010) ? 2u : 1u;
      for (size_t p = 0; p < 2; ++p) {
        const auto* sp =
            static_cast<const uint8_t*>(IOSurfaceGetBaseAddressOfPlane(src, p));
        auto* dp =
            static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(dst, p));
        const int ss = static_cast<int>(IOSurfaceGetBytesPerRowOfPlane(src, p));
        const int ds = static_cast<int>(IOSurfaceGetBytesPerRowOfPlane(dst, p));
        const int rows = (p == 0) ? sz.height() : (sz.height() / 2);
        const size_t rb = static_cast<size_t>(sz.width()) * bpp;
        if (!sp || !dp || static_cast<size_t>(ss) < rb ||
            static_cast<size_t>(ds) < rb) {
          ok = false;
          break;
        }
        StreamCopyRawRows(sp, ss, dp, ds, rb, rows);
      }
    } else {
      const auto* sp = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(src));
      auto* dp = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(dst));
      const int ss = static_cast<int>(IOSurfaceGetBytesPerRow(src));
      const int ds = static_cast<int>(IOSurfaceGetBytesPerRow(dst));
      const size_t rb = static_cast<size_t>(sz.width()) * 4u;
      if (!sp || !dp || static_cast<size_t>(ss) < rb ||
          static_cast<size_t>(ds) < rb) {
        ok = false;
      } else {
        StreamCopyRawRows(sp, ss, dp, ds, rb, sz.height());
      }
    }
    StreamStoreFence();
    IOSurfaceUnlock(dst, 0, nullptr);
    IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, nullptr);
    return ok;
  };

  scoped_refptr<TextureSlot> tex_slot;
  bool need_cold = false;
  bool post_alloc = false;
  bool post_reclaim = false;
  bool drop_after_lock = false;

  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ == BackendMode::kSharedMemory) {
      return false;
    }
    desired_coded_size_ = coded_size;
    desired_pool_format_ = slot_fmt;
    desired_color_space_ = color_space;

    if (mode_ == BackendMode::kPendingInit) {
      need_cold = true;
    } else if (texture_pool_coded_size_ == coded_size &&
               texture_pool_format_ == slot_fmt) {
      if (device_ready_ && !texture_alloc_in_flight_ && !reclaim_in_flight_ &&
          HasStaleInFlightSlotLocked(now_ticks)) {
        reclaim_in_flight_ = true;
        post_reclaim = true;
      }
      if (!free_texture_slots_.empty()) {
        tex_slot = std::move(free_texture_slots_.front());
        free_texture_slots_.pop_front();
        tex_slot->submit_seq = ++next_submit_seq_;
        tex_slot->in_flight_since = now_ticks;
        tex_slot->dma_in_progress = true;
        in_flight_texture_slots_[tex_slot->buffer_id] = tex_slot;
      } else {
        drop_after_lock = true;
      }
    } else {
      if (!has_completed_initial_setup_) {
        need_cold = true;
      }
      if (device_ready_ && !texture_alloc_in_flight_) {
        texture_alloc_in_flight_ = true;
        post_alloc = true;
      }
    }
  }

  if (post_reclaim) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::ReclaimStaleTextureSlotsOnSequence,
                       base::WrapRefCounted(this)));
  }
  if (drop_after_lock) {
    return true;
  }

  if (tex_slot) {
    if (!copy_iosurface(src_surface, tex_slot->io_surface, coded_size,
                        slot_fmt)) {
      ReturnTransientDroppedSlot(tex_slot->buffer_id);
      return false;
    }
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::SubmitTextureFrameOnSequence,
                       base::WrapRefCounted(this), tex_slot->buffer_id,
                       slot_fmt, coded_size, visible_rect, frame.timestamp_us,
                       now_ticks, color_space));
    return true;
  }

  if (need_cold) {
    gfx::ScopedIOSurface cold_surf(
        gfx::CreateIOSurface(coded_size, ToGfxBufferFormat(slot_fmt), false));
    if (cold_surf && copy_iosurface(src_surface, cold_surf, coded_size, slot_fmt)) {
      auto cold = std::make_unique<ColdStartGpuFrame>();
      cold->slot_format = slot_fmt;
      cold->coded_size = coded_size;
      cold->visible_rect = visible_rect;
      cold->timestamp_us = frame.timestamp_us;
      cold->reference_time = now_ticks;
      cold->color_space = color_space;
      cold->io_surface_copy = std::move(cold_surf);

      base::AutoLock lock(lock_);
      if (!shut_down_ && !has_completed_initial_setup_) {
        cold_start_gpu_frame_ = std::move(cold);
        cold_start_frame_ = nullptr;
      }
    }
  }

  if (post_alloc) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::EnsureTexturePoolOnSequence,
                       base::WrapRefCounted(this)));
  }
  return true;
#else
  (void)now_ticks;
  return false;
#endif
}

void ExternalVideoSource::Shutdown() {
  std::unique_ptr<ColdStartGpuFrame> cold_gpu;
  {
    base::AutoLock lock(lock_);
    shut_down_ = true;
    device_ready_ = false;
    cold_start_frame_ = nullptr;
    cold_gpu = std::move(cold_start_gpu_frame_);
    reserved_slots_.clear();
    shmem_buffers_.clear();
    free_texture_slots_.clear();
#if BUILDFLAG(IS_WIN)
    d3d12_uploader_shared_.reset();
#endif
  }
  cold_gpu.reset();
  task_runner_->PostTask(
      FROM_HERE, base::BindOnce(&ExternalVideoSource::ShutdownOnSequence,
                                base::WrapRefCounted(this)));
}

void ExternalVideoSource::InitOnSequence(
    mojo::PendingRemote<video_capture::mojom::VideoSourceProvider> provider,
    scoped_refptr<gpu::GpuChannelHost> gpu_channel,
    gpu::GpuMemoryBufferManager* gmb_manager) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  {
    base::AutoLock lock(lock_);
    if (shut_down_) {
      return;
    }
  }

  provider_.Bind(std::move(provider));
  provider_.set_disconnect_handler(base::BindOnce(
      &ExternalVideoSource::OnProviderError, base::Unretained(this)));

  if (TryInitTextureBackendOnSequence(std::move(gpu_channel), gmb_manager)) {
    return;
  }

  InitSharedMemoryBackendOnSequence(
      "GPU compositing disabled, software renderer, or native texture unsupported");
}

bool ExternalVideoSource::TryInitTextureBackendOnSequence(
    scoped_refptr<gpu::GpuChannelHost> gpu_channel,
    gpu::GpuMemoryBufferManager* gmb_manager) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());

#if BUILDFLAG(IS_WIN) || BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS) || \
    BUILDFLAG(IS_MAC)
  if (!gpu_channel || gpu_channel->IsLost() ||
      !IsHardwareGpuInfoUsable(gpu_channel->gpu_info())) {
    return false;
  }

  std::unique_ptr<gpu::ClientSharedImageInterface> sii =
      gpu_channel->CreateClientSharedImageInterface();
  if (!sii) {
    return false;
  }

#if BUILDFLAG(IS_WIN)
  auto uploader = SharedD3D12CopyUploader::GetOrCreate(
      gpu_channel->gpu_info().active_gpu().luid);
  if (!uploader) {
    return false;
  }
  d3d12_uploader_ = uploader;
  const char* backend_detail =
      "Windows D3D11/D3D12 DMA + keyless DXGI SharedImage";
#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
  const int probe_mode =
      ProbeLinuxNativePixmapNV12(gpu_channel->channel_id(), gmb_manager);
  if (probe_mode < 0) {
    return false;
  }
  linux_use_scanout_gmb_ = (probe_mode == 1);
  const char* backend_detail = linux_use_scanout_gmb_
                                   ? "Linux NativePixmap DMA-BUF (scanout)"
                                   : "Linux NativePixmap DMA-BUF (linear)";
#elif BUILDFLAG(IS_MAC)
  if (!gmb_manager) {
    return false;
  }
  const char* backend_detail = "macOS IOSurface SharedImage";
#endif

  gpu_channel_ = std::move(gpu_channel);
  sii_ = std::move(sii);
  gmb_manager_ = gmb_manager;

  media::VideoCaptureDeviceInfo tex_device_info = device_info_;
  for (auto& fmt : tex_device_info.supported_formats) {
    fmt.pixel_format = media::PIXEL_FORMAT_NV12;
  }

  provider_->AddTextureVirtualDevice(
      tex_device_info, texture_device_.BindNewPipeAndPassReceiver());
  texture_device_.set_disconnect_handler(base::BindOnce(
      &ExternalVideoSource::OnTextureDeviceError, base::Unretained(this)));
  texture_device_->OnFrameAccessHandlerReady(
      access_handler_receiver_.BindNewPipeAndPassRemote());

  LogTextureBackendActivatedOnce(backend_detail);

  bool should_allocate_pool = false;
  std::unique_ptr<ImportedGpuPayload> pending_imported_cold;
  {
    base::AutoLock lock(lock_);
    if (shut_down_) {
      return true;
    }
    mode_ = BackendMode::kTexture;
    device_ready_ = true;
#if BUILDFLAG(IS_WIN)
    d3d12_uploader_shared_ = d3d12_uploader_;
#endif
    if (cold_start_gpu_frame_ && cold_start_gpu_frame_->imported_payload) {
      pending_imported_cold =
          std::move(cold_start_gpu_frame_->imported_payload);
      cold_start_gpu_frame_.reset();
    }
    if (!desired_coded_size_.IsEmpty() && !texture_alloc_in_flight_) {
      texture_alloc_in_flight_ = true;
      should_allocate_pool = true;
    }
  }

  if (pending_imported_cold) {
    SubmitImportedGpuFrameOnSequence(std::move(pending_imported_cold));
  }
  if (should_allocate_pool) {
    EnsureTexturePoolOnSequence();
  }
  return true;
#else
  (void)gpu_channel;
  (void)gmb_manager;
  return false;
#endif
}

void ExternalVideoSource::InitSharedMemoryBackendOnSequence(
    const char* fallback_reason) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  if (!provider_.is_bound()) {
    return;
  }

  if (!logged_shmem_fallback_) {
    logged_shmem_fallback_ = true;
    LOG(WARNING) << "electron_external_video[" << device_info_.descriptor.device_id
                 << "]: GPU texture backend unavailable ("
                 << (fallback_reason ? fallback_reason : "unspecified")
                 << "); using pre-reserved shared memory fallback";
  }

  shmem_ipc_in_flight_ = false;
  producer_receiver_.reset();
  shmem_device_.reset();
  provider_->AddSharedMemoryVirtualDevice(
      device_info_, producer_receiver_.BindNewPipeAndPassRemote(),
      shmem_device_.BindNewPipeAndPassReceiver());
  shmem_device_.set_disconnect_handler(base::BindOnce(
      &ExternalVideoSource::OnShmemDeviceError, base::Unretained(this)));

  bool should_reserve = false;
  std::unique_ptr<ColdStartGpuFrame> drop_cold_gpu;
  {
    base::AutoLock lock(lock_);
    if (shut_down_) {
      return;
    }
    mode_ = BackendMode::kSharedMemory;
    device_ready_ = true;
    texture_alloc_in_flight_ = false;
    reclaim_in_flight_ = false;
    texture_pool_coded_size_ = gfx::Size();
    free_texture_slots_.clear();
    in_flight_texture_slots_.clear();
    drop_cold_gpu = std::move(cold_start_gpu_frame_);
#if BUILDFLAG(IS_WIN)
    d3d12_uploader_shared_.reset();
#endif
    reserved_slots_.clear();
    if (!desired_coded_size_.IsEmpty() && !reserve_in_flight_) {
      reserve_in_flight_ = true;
      consecutive_empty_reserves_ = 0;
      should_reserve = true;
    }
  }
  drop_cold_gpu.reset();

  if (should_reserve) {
    ReserveBufferOnSequence();
  }
}

void ExternalVideoSource::FallbackToSharedMemoryOnSequence(const char* reason) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ == BackendMode::kSharedMemory) {
      return;
    }
  }
  ReleaseAllTextureResourcesOnSequence(/*retire_on_device=*/false);
  access_handler_receiver_.reset();
  texture_device_.reset();
  sii_.reset();
  gpu_channel_.reset();
  gmb_manager_ = nullptr;
#if BUILDFLAG(IS_WIN)
  d3d12_uploader_.reset();
  {
    base::AutoLock lock(lock_);
    d3d12_uploader_shared_.reset();
  }
#endif

  InitSharedMemoryBackendOnSequence(reason);
}

bool ExternalVideoSource::RegisterSlotMailboxesOnSequence(
    const TextureSlot& slot,
    const gpu::SyncToken& sync_token) {
  if (!texture_device_.is_bound()) {
    return false;
  }
  auto handle_set = media::mojom::MailboxBufferHandleSet::New();
  handle_set->mailbox_holder.resize(media::VideoFrame::kMaxPlanes);
  handle_set->mailbox_holder[0] =
      gpu::MailboxHolder(slot.mailbox_y, sync_token, slot.texture_target);
  if (IsBiplanarSlotFormat(slot.slot_format)) {
    handle_set->mailbox_holder[1] =
        gpu::MailboxHolder(slot.mailbox_uv, sync_token, slot.texture_target);
  }
  texture_device_->OnNewMailboxHolderBufferHandle(slot.buffer_id,
                                                  std::move(handle_set));
  registered_texture_buffer_ids_.insert(slot.buffer_id);
  return true;
}

void ExternalVideoSource::EnsureTexturePoolOnSequence() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());

  gfx::Size target_size;
  SlotPixelFormat target_fmt = SlotPixelFormat::kNV12;
  gfx::ColorSpace target_cs;
  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ != BackendMode::kTexture ||
        !texture_device_.is_bound() || desired_coded_size_.IsEmpty() ||
        (texture_pool_coded_size_ == desired_coded_size_ &&
         texture_pool_format_ == desired_pool_format_)) {
      texture_alloc_in_flight_ = false;
      return;
    }
    target_size = desired_coded_size_;
    target_fmt = desired_pool_format_;
    target_cs = desired_color_space_;
  }

  if (!gpu_channel_ || gpu_channel_->IsLost() || !sii_) {
    FallbackToSharedMemoryOnSequence("GPU channel lost before pool allocation");
    return;
  }

  if (!target_cs.IsValid()) {
    target_cs = ResolveGpuFrameColorSpace(nullptr, target_size.height(),
                                          target_fmt);
  }

  std::deque<scoped_refptr<TextureSlot>> old_idle_slots;
  {
    base::AutoLock lock(lock_);
    old_idle_slots.swap(free_texture_slots_);
    texture_pool_coded_size_ = gfx::Size();
  }
  for (const auto& old_slot : old_idle_slots) {
    if (registered_texture_buffer_ids_.erase(old_slot->buffer_id) > 0 &&
        texture_device_.is_bound()) {
      texture_device_->OnBufferRetired(old_slot->buffer_id);
    }
    DestroySlotSharedImagesOnSequence(*old_slot);
  }
  old_idle_slots.clear();

  std::vector<scoped_refptr<TextureSlot>> new_slots;
  new_slots.reserve(kTexturePoolSlots);
  for (size_t i = 0; i < kTexturePoolSlots; ++i) {
    const int32_t buffer_id = next_texture_buffer_id_++;
    scoped_refptr<TextureSlot> slot =
        CreateTextureSlotOnSequence(buffer_id, target_size, target_fmt,
                                    target_cs);
    if (!slot) {
      for (const auto& partial : new_slots) {
        DestroySlotSharedImagesOnSequence(*partial);
      }
      FallbackToSharedMemoryOnSequence(
          "failed to allocate GPU texture pool slot");
      return;
    }
    new_slots.push_back(std::move(slot));
  }

  const gpu::SyncToken sync_token = sii_->GenVerifiedSyncToken();
  if (!sync_token.HasData() || gpu_channel_->IsLost()) {
    for (const auto& partial : new_slots) {
      DestroySlotSharedImagesOnSequence(*partial);
    }
    FallbackToSharedMemoryOnSequence(
        "failed to verify SharedImage SyncToken on GPU channel");
    return;
  }

  for (const auto& slot : new_slots) {
    RegisterSlotMailboxesOnSequence(*slot, sync_token);
  }

  scoped_refptr<media::VideoFrame> cold_frame;
  std::unique_ptr<ColdStartGpuFrame> cold_gpu;
  scoped_refptr<TextureSlot> cold_slot;
  bool config_changed_again = false;
  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ != BackendMode::kTexture) {
      texture_alloc_in_flight_ = false;
      return;
    }

    texture_pool_coded_size_ = target_size;
    texture_pool_format_ = target_fmt;
    has_completed_initial_setup_ = true;

    if (cold_start_gpu_frame_ &&
        cold_start_gpu_frame_->coded_size == target_size &&
        cold_start_gpu_frame_->slot_format == target_fmt) {
      cold_gpu = std::move(cold_start_gpu_frame_);
      cold_start_frame_ = nullptr;
      cold_slot = new_slots[0];
      cold_slot->submit_seq = ++next_submit_seq_;
      cold_slot->in_flight_since = base::TimeTicks::Now();
      cold_slot->dma_in_progress = true;
      in_flight_texture_slots_[cold_slot->buffer_id] = cold_slot;
      for (size_t i = 1; i < new_slots.size(); ++i) {
        free_texture_slots_.push_back(std::move(new_slots[i]));
      }
    } else if (cold_start_frame_ &&
               cold_start_frame_->coded_size() == target_size &&
               target_fmt == SlotPixelFormat::kNV12) {
      cold_frame = std::move(cold_start_frame_);
      cold_start_gpu_frame_.reset();
      cold_slot = new_slots[0];
      cold_slot->submit_seq = ++next_submit_seq_;
      cold_slot->in_flight_since = base::TimeTicks::Now();
      cold_slot->dma_in_progress = true;
      in_flight_texture_slots_[cold_slot->buffer_id] = cold_slot;
      for (size_t i = 1; i < new_slots.size(); ++i) {
        free_texture_slots_.push_back(std::move(new_slots[i]));
      }
    } else {
      cold_start_frame_ = nullptr;
      cold_start_gpu_frame_.reset();
      for (auto& slot : new_slots) {
        free_texture_slots_.push_back(std::move(slot));
      }
    }

    if (!desired_coded_size_.IsEmpty() &&
        (desired_coded_size_ != target_size ||
         desired_pool_format_ != target_fmt)) {
      config_changed_again = true;
    } else {
      texture_alloc_in_flight_ = false;
    }
  }

  if (cold_gpu && cold_slot) {
#if BUILDFLAG(IS_WIN)
    if (cold_gpu->d3d11_temp_tex && cold_slot->uploader) {
      const int32_t buf_id = cold_slot->buffer_id;
      const SlotPixelFormat sfmt = cold_gpu->slot_format;
      const gfx::Size sz = cold_gpu->coded_size;
      const gfx::Rect vr = cold_gpu->visible_rect;
      const int64_t ts = cold_gpu->timestamp_us;
      const base::TimeTicks rt = cold_gpu->reference_time;
      const gfx::ColorSpace cs = cold_gpu->color_space;
      scoped_refptr<ExternalVideoSource> self = base::WrapRefCounted(this);
      auto status = cold_slot->uploader->SubmitGpuTextureCopy(
          cold_gpu->d3d11_temp_tex.Get(), cold_gpu->d3d11_temp_desc,
          cold_slot->d3d11_texture, sfmt, /*direct_copy_ok=*/true, 0, 0,
          /*wait_until_gpu_done=*/true,
          base::BindOnce(
              [](scoped_refptr<ExternalVideoSource> src, int32_t id,
                 SlotPixelFormat fmt, gfx::Size csz, gfx::Rect vis,
                 int64_t ts_us, base::TimeTicks ref_t, gfx::ColorSpace col,
                 bool ok) {
                if (ok) {
                  src->task_runner_->PostTask(
                      FROM_HERE,
                      base::BindOnce(
                          &ExternalVideoSource::SubmitTextureFrameOnSequence,
                          src, id, fmt, csz, vis, ts_us, ref_t, col));
                } else {
                  src->ReturnTransientDroppedSlot(id);
                }
              },
              self, buf_id, sfmt, sz, vr, ts, rt, cs));
      if (status != SharedD3D12CopyUploader::UploadStatus::kSubmitted) {
        ReturnTransientDroppedSlot(buf_id);
      }
    } else {
      ReturnTransientDroppedSlot(cold_slot->buffer_id);
    }
#elif BUILDFLAG(IS_MAC)
    bool ok = false;
    if (cold_gpu->io_surface_copy && cold_slot->io_surface &&
        IOSurfaceLock(cold_gpu->io_surface_copy, kIOSurfaceLockReadOnly,
                      nullptr) == kIOReturnSuccess) {
      if (IOSurfaceLock(cold_slot->io_surface, 0, nullptr) ==
          kIOReturnSuccess) {
        ok = true;
        if (IsBiplanarSlotFormat(cold_gpu->slot_format)) {
          const size_t bpp =
              (cold_gpu->slot_format == SlotPixelFormat::kP010) ? 2u : 1u;
          for (size_t p = 0; p < 2; ++p) {
            const auto* sp = static_cast<const uint8_t*>(
                IOSurfaceGetBaseAddressOfPlane(cold_gpu->io_surface_copy, p));
            auto* dp = static_cast<uint8_t*>(
                IOSurfaceGetBaseAddressOfPlane(cold_slot->io_surface, p));
            const int ss = static_cast<int>(
                IOSurfaceGetBytesPerRowOfPlane(cold_gpu->io_surface_copy, p));
            const int ds = static_cast<int>(
                IOSurfaceGetBytesPerRowOfPlane(cold_slot->io_surface, p));
            const int rows = (p == 0) ? cold_gpu->coded_size.height()
                                      : (cold_gpu->coded_size.height() / 2);
            StreamCopyRawRows(sp, ss, dp, ds,
                              static_cast<size_t>(cold_gpu->coded_size.width()) *
                                  bpp,
                              rows);
          }
        } else {
          StreamCopyRawRows(
              static_cast<const uint8_t*>(
                  IOSurfaceGetBaseAddress(cold_gpu->io_surface_copy)),
              static_cast<int>(
                  IOSurfaceGetBytesPerRow(cold_gpu->io_surface_copy)),
              static_cast<uint8_t*>(
                  IOSurfaceGetBaseAddress(cold_slot->io_surface)),
              static_cast<int>(IOSurfaceGetBytesPerRow(cold_slot->io_surface)),
              static_cast<size_t>(cold_gpu->coded_size.width()) * 4u,
              cold_gpu->coded_size.height());
        }
        StreamStoreFence();
        IOSurfaceUnlock(cold_slot->io_surface, 0, nullptr);
      }
      IOSurfaceUnlock(cold_gpu->io_surface_copy, kIOSurfaceLockReadOnly,
                      nullptr);
    }
    if (ok) {
      SubmitTextureFrameOnSequence(
          cold_slot->buffer_id, cold_gpu->slot_format, cold_gpu->coded_size,
          cold_gpu->visible_rect, cold_gpu->timestamp_us,
          cold_gpu->reference_time, cold_gpu->color_space);
    } else {
      ReturnTransientDroppedSlot(cold_slot->buffer_id);
    }
#else
    ReturnTransientDroppedSlot(cold_slot->buffer_id);
#endif
  }

  if (cold_frame && cold_slot) {
    const base::TimeTicks rt =
        cold_frame->metadata().reference_time.value_or(base::TimeTicks::Now());
    const int64_t ts_us = cold_frame->timestamp().InMicroseconds();
    const gfx::ColorSpace cs = cold_frame->ColorSpace();
    const gfx::Rect vis_rect = cold_frame->visible_rect();
#if BUILDFLAG(IS_WIN)
    const int32_t buf_id = cold_slot->buffer_id;
    const gfx::Size slot_size = cold_slot->coded_size;
    scoped_refptr<ExternalVideoSource> self = base::WrapRefCounted(this);
    auto on_dma_done = base::BindOnce(
        [](scoped_refptr<ExternalVideoSource> src, int32_t id, gfx::Size sz,
           gfx::Rect vr, int64_t ts, base::TimeTicks ref_t,
           gfx::ColorSpace color_s, bool ok) {
          if (ok) {
            src->task_runner_->PostTask(
                FROM_HERE,
                base::BindOnce(
                    &ExternalVideoSource::SubmitTextureFrameOnSequence, src, id,
                    SlotPixelFormat::kNV12, sz, vr, ts, ref_t, color_s));
          } else {
            src->task_runner_->PostTask(
                FROM_HERE,
                base::BindOnce(
                    &ExternalVideoSource::HandleTextureUploadFailureOnSequence,
                    src, id, "D3D12 cold-start copy queue fence failed"));
          }
        },
        self, buf_id, slot_size, vis_rect, ts_us, rt, cs);

    const auto status =
        cold_slot->uploader
            ? cold_slot->uploader->SubmitAsyncUploadNV12(
                  cold_slot->d3d12_resource, cold_slot->footprints,
                  cold_slot->upload_total_bytes, slot_size,
                  cold_frame->data(media::VideoFrame::kYPlane),
                  cold_frame->stride(media::VideoFrame::kYPlane),
                  cold_frame->data(media::VideoFrame::kUPlane),
                  cold_frame->stride(media::VideoFrame::kUPlane),
                  cold_frame->data(media::VideoFrame::kVPlane),
                  cold_frame->stride(media::VideoFrame::kVPlane),
                  vis_rect.width(), vis_rect.height(), std::move(on_dma_done))
            : SharedD3D12CopyUploader::UploadStatus::kFatalError;
    if (status == SharedD3D12CopyUploader::UploadStatus::kTransientDrop) {
      ReturnTransientDroppedSlot(buf_id);
    } else if (status == SharedD3D12CopyUploader::UploadStatus::kFatalError) {
      HandleTextureUploadFailureOnSequence(
          buf_id, "D3D12 cold-start NV12 upload device failure");
      return;
    }
#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
    bool ok = false;
    if (cold_slot->gmb && cold_slot->gmb->Map()) {
      uint8_t* dst_y = static_cast<uint8_t*>(cold_slot->gmb->memory(0));
      uint8_t* dst_uv = static_cast<uint8_t*>(cold_slot->gmb->memory(1));
      if (dst_y && dst_uv) {
        StreamCopyI420ToNV12Planes(
            cold_frame->data(media::VideoFrame::kYPlane),
            cold_frame->stride(media::VideoFrame::kYPlane),
            cold_frame->data(media::VideoFrame::kUPlane),
            cold_frame->stride(media::VideoFrame::kUPlane),
            cold_frame->data(media::VideoFrame::kVPlane),
            cold_frame->stride(media::VideoFrame::kVPlane), vis_rect.width(),
            vis_rect.height(), cold_slot->coded_size, dst_y,
            cold_slot->gmb->stride(0), dst_uv, cold_slot->gmb->stride(1));
        ok = true;
      }
      cold_slot->gmb->Unmap();
    }
    if (ok) {
      SubmitTextureFrameOnSequence(cold_slot->buffer_id, SlotPixelFormat::kNV12,
                                   cold_slot->coded_size, vis_rect, ts_us, rt,
                                   cs);
    } else {
      HandleTextureUploadFailureOnSequence(
          cold_slot->buffer_id, "Linux cold-start NativePixmap Map failed");
      return;
    }
#elif BUILDFLAG(IS_MAC)
    bool ok = false;
    if (cold_slot->io_surface &&
        IOSurfaceLock(cold_slot->io_surface, 0, nullptr) == kIOReturnSuccess) {
      uint8_t* dst_y = static_cast<uint8_t*>(
          IOSurfaceGetBaseAddressOfPlane(cold_slot->io_surface, 0));
      uint8_t* dst_uv = static_cast<uint8_t*>(
          IOSurfaceGetBaseAddressOfPlane(cold_slot->io_surface, 1));
      const int stride_y = static_cast<int>(
          IOSurfaceGetBytesPerRowOfPlane(cold_slot->io_surface, 0));
      const int stride_uv = static_cast<int>(
          IOSurfaceGetBytesPerRowOfPlane(cold_slot->io_surface, 1));
      if (dst_y && dst_uv) {
        StreamCopyI420ToNV12Planes(
            cold_frame->data(media::VideoFrame::kYPlane),
            cold_frame->stride(media::VideoFrame::kYPlane),
            cold_frame->data(media::VideoFrame::kUPlane),
            cold_frame->stride(media::VideoFrame::kUPlane),
            cold_frame->data(media::VideoFrame::kVPlane),
            cold_frame->stride(media::VideoFrame::kVPlane), vis_rect.width(),
            vis_rect.height(), cold_slot->coded_size, dst_y, stride_y, dst_uv,
            stride_uv);
        ok = true;
      }
      IOSurfaceUnlock(cold_slot->io_surface, 0, nullptr);
    }
    if (ok) {
      SubmitTextureFrameOnSequence(cold_slot->buffer_id, SlotPixelFormat::kNV12,
                                   cold_slot->coded_size, vis_rect, ts_us, rt,
                                   cs);
    } else {
      HandleTextureUploadFailureOnSequence(
          cold_slot->buffer_id, "macOS cold-start IOSurface Lock failed");
      return;
    }
#endif
  }

  if (config_changed_again) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&ExternalVideoSource::EnsureTexturePoolOnSequence,
                       base::WrapRefCounted(this)));
  }
}

bool ExternalVideoSource::HasStaleInFlightSlotLocked(
    base::TimeTicks now) const {
  const bool pool_exhausted = free_texture_slots_.empty();
  for (const auto& [id, slot] : in_flight_texture_slots_) {
    if (slot->is_imported || slot->dma_in_progress) {
      continue;
    }
    if (now - slot->in_flight_since < kStaleTextureSlotTimeout) {
      continue;
    }
    if (slot->submit_seq < last_completed_seq_ || pool_exhausted) {
      return true;
    }
  }
  return false;
}

void ExternalVideoSource::ReclaimStaleTextureSlotsOnSequence() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());

  std::vector<scoped_refptr<TextureSlot>> stale_slots;
  gfx::Size target_size;
  SlotPixelFormat target_fmt = SlotPixelFormat::kNV12;
  gfx::ColorSpace target_cs;
  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ != BackendMode::kTexture ||
        !texture_device_.is_bound() || texture_alloc_in_flight_ ||
        texture_pool_coded_size_.IsEmpty()) {
      reclaim_in_flight_ = false;
      return;
    }

    const base::TimeTicks now = base::TimeTicks::Now();
    const bool pool_exhausted = free_texture_slots_.empty();
    for (auto it = in_flight_texture_slots_.begin();
         it != in_flight_texture_slots_.end();) {
      const scoped_refptr<TextureSlot>& slot = it->second;
      if (!slot->is_imported && !slot->dma_in_progress &&
          (now - slot->in_flight_since >= kStaleTextureSlotTimeout) &&
          (slot->submit_seq < last_completed_seq_ || pool_exhausted)) {
        stale_slots.push_back(slot);
        it = in_flight_texture_slots_.erase(it);
      } else {
        ++it;
      }
    }

    if (stale_slots.empty()) {
      reclaim_in_flight_ = false;
      return;
    }
    target_size = texture_pool_coded_size_;
    target_fmt = texture_pool_format_;
    target_cs = desired_color_space_;
  }

  if (!gpu_channel_ || gpu_channel_->IsLost() || !sii_) {
    FallbackToSharedMemoryOnSequence("GPU channel lost during slot reclaim");
    return;
  }

  if (!target_cs.IsValid()) {
    target_cs = ResolveGpuFrameColorSpace(nullptr, target_size.height(),
                                          target_fmt);
  }

  for (const auto& old_slot : stale_slots) {
    old_slot->release_runner.RunNow();
    if (registered_texture_buffer_ids_.erase(old_slot->buffer_id) > 0 &&
        texture_device_.is_bound()) {
      texture_device_->OnBufferRetired(old_slot->buffer_id);
    }
    DestroySlotSharedImagesOnSequence(*old_slot);
  }

  std::vector<scoped_refptr<TextureSlot>> replacements;
  replacements.reserve(stale_slots.size());
  for (size_t i = 0; i < stale_slots.size(); ++i) {
    const int32_t new_id = next_texture_buffer_id_++;
    scoped_refptr<TextureSlot> slot =
        CreateTextureSlotOnSequence(new_id, target_size, target_fmt, target_cs);
    if (!slot) {
      for (const auto& partial : replacements) {
        DestroySlotSharedImagesOnSequence(*partial);
      }
      FallbackToSharedMemoryOnSequence(
          "failed to allocate replacement GPU texture slot");
      return;
    }
    replacements.push_back(std::move(slot));
  }

  const gpu::SyncToken sync_token = sii_->GenVerifiedSyncToken();
  if (!sync_token.HasData() || gpu_channel_->IsLost()) {
    for (const auto& partial : replacements) {
      DestroySlotSharedImagesOnSequence(*partial);
    }
    FallbackToSharedMemoryOnSequence(
        "failed to verify replacement SharedImage SyncToken");
    return;
  }

  for (const auto& slot : replacements) {
    RegisterSlotMailboxesOnSequence(*slot, sync_token);
  }

  std::vector<scoped_refptr<TextureSlot>> discard_slots;
  {
    base::AutoLock lock(lock_);
    reclaim_in_flight_ = false;
    if (!shut_down_ && mode_ == BackendMode::kTexture &&
        texture_pool_coded_size_ == target_size &&
        texture_pool_format_ == target_fmt) {
      for (auto& slot : replacements) {
        free_texture_slots_.push_back(std::move(slot));
      }
    } else {
      discard_slots.swap(replacements);
    }
  }

  for (const auto& slot : discard_slots) {
    if (registered_texture_buffer_ids_.erase(slot->buffer_id) > 0 &&
        texture_device_.is_bound()) {
      texture_device_->OnBufferRetired(slot->buffer_id);
    }
    DestroySlotSharedImagesOnSequence(*slot);
  }
}

scoped_refptr<ExternalVideoSource::TextureSlot>
ExternalVideoSource::CreateTextureSlotOnSequence(
    int32_t buffer_id,
    const gfx::Size& coded_size,
    SlotPixelFormat slot_format,
    const gfx::ColorSpace& color_space) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  if (!sii_ || !gpu_channel_ || gpu_channel_->IsLost()) {
    return nullptr;
  }

  const gfx::BufferFormat buf_fmt = ToGfxBufferFormat(slot_format);
  const bool biplanar = IsBiplanarSlotFormat(slot_format);

#if BUILDFLAG(IS_WIN)
  if (!d3d12_uploader_ || !d3d12_uploader_->IsDeviceHealthy()) {
    return nullptr;
  }

  Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11_texture;
  Microsoft::WRL::ComPtr<ID3D12Resource> d3d12_resource;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2] = {};
  UINT64 total_bytes = 0;
  base::win::ScopedHandle shared_handle;
  if (!d3d12_uploader_->CreateSharedSlotTexture(
          coded_size, slot_format, &d3d11_texture, &d3d12_resource, footprints,
          &total_bytes, &shared_handle)) {
    return nullptr;
  }

  gfx::GpuMemoryBufferHandle gmb_handle;
  gmb_handle.type = gfx::DXGI_SHARED_HANDLE;
  gmb_handle.id = NextGpuMemoryBufferId();
  gmb_handle.dxgi_handle = std::move(shared_handle);
  gmb_handle.dxgi_token = gfx::DXGIHandleToken();

  auto gmb_dxgi = gpu::GpuMemoryBufferImplDXGI::CreateFromHandle(
      std::move(gmb_handle), coded_size, buf_fmt, gfx::BufferUsage::GPU_READ,
      base::DoNothing(), nullptr, nullptr);
  if (!gmb_dxgi) {
    return nullptr;
  }

  constexpr uint32_t kUsage =
      gpu::SHARED_IMAGE_USAGE_GLES2 | gpu::SHARED_IMAGE_USAGE_RASTER |
      gpu::SHARED_IMAGE_USAGE_DISPLAY_READ | gpu::SHARED_IMAGE_USAGE_SCANOUT;

  // Chromium 108's D3DImageBackingFactory creates biplanar DXGI SharedImages
  // (BufferPlane::Y / BufferPlane::UV) with GL_TEXTURE_EXTERNAL_OES and
  // single-plane (BufferPlane::DEFAULT) with GL_TEXTURE_2D.
  const uint32_t win_texture_target =
      biplanar ? static_cast<uint32_t>(GL_TEXTURE_EXTERNAL_OES)
               : static_cast<uint32_t>(GL_TEXTURE_2D);

  auto slot = base::MakeRefCounted<TextureSlot>(
      buffer_id, coded_size, slot_format, win_texture_target,
      /*overlay_capable=*/true);
  if (biplanar) {
    slot->mailbox_y = sii_->CreateSharedImage(
        gmb_dxgi.get(), nullptr, gfx::BufferPlane::Y, color_space,
        kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, kUsage);
    slot->mailbox_uv = sii_->CreateSharedImage(
        gmb_dxgi.get(), nullptr, gfx::BufferPlane::UV, color_space,
        kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, kUsage);
    if (slot->mailbox_y.IsZero() || slot->mailbox_uv.IsZero()) {
      DestroySlotSharedImagesOnSequence(*slot);
      return nullptr;
    }
  } else {
    slot->mailbox_y = sii_->CreateSharedImage(
        gmb_dxgi.get(), nullptr, gfx::BufferPlane::DEFAULT, color_space,
        kTopLeft_GrSurfaceOrigin, kOpaque_SkAlphaType, kUsage);
    if (slot->mailbox_y.IsZero()) {
      return nullptr;
    }
  }

  slot->uploader = d3d12_uploader_;
  slot->d3d11_texture = std::move(d3d11_texture);
  slot->d3d12_resource = std::move(d3d12_resource);
  slot->footprints[0] = footprints[0];
  slot->footprints[1] = footprints[1];
  slot->upload_total_bytes = total_bytes;
  slot->gmb_dxgi = std::move(gmb_dxgi);
  return slot;

#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
  if (!gmb_manager_) {
    return nullptr;
  }

  const gfx::BufferUsage gmb_usage =
      linux_use_scanout_gmb_ ? gfx::BufferUsage::SCANOUT_CPU_READ_WRITE
                             : gfx::BufferUsage::GPU_READ_CPU_READ_WRITE;
  auto gmb = gmb_manager_->CreateGpuMemoryBuffer(
      coded_size, buf_fmt, gmb_usage, gpu::kNullSurfaceHandle, nullptr);
  if (!gmb || gmb->GetType() != gfx::NATIVE_PIXMAP) {
    return nullptr;
  }

  uint32_t si_usage = gpu::SHARED_IMAGE_USAGE_GLES2 |
                      gpu::SHARED_IMAGE_USAGE_RASTER |
                      gpu::SHARED_IMAGE_USAGE_DISPLAY_READ;
  if (linux_use_scanout_gmb_) {
    si_usage |= gpu::SHARED_IMAGE_USAGE_SCANOUT;
  }

  const gfx::BufferFormat plane0_fmt =
      biplanar ? gfx::BufferFormat::R_8 : buf_fmt;
  const gfx::BufferPlane plane0 =
      biplanar ? gfx::BufferPlane::Y : gfx::BufferPlane::DEFAULT;
  const uint32_t target =
      gpu::NativeBufferNeedsPlatformSpecificTextureTarget(plane0_fmt, plane0)
          ? gpu::GetPlatformSpecificTextureTarget()
          : static_cast<uint32_t>(GL_TEXTURE_2D);

  auto slot = base::MakeRefCounted<TextureSlot>(
      buffer_id, coded_size, slot_format, target, linux_use_scanout_gmb_);
  if (biplanar) {
    slot->mailbox_y = sii_->CreateSharedImage(
        gmb.get(), gmb_manager_, gfx::BufferPlane::Y, color_space,
        kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, si_usage);
    slot->mailbox_uv = sii_->CreateSharedImage(
        gmb.get(), gmb_manager_, gfx::BufferPlane::UV, color_space,
        kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, si_usage);
    if (slot->mailbox_y.IsZero() || slot->mailbox_uv.IsZero()) {
      DestroySlotSharedImagesOnSequence(*slot);
      return nullptr;
    }
  } else {
    slot->mailbox_y = sii_->CreateSharedImage(
        gmb.get(), gmb_manager_, gfx::BufferPlane::DEFAULT, color_space,
        kTopLeft_GrSurfaceOrigin, kOpaque_SkAlphaType, si_usage);
    if (slot->mailbox_y.IsZero()) {
      return nullptr;
    }
  }

  slot->gmb = std::move(gmb);
  return slot;

#elif BUILDFLAG(IS_MAC)
  if (!gmb_manager_) {
    return nullptr;
  }

  gfx::ScopedIOSurface io_surface(
      gfx::CreateIOSurface(coded_size, buf_fmt, /*should_clear=*/false));
  if (!io_surface) {
    return nullptr;
  }

  gfx::GpuMemoryBufferHandle gmb_handle;
  gmb_handle.type = gfx::IO_SURFACE_BUFFER;
  gmb_handle.id = NextGpuMemoryBufferId();
  gmb_handle.io_surface = io_surface;

  auto gmb_iosurface = gpu::GpuMemoryBufferImplIOSurface::CreateFromHandle(
      gmb_handle, coded_size, buf_fmt, gfx::BufferUsage::SCANOUT_VEA_CPU_READ,
      base::DoNothing());
  if (!gmb_iosurface) {
    return nullptr;
  }

  constexpr uint32_t kMacUsage =
      gpu::SHARED_IMAGE_USAGE_GLES2 | gpu::SHARED_IMAGE_USAGE_RASTER |
      gpu::SHARED_IMAGE_USAGE_DISPLAY_READ | gpu::SHARED_IMAGE_USAGE_SCANOUT |
      gpu::SHARED_IMAGE_USAGE_MACOS_VIDEO_TOOLBOX;
  const uint32_t target = gpu::GetPlatformSpecificTextureTarget();

  auto slot = base::MakeRefCounted<TextureSlot>(
      buffer_id, coded_size, slot_format, target, /*overlay_capable=*/true);
  if (biplanar) {
    slot->mailbox_y = sii_->CreateSharedImage(
        gmb_iosurface.get(), gmb_manager_, gfx::BufferPlane::Y, color_space,
        kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, kMacUsage);
    slot->mailbox_uv = sii_->CreateSharedImage(
        gmb_iosurface.get(), gmb_manager_, gfx::BufferPlane::UV, color_space,
        kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, kMacUsage);
    if (slot->mailbox_y.IsZero() || slot->mailbox_uv.IsZero()) {
      DestroySlotSharedImagesOnSequence(*slot);
      return nullptr;
    }
  } else {
    slot->mailbox_y = sii_->CreateSharedImage(
        gmb_iosurface.get(), gmb_manager_, gfx::BufferPlane::DEFAULT,
        color_space, kTopLeft_GrSurfaceOrigin, kOpaque_SkAlphaType, kMacUsage);
    if (slot->mailbox_y.IsZero()) {
      return nullptr;
    }
  }

  slot->io_surface = std::move(io_surface);
  slot->gmb_iosurface = std::move(gmb_iosurface);
  return slot;
#else
  (void)buffer_id;
  (void)coded_size;
  (void)slot_format;
  (void)color_space;
  (void)buf_fmt;
  (void)biplanar;
  return nullptr;
#endif
}

void ExternalVideoSource::SubmitImportedGpuFrameOnSequence(
    std::unique_ptr<ImportedGpuPayload> payload) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  if (!payload) {
    return;
  }

  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ != BackendMode::kTexture ||
        !texture_device_.is_bound()) {
      return;
    }
    has_completed_initial_setup_ = true;
  }

  if (!gpu_channel_ || gpu_channel_->IsLost() || !sii_) {
    return;
  }

  const ImportedCacheKey key{payload->surface_key, payload->coded_size,
                             payload->slot_format};
  scoped_refptr<TextureSlot> slot;

  if (payload->surface_key != 0) {
    for (auto it = imported_lru_slots_.begin(); it != imported_lru_slots_.end();
         ++it) {
      if ((*it)->import_key == key && !(*it)->in_use_by_consumer) {
        slot = *it;
        imported_lru_slots_.erase(it);
        imported_lru_slots_.push_front(slot);
        break;
      }
    }
  }

  const gfx::BufferFormat buf_fmt = ToGfxBufferFormat(payload->slot_format);
  const bool biplanar = IsBiplanarSlotFormat(payload->slot_format);

  if (!slot) {
    const bool cacheable = (payload->surface_key != 0);
    const int32_t new_id = next_texture_buffer_id_++;

#if BUILDFLAG(IS_WIN)
    if (!payload->dxgi_nt_handle.IsValid()) {
      return;
    }
    gfx::GpuMemoryBufferHandle gmb_handle;
    gmb_handle.type = gfx::DXGI_SHARED_HANDLE;
    gmb_handle.id = NextGpuMemoryBufferId();
    gmb_handle.dxgi_handle = std::move(payload->dxgi_nt_handle);
    gmb_handle.dxgi_token = gfx::DXGIHandleToken();

    auto gmb_dxgi = gpu::GpuMemoryBufferImplDXGI::CreateFromHandle(
        std::move(gmb_handle), payload->coded_size, buf_fmt,
        gfx::BufferUsage::GPU_READ, base::DoNothing(), nullptr, nullptr);
    if (!gmb_dxgi) {
      return;
    }
    constexpr uint32_t kUsage =
        gpu::SHARED_IMAGE_USAGE_GLES2 | gpu::SHARED_IMAGE_USAGE_RASTER |
        gpu::SHARED_IMAGE_USAGE_DISPLAY_READ | gpu::SHARED_IMAGE_USAGE_SCANOUT;

    // Chromium 108's D3DImageBackingFactory creates biplanar DXGI SharedImages
    // (BufferPlane::Y / BufferPlane::UV) with GL_TEXTURE_EXTERNAL_OES and
    // single-plane (BufferPlane::DEFAULT) with GL_TEXTURE_2D.
    const uint32_t win_texture_target =
        biplanar ? static_cast<uint32_t>(GL_TEXTURE_EXTERNAL_OES)
                 : static_cast<uint32_t>(GL_TEXTURE_2D);

    slot = base::MakeRefCounted<TextureSlot>(
        new_id, payload->coded_size, payload->slot_format, win_texture_target,
        /*overlay_capable=*/true, /*imported=*/true, cacheable);
    slot->import_key = key;
    if (biplanar) {
      slot->mailbox_y = sii_->CreateSharedImage(
          gmb_dxgi.get(), nullptr, gfx::BufferPlane::Y, payload->color_space,
          kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, kUsage);
      slot->mailbox_uv = sii_->CreateSharedImage(
          gmb_dxgi.get(), nullptr, gfx::BufferPlane::UV, payload->color_space,
          kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, kUsage);
      if (slot->mailbox_y.IsZero() || slot->mailbox_uv.IsZero()) {
        DestroySlotSharedImagesOnSequence(*slot);
        return;
      }
    } else {
      slot->mailbox_y = sii_->CreateSharedImage(
          gmb_dxgi.get(), nullptr, gfx::BufferPlane::DEFAULT,
          payload->color_space, kTopLeft_GrSurfaceOrigin, kOpaque_SkAlphaType,
          kUsage);
      if (slot->mailbox_y.IsZero()) {
        return;
      }
    }
    slot->gmb_dxgi = std::move(gmb_dxgi);

#elif BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
    if (payload->native_pixmap_handle.planes.empty()) {
      return;
    }
    auto gmb = std::make_unique<ExternalNativePixmapGmbImpl>(
        NextGpuMemoryBufferId(), payload->coded_size, buf_fmt,
        std::move(payload->native_pixmap_handle));
    constexpr uint32_t kUsage = gpu::SHARED_IMAGE_USAGE_GLES2 |
                                gpu::SHARED_IMAGE_USAGE_RASTER |
                                gpu::SHARED_IMAGE_USAGE_DISPLAY_READ;
    const gfx::BufferFormat plane0_fmt =
        biplanar ? gfx::BufferFormat::R_8 : buf_fmt;
    const gfx::BufferPlane plane0 =
        biplanar ? gfx::BufferPlane::Y : gfx::BufferPlane::DEFAULT;
    const uint32_t target =
        gpu::NativeBufferNeedsPlatformSpecificTextureTarget(plane0_fmt, plane0)
            ? gpu::GetPlatformSpecificTextureTarget()
            : static_cast<uint32_t>(GL_TEXTURE_2D);

    slot = base::MakeRefCounted<TextureSlot>(
        new_id, payload->coded_size, payload->slot_format, target,
        /*overlay_capable=*/false, /*imported=*/true, cacheable);
    slot->import_key = key;
    if (biplanar) {
      slot->mailbox_y = sii_->CreateSharedImage(
          gmb.get(), gmb_manager_, gfx::BufferPlane::Y, payload->color_space,
          kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, kUsage);
      slot->mailbox_uv = sii_->CreateSharedImage(
          gmb.get(), gmb_manager_, gfx::BufferPlane::UV, payload->color_space,
          kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType, kUsage);
      if (slot->mailbox_y.IsZero() || slot->mailbox_uv.IsZero()) {
        DestroySlotSharedImagesOnSequence(*slot);
        return;
      }
    } else {
      slot->mailbox_y = sii_->CreateSharedImage(
          gmb.get(), gmb_manager_, gfx::BufferPlane::DEFAULT,
          payload->color_space, kTopLeft_GrSurfaceOrigin, kOpaque_SkAlphaType,
          kUsage);
      if (slot->mailbox_y.IsZero()) {
        return;
      }
    }
    slot->gmb = std::move(gmb);

#elif BUILDFLAG(IS_MAC)
    if (!payload->io_surface || !gmb_manager_) {
      return;
    }
    gfx::GpuMemoryBufferHandle gmb_handle;
    gmb_handle.type = gfx::IO_SURFACE_BUFFER;
    gmb_handle.id = NextGpuMemoryBufferId();
    gmb_handle.io_surface = payload->io_surface;

    auto gmb_iosurface = gpu::GpuMemoryBufferImplIOSurface::CreateFromHandle(
        gmb_handle, payload->coded_size, buf_fmt,
        gfx::BufferUsage::SCANOUT_VEA_CPU_READ, base::DoNothing());
    if (!gmb_iosurface) {
      return;
    }

    constexpr uint32_t kMacUsage =
        gpu::SHARED_IMAGE_USAGE_GLES2 | gpu::SHARED_IMAGE_USAGE_RASTER |
        gpu::SHARED_IMAGE_USAGE_DISPLAY_READ | gpu::SHARED_IMAGE_USAGE_SCANOUT |
        gpu::SHARED_IMAGE_USAGE_MACOS_VIDEO_TOOLBOX;
    const uint32_t target = gpu::GetPlatformSpecificTextureTarget();

    slot = base::MakeRefCounted<TextureSlot>(
        new_id, payload->coded_size, payload->slot_format, target,
        /*overlay_capable=*/true, /*imported=*/true, cacheable);
    slot->import_key = key;
    if (biplanar) {
      slot->mailbox_y = sii_->CreateSharedImage(
          gmb_iosurface.get(), gmb_manager_, gfx::BufferPlane::Y,
          payload->color_space, kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType,
          kMacUsage);
      slot->mailbox_uv = sii_->CreateSharedImage(
          gmb_iosurface.get(), gmb_manager_, gfx::BufferPlane::UV,
          payload->color_space, kTopLeft_GrSurfaceOrigin, kPremul_SkAlphaType,
          kMacUsage);
      if (slot->mailbox_y.IsZero() || slot->mailbox_uv.IsZero()) {
        DestroySlotSharedImagesOnSequence(*slot);
        return;
      }
    } else {
      slot->mailbox_y = sii_->CreateSharedImage(
          gmb_iosurface.get(), gmb_manager_, gfx::BufferPlane::DEFAULT,
          payload->color_space, kTopLeft_GrSurfaceOrigin, kOpaque_SkAlphaType,
          kMacUsage);
      if (slot->mailbox_y.IsZero()) {
        return;
      }
    }
    slot->io_surface = std::move(payload->io_surface);
    slot->gmb_iosurface = std::move(gmb_iosurface);
#else
    (void)buf_fmt;
    (void)biplanar;
    return;
#endif

#if BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
    if (payload->sync_fence_fd.is_valid()) {
      gfx::GpuFenceHandle fh;
      fh.owned_fd = std::move(payload->sync_fence_fd);
      auto fence = std::make_unique<gfx::GpuFence>(std::move(fh));
      sii_->UpdateSharedImage(gpu::SyncToken(), std::move(fence),
                              slot->mailbox_y);
    }
#endif

    const gpu::SyncToken sync_token = sii_->GenVerifiedSyncToken();
    if (!sync_token.HasData() || gpu_channel_->IsLost()) {
      DestroySlotSharedImagesOnSequence(*slot);
      return;
    }
    RegisterSlotMailboxesOnSequence(*slot, sync_token);
    if (cacheable) {
      imported_lru_slots_.push_front(slot);
      EvictIdleImportedSlotsIfNeededOnSequence();
    }
  } else {
    // Existing cached SharedImage hit: notify GPU service of updated content.
#if BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)
    if (payload->sync_fence_fd.is_valid()) {
      gfx::GpuFenceHandle fh;
      fh.owned_fd = std::move(payload->sync_fence_fd);
      auto fence = std::make_unique<gfx::GpuFence>(std::move(fh));
      sii_->UpdateSharedImage(gpu::SyncToken(), std::move(fence),
                              slot->mailbox_y);
      if (biplanar) {
        sii_->UpdateSharedImage(gpu::SyncToken(), slot->mailbox_uv);
      }
    } else {
      sii_->UpdateSharedImage(gpu::SyncToken(), slot->mailbox_y);
      if (biplanar) {
        sii_->UpdateSharedImage(gpu::SyncToken(), slot->mailbox_uv);
      }
    }
    sii_->Flush();
#elif BUILDFLAG(IS_MAC)
    sii_->UpdateSharedImage(gpu::SyncToken(), slot->mailbox_y);
    if (biplanar) {
      sii_->UpdateSharedImage(gpu::SyncToken(), slot->mailbox_uv);
    }
    sii_->Flush();
#endif
  }

  slot->in_use_by_consumer = true;
  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ != BackendMode::kTexture ||
        !texture_device_.is_bound()) {
      slot->in_use_by_consumer = false;
      return;
    }
    slot->submit_seq = ++next_submit_seq_;
    slot->in_flight_since = base::TimeTicks::Now();
    slot->dma_in_progress = false;
    slot->release_runner = std::move(payload->release_runner);
    in_flight_texture_slots_[slot->buffer_id] = slot;
  }

  media::mojom::VideoFrameInfoPtr info = media::mojom::VideoFrameInfo::New();
  info->timestamp = base::Microseconds(payload->timestamp_us);
  info->metadata.frame_rate = max_fps_;
  info->metadata.reference_time = payload->reference_time;
  info->metadata.allow_overlay = slot->allow_overlay;
  info->metadata.read_lock_fences_enabled = true;
  info->pixel_format = ToMediaVideoPixelFormat(payload->slot_format);
  info->coded_size = payload->coded_size;
  info->visible_rect = payload->visible_rect;
  info->is_premapped = false;
  info->color_space = payload->color_space;
  texture_device_->OnFrameReadyInBuffer(slot->buffer_id, std::move(info));
}

void ExternalVideoSource::EvictIdleImportedSlotsIfNeededOnSequence() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  while (imported_lru_slots_.size() > kMaxImportedLruSlots) {
    bool evicted = false;
    for (auto it = imported_lru_slots_.rbegin();
         it != imported_lru_slots_.rend(); ++it) {
      if (!(*it)->in_use_by_consumer) {
        scoped_refptr<TextureSlot> victim = *it;
        imported_lru_slots_.erase(std::next(it).base());
        if (registered_texture_buffer_ids_.erase(victim->buffer_id) > 0 &&
            texture_device_.is_bound()) {
          texture_device_->OnBufferRetired(victim->buffer_id);
        }
        DestroySlotSharedImagesOnSequence(*victim);
        evicted = true;
        break;
      }
    }
    if (!evicted) {
      break;
    }
  }
}

void ExternalVideoSource::DestroySlotSharedImagesOnSequence(
    const TextureSlot& slot) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  if (!sii_) {
    return;
  }
  if (!slot.mailbox_y.IsZero()) {
    sii_->DestroySharedImage(gpu::SyncToken(), slot.mailbox_y);
  }
  if (!slot.mailbox_uv.IsZero()) {
    sii_->DestroySharedImage(gpu::SyncToken(), slot.mailbox_uv);
  }
  sii_->Flush();
}

void ExternalVideoSource::ReleaseAllTextureResourcesOnSequence(
    bool retire_on_device) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  std::deque<scoped_refptr<TextureSlot>> free_slots;
  std::map<int32_t, scoped_refptr<TextureSlot>> in_flight_slots;
  std::unique_ptr<ColdStartGpuFrame> cold_gpu;
  {
    base::AutoLock lock(lock_);
    free_slots.swap(free_texture_slots_);
    in_flight_slots.swap(in_flight_texture_slots_);
    cold_gpu = std::move(cold_start_gpu_frame_);
    texture_pool_coded_size_ = gfx::Size();
    texture_alloc_in_flight_ = false;
    reclaim_in_flight_ = false;
  }
  cold_gpu.reset();

  for (const auto& slot : free_slots) {
    slot->release_runner.RunNow();
    if (retire_on_device && texture_device_.is_bound() &&
        registered_texture_buffer_ids_.erase(slot->buffer_id) > 0) {
      texture_device_->OnBufferRetired(slot->buffer_id);
    }
    DestroySlotSharedImagesOnSequence(*slot);
  }
  for (const auto& [id, slot] : in_flight_slots) {
    slot->release_runner.RunNow();
    slot->in_use_by_consumer = false;
    DestroySlotSharedImagesOnSequence(*slot);
  }
  for (const auto& lru_slot : imported_lru_slots_) {
    lru_slot->release_runner.RunNow();
    if (in_flight_slots.find(lru_slot->buffer_id) == in_flight_slots.end()) {
      if (retire_on_device && texture_device_.is_bound() &&
          registered_texture_buffer_ids_.erase(lru_slot->buffer_id) > 0) {
        texture_device_->OnBufferRetired(lru_slot->buffer_id);
      }
      DestroySlotSharedImagesOnSequence(*lru_slot);
    }
  }
  imported_lru_slots_.clear();
  registered_texture_buffer_ids_.clear();
}

void ExternalVideoSource::SubmitTextureFrameOnSequence(
    int32_t buffer_id,
    SlotPixelFormat slot_format,
    gfx::Size coded_size,
    gfx::Rect visible_rect,
    int64_t timestamp_us,
    base::TimeTicks reference_time,
    gfx::ColorSpace color_space) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());

  scoped_refptr<TextureSlot> slot;
  ScopedGpuReleaseRunner orphan_release;
  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ != BackendMode::kTexture ||
        !texture_device_.is_bound()) {
      auto it = in_flight_texture_slots_.find(buffer_id);
      if (it != in_flight_texture_slots_.end()) {
        orphan_release = std::move(it->second->release_runner);
        in_flight_texture_slots_.erase(it);
      }
      return;
    }
    auto it = in_flight_texture_slots_.find(buffer_id);
    if (it == in_flight_texture_slots_.end()) {
      return;
    }
    it->second->dma_in_progress = false;
    it->second->in_flight_since = base::TimeTicks::Now();
    slot = it->second;
  }
  orphan_release.RunNow();

  if (!gpu_channel_ || gpu_channel_->IsLost()) {
    FallbackToSharedMemoryOnSequence("GPU channel lost during frame submit");
    return;
  }

#if BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS) || BUILDFLAG(IS_MAC)
  if (sii_ && slot) {
    sii_->UpdateSharedImage(gpu::SyncToken(), slot->mailbox_y);
    if (!slot->mailbox_uv.IsZero()) {
      sii_->UpdateSharedImage(gpu::SyncToken(), slot->mailbox_uv);
    }
    sii_->Flush();
  }
#endif

  media::mojom::VideoFrameInfoPtr info = media::mojom::VideoFrameInfo::New();
  info->timestamp = base::Microseconds(timestamp_us);
  info->metadata.frame_rate = max_fps_;
  info->metadata.reference_time = reference_time;
  info->metadata.allow_overlay = slot->allow_overlay;
  info->metadata.read_lock_fences_enabled = true;
  info->pixel_format = ToMediaVideoPixelFormat(slot_format);
  info->coded_size = coded_size;
  info->visible_rect = visible_rect;
  info->is_premapped = false;
  info->color_space = color_space;
  texture_device_->OnFrameReadyInBuffer(buffer_id, std::move(info));
}

void ExternalVideoSource::HandleTextureUploadFailureOnSequence(
    int32_t buffer_id,
    const char* reason) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  ScopedGpuReleaseRunner release_runner;
  {
    base::AutoLock lock(lock_);
    auto it = in_flight_texture_slots_.find(buffer_id);
    if (it != in_flight_texture_slots_.end()) {
      release_runner = std::move(it->second->release_runner);
      in_flight_texture_slots_.erase(it);
    }
  }
  release_runner.RunNow();
  FallbackToSharedMemoryOnSequence(reason ? reason : "GPU upload failed");
}

void ExternalVideoSource::ReturnTransientDroppedSlot(int32_t buffer_id) {
  scoped_refptr<TextureSlot> stale_slot;
  ScopedGpuReleaseRunner release_runner;
  {
    base::AutoLock lock(lock_);
    auto it = in_flight_texture_slots_.find(buffer_id);
    if (it == in_flight_texture_slots_.end()) {
      return;
    }
    scoped_refptr<TextureSlot> slot = std::move(it->second);
    in_flight_texture_slots_.erase(it);
    slot->dma_in_progress = false;
    release_runner = std::move(slot->release_runner);
    if (!shut_down_ && mode_ == BackendMode::kTexture && !slot->is_imported &&
        slot->coded_size == texture_pool_coded_size_ &&
        slot->slot_format == texture_pool_format_) {
      free_texture_slots_.push_back(std::move(slot));
    } else {
      stale_slot = std::move(slot);
    }
  }
  release_runner.RunNow();
  if (stale_slot) {
    task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](scoped_refptr<ExternalVideoSource> self,
               scoped_refptr<TextureSlot> s) {
              s->in_use_by_consumer = false;
              if (!s->cache_in_lru) {
                if (self->registered_texture_buffer_ids_.erase(s->buffer_id) >
                        0 &&
                    self->texture_device_.is_bound()) {
                  self->texture_device_->OnBufferRetired(s->buffer_id);
                }
                self->DestroySlotSharedImagesOnSequence(*s);
              }
            },
            base::WrapRefCounted(this), std::move(stale_slot)));
  }
}

void ExternalVideoSource::OnFinishedConsumingBuffer(int32_t buffer_id) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());

  scoped_refptr<TextureSlot> finished_slot;
  ScopedGpuReleaseRunner release_runner;
  bool return_to_pool = false;
  bool keep_in_lru = false;
  {
    base::AutoLock lock(lock_);
    auto it = in_flight_texture_slots_.find(buffer_id);
    if (it == in_flight_texture_slots_.end()) {
      return;
    }
    finished_slot = std::move(it->second);
    in_flight_texture_slots_.erase(it);
    finished_slot->dma_in_progress = false;
    release_runner = std::move(finished_slot->release_runner);
    if (finished_slot->submit_seq > last_completed_seq_) {
      last_completed_seq_ = finished_slot->submit_seq;
    }

    if (!finished_slot->is_imported && !shut_down_ &&
        mode_ == BackendMode::kTexture &&
        finished_slot->coded_size == texture_pool_coded_size_ &&
        finished_slot->slot_format == texture_pool_format_) {
      free_texture_slots_.push_back(finished_slot);
      return_to_pool = true;
    } else if (finished_slot->is_imported && finished_slot->cache_in_lru &&
               !shut_down_ && mode_ == BackendMode::kTexture) {
      keep_in_lru = true;
    }
  }

  release_runner.RunNow();
  if (return_to_pool || !finished_slot) {
    return;
  }

  if (finished_slot->is_imported) {
    finished_slot->in_use_by_consumer = false;
    if (keep_in_lru) {
      EvictIdleImportedSlotsIfNeededOnSequence();
      return;
    }
  }

  if (registered_texture_buffer_ids_.erase(finished_slot->buffer_id) > 0 &&
      texture_device_.is_bound()) {
    texture_device_->OnBufferRetired(finished_slot->buffer_id);
  }
  DestroySlotSharedImagesOnSequence(*finished_slot);
}

// ---------------------------------------------------------------------------
// Pre-reserved SharedMemory fallback backend (2-slot pre-reserved queue)
// ---------------------------------------------------------------------------

void ExternalVideoSource::ReserveBufferOnSequence() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  if (shmem_ipc_in_flight_) {
    return;
  }

  gfx::Size coded_size;
  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ != BackendMode::kSharedMemory ||
        !shmem_device_.is_bound() || desired_coded_size_.IsEmpty() ||
        reserved_slots_.size() >= kTargetReservedShmemSlots) {
      reserve_in_flight_ = false;
      return;
    }
    reserve_in_flight_ = true;
    coded_size = desired_coded_size_;
  }

  shmem_ipc_in_flight_ = true;
  shmem_device_->RequestFrameBuffer(
      coded_size, media::PIXEL_FORMAT_I420, /*strides=*/nullptr,
      base::BindOnce(&ExternalVideoSource::OnBufferReserved,
                     base::WrapRefCounted(this), coded_size));
}

void ExternalVideoSource::OnBufferReserved(gfx::Size requested_coded_size,
                                           int32_t buffer_id) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  shmem_ipc_in_flight_ = false;

  if (buffer_id == video_capture::mojom::kInvalidBufferId) {
    bool schedule_retry = false;
    {
      base::AutoLock lock(lock_);
      has_completed_initial_setup_ = true;
      cold_start_frame_ = nullptr;
      if (!shut_down_ && mode_ == BackendMode::kSharedMemory &&
          shmem_device_.is_bound() && reserved_slots_.empty() &&
          consecutive_empty_reserves_ < kMaxEmptyReserveRetries) {
        ++consecutive_empty_reserves_;
        schedule_retry = true;
      } else {
        reserve_in_flight_ = false;
      }
    }
    if (schedule_retry) {
      task_runner_->PostDelayedTask(
          FROM_HERE,
          base::BindOnce(&ExternalVideoSource::ReserveBufferOnSequence,
                         base::WrapRefCounted(this)),
          kEmptyReserveRetryDelay);
    }
    return;
  }

  scoped_refptr<SharedBufferSlot> slot;
  scoped_refptr<media::VideoFrame> cold_frame;
  bool want_another_reserve = false;
  {
    base::AutoLock lock(lock_);
    if (shut_down_ || mode_ != BackendMode::kSharedMemory ||
        !shmem_device_.is_bound()) {
      reserve_in_flight_ = false;
      return;
    }

    has_completed_initial_setup_ = true;
    consecutive_empty_reserves_ = 0;

    auto it = shmem_buffers_.find(buffer_id);
    if (it == shmem_buffers_.end() || !it->second ||
        !it->second->mapping.IsValid()) {
      LOG(ERROR) << "electron_external_video: unknown or unmapped buffer "
                 << buffer_id;
      reserve_in_flight_ = false;
      return;
    }
    slot = it->second;

    if (cold_start_frame_) {
      cold_frame = std::move(cold_start_frame_);
    } else {
      reserved_slots_.emplace_back(std::move(slot), requested_coded_size);
      want_another_reserve =
          (reserved_slots_.size() < kTargetReservedShmemSlots);
      if (!want_another_reserve) {
        reserve_in_flight_ = false;
      }
    }
  }

  if (!cold_frame) {
    if (want_another_reserve) {
      ReserveBufferOnSequence();
    }
    return;
  }

  const size_t needed = media::VideoFrame::AllocationSize(
      media::PIXEL_FORMAT_I420, cold_frame->coded_size());
  if (slot->mapping.size() >= needed &&
      cold_frame->coded_size() == requested_coded_size) {
    StreamCopyI420ToMapping(
        cold_frame->data(media::VideoFrame::kYPlane),
        cold_frame->stride(media::VideoFrame::kYPlane),
        cold_frame->data(media::VideoFrame::kUPlane),
        cold_frame->stride(media::VideoFrame::kUPlane),
        cold_frame->data(media::VideoFrame::kVPlane),
        cold_frame->stride(media::VideoFrame::kVPlane),
        cold_frame->visible_rect().width(),
        cold_frame->visible_rect().height(), cold_frame->coded_size(),
        static_cast<uint8_t*>(slot->mapping.memory()));
    SubmitShmemFrameOnSequence(
        slot->buffer_id, cold_frame->coded_size(), cold_frame->visible_rect(),
        cold_frame->timestamp().InMicroseconds(),
        cold_frame->metadata().reference_time.value_or(base::TimeTicks::Now()),
        cold_frame->ColorSpace());
  } else {
    const int dw = requested_coded_size.width();
    const int dh = requested_coded_size.height();
    const int dcw = dw / 2;
    const int dch = dh / 2;
    uint8_t* dst_y = static_cast<uint8_t*>(slot->mapping.memory());
    uint8_t* dst_u = dst_y + static_cast<size_t>(dw) * dh;
    uint8_t* dst_v = dst_u + static_cast<size_t>(dcw) * dch;
    libyuv::I420Scale(cold_frame->data(media::VideoFrame::kYPlane),
                      cold_frame->stride(media::VideoFrame::kYPlane),
                      cold_frame->data(media::VideoFrame::kUPlane),
                      cold_frame->stride(media::VideoFrame::kUPlane),
                      cold_frame->data(media::VideoFrame::kVPlane),
                      cold_frame->stride(media::VideoFrame::kVPlane),
                      cold_frame->visible_rect().width(),
                      cold_frame->visible_rect().height(), dst_y, dw, dst_u,
                      dcw, dst_v, dcw, dw, dh, libyuv::kFilterBilinear);
    SubmitShmemFrameOnSequence(
        slot->buffer_id, requested_coded_size, gfx::Rect(dw, dh),
        cold_frame->timestamp().InMicroseconds(),
        cold_frame->metadata().reference_time.value_or(base::TimeTicks::Now()),
        cold_frame->ColorSpace());
  }
}

void ExternalVideoSource::SubmitShmemFrameOnSequence(
    int32_t buffer_id,
    gfx::Size coded_size,
    gfx::Rect visible_rect,
    int64_t timestamp_us,
    base::TimeTicks reference_time,
    gfx::ColorSpace color_space) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  if (!shmem_device_.is_bound()) {
    base::AutoLock lock(lock_);
    reserve_in_flight_ = false;
    return;
  }

  media::mojom::VideoFrameInfoPtr info = media::mojom::VideoFrameInfo::New();
  info->timestamp = base::Microseconds(timestamp_us);
  info->metadata.frame_rate = max_fps_;
  info->metadata.reference_time = reference_time;
  info->pixel_format = media::PIXEL_FORMAT_I420;
  info->coded_size = coded_size;
  info->visible_rect = visible_rect;
  info->is_premapped = false;
  info->color_space = color_space;
  shmem_device_->OnFrameReadyInBuffer(buffer_id, std::move(info));

  ReserveBufferOnSequence();
}

void ExternalVideoSource::OnNewBuffer(
    int32_t buffer_id,
    media::mojom::VideoBufferHandlePtr buffer_handle,
    OnNewBufferCallback callback) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  if (buffer_handle->is_unsafe_shmem_region()) {
    base::WritableSharedMemoryMapping mapping =
        buffer_handle->get_unsafe_shmem_region().Map();
    if (mapping.IsValid()) {
      base::AutoLock lock(lock_);
      if (!shut_down_) {
        shmem_buffers_[buffer_id] = base::MakeRefCounted<SharedBufferSlot>(
            buffer_id, std::move(mapping));
      }
    } else {
      LOG(ERROR) << "electron_external_video: failed to map buffer " << buffer_id;
    }
  } else {
    LOG(ERROR) << "electron_external_video: unexpected buffer handle type";
  }
  std::move(callback).Run();
}

void ExternalVideoSource::OnBufferRetired(int32_t buffer_id) {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  shmem_buffers_.erase(buffer_id);
  for (auto it = reserved_slots_.begin(); it != reserved_slots_.end();) {
    if (it->first && it->first->buffer_id == buffer_id) {
      it = reserved_slots_.erase(it);
    } else {
      ++it;
    }
  }
}

// ---------------------------------------------------------------------------
// Teardown & Mojo error handlers
// ---------------------------------------------------------------------------

void ExternalVideoSource::ShutdownOnSequence() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  ReleaseAllTextureResourcesOnSequence(/*retire_on_device=*/false);
  access_handler_receiver_.reset();
  texture_device_.reset();
  sii_.reset();
  gpu_channel_.reset();
  gmb_manager_ = nullptr;
#if BUILDFLAG(IS_WIN)
  d3d12_uploader_.reset();
#endif

  shmem_ipc_in_flight_ = false;
  shmem_device_.reset();
  producer_receiver_.reset();
  provider_.reset();

  std::unique_ptr<ColdStartGpuFrame> cold_gpu;
  {
    base::AutoLock lock(lock_);
    shut_down_ = true;
    device_ready_ = false;
    reserve_in_flight_ = false;
    reserved_slots_.clear();
    cold_start_frame_ = nullptr;
    cold_gpu = std::move(cold_start_gpu_frame_);
    shmem_buffers_.clear();
#if BUILDFLAG(IS_WIN)
    d3d12_uploader_shared_.reset();
#endif
  }
  cold_gpu.reset();
}

void ExternalVideoSource::OnProviderError() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  LOG(WARNING) << "electron_external_video: lost connection to the video capture "
                  "service for device "
               << device_info_.descriptor.device_id;
  ShutdownOnSequence();
}

void ExternalVideoSource::OnTextureDeviceError() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  if (provider_.is_bound()) {
    FallbackToSharedMemoryOnSequence("TextureVirtualDevice pipe disconnected");
    return;
  }
  OnProviderError();
}

void ExternalVideoSource::OnShmemDeviceError() {
  DCHECK(task_runner_->RunsTasksInCurrentSequence());
  OnProviderError();
}

}  // namespace electron_external_video

// C API (include/electron_external_video.h).

struct _electron_external_video_t {
  scoped_refptr<electron_external_video::ExternalVideoSource> source;
};

#if !BUILDFLAG(IS_WIN)
__attribute__((used))
#endif
ELECTRON_EXTERNAL_VIDEO_EXPORT electron_external_video_t* electron_external_video_create(
    const char* device_id,
    const char* label,
    int max_width,
    int max_height,
    float max_fps) {
  if (!device_id || max_width < 0 || max_height < 0 || !(max_fps >= 0.f))
    return nullptr;
  if (max_width == 0)
    max_width = ELECTRON_EXTERNAL_VIDEO_DEFAULT_MAX_WIDTH;
  if (max_height == 0)
    max_height = ELECTRON_EXTERNAL_VIDEO_DEFAULT_MAX_HEIGHT;
  if (max_fps == 0.f)
    max_fps = ELECTRON_EXTERNAL_VIDEO_DEFAULT_MAX_FPS;
  auto source = electron_external_video::ExternalVideoSource::Create(
      device_id, label ? label : "", gfx::Size(max_width, max_height),
      max_fps);
  if (!source)
    return nullptr;
  return new _electron_external_video_t{std::move(source)};
}

#if !BUILDFLAG(IS_WIN)
__attribute__((used))
#endif
ELECTRON_EXTERNAL_VIDEO_EXPORT int electron_external_video_push_frame(
    electron_external_video_t* handle,
    const uint8_t* y_data,
    int y_stride,
    const uint8_t* u_data,
    int u_stride,
    const uint8_t* v_data,
    int v_stride,
    int width,
    int height,
    int64_t timestamp_us,
    const electron_external_video_color_t* color) {
  if (!handle || !handle->source)
    return 0;
  return handle->source->PushFrame(
             y_data, y_stride, u_data, u_stride, v_data, v_stride, width,
             height, timestamp_us,
             electron_external_video::ToGfxColorSpace(color, height))
             ? 1
             : 0;
}

#if !BUILDFLAG(IS_WIN)
__attribute__((used))
#endif
ELECTRON_EXTERNAL_VIDEO_EXPORT int electron_external_video_push_gpu_frame(
    electron_external_video_t* handle,
    const electron_external_video_gpu_frame_t* frame) {
  if (!handle || !handle->source || !frame)
    return 0;
  return handle->source->PushGpuFrame(*frame) ? 1 : 0;
}

#if !BUILDFLAG(IS_WIN)
__attribute__((used))
#endif
ELECTRON_EXTERNAL_VIDEO_EXPORT void electron_external_video_destroy(electron_external_video_t* handle) {
  if (!handle)
    return;
  if (handle->source)
    handle->source->Shutdown();
  delete handle;
}
