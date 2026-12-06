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

#include <array>
#include <chrono>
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

/* Shows the client target on a display of another GPU than the one that
 * renders, such as the HDMI port of a laptop's NVIDIA GPU with the panel on
 * the Intel one. That display cannot scan out the renderer's buffers: its
 * driver refuses their layout, or would move them into its own memory once and
 * never see a new frame. Each frame the CPU copies the client target, which
 * gralloc keeps linear on such machines, into a dumb buffer of the display's
 * device, and that buffer is scanned out instead. Every other layer of the
 * display goes to client composition. */
class ClientTargetCopier {
 public:
  ClientTargetCopier(DrmDevice &device, DrmFbImporter &importer);

  /* A framebuffer of the display's device with the size and format of |bi|,
   * the latest copy, for the client layer to be usable before a frame is
   * copied. Null for a buffer that cannot be copied. */
  auto GetFb(const BufferInfo &bi) -> std::shared_ptr<DrmFbIdHandle>;

  /* Copies |layer|'s buffer, once its acquire fence signals, into the next
   * dumb buffer: |layer| with that buffer's framebuffer and no fence. */
  auto Copy(const LayerData &layer) -> std::optional<LayerData>;

 private:
  struct Target {
    std::shared_ptr<DrmFbIdHandle> fb;
    uint8_t *pixels{};
    uint32_t pitch{};
    /* Holds the dumb buffer's prime fd and mapping. */
    BufferInfo bi{};
  };

  /* Three, so that the buffer written is neither on screen nor waiting to be:
   * the composer commits a frame only after the previous one was shown. */
  static constexpr size_t kTargets = 3;

  void LogCopy(const BufferInfo &bi, const Target &target,
               std::chrono::steady_clock::time_point start);
  auto PrepareTargets(const BufferInfo &bi) -> bool;
  auto CreateTarget(const BufferInfo &bi) -> std::optional<Target>;

  DrmDevice *const device_;
  DrmFbImporter *const importer_;
  std::array<std::optional<Target>, kTargets> targets_;
  size_t next_ = 0;
  uint64_t copies_ = 0;
};

}  // namespace android::drm_hwcomposer
