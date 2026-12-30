/*
 * Copyright (C) 2025 The Android Open Source Project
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
#include <unordered_map>

#include "compositor/CompositionPlanner.h"

namespace android::drm_hwcomposer {

enum class CompositionType;
class ICompositorDisplay;
class HwcLayer;

// Implementation of CompositionPlanner built on top of upstream drm uAPI.
class GenericCompositionPlanner : public CompositionPlanner {
 public:
  ~GenericCompositionPlanner() override = default;
  ValidatedComposition ValidateDisplay(
      const ICompositorDisplay* display) override;
  void OnPresentFailed(const ICompositorDisplay* display,
                       const CompositionTypeMap& composition_types) override;

 private:
  // A layout of layers on planes, as a test commit sees it: which layers go on
  // planes and their formats, sizes, transforms and blending. Positions are
  // left out, so a window dragged across the screen or a moving pointer is one
  // layout.
  struct PlaneLayout {
    uint64_t key;
    // More than one plane besides the cursor plane.
    bool uses_overlays;
  };

  // Layouts the driver refused in a test commit are not tested again every
  // frame (#351): each refusal on amdgpu costs a kernel error message and a
  // second test, and a layout that flips between planes and the GPU flickers.
  // A refused layout waits 16 frames before its next test, twice as long after
  // every further refusal, up to 2048 frames. Four refused overlay layouts in
  // a row, without one accepted in between, keep every overlay layout on the
  // GPU for a while too, growing the same way: a layout whose size changes
  // every frame (an animation) is a new layout each time.
  class LayoutBackoff {
   public:
    void NewFrame() {
      ++frame_;
    }
    bool ShouldTest(const PlaneLayout& layout) const;
    void Record(const PlaneLayout& layout, bool accepted);

   private:
    struct Refusal {
      uint32_t count;
      uint64_t retry_frame;
    };
    std::unordered_map<uint64_t, Refusal> refused_;
    uint64_t frame_ = 0;
    uint32_t overlay_refusals_in_row_ = 0;
    uint64_t overlays_held_until_ = 0;
  };

  // TestComposition of |display|, unless |composition|'s layout is refused
  // and waiting for its next test.
  bool TestComposition(const ICompositorDisplay* display,
                       const std::vector<const HwcLayer*>& layers,
                       ValidatedComposition& composition);
  static PlaneLayout GetPlaneLayout(const ICompositorDisplay* display,
                                    const std::vector<const HwcLayer*>& layers,
                                    const CompositionTypeMap& types);

  static std::tuple<size_t, size_t> GetClientLayers(
      const ICompositorDisplay* display,
      const std::vector<const HwcLayer*>& layers, bool use_cursor_plane,
      bool cursor_to_client);
  static bool IsClientLayer(const ICompositorDisplay* display,
                            const HwcLayer* layer);

  static CompositionTypeMap GetCompositionTypes(
      const std::vector<const HwcLayer*>& layers, size_t client_first_z,
      size_t client_size, bool use_cursor_plane);
  static bool HardwareSupportsLayerType(CompositionType comp_type);
  static uint32_t CalcPixOps(const std::vector<const HwcLayer*>& layers,
                             size_t first_z, size_t size);
  static std::tuple<size_t, size_t> GetExtraClientRange(
      const ICompositorDisplay* display,
      const std::vector<const HwcLayer*>& layers, size_t client_start,
      size_t client_size, bool use_cursor_plane);

  LayoutBackoff backoff_;
};

}  // namespace android::drm_hwcomposer
