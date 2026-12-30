/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include "LayerToPlaneJoiningPlan.h"

#include "compositor/LayerData.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmPlane.h"
#include "utils/plane_zpos.h"

namespace android::drm_hwcomposer {

auto LayerToPlaneJoiningPlan::CreateLayerToPlaneJoiningPlan(
    const DrmDisplayPipeline &pipe, std::vector<LayerData> composition,
    std::optional<LayerData> cursor_layer)
    -> std::unique_ptr<LayerToPlaneJoiningPlan> {
  auto plan = std::make_unique<LayerToPlaneJoiningPlan>();

  auto [avail_planes, cursor_plane] = pipe.GetUsablePlanes();

  /* Absolute zpos values, each plane above the one before (#351). */
  ZposStack zpos_stack;
  for (auto &dhl : composition) {
    std::shared_ptr<BindingOwner<DrmPlane>> plane;
    std::optional<uint64_t> z_pos;
    /* Skip unsupported planes and planes that cannot go above the layers
     * placed. */
    do {
      if (avail_planes.empty()) {
        return {};
      }

      plane = *avail_planes.begin();
      avail_planes.erase(avail_planes.begin());
      z_pos.reset();
      if (plane->Get()->IsValidForLayer(&dhl)) {
        z_pos = zpos_stack.Place(plane->Get()->GetZpos());
      }
    } while (!z_pos);

    LayerToPlaneJoining joining = {
        .layer = std::move(dhl),
        .plane = plane,
        .z_pos = static_cast<uint32_t>(*z_pos),
    };

    plan->plan.emplace_back(std::move(joining));
  }

  // Add cursor plane last to ensure it gets highest z-pos.
  if (cursor_layer.has_value()) {
    std::optional<uint64_t> cursor_z_pos;
    if (cursor_plane &&
        cursor_plane->Get()->IsValidForLayer(&cursor_layer.value())) {
      cursor_z_pos = zpos_stack.Place(cursor_plane->Get()->GetZpos());
    }
    if (cursor_z_pos) {
      plan->plan.emplace_back(
          LayerToPlaneJoining{.layer = std::move(cursor_layer.value()),
                              .plane = cursor_plane,
                              .z_pos = static_cast<uint32_t>(*cursor_z_pos)});
    } else {
      // Cursor plane can't be used. The cursor layer may need to fallback to
      // device or client composition.
      return {};
    }
  }

  return plan;
}

}  // namespace android::drm_hwcomposer
