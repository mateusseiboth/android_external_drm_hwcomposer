/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "properties.h"

#include <algorithm>
#include <charconv>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <android-base/properties.h>

#include "utils/log.h"

#ifdef ANDROID

#include <cutils/properties.h>

#else

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
// NOLINTNEXTLINE(readability-identifier-naming)
constexpr int PROPERTY_VALUE_MAX = 92;

// NOLINTNEXTLINE(readability-identifier-naming)
auto inline property_get(const char *name, char *value,
                         const char *default_value) -> int {
  // NOLINTNEXTLINE (concurrency-mt-unsafe)
  char *prop = std::getenv(name);
  snprintf(value, PROPERTY_VALUE_MAX, "%s",
           (prop == nullptr) ? default_value : prop);
  return static_cast<int>(strlen(value));
}

/**
 * Bluntly copied from system/core/libcutils/properties.cpp,
 * which is part of the Android Project and licensed under Apache 2.
 * Source:
 * https://cs.android.com/android/platform/superproject/main/+/main:system/core/libcutils/properties.cpp;l=27
 */
auto inline property_get_bool(const char *key, int8_t default_value) -> int8_t {
  if (!key)
    return default_value;

  int8_t result = default_value;
  char buf[PROPERTY_VALUE_MAX] = {};

  int len = property_get(key, buf, "");
  if (len == 1) {
    char ch = buf[0];
    if (ch == '0' || ch == 'n') {
      result = false;
    } else if (ch == '1' || ch == 'y') {
      result = true;
    }
  } else if (len > 1) {
    if (!strcmp(buf, "no") || !strcmp(buf, "false") || !strcmp(buf, "off")) {
      result = false;
    } else if (!strcmp(buf, "yes") || !strcmp(buf, "true") ||
               !strcmp(buf, "on")) {
      result = true;
    }
  }

  return result;
}

}  // namespace
#endif

namespace android::drm_hwcomposer {

/**
 * Workaround for b/448564475. Adds DCI-P3 and Display-P3 support to internal
 * panels regardless of the information provided by the EDID.
 */
auto Properties::ForceP3Support() -> bool {
  return (property_get_bool("vendor.hwc.drm.force_p3_support", 0) != 0);
}

/**
 * Determine if color pipeline feature is enabled. This uses the color pipeline
 * plane property to configure color settings instead of color_encoding etc.
 */
auto Properties::UseColorPipeline() -> bool {
  return (property_get_bool("vendor.hwc.drm.enable_color_pipeline", 0) != 0);
}

/**
 * @brief Determine if the "Present Not Reliable" property is enabled.
 *
 * @return boolean
 */
auto Properties::IsPresentFenceNotReliable() -> bool {
  return (property_get_bool("ro.vendor.hwc.drm.present_fence_not_reliable",
                            0) != 0);
}

auto Properties::InternalDisplayNames() -> std::string {
  char buf[PROPERTY_VALUE_MAX] = {};
  property_get("vendor.hwc.drm.internal_display_names", buf, "");
  return {buf};
}

/**
 * Settings > Display > Use only the external display (#283): with a monitor
 * connected, the built-in panel stays off.
 */
auto Properties::UseExternalDisplayOnly() -> bool {
  return (property_get_bool("persist.sys.pc.display.external_only", 0) != 0);
}

/**
 * Tells the system whether the primary display (the first one SurfaceFlinger
 * gets, always reported as internal) is a monitor or the PC's own panel. Read
 * by Settings and the window manager, which cannot tell it from the type.
 */
void Properties::SetPrimaryDisplayIsMonitor(bool is_monitor) {
#ifdef ANDROID
  android::base::SetProperty("vendor.pc.display.primary_is_monitor",
                             is_monitor ? "1" : "0");
#else
  (void)is_monitor;
#endif
}

/**
 * Tells Settings that a screen able to vary its refresh (vrr_capable, #351)
 * got a mode in this boot: Settings > Display shows the variable refresh rate
 * switch only then. Set once and kept until the next boot.
 */
void Properties::SetVrrCapableSeen() {
#ifdef ANDROID
  static bool seen = false;
  if (seen) {
    return;
  }
  seen = true;
  android::base::SetProperty("vendor.pc.display.vrr_capable", "1");
#endif
}

/**
 * persist.sys.pc.display.max_bpc (#754), the colour depth in Settings >
 * Display: bits per channel for the connector's "max bpc", 0 or unset for
 * automatic (the driver's own default).
 */
auto Properties::MaxBpc() -> int {
  char value[PROPERTY_VALUE_MAX];
  property_get("persist.sys.pc.display.max_bpc", value, "");
  const std::string_view text(value);
  int bpc = 0;
  const auto [end, err] = std::from_chars(text.data(),
                                          text.data() + text.size(), bpc);
  if (err != std::errc() || end != text.data() + text.size() || bpc < 0) {
    return 0;
  }
  return bpc;
}

/**
 * Tells Settings which depths a connector's "max bpc" accepts, as "MIN-MAX"
 * in vendor.pc.display.max_bpc_range (#754): Settings > Display shows the
 * colour depth list only then. Kept until the next boot, and widened when a
 * later screen accepts more.
 */
void Properties::SetMaxBpcRangeSeen(int range_min, int range_max) {
#ifdef ANDROID
  static std::mutex mutex;
  static int seen_min = 0;
  static int seen_max = 0;
  const std::lock_guard lock(mutex);
  const bool first = seen_max == 0;
  const int new_min = first ? range_min : std::min(seen_min, range_min);
  const int new_max = first ? range_max : std::max(seen_max, range_max);
  if (!first && new_min == seen_min && new_max == seen_max) {
    return;
  }
  seen_min = new_min;
  seen_max = new_max;
  android::base::SetProperty("vendor.pc.display.max_bpc_range",
                             std::to_string(seen_min) + "-" +
                                 std::to_string(seen_max));
#else
  (void)range_min;
  (void)range_max;
#endif
}

/* The words property_get_bool() takes for on and off. */
static auto ParseOnOff(std::string_view value) -> std::optional<bool> {
  if (value == "1" || value == "y" || value == "yes" || value == "true" ||
      value == "on") {
    return true;
  }
  if (value == "0" || value == "n" || value == "no" || value == "false" ||
      value == "off") {
    return false;
  }
  return std::nullopt;
}

static auto ParseOverlayPlanes(std::string_view value)
    -> std::optional<OverlayPlanes> {
  if (value == "panel") {
    return OverlayPlanes::kPanelOnly;
  }
  const auto on = ParseOnOff(value);
  if (!on) {
    return std::nullopt;
  }
  return *on ? OverlayPlanes::kOn : OverlayPlanes::kOff;
}

/* ro.vendor.hwc.use_overlay_planes, which the build sets. For a test,
 * vendor.hwc.drm.use_overlay_planes overrides it from the next frame on,
 * without a new build: setprop vendor.hwc.drm.use_overlay_planes panel (and an
 * empty value to go back). Unset or unknown: "1", drm_hwcomposer's default. */
auto Properties::GetOverlayPlanes() -> OverlayPlanes {
  char value[PROPERTY_VALUE_MAX];
  property_get("vendor.hwc.drm.use_overlay_planes", value, "");
  auto planes = ParseOverlayPlanes(value);
  if (planes) {
    return *planes;
  }
  property_get("ro.vendor.hwc.use_overlay_planes", value, "");
  return ParseOverlayPlanes(value).value_or(OverlayPlanes::kOn);
}

/* vendor.hwc.drm.cursor_plane, read every frame like the overlay planes, so a
 * test needs no restart: setprop vendor.hwc.drm.cursor_plane 0 (or 1, and
 * "auto" or an empty value to go back). Unset or unknown: kAuto. */
auto Properties::GetCursorPlane() -> CursorPlane {
  char value[PROPERTY_VALUE_MAX];
  property_get("vendor.hwc.drm.cursor_plane", value, "");
  const auto on = ParseOnOff(value);
  if (!on) {
    return CursorPlane::kAuto;
  }
  return *on ? CursorPlane::kOn : CursorPlane::kOff;
}

/* Variable refresh on sinks that can vary it (#351). vendor.hwc.drm.vrr (0 or
 * 1, read every frame) overrides for a test; else persist.sys.pc.display.vrr,
 * the switch in Settings > Display; on when neither is set. */
auto Properties::IsVrrAllowed() -> bool {
  char value[PROPERTY_VALUE_MAX];
  property_get("vendor.hwc.drm.vrr", value, "");
  if (const auto on = ParseOnOff(value)) {
    return *on;
  }
  property_get("persist.sys.pc.display.vrr", value, "");
  return ParseOnOff(value).value_or(true);
}

auto Properties::ScaleWithGpu() -> bool {
  return (property_get_bool("vendor.hwc.drm.scale_with_gpu", 0) != 0);
}

auto Properties::EnableVirtualDisplay() -> bool {
  return (property_get_bool("vendor.hwc.drm.enable_virtual_display", 0) != 0);
}

auto Properties::ForcedHolePunchingEnabled() -> bool {
  return (property_get_bool("ro.surface_flinger.force_hole_punch", 0) != 0);
}

auto Properties::GetCtmHandling() -> CtmHandling {
  char proptext[PROPERTY_VALUE_MAX];
  constexpr char kDrmOrGpu[] = "DRM_OR_GPU";
  constexpr char kDrmOrIgnore[] = "DRM_OR_IGNORE";
  property_get("vendor.hwc.drm.ctm", proptext, "");
  if (strncmp(proptext, kDrmOrGpu, sizeof(kDrmOrGpu)) == 0) {
    return CtmHandling::kDrmOrGpu;
  }
  if (strncmp(proptext, kDrmOrIgnore, sizeof(kDrmOrIgnore)) == 0) {
    return CtmHandling::kDrmOrIgnore;
  }

  ALOGE_IF(proptext[0] != '\0', "Invalid value for vendor.hwc.drm.ctm: %s",
           proptext);
  // Default value.
  return CtmHandling::kDrmOrGpu;
}

auto Properties::GetBackendOverride() -> std::string {
  char backend_override[PROPERTY_VALUE_MAX];
  property_get("vendor.hwc.backend_override", backend_override, "");
  return {backend_override};
}

auto Properties::GetDevicePath() -> std::string {
  char path_pattern[PROPERTY_VALUE_MAX];
  // Could be a valid path or it can have at the end of it the wildcard %
  // which means that it will try open all devices until an error is met.
  property_get("vendor.hwc.drm.device", path_pattern, "");
  return {path_pattern};
}

auto Properties::DropDrmMasterAfterInit() -> bool {
  return (property_get_bool("ro.vendor.hwc.drop_drm_master", 0) != 0);
}

}  // namespace android::drm_hwcomposer
