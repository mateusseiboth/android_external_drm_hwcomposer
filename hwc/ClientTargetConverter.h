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

#pragma once

#include <drm/drm_fourcc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "bufferinfo/BufferInfo.h"
#include "compositor/LayerData.h"

namespace android::drm_hwcomposer {

class DrmDevice;
class DrmFbIdHandle;
class DrmFbImporter;
class DrmPlane;

/* Shows the client target on a screen whose primary plane cannot scan it out.
 * The display devices of a PC or VM without a 3D GPU (hyperv_drm, vboxvideo,
 * cirrus, simpledrm without kernel patch 0027) take XRGB8888 alone, while
 * SurfaceFlinger renders the client target in RGBA (ABGR8888 or XBGR8888): no
 * framebuffer could be made of it and the screen stayed black (#202).
 * VirtualBox's VMSVGA with 3D off lists RGBA, but vmwgfx scans it out only
 * from a 3D surface and refuses it for the dumb buffers rendered in software.
 *
 * Each frame the CPU copies the client target into one of a few dumb buffers
 * of the display's device, red and blue swapped, and the commit scans that
 * buffer out. Every other layer of the display goes to client composition.
 * Everything runs on the composer thread, inside the present call. */
class ClientTargetConverter {
 public:
  static constexpr uint32_t kScanoutFormat = DRM_FORMAT_XRGB8888;

  /* Null when the primary plane takes the client target as it is. */
  static auto CreateIfNeeded(DrmDevice &device, DrmFbImporter &importer,
                             const DrmPlane &primary_plane)
      -> std::unique_ptr<ClientTargetConverter>;

  /* For a client target |bi| the device refused to make a framebuffer of.
   * Null when it cannot be converted either. */
  static auto CreateForRefused(DrmDevice &device, DrmFbImporter &importer,
                               const DrmPlane &primary_plane,
                               const BufferInfo &bi)
      -> std::unique_ptr<ClientTargetConverter>;

  ClientTargetConverter(DrmDevice &device, DrmFbImporter &importer);
  ~ClientTargetConverter();
  ClientTargetConverter(const ClientTargetConverter &) = delete;
  ClientTargetConverter(ClientTargetConverter &&) = delete;
  auto operator=(const ClientTargetConverter &) = delete;
  auto operator=(ClientTargetConverter &&) = delete;

  /* A framebuffer of the converted buffers with the size of |bi|, the one
   * written last (black at first), for the client layer to be planned and
   * tested before a frame is converted. Null for a buffer that cannot be
   * converted. */
  auto GetFb(const BufferInfo &bi) -> std::shared_ptr<DrmFbIdHandle>;

  /* The framebuffer written last, the one on screen: what the client layer
   * stands for in a plan until Convert gives it the next frame. */
  auto GetShownFb() const -> std::shared_ptr<DrmFbIdHandle> {
    return buffers_[latest_].fb;
  }

  /* Waits for |source| (the client layer) to be rendered, copies it into a
   * buffer that is not on screen and points |target| (the client layer in the
   * plan to commit) at that buffer. False loses the frame. */
  auto Convert(const LayerData &source, LayerData &target) -> bool;

 private:
  /* The present call waits for the frame before it to be on screen
   * (DrmAtomicStateManager::WaitLastFrame), so one buffer is on screen while
   * the next is written; the third is a spare. */
  static constexpr size_t kBuffers = 3;

  struct Buffer {
    std::shared_ptr<DrmFbIdHandle> fb;
    uint8_t *pixels{};
    uint32_t pitch{};
    /* Keeps the dumb buffer's prime fd and mapping. */
    BufferInfo bi{};
  };

  auto CreatePool(const BufferInfo &bi) -> bool;
  auto CreateBuffer(uint32_t width, uint32_t height) -> std::optional<Buffer>;

  DrmDevice *const device_;
  DrmFbImporter *const importer_;

  std::array<Buffer, kBuffers> buffers_{};
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  /* The buffer written last. */
  size_t latest_ = 0;
};

}  // namespace android::drm_hwcomposer
