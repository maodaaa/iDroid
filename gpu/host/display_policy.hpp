// SPDX-License-Identifier: GPL-3.0-or-later

// Pure display-link policy helpers shared by gpu/host/display_out.hpp and host unit tests:
// AHardwareBuffer usage flags, swapchain image queue depth, and PanVK acquire-fence handoff.
#pragma once
#include <cstdint>
#include <cstdlib>

namespace idroid::display_policy {

// Mirror the NDK AHardwareBuffer_UsageFlags constants so host tests on Linux/macOS do not
// require <android/hardware_buffer.h> while staying bit-identical to Android NDK headers.
inline constexpr uint64_t kUsageCpuReadOften = 0x3ull;
inline constexpr uint64_t kUsageGpuSampledImage = 1ull << 8;
inline constexpr uint64_t kUsageGpuFramebuffer = 1ull << 9;
inline constexpr uint64_t kUsageComposerOverlay = 1ull << 11;

inline constexpr int32_t kMinImages = 3;
inline constexpr int32_t kMaxImages = 8;
inline constexpr int32_t kDefaultImages = 8;
inline constexpr int32_t kDefaultPanvkImages = 5;

// AHardwareBuffer usage flags for DisplayOut's AImageReader.
// Older PanVK builds over mali_kbase needed CPU_READ_OFTEN (without COMPOSER_OVERLAY) to avoid
// incompatible vendor AFBC layouts; PanVK builds that already pass MALI_GRALLOC_USAGE_NO_AFBC
// can enable COMPOSER_OVERLAY (IDROID_PANVK_OVERLAY=1) for direct zero-copy HWC scanout.
inline constexpr uint64_t buffer_usage(bool panvk, bool panvk_overlay) {
  return (panvk && !panvk_overlay)
             ? (kUsageGpuFramebuffer | kUsageGpuSampledImage | kUsageCpuReadOften)
             : (kUsageGpuSampledImage | kUsageComposerOverlay);
}

// Swapchain AImageReader image count: tightened to 5 by default on PanVK to cut pinned display
// RAM (~37% less at 1220x2712 RGBA8888) and bound presentation queue latency; overridable via
// IDROID_DISPLAY_IMAGES clamped to [kMinImages, kMaxImages].
inline int32_t image_count(bool panvk, const char* env_images) {
  int32_t fallback = panvk ? kDefaultPanvkImages : kDefaultImages;
  if (!env_images || !*env_images) return fallback;
  char* end = nullptr;
  long parsed = std::strtol(env_images, &end, 10);
  if (end == env_images || *end != '\0') return fallback;
  if (parsed < kMinImages) return kMinImages;
  if (parsed > kMaxImages) return kMaxImages;
  return static_cast<int32_t>(parsed);
}

// Whether DisplayOut must block its AImageReader callback thread polling PanVK's acquire fence
// before sending the buffer to SurfaceFlinger. When IDROID_PANVK_ASYNC_FENCE=1 is set on CSF
// PanVK (real kernel KCPU sync_file fences), forwarding the acquire fence directly to
// SurfaceFlinger avoids stalling the host display callback on CPU poll().
inline constexpr bool wait_acquire_fence_in_host(bool panvk, bool panvk_async_fence) {
  return panvk && !panvk_async_fence;
}

}  // namespace idroid::display_policy
