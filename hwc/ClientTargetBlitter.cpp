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

#include "ClientTargetBlitter.h"

#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>

#include "utils/log.h"

namespace android::drm_hwcomposer {

namespace {

constexpr uint32_t kBytesPerPixel = 4;

/* The client target formats a 32 bits per pixel buffer holds. */
constexpr std::array<uint32_t, 8> kBlittableFormats = {
    DRM_FORMAT_ABGR8888,    DRM_FORMAT_XBGR8888,    DRM_FORMAT_ARGB8888,
    DRM_FORMAT_XRGB8888,    DRM_FORMAT_ABGR2101010, DRM_FORMAT_XBGR2101010,
    DRM_FORMAT_ARGB2101010, DRM_FORMAT_XRGB2101010,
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

/* 8 bits per channel with red in the first byte (R, G, B, A in memory). */
auto IsRedFirst(uint32_t format) -> bool {
  return format == DRM_FORMAT_ABGR8888 || format == DRM_FORMAT_XBGR8888;
}

auto IsEightBitRgb(uint32_t format) -> bool {
  return IsRedFirst(format) || format == DRM_FORMAT_ARGB8888 ||
         format == DRM_FORMAT_XRGB8888;
}

class CpuBlitter : public ClientTargetBlitter {
 public:
  auto GetName() const -> const char * override {
    return "CPU";
  }

  /* XRGB8888 is the format every KMS driver scans out (bochs, the VM's second
   * card, takes nothing else): an 8 bit RGB client target is written in it,
   * with red and blue swapped for the ABGR/XBGR ones Android renders to. The
   * 10 bit formats are copied as they are. */
  auto GetDestinationFormat(const BufferInfo &src) const -> uint32_t override {
    return IsEightBitRgb(src.format) ? DRM_FORMAT_XRGB8888 : src.format;
  }

  auto Blit(const BufferInfo &src, const ScanoutBuffer &dst,
            const SubmittedFn & /*on_submitted*/) -> bool override {
    const int src_fd = src.prime_fds[0];
    const size_t src_size = size_t(src.offsets[0]) +
                            (size_t(src.pitches[0]) * src.height);
    void *mapping = mmap(nullptr, src_size, PROT_READ, MAP_SHARED, src_fd, 0);
    if (mapping == MAP_FAILED) {
      ALOGE("Failed to map the client target: %s", strerror(errno));
      return false;
    }

    const bool synced = SyncDmaBuf(src_fd,
                                   DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    ALOGW_IF(!synced, "DMA_BUF_IOCTL_SYNC failed: %s", strerror(errno));
    const auto *src_pixels = static_cast<const uint8_t *>(mapping) +
                             src.offsets[0];
    const size_t row_size = size_t(src.width) * kBytesPerPixel;
    const bool swap_red_blue = IsRedFirst(src.format);
    for (size_t row = 0; row < src.height; row++) {
      uint8_t *dst_row = dst.pixels + (row * dst.pitch);
      const uint8_t *src_row = src_pixels + (row * src.pitches[0]);
      if (!swap_red_blue) {
        memcpy(dst_row, src_row, row_size);
        continue;
      }
      for (size_t x = 0; x < row_size; x += kBytesPerPixel) {
        dst_row[x] = src_row[x + 2];
        dst_row[x + 1] = src_row[x + 1];
        dst_row[x + 2] = src_row[x];
        dst_row[x + 3] = 0xff;
      }
    }
    if (synced) {
      SyncDmaBuf(src_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    }
    munmap(mapping, src_size);
    return true;
  }
};

}  // namespace

auto IsBlittable(const BufferInfo &bi) -> bool {
  const bool known_format = std::find(kBlittableFormats.begin(),
                                      kBlittableFormats.end(),
                                      bi.format) != kBlittableFormats.end();
  // Gralloc hands linear buffers with an implicit modifier (INVALID): treated as linear, as
  // the converter does.
  const bool linear = bi.modifiers[0] == DRM_FORMAT_MOD_LINEAR ||
                      bi.modifiers[0] == DRM_FORMAT_MOD_INVALID;
  return known_format && linear && bi.prime_fds[0] >= 0 && bi.pitches[0] >= bi.width * kBytesPerPixel;
}

auto CreateCpuBlitter() -> std::unique_ptr<ClientTargetBlitter> {
  return std::make_unique<CpuBlitter>();
}

auto CreateBlitter(int drm_fd) -> std::unique_ptr<ClientTargetBlitter> {
  auto egl = CreateEglBlitter(drm_fd);
  if (egl) {
    return egl;
  }
  return CreateCpuBlitter();
}

}  // namespace android::drm_hwcomposer
