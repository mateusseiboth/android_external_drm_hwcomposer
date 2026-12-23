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

#include <cstdint>
#include <memory>
#include <optional>

#include "drm/DrmAtomicCommitSink.h"
#include "drm/DrmMode.h"

namespace android::drm_hwcomposer {

class IDrmFbIdHandle;
struct DrmDisplayPipeline;

/*
 * Shows frames on a driver without atomic modesetting (#519: radeon, the
 * driver of every AMD GPU before GCN, and amdgpu with dc=0). Only the primary
 * plane is used, whole screen and unscaled, as drm_crtc_init() makes it: a
 * mode, the screen turned on or a new format goes through drmModeSetCrtc, any
 * other frame through drmModePageFlip.
 *
 * There is no out fence without atomic: a commit returns once its flip is on
 * the screen, so the buffer shown before is free when SurfaceFlinger gets no
 * present fence and reuses it at once.
 */
class DrmLegacyCommitSink : public DrmAtomicCommitSink {
 public:
  static auto CreateInstance(DrmDisplayPipeline *pipe)
      -> std::unique_ptr<DrmLegacyCommitSink>;

  bool TestAtomicCommit(AtomicCommitArgs &args) override;
  std::optional<AtomicCommitResult> ExecuteAtomicCommit(
      AtomicCommitArgs &args) override;
  bool IsActive() const override;
  void WaitLastFrame() override;

 private:
  explicit DrmLegacyCommitSink(DrmDisplayPipeline *pipe) : pipe_(pipe) {};

  auto FindFrameLayer(const AtomicCommitArgs &args) const -> LayerData *;
  auto IsShowable(const AtomicCommitArgs &args) const -> bool;
  auto TurnOff() -> bool;
  auto SetCrtc(const LayerData &layer, const DrmMode &mode) -> bool;
  auto PageFlip(const LayerData &layer) -> int;
  void WaitForFlip();

  DrmDisplayPipeline *const pipe_;

  bool active_{};
  std::optional<DrmMode> mode_;

  /* The framebuffer on the screen, and the one of a flip not done yet: a
   * framebuffer removed while it is shown turns the CRTC off. */
  std::shared_ptr<IDrmFbIdHandle> shown_fb_;
  std::shared_ptr<IDrmFbIdHandle> flipping_fb_;
};

}  // namespace android::drm_hwcomposer
