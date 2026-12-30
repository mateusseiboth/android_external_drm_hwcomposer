/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include "GenericCompositionPlanner.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <tuple>
#include <vector>

#include "compositor/FlatteningController.h"
#include "compositor/LayerData.h"
#include "drm/DrmPlane.h"
#include "hwc/HwcLayer.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

namespace {

const HwcLayer* GetCursorLayer(const std::vector<const HwcLayer*>& layers) {
  auto it = std::find_if(layers.begin(), layers.end(),
                         [&](auto* layer) -> bool {
                           return layer->GetSfType() ==
                                  CompositionType::kCursor;
                         });
  if (it == layers.end()) {
    return nullptr;
  }
  return *it;
}

// FNV-1a, a byte at a time.
uint64_t Mix(uint64_t hash, uint64_t value) {
  constexpr uint64_t kPrime = 0x100000001b3ULL;
  constexpr int kBytes = 8;
  constexpr int kBitsPerByte = 8;
  constexpr uint64_t kByteMask = 0xff;
  for (int i = 0; i < kBytes; i++) {
    hash ^= (value >> (i * kBitsPerByte)) & kByteMask;
    hash *= kPrime;
  }
  return hash;
}

constexpr uint64_t kFirstWaitFrames = 16;
constexpr uint64_t kMaxWaitFrames = 2048;
constexpr uint32_t kOverlayRefusalsBeforeHold = 4;
constexpr size_t kMaxRefusedLayouts = 64;

// 16 frames after the first refusal, twice as many after each further one, at
// most 2048.
uint64_t GetWaitFrames(uint32_t refusals) {
  constexpr uint32_t kMaxShift = 7;
  const uint32_t shift = std::min(refusals > 0 ? refusals - 1 : 0, kMaxShift);
  return std::min(kFirstWaitFrames << shift, kMaxWaitFrames);
}

}  // namespace

bool GenericCompositionPlanner::LayoutBackoff::ShouldTest(
    const PlaneLayout& layout) const {
  if (layout.uses_overlays && frame_ < overlays_held_until_) {
    return false;
  }
  auto it = refused_.find(layout.key);
  return it == refused_.end() || frame_ >= it->second.retry_frame;
}

void GenericCompositionPlanner::LayoutBackoff::Record(const PlaneLayout& layout,
                                                      bool accepted) {
  if (accepted) {
    refused_.erase(layout.key);
    if (layout.uses_overlays) {
      overlay_refusals_in_row_ = 0;
    }
    return;
  }

  if (refused_.size() >= kMaxRefusedLayouts) {
    for (auto it = refused_.begin(); it != refused_.end();) {
      it = frame_ >= it->second.retry_frame ? refused_.erase(it)
                                            : std::next(it);
    }
    if (refused_.size() >= kMaxRefusedLayouts) {
      refused_.clear();
    }
  }

  auto& refusal = refused_[layout.key];
  ++refusal.count;
  const uint64_t wait = GetWaitFrames(refusal.count);
  refusal.retry_frame = frame_ + wait;

  uint64_t hold = 0;
  if (layout.uses_overlays &&
      ++overlay_refusals_in_row_ >= kOverlayRefusalsBeforeHold) {
    hold = GetWaitFrames(overlay_refusals_in_row_ - kOverlayRefusalsBeforeHold +
                         1);
    overlays_held_until_ = frame_ + hold;
  }

  static std::atomic<uint32_t> refusals;
  const uint32_t count = ++refusals;
  ALOGI_IF(IsLogDue(count),
           "Plane layout refused by the driver (%u times), tested again in "
           "%" PRIu64 " frames%s",
           count, wait, hold != 0 ? ", every overlay layout waits too" : "");
}

auto GenericCompositionPlanner::GetPlaneLayout(
    const ICompositorDisplay* display,
    const std::vector<const HwcLayer*>& layers, const CompositionTypeMap& types)
    -> PlaneLayout {
  constexpr uint64_t kOffsetBasis = 0xcbf29ce484222325ULL;
  uint64_t key = kOffsetBasis;
  size_t device_layers = 0;
  bool has_client = false;
  const auto [width, height] = display->GetSize();

  for (const auto* layer : layers) {
    auto it = types.find(layer);
    const auto type = it != types.end() ? it->second
                                        : CompositionType::kInvalid;
    key = Mix(key, static_cast<uint64_t>(type));
    if (type == CompositionType::kClient) {
      has_client = true;
      continue;
    }
    if (type != CompositionType::kDevice && type != CompositionType::kCursor) {
      continue;
    }
    device_layers += type == CompositionType::kDevice ? 1 : 0;

    const auto& data = layer->GetLayerData();
    const auto& pi = data.pi;
    if (data.bi) {
      key = Mix(key, data.bi->format);
      key = Mix(key, data.bi->modifiers[0]);
      key = Mix(key, static_cast<uint64_t>(data.bi->blend_mode));
    }
    const auto& src = pi.source_crop.f_rect;
    const auto& dst = pi.display_frame.i_rect;
    key = Mix(key, src ? static_cast<uint64_t>(std::lround(src->Width())) : 0);
    key = Mix(key, src ? static_cast<uint64_t>(std::lround(src->Height())) : 0);
    key = Mix(key, dst ? static_cast<uint64_t>(dst->Width()) : 0);
    key = Mix(key, dst ? static_cast<uint64_t>(dst->Height()) : 0);
    // amdgpu shows the cursor as an overlay when the planes under it leave
    // part of the screen uncovered.
    const bool covers_display = !dst ||
                                (dst->left <= 0 && dst->top <= 0 &&
                                 dst->right >= static_cast<int32_t>(width) &&
                                 dst->bottom >= static_cast<int32_t>(height));
    key = Mix(key, covers_display ? 1 : 0);
    key = Mix(key, pi.RequireScalingOrPhasing() ? 1 : 0);
    key = Mix(key, (pi.transform.hflip ? 1U : 0U) |
                       (pi.transform.vflip ? 2U : 0U) |
                       (pi.transform.rotate90 ? 4U : 0U));
    key = Mix(key, pi.alpha < kAlphaOpaque ? 1 : 0);
  }

  return {.key = key,
          .uses_overlays = device_layers + (has_client ? 1 : 0) > 1};
}

bool GenericCompositionPlanner::TestComposition(
    const ICompositorDisplay* display,
    const std::vector<const HwcLayer*>& layers,
    ValidatedComposition& composition) {
  const auto layout = GetPlaneLayout(display, layers,
                                     composition.composition_types);
  if (!backoff_.ShouldTest(layout)) {
    return false;
  }
  const bool accepted = display->TestComposition(composition);
  backoff_.Record(layout, accepted);
  return accepted;
}

// Every test of the layout passed, but the commit at present did not: the
// frame was lost and SurfaceFlinger composes the next one whole. Retested at
// once, the layout passed again and failed again, a lost frame every other
// frame. It now waits like a layout refused in a test.
void GenericCompositionPlanner::OnPresentFailed(
    const ICompositorDisplay* display,
    const CompositionTypeMap& composition_types) {
  const auto layers = display->GetOrderLayersByZPos();
  backoff_.Record(GetPlaneLayout(display, layers, composition_types),
                  /*accepted=*/false);
}

auto GenericCompositionPlanner::ValidateDisplay(
    const ICompositorDisplay* display) -> ValidatedComposition {
  backoff_.NewFrame();
  const auto layers = display->GetOrderLayersByZPos();

  const FlatteningController* flatcon = display->GetFlatCon();
  const bool static_scene = flatcon != nullptr && flatcon->ShouldFlatten();

  // A color matrix the GPU applies covers the pointer too.
  if (display->CtmByGpu()) {
    return GetFlattenedComposition(layers, static_scene
                                               ? FlattenReason::kStaticScene
                                               : FlattenReason::kCtmWithOffset);
  }

  bool use_cursor_plane = false;
  ValidatedComposition cursor_composition{};
  const auto* cursor_layer = GetCursorLayer(layers);
  const auto cursor_plane = display->GetCursorPlane();
  if (cursor_layer != nullptr && cursor_plane != nullptr &&
      !IsClientLayer(display, cursor_layer) &&
      cursor_plane->Get()->IsValidForLayer(&cursor_layer->GetLayerData())) {
    // Create and test a composition using only cursor plane and all other
    // layers client-composited to infer whether the cursor plane can be used.
    cursor_composition
        .composition_types = GetCompositionTypes(layers, 0, layers.size() - 1,
                                                 /*use_cursor_plane=*/true);
    use_cursor_plane = TestComposition(display, layers, cursor_composition);
  }

  // A static scene goes to the GPU in one client target, but the pointer stays
  // on the cursor plane (#510). Flattened with the rest, it went from cursor to
  // client after a second without frames and back to cursor at its next move,
  // and SurfaceFlinger's composition prediction then reported a change from
  // client to cursor at every move that followed a pause.
  if (static_scene && use_cursor_plane) {
    cursor_composition.flatten_reason = FlattenReason::kStaticScene;
    cursor_composition.cursor_plane_validated = true;
    return cursor_composition;
  }
  if (static_scene) {
    return GetFlattenedComposition(layers, FlattenReason::kStaticScene);
  }

  // The pointer goes on the cursor plane or to the GPU, never on an overlay
  // plane (#351): the overlay planes stay for windows, and a pointer moving on
  // one changes the layout of the planes every frame. That holds too when the
  // cursor plane is left unused on purpose (#279, amdgpu on DCE 8).
  const bool cursor_to_client = cursor_layer != nullptr && !use_cursor_plane &&
                                (cursor_plane != nullptr ||
                                 display->IsCursorPlaneOff());

  size_t client_start = 0;
  size_t client_size = 0;
  ValidatedComposition validated_composition{};

  // Populates and tests |validated_composition|, returning whether it
  // succeeded.
  auto validate_and_test = [&]() -> bool {
    validated_composition
        .composition_types = GetCompositionTypes(layers, client_start,
                                                 client_size, use_cursor_plane);

    bool testing_needed = client_start != 0 || client_size != layers.size();
    if (testing_needed) {
      return TestComposition(display, layers, validated_composition);
    }

    // Reset the plan in case it was set during a previous test.
    validated_composition.composition_plan.reset();

    return true;
  };

  // Initial composition attempt.
  std::tie(client_start, client_size) = GetClientLayers(display, layers,
                                                        use_cursor_plane,
                                                        cursor_to_client);
  bool success = validate_and_test();

  // Cursor fallback: convert all non-cursor layers to client composition and
  // reattempt. (Cursor layer is preserved as _either_ cursor _or_ device
  // composited.)
  if (!success && cursor_layer != nullptr && !cursor_to_client) {
    if (layers.back()->GetSfType() != CompositionType::kCursor) {
      ALOGE("Cursor layer was not found at highest z-order");
      // Continue to next fallback.
    } else {
      client_start = 0;
      client_size = layers.size() - 1;
      success = validate_and_test();
    }
  }

  // Final fallback: convert all layers to client composition.
  if (!success) {
    validated_composition = GetFlattenedComposition(layers,
                                                    FlattenReason::
                                                        kValidateFailed);
  }

  if (use_cursor_plane) {
    validated_composition.cursor_plane_validated = success;
  }

  return validated_composition;
}

std::tuple<size_t, size_t> GenericCompositionPlanner::GetClientLayers(
    const ICompositorDisplay* display,
    const std::vector<const HwcLayer*>& layers, bool use_cursor_plane,
    bool cursor_to_client) {
  size_t client_start = 0;
  size_t client_size = 0;

  for (size_t z_order = 0; z_order < layers.size(); ++z_order) {
    const bool client_cursor = cursor_to_client &&
                               layers[z_order]->GetSfType() ==
                                   CompositionType::kCursor;
    if (client_cursor || IsClientLayer(display, layers[z_order])) {
      if (client_size == 0) {
        client_start = z_order;
      }
      client_size = (z_order - client_start) + 1;
    }
  }

  return GetExtraClientRange(display, layers, client_start, client_size,
                             use_cursor_plane);
}

// A layer the driver refuses on every plane goes to the client target from
// the start (#351): on amdgpu a sliver of a window left on the screen or a
// layer shrunk more than 4 times failed a test commit every frame. The pointer
// is left out: it goes on the cursor plane, which the driver checks apart, and
// a pointer at the edge of the screen keeps its plane.
bool GenericCompositionPlanner::IsClientLayer(const ICompositorDisplay* display,
                                              const HwcLayer* layer) {
  return !HardwareSupportsLayerType(layer->GetSfType()) ||
         !layer->IsLayerUsableAsDevice() || display->CtmByGpu() ||
         (layer->GetLayerData().pi.RequireScalingOrPhasing() &&
          display->ForcedScalingWithGpu()) ||
         (layer->GetSfType() != CompositionType::kCursor &&
          display->IsOutsidePlaneLimits(layer));
}

bool GenericCompositionPlanner::HardwareSupportsLayerType(
    CompositionType comp_type) {
  return comp_type == CompositionType::kDevice ||
         comp_type == CompositionType::kCursor;
}

uint32_t GenericCompositionPlanner::CalcPixOps(
    const std::vector<const HwcLayer*>& layers, size_t first_z, size_t size) {
  uint32_t pixops = 0;
  ALOGE_IF(first_z + size > layers.size(),
           "CalcPixOps provided range outside of layers");
  for (size_t z_order = first_z;
       z_order < std::min(first_z + size, layers.size()); ++z_order) {
    pixops += layers[z_order]->GetPixOps();
  }
  return pixops;
}

auto GenericCompositionPlanner::GetCompositionTypes(
    const std::vector<const HwcLayer*>& layers, size_t client_first_z,
    size_t client_size, bool use_cursor_plane) -> CompositionTypeMap {
  CompositionTypeMap composition_types;
  for (size_t z_order = 0; z_order < layers.size(); ++z_order) {
    if (z_order >= client_first_z && z_order < client_first_z + client_size) {
      composition_types[layers[z_order]] = CompositionType::kClient;
    } else if (use_cursor_plane &&
               layers[z_order]->GetSfType() == CompositionType::kCursor) {
      composition_types[layers[z_order]] = CompositionType::kCursor;
    } else {
      composition_types[layers[z_order]] = CompositionType::kDevice;
    }
  }
  return composition_types;
}

std::tuple<size_t, size_t> GenericCompositionPlanner::GetExtraClientRange(
    const ICompositorDisplay* display,
    const std::vector<const HwcLayer*>& layers, size_t client_start,
    size_t client_size, bool use_cursor_plane) {
  size_t avail_planes = display->GetNumAvailablePlanes();
  size_t layers_size = layers.size();

  // Cursor plane is not counted among |avail_planes|, so the cursor layer
  // shouldn't be counted in |layers_size|.
  if (use_cursor_plane) {
    ALOGE_IF(layers.empty() ||
                 layers.back()->GetSfType() != CompositionType::kCursor,
             "Cursor layer was not found at highest z-order");
    --layers_size;
  }

  // If there are more layers than planes, save one plane for client composited
  // layers.
  if (avail_planes < layers_size) {
    avail_planes--;
  }

  // If the cursor plane isn't being used, and the cursor layer isn't already
  // in the client range, reserve a plane for it to be device composited.
  if (!use_cursor_plane && avail_planes > 0 && layers_size > 0 &&
      client_start + client_size < layers_size &&
      layers.back()->GetSfType() == CompositionType::kCursor) {
    avail_planes--;
    layers_size--;
  }

  ALOGE_IF(client_start + client_size > layers.size(),
           "GetExtraClientRange provided client range outside of layers");
  // If extra layers need to be added to the client range, prepare to perform a
  // sliding window search.
  if (layers_size - client_size > avail_planes) {
    const size_t extra_client = (layers_size - client_size) - avail_planes;
    size_t start = 0;
    size_t steps = 0;
    if (client_size != 0) {
      // There are already client layers present, so the window needs to
      // encompass them. Determine the maximum offsets of the ensuing search.
      const size_t prepend = std::min(client_start, extra_client);
      const size_t append = std::min(layers_size - (client_start + client_size),
                                     extra_client);
      start = client_start - prepend;
      client_size += extra_client;
      steps = 1 + std::min(std::min(append, prepend),
                           layers_size - (start + client_size));
    } else {
      // There are no other client layers present, so the window may search the
      // entire range.
      client_size = extra_client;
      steps = 1 + layers_size - extra_client;
    }

    // Use a sliding window to determine the client range that results in the
    // fewest GPU pixops.
    uint32_t gpu_pixops = UINT32_MAX;
    for (size_t i = 0; i < steps; i++) {
      const uint32_t po = CalcPixOps(layers, start + i, client_size);
      if (po < gpu_pixops) {
        gpu_pixops = po;
        client_start = start + i;
      }
    }
  }

  return std::make_tuple(client_start, client_size);
}

}  // namespace android::drm_hwcomposer
