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

#pragma once

#include <optional>
#include <string>

namespace android::drm_hwcomposer {

enum class CtmHandling {
  kDrmOrGpu,    /* Handled by DRM is possible, otherwise by GPU */
  kDrmOrIgnore, /* Handled by DRM is possible, otherwise displayed as is */
};

/* ro.vendor.hwc.use_overlay_planes (vendor.hwc.drm.use_overlay_planes
 * overrides it for tests): which displays put layers on overlay planes. */
enum class OverlayPlanes {
  kOff,       /* "0": only the primary and cursor planes */
  kOn,        /* "1", the default: every display */
  kPanelOnly, /* "panel": the PC's own panel while it is the only display */
};

/* vendor.hwc.drm.cursor_plane (#279): whether the pointer goes on the
 * driver's cursor plane. */
enum class CursorPlane {
  kAuto, /* "auto", the default: unless the display engine draws it badly */
  kOff,  /* "0": SurfaceFlinger draws the pointer with the other layers */
  kOn,   /* "1": always, where the driver offers a cursor plane */
};

class Properties {
 public:
  static auto IsPresentFenceNotReliable() -> bool;
  static auto InternalDisplayNames() -> std::string;
  static auto UseExternalDisplayOnly() -> bool;
  static void SetPrimaryDisplayIsMonitor(bool is_monitor);
  static auto GetOverlayPlanes() -> OverlayPlanes;
  static auto GetCursorPlane() -> CursorPlane;
  static auto IsVrrAllowed() -> bool;
  static void SetVrrCapableSeen();
  static auto MaxBpc() -> int;
  static void SetMaxBpcRangeSeen(int range_min, int range_max);
  static auto ScaleWithGpu() -> bool;
  static auto EnableVirtualDisplay() -> bool;
  static auto GetCtmHandling() -> CtmHandling;
  static auto GetBackendOverride() -> std::string;
  static auto GetDevicePath() -> std::string;
  static auto UseColorPipeline() -> bool;
  static auto DropDrmMasterAfterInit() -> bool;
  static auto ForcedHolePunchingEnabled() -> bool;
  static auto ForceP3Support() -> bool;
};

}  // namespace android::drm_hwcomposer
