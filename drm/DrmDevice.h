/*
 * Copyright (C) 2015 The Android Open Source Project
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
#include <map>
#include <optional>
#include <string>
#include <tuple>

#include "drm/DrmUnique.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {

struct BufferInfo;
class DrmConnector;
class DrmCrtc;
class DrmEncoder;
class DrmFbImporter;
class DrmPlane;
class DrmProperty;
class ResourceManager;

class DrmDevice {
  friend class FakeDrmDevice;
  friend class FakeCompositorDrmDevice;

 public:
  ~DrmDevice();

  static auto CreateInstance(std::string const &path, ResourceManager *res_man,
                             uint32_t index) -> std::unique_ptr<DrmDevice>;

  auto &GetFd() const {
    return fd_;
  }

  auto GetIndexInDevArray() const {
    return index_in_dev_array_;
  }

  auto &GetResMan() {
    return *res_man_;
  }

  auto GetConnectors() -> const std::vector<std::unique_ptr<DrmConnector>> &;
  auto GetPlanes() -> const std::vector<std::unique_ptr<DrmPlane>> &;
  auto GetCrtcs() -> const std::vector<std::unique_ptr<DrmCrtc>> &;
  auto GetEncoders() -> const std::vector<std::unique_ptr<DrmEncoder>> &;

  auto GetWritebackConnectors()
      -> const std::vector<std::unique_ptr<DrmConnector>> & {
    return writeback_connectors_;
  }

  auto GetMinResolution() const {
    return min_resolution_;
  }

  auto GetMaxResolution() const {
    return max_resolution_;
  }

  std::string GetName() const;

  auto RegisterUserPropertyBlob(const void *data, size_t length) const
      -> DrmModeUserPropertyBlobUnique;

  auto HasAddFb2ModifiersSupport() const {
    return HasAddFb2ModifiersSupport_;
  }

  /* The driver has no atomic modesetting (radeon, amdgpu with dc=0): the
   * atomic properties of CRTCs, connectors and planes are hidden, and a frame
   * is shown with drmModeSetCrtc and drmModePageFlip on the primary plane
   * (DrmLegacyCommitSink). */
  auto IsLegacyKms() const {
    return is_legacy_kms_;
  }

  /* Whether the GPU that renders (allocates every buffer: the one that drives
   * the laptop's panel) drives this device's displays. A display of another device, such as the HDMI port of a laptop's
   * discrete GPU, cannot scan out the renderer's buffers. */
  auto IsRenderGpu() const {
    return is_render_gpu_;
  }

  /* The GPU in sysfs, such as /sys/devices/pci0000:00/0000:00:02.0. Empty when
   * sysfs does not say. */
  auto GetSysfsPath() const -> const std::string & {
    return sysfs_path_;
  }

  auto CreateBufferForModeset(uint32_t width, uint32_t height)
      -> std::optional<BufferInfo>;

  auto &GetDefaultFbImporter() {
    return *drm_fb_importer_;
  }

  DrmCrtc *FindCrtcById(uint32_t id) const;

  DrmEncoder *FindEncoderById(uint32_t id) const;

  int GetProperty(uint32_t obj_id, uint32_t obj_type, const char *prop_name,
                  DrmProperty *property) const;

  /* What the driver blends on one CRTC at a time, when it refuses more than the
   * planes it offers for that CRTC (#351). */
  struct PlaneBudget {
    /* Planes on one CRTC, the primary plane included. */
    size_t max_planes_per_crtc;
    /* The cursor plane can take one of them. */
    bool cursor_takes_a_plane;
    /* Planes left unused on every CRTC: their display pipes come from one
     * pool for every screen, and a screen that turns on needs one. */
    size_t planes_kept_free;
  };

  /* nullopt: every plane offered for a CRTC can be used at once. */
  auto GetPlaneBudget() const -> const std::optional<PlaneBudget> & {
    return plane_budget_;
  }

  /* What one layer on a plane must look like for the driver to accept it
   * (#351). A layer outside these limits fails every test commit, so it goes
   * to the client target from the start. */
  struct PlaneLimits {
    /* The part of the layer on the screen, in pixels. */
    int32_t min_visible_width;
    int32_t min_visible_height;
    /* How many times smaller or larger than its source a layer may be shown,
     * on each axis. */
    int32_t max_downscale;
    int32_t max_upscale;
  };

  /* nullopt: the driver's test commit is the only check. */
  auto GetPlaneLimits() const -> const std::optional<PlaneLimits> & {
    return plane_limits_;
  }

  /* The display engine draws the pointer on the cursor plane with artifacts
   * (#279): unless vendor.hwc.drm.cursor_plane says otherwise, the cursor
   * plane stays unused. */
  auto IsCursorPlaneUnreliable() const {
    return cursor_plane_unreliable_;
  }

  const std::optional<std::pair<uint64_t, uint64_t>> &GetCapCursorSize() const {
    return cap_cursor_size_;
  }

  auto RefreshConnectors() -> std::vector<std::unique_ptr<DrmConnector>>;
  auto ResetConnectorsAndCrtcs() -> void;

 private:
  explicit DrmDevice(ResourceManager *res_man, uint32_t index);
  auto Init(const char *path) -> int;

  static auto IsKMSDev(const char *path) -> bool;

  SharedFd fd_;
  const uint32_t index_in_dev_array_;

  std::vector<std::unique_ptr<DrmConnector>> connectors_;
  std::vector<std::unique_ptr<DrmConnector>> writeback_connectors_;
  std::vector<std::unique_ptr<DrmEncoder>> encoders_;
  std::vector<std::unique_ptr<DrmCrtc>> crtcs_;
  std::vector<std::unique_ptr<DrmPlane>> planes_;

  std::pair<uint32_t, uint32_t> min_resolution_;
  std::pair<uint32_t, uint32_t> max_resolution_;
  std::optional<std::pair<uint64_t, uint64_t>> cap_cursor_size_;
  std::optional<PlaneBudget> plane_budget_;
  std::optional<PlaneLimits> plane_limits_;

  bool HasAddFb2ModifiersSupport_{};
  bool is_legacy_kms_ = false;
  bool is_render_gpu_ = true;
  bool cursor_plane_unreliable_ = false;
  std::string sysfs_path_;

  std::unique_ptr<DrmFbImporter> drm_fb_importer_;

  ResourceManager *const res_man_;
};

}  // namespace android::drm_hwcomposer
