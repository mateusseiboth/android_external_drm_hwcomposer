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

#include "ClientTargetConverter.h"

#include <linux/dma-buf.h>
#include <sync/sync.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <utils/Trace.h>
#include <xf86drm.h>

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstring>
#include <utility>

#include "drm/DrmDevice.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmPlane.h"
#include "utils/fd.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

namespace {

constexpr uint32_t kBytesPerPixel = 4;
constexpr int kFenceTimeoutMs = 1000;

/* 8 bits per channel with red in the first byte (R, G, B, A in memory), the
 * client target of Android's RGBA_8888 and RGBX_8888. */
auto IsRedFirst(uint32_t format) -> bool {
  return format == DRM_FORMAT_ABGR8888 || format == DRM_FORMAT_XBGR8888;
}

auto IsBlueFirst(uint32_t format) -> bool {
  return format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XRGB8888;
}

auto IsConvertible(const BufferInfo &bi) -> bool {
  const bool linear = bi.modifiers[0] == DRM_FORMAT_MOD_LINEAR ||
                      bi.modifiers[0] == DRM_FORMAT_MOD_INVALID;
  return (IsRedFirst(bi.format) || IsBlueFirst(bi.format)) && linear &&
         bi.prime_fds[0] >= 0 && bi.pitches[0] >= bi.width * kBytesPerPixel;
}

void LogNotConvertible(const BufferInfo &bi) {
  static std::atomic<uint32_t> failures;
  const uint32_t count = ++failures;
  ALOGE_IF(IsLogDue(count),
           "Client target %ux%u %c%c%c%c modifier 0x%" PRIx64
           " is not linear 8 bit RGB: it cannot be converted to XRGB8888 (%u "
           "times)",
           bi.width, bi.height, bi.format, bi.format >> 8, bi.format >> 16,
           bi.format >> 24, bi.modifiers[0], count);
}

/* Brackets CPU access to a dma-buf: the exporter flushes or waits as its
 * memory needs. */
auto SyncDmaBuf(int fd, uint64_t flags) -> bool {
  struct dma_buf_sync sync = {.flags = flags};
  int ret = 0;
  do {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    ret = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
  } while (ret != 0 && (errno == EINTR || errno == EAGAIN));
  return ret == 0;
}

/* XRGB8888 is 0xXXRRGGBB in a little-endian word, ABGR8888 0xAABBGGRR: red
 * and blue trade places, green stays. */
void CopyRowSwappingRedBlue(const uint8_t *src, uint8_t *dst, uint32_t width) {
  for (uint32_t x = 0; x < width; x++) {
    uint32_t pixel = 0;
    memcpy(&pixel, src + (size_t(x) * kBytesPerPixel), kBytesPerPixel);
    pixel = (pixel & 0x0000ff00U) | ((pixel & 0x000000ffU) << 16U) |
            ((pixel >> 16U) & 0x000000ffU);
    memcpy(dst + (size_t(x) * kBytesPerPixel), &pixel, kBytesPerPixel);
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

}  // namespace

auto ClientTargetConverter::CreateIfNeeded(DrmDevice &device,
                                           DrmFbImporter &importer,
                                           const DrmPlane &primary_plane)
    -> std::unique_ptr<ClientTargetConverter> {
  const bool takes_rgba = primary_plane.IsFormatSupported(
                              DRM_FORMAT_ABGR8888) ||
                          primary_plane.IsFormatSupported(DRM_FORMAT_XBGR8888);
  if (takes_rgba || !primary_plane.IsFormatSupported(kScanoutFormat)) {
    return nullptr;
  }
  ALOGI(
      "The screen of %s takes XRGB8888 and no RGBA: the CPU converts the "
      "client target",
      device.GetName().c_str());
  return std::make_unique<ClientTargetConverter>(device, importer);
}

auto ClientTargetConverter::CreateForRefused(DrmDevice &device,
                                             DrmFbImporter &importer,
                                             const DrmPlane &primary_plane,
                                             const BufferInfo &bi)
    -> std::unique_ptr<ClientTargetConverter> {
  if (!IsConvertible(bi) || !primary_plane.IsFormatSupported(kScanoutFormat)) {
    return nullptr;
  }
  ALOGI(
      "%s refused the client target %c%c%c%c: the CPU converts it to XRGB8888 "
      "from now on",
      device.GetName().c_str(), bi.format, bi.format >> 8, bi.format >> 16,
      bi.format >> 24);
  return std::make_unique<ClientTargetConverter>(device, importer);
}

ClientTargetConverter::ClientTargetConverter(DrmDevice &device,
                                             DrmFbImporter &importer)
    : device_(&device), importer_(&importer) {
}

ClientTargetConverter::~ClientTargetConverter() = default;

auto ClientTargetConverter::GetFb(const BufferInfo &bi)
    -> std::shared_ptr<DrmFbIdHandle> {
  if (!IsConvertible(bi)) {
    LogNotConvertible(bi);
    return {};
  }
  const bool pool_fits = bi.width == width_ && bi.height == height_;
  if (!pool_fits && !CreatePool(bi)) {
    return {};
  }
  return buffers_[latest_].fb;
}

auto ClientTargetConverter::Convert(const LayerData &source, LayerData &target)
    -> bool {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("Convert the client target to XRGB8888");

  if (!source.bi || !IsConvertible(*source.bi)) {
    LogNotConvertible(source.bi.value_or(BufferInfo{}));
    return false;
  }
  const BufferInfo &bi = *source.bi;
  const bool pool_fits = bi.width == width_ && bi.height == height_;
  if (!pool_fits && !CreatePool(bi)) {
    return false;
  }

  const SharedFd &fence = source.acquire_fence;
  if (fence && *fence >= 0 && sync_wait(*fence, kFenceTimeoutMs) != 0) {
    ALOGE("Client target not rendered in %d ms (errno %d), frame skipped",
          kFenceTimeoutMs, errno);
    return false;
  }

  const int src_fd = bi.prime_fds[0];
  const size_t src_size = size_t(bi.offsets[0]) +
                          (size_t(bi.pitches[0]) * bi.height);
  void *mapping = mmap(nullptr, src_size, PROT_READ, MAP_SHARED, src_fd, 0);
  if (mapping == MAP_FAILED) {
    ALOGE("Failed to map the client target: %s", strerror(errno));
    return false;
  }
  const bool synced = SyncDmaBuf(src_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);

  const size_t index = (latest_ + 1) % kBuffers;
  const Buffer &dst = buffers_[index];
  const auto *src_pixels = static_cast<const uint8_t *>(mapping) +
                           bi.offsets[0];
  const size_t row_size = size_t(bi.width) * kBytesPerPixel;
  const bool swap_red_blue = IsRedFirst(bi.format);
  for (size_t row = 0; row < bi.height; row++) {
    const uint8_t *src_row = src_pixels + (row * bi.pitches[0]);
    uint8_t *dst_row = dst.pixels + (row * dst.pitch);
    if (swap_red_blue) {
      CopyRowSwappingRedBlue(src_row, dst_row, bi.width);
      continue;
    }
    memcpy(dst_row, src_row, row_size);
  }

  if (synced) {
    SyncDmaBuf(src_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
  }
  munmap(mapping, src_size);

  latest_ = index;
  target.fb = dst.fb;
  if (target.bi) {
    target.bi->format = kScanoutFormat;
  }
  /* Rendered, and read by now. */
  target.acquire_fence = {};
  return true;
}

auto ClientTargetConverter::CreatePool(const BufferInfo &bi) -> bool {
  std::array<Buffer, kBuffers> buffers{};
  for (auto &buffer : buffers) {
    auto created = CreateBuffer(bi.width, bi.height);
    if (!created) {
      return false;
    }
    buffer = std::move(*created);
  }
  /* The old buffers live on in the framebuffers of the frames that still use
   * them. */
  buffers_ = std::move(buffers);
  width_ = bi.width;
  height_ = bi.height;
  latest_ = 0;
  ALOGI("%zu buffers %ux%u XR24 for the converted client target", kBuffers,
        width_, height_);
  return true;
}

auto ClientTargetConverter::CreateBuffer(uint32_t width, uint32_t height)
    -> std::optional<Buffer> {
  const int fd = *device_->GetFd();
  struct drm_mode_create_dumb create = {
      .height = height,
      .width = width,
      .bpp = kBytesPerPixel * 8,
      .flags = 0,
  };
  if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
    ALOGE("Failed to create a %ux%u dumb buffer: %s", width, height,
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
  /* Black, until the first frame. */
  memset(mapping->addr, 0, mapping->size);

  Buffer buffer{
      .pixels = static_cast<uint8_t *>(mapping->addr),
      .pitch = create.pitch,
      .bi =
          {
              .width = width,
              .height = height,
              .format = kScanoutFormat,
              .pitches = {create.pitch},
              .prime_fds = {prime_fd, -1, -1, -1},
              .modifiers = {DRM_FORMAT_MOD_LINEAR},
              .color_encoding = BufferColorEncoding::kUndefined,
              .sample_range = BufferSampleRange::kUndefined,
              .blend_mode = BufferBlendMode::kNone,
              .fds_shared = mapping,
          },
  };
  /* The importer logs why when the device refuses it. */
  buffer.fb = importer_->GetOrCreateFbId(&buffer.bi);
  if (!buffer.fb) {
    return std::nullopt;
  }
  return buffer;
}

}  // namespace android::drm_hwcomposer
