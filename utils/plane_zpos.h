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

#include <algorithm>
#include <cstdint>
#include <optional>

namespace android {

/* What a plane's zpos property allows. An immutable zpos has min == max. */
struct PlaneZpos {
  bool has_zpos;
  bool immutable;
  uint64_t min;
  uint64_t max;
  uint32_t plane_id;
};

/*
 * Absolute zpos values for planes stacked from the bottom, each above the one before (#351). A
 * plane with an immutable zpos keeps it; a mutable one gets the lowest value above the planes
 * placed, within its range. amdgpu's primary plane is immutable at 3 (DCN 2.1) and its overlays
 * range over 0..254: counting 0, 1, 2 from the bottom put the overlay under the opaque primary,
 * where it was hidden. Here the primary stays 3 and the overlays get 4 and 5.
 *
 * Equal values are stacked by plane id (drm_atomic_normalize_zpos), so a plane with the same
 * immutable value but a higher id still goes above. A plane without a zpos property gets the next
 * value, which is not written. A plane that cannot go above the planes placed is refused and the
 * stack does not move.
 */
class ZposStack {
 public:
  auto Place(const PlaneZpos &plane) -> std::optional<uint64_t> {
    const uint64_t next = top_ ? *top_ + 1 : 0;
    const std::optional<uint64_t> zpos = Choose(plane, next);
    if (!zpos) {
      return {};
    }
    top_ = zpos;
    top_plane_id_ = plane.plane_id;
    return zpos;
  }

 private:
  auto Choose(const PlaneZpos &plane, uint64_t next) const
      -> std::optional<uint64_t> {
    if (!plane.has_zpos) {
      return next;
    }
    if (plane.immutable) {
      return FitsImmutable(plane) ? std::optional<uint64_t>(plane.min)
                                  : std::nullopt;
    }
    const uint64_t zpos = std::max(next, plane.min);
    return zpos <= plane.max ? std::optional<uint64_t>(zpos) : std::nullopt;
  }

  auto FitsImmutable(const PlaneZpos &plane) const -> bool {
    if (!top_ || plane.min > *top_) {
      return true;
    }
    return plane.min == *top_ && plane.plane_id > top_plane_id_;
  }

  std::optional<uint64_t> top_;
  uint32_t top_plane_id_ = 0;
};

}  // namespace android
