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

class CpuBlitter : public ClientTargetBlitter {
 public:
  auto GetName() const -> const char * override {
    return "CPU";
  }

  /* The bits are copied as they are, so the format stays. */
  auto GetDestinationFormat(const BufferInfo &src) const -> uint32_t override {
    return src.format;
  }

  auto Blit(const BufferInfo &src, const ScanoutBuffer &dst) -> bool override {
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
    for (size_t row = 0; row < src.height; row++) {
      memcpy(dst.pixels + (row * dst.pitch),
             src_pixels + (row * src.pitches[0]), row_size);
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
  return known_format && bi.modifiers[0] == DRM_FORMAT_MOD_LINEAR &&
         bi.prime_fds[0] >= 0 && bi.pitches[0] >= bi.width * kBytesPerPixel;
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
