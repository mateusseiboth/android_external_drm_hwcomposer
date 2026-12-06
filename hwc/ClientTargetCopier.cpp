/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define ATRACE_TAG ATRACE_TAG_GRAPHICS

#include "ClientTargetCopier.h"

#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <sync/sync.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <utils/Trace.h>
#include <xf86drm.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstring>
#include <utility>

#include "drm/DrmDevice.h"
#include "drm/DrmFbImporter.h"
#include "utils/fd.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

namespace {

constexpr uint32_t kBytesPerPixel = 4;

/* The client target formats a dumb buffer (32 bits per pixel) holds. */
constexpr std::array<uint32_t, 8> kCopyableFormats = {
    DRM_FORMAT_ABGR8888,    DRM_FORMAT_XBGR8888,    DRM_FORMAT_ARGB8888,
    DRM_FORMAT_XRGB8888,    DRM_FORMAT_ABGR2101010, DRM_FORMAT_XBGR2101010,
    DRM_FORMAT_ARGB2101010, DRM_FORMAT_XRGB2101010,
};

auto IsCopyable(const BufferInfo &bi) -> bool {
  const bool known_format = std::find(kCopyableFormats.begin(),
                                      kCopyableFormats.end(),
                                      bi.format) != kCopyableFormats.end();
  return known_format && bi.modifiers[0] == DRM_FORMAT_MOD_LINEAR &&
         bi.prime_fds[0] >= 0 && bi.pitches[0] >= bi.width * kBytesPerPixel;
}

void LogNotCopyable(const BufferInfo &bi) {
  static std::atomic<uint32_t> failures;
  const uint32_t count = ++failures;
  if (IsLogDue(count)) {
    ALOGE("Client target %ux%u %c%c%c%c modifier 0x%" PRIx64
          " is not linear RGB, no copy for a display of another GPU (%u "
          "times)",
          bi.width, bi.height, bi.format, bi.format >> 8, bi.format >> 16,
          bi.format >> 24, bi.modifiers[0], count);
  }
}

/* A dumb buffer lives on in its prime fd and its mapping, after its handle
 * was destroyed. */
class DumbBufferMapping : public PrimeFdsSharedBase {
 public:
  DumbBufferMapping() = default;
  DumbBufferMapping(const DumbBufferMapping &) = delete;
  DumbBufferMapping(DumbBufferMapping &&) = delete;
  auto operator=(const DumbBufferMapping &) = delete;
  auto operator=(DumbBufferMapping &&) = delete;

  ~DumbBufferMapping() override {
    if (addr != MAP_FAILED) {
      munmap(addr, size);
    }
  }

  SharedFd fd;
  void *addr = MAP_FAILED;
  size_t size = 0;
};

/* Brackets CPU access to a dma-buf: the exporter flushes or waits for the GPU
 * as its memory needs. */
auto SyncDmaBuf(int fd, uint64_t flags) -> bool {
  struct dma_buf_sync sync = {.flags = flags};
  int ret = 0;
  do {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    ret = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
  } while (ret != 0 && (errno == EINTR || errno == EAGAIN));
  return ret == 0;
}

}  // namespace

ClientTargetCopier::ClientTargetCopier(DrmDevice &device,
                                       DrmFbImporter &importer)
    : device_(&device), importer_(&importer) {
}

auto ClientTargetCopier::GetFb(const BufferInfo &bi)
    -> std::shared_ptr<DrmFbIdHandle> {
  if (!IsCopyable(bi)) {
    LogNotCopyable(bi);
    return {};
  }
  if (!PrepareTargets(bi)) {
    return {};
  }
  return targets_[(next_ + kTargets - 1) % kTargets]->fb;
}

auto ClientTargetCopier::Copy(const LayerData &layer)
    -> std::optional<LayerData> {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("Copy client target to the display's GPU");

  if (!layer.bi) {
    return std::nullopt;
  }
  const BufferInfo &bi = layer.bi.value();
  if (!IsCopyable(bi)) {
    LogNotCopyable(bi);
    return std::nullopt;
  }
  if (!PrepareTargets(bi)) {
    return std::nullopt;
  }

  constexpr int kFenceTimeoutMs = 500;
  if (layer.acquire_fence &&
      sync_wait(*layer.acquire_fence, kFenceTimeoutMs) != 0) {
    ALOGE("Client target not rendered in %d ms (errno %d), frame skipped",
          kFenceTimeoutMs, errno);
    return std::nullopt;
  }

  const int src_fd = bi.prime_fds[0];
  const size_t src_size = size_t(bi.offsets[0]) +
                          (size_t(bi.pitches[0]) * bi.height);
  void *src = mmap(nullptr, src_size, PROT_READ, MAP_SHARED, src_fd, 0);
  if (src == MAP_FAILED) {
    ALOGE("Failed to map the client target: %s", strerror(errno));
    return std::nullopt;
  }

  const auto started = std::chrono::steady_clock::now();
  Target &target = targets_[next_].value();
  const bool synced = SyncDmaBuf(src_fd,
                                 DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
  ALOGW_IF(!synced, "DMA_BUF_IOCTL_SYNC failed: %s", strerror(errno));
  const auto *src_pixels = static_cast<const uint8_t *>(src) + bi.offsets[0];
  const size_t row_size = size_t(bi.width) * kBytesPerPixel;
  for (size_t row = 0; row < bi.height; row++) {
    memcpy(target.pixels + (row * target.pitch),
           src_pixels + (row * bi.pitches[0]), row_size);
  }
  if (synced) {
    SyncDmaBuf(src_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
  }
  munmap(src, src_size);
  LogCopy(bi, target, started);

  next_ = (next_ + 1) % kTargets;

  LayerData copy = layer;
  copy.fb = target.fb;
  copy.acquire_fence = {};
  return copy;
}

/* The first copy says what is being copied, and a slow one is logged (capped):
 * the copy runs in the composer's present call, so a copy over a frame stalls
 * SurfaceFlinger for every display. */
void ClientTargetCopier::LogCopy(const BufferInfo &bi, const Target &target,
                                 std::chrono::steady_clock::time_point start) {
  constexpr auto kSlowCopy = std::chrono::milliseconds(12);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed)
                      .count();
  ALOGI_IF(copies_ == 0,
           "First copy of a client target: %ux%u %c%c%c%c pitch %u to pitch %u "
           "of the display's GPU, %" PRId64 " ms",
           bi.width, bi.height, bi.format, bi.format >> 8, bi.format >> 16,
           bi.format >> 24, bi.pitches[0], target.pitch,
           static_cast<int64_t>(ms));
  copies_++;
  if (elapsed <= kSlowCopy) {
    return;
  }
  static std::atomic<uint32_t> slow;
  const uint32_t count = ++slow;
  ALOGW_IF(IsLogDue(count),
           "Copy of the client target took %" PRId64
           " ms (%u slow copies of %" PRIu64 ")",
           static_cast<int64_t>(ms), count, copies_);
}

auto ClientTargetCopier::PrepareTargets(const BufferInfo &bi) -> bool {
  for (auto &target : targets_) {
    if (target && target->bi.width == bi.width &&
        target->bi.height == bi.height && target->bi.format == bi.format) {
      continue;
    }
    target = CreateTarget(bi);
    if (!target) {
      return false;
    }
  }
  return true;
}

auto ClientTargetCopier::CreateTarget(const BufferInfo &bi)
    -> std::optional<Target> {
  const int fd = *device_->GetFd();
  struct drm_mode_create_dumb create = {
      .height = bi.height,
      .width = bi.width,
      .bpp = kBytesPerPixel * 8,
      .flags = 0,
  };
  if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
    ALOGE("Failed to create a %ux%u dumb buffer: %s", bi.width, bi.height,
          strerror(errno));
    return std::nullopt;
  }

  auto mapping = std::make_shared<DumbBufferMapping>();
  struct drm_mode_map_dumb map = {.handle = create.handle};
  int prime_fd = -1;
  bool ok = drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0;
  if (ok) {
    mapping->addr = mmap(nullptr, create.size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, static_cast<off_t>(map.offset));
    mapping->size = create.size;
    ok = mapping->addr != MAP_FAILED;
  }
  ok = ok && drmPrimeHandleToFD(fd, create.handle, DRM_CLOEXEC, &prime_fd) == 0;
  const int err = errno;
  mapping->fd = MakeSharedFd(prime_fd);

  /* The prime fd and the mapping keep the buffer. */
  struct drm_mode_destroy_dumb destroy = {.handle = create.handle};
  drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);

  if (!ok) {
    ALOGE("Failed to map or export a dumb buffer: %s", strerror(err));
    return std::nullopt;
  }
  memset(mapping->addr, 0, mapping->size);

  Target target{
      .pixels = static_cast<uint8_t *>(mapping->addr),
      .pitch = create.pitch,
      .bi =
          {
              .width = bi.width,
              .height = bi.height,
              .format = bi.format,
              .pitches = {create.pitch},
              .prime_fds = {prime_fd, -1, -1, -1},
              .modifiers = {DRM_FORMAT_MOD_LINEAR},
              .color_encoding = BufferColorEncoding::kUndefined,
              .sample_range = BufferSampleRange::kUndefined,
              .blend_mode = BufferBlendMode::kNone,
              .fds_shared = mapping,
          },
  };
  /* The importer logs why when the device refuses the format. */
  target.fb = importer_->GetOrCreateFbId(&target.bi);
  if (!target.fb) {
    return std::nullopt;
  }
  return target;
}

}  // namespace android::drm_hwcomposer
