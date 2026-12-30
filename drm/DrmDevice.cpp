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

#include "DrmDevice.h"

#include <amdgpu_drm.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <glob.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <array>
#include <chrono>
#include <cinttypes>
#include <climits>
#include <cstring>
#include <cstdint>
#include <string>
#include <thread>

#include "bufferinfo/BufferInfo.h"
#include "drm/DrmConnector.h"
#include "drm/DrmCrtc.h"
#include "drm/DrmEncoder.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmPlane.h"
#include "drm/DrmProperty.h"
#include "drm/DrmUnique.h"
#include "drm/ResourceManager.h"
#include "drm/drm.h"
#include "utils/fd.h"
#include "utils/log.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

DrmDevice::~DrmDevice() = default;

/* amdgpu's display core blends at most MAX_SURFACES (4, dc/dc.h) planes on one
 * stream: dc_state_add_plane() refuses a fifth with "can not attach plane_state
 * ... Maximum is: 4" and the commit fails with EINVAL. The driver offers one
 * primary plane per CRTC and max_slave_planes overlay planes for any CRTC (3 on
 * DCN 2.1, 3.5 and 3.5.1), so the primary plane and every overlay plane fill a
 * stream. The cursor plane then takes a fifth one whenever the display core
 * draws it as an overlay: a plane under it is scaled, YUV or has a color
 * pipeline, or the planes leave part of the screen uncovered
 * (dm_crtc_get_cursor_mode()). With overlay planes on the panel (#351) the ROG
 * Flow Z13 (DCN 3.5.1) refused about 60 test commits a second that way.
 *
 * Every plane in use, the overlay cursor included, also takes a display pipe,
 * and the pipes are one pool for every screen: 4 on DCN 2.1 (Renoir), 3.5 and
 * 3.5.1. Primary, 2 overlays and an overlay cursor took all 4, so a monitor
 * plugged in had no pipe to light up with until the panel gave its planes back
 * on its next frame, and the display core had none left to split a pipe for a
 * high pixel rate. One plane stays free for that: the panel gets the primary
 * plane, 1 overlay plane and the cursor plane. That also keeps panels with
 * Panel Replay or PSR (on by default from DCN 3.1, where the Z13 hung) to one
 * overlay plane: the display engine cannot tell userspace whether self refresh
 * is active, so the limit holds for every amdgpu panel. */
static auto FindPlaneBudget(const std::string &driver)
    -> std::optional<DrmDevice::PlaneBudget> {
  struct DriverPlaneBudget {
    const char *driver;
    DrmDevice::PlaneBudget budget;
  };
  static constexpr std::array<DriverPlaneBudget, 1> kBudgets = {{
      {.driver = "amdgpu",
       .budget = {.max_planes_per_crtc = 4,
                  .cursor_takes_a_plane = true,
                  .planes_kept_free = 1}},
  }};
  for (const auto &entry : kBudgets) {
    if (driver == entry.driver) {
      return entry.budget;
    }
  }
  return std::nullopt;
}

/* amdgpu_dm_plane_helper_check_state() and
 * amdgpu_dm_plane_fill_dc_scaling_info() refuse with EINVAL a plane whose part
 * on the screen is narrower than 24 or lower than 12 pixels (MIN_VIEWPORT_SIZE,
 * doubled in width for pipe split), that lies wholly off the screen, whose
 * source is under a pixel, or that is shown more than 4 times smaller or 16
 * times larger than its source (the plane caps of DCN 2.1 and 3.5 for RGB; DCN
 * 3.5 shrinks video up to 6 times, 4 is the limit both share). Such a layer
 * goes to the client target instead of failing a test commit every frame
 * (#351). */
static auto FindPlaneLimits(const std::string &driver)
    -> std::optional<DrmDevice::PlaneLimits> {
  struct DriverPlaneLimits {
    const char *driver;
    DrmDevice::PlaneLimits limits;
  };
  static constexpr std::array<DriverPlaneLimits, 1> kLimits = {{
      {.driver = "amdgpu",
       .limits = {.min_visible_width = 24,
                  .min_visible_height = 12,
                  .max_downscale = 4,
                  .max_upscale = 16}},
  }};
  for (const auto &entry : kLimits) {
    if (driver == entry.driver) {
      return entry.limits;
    }
  }
  return std::nullopt;
}

/* amdgpu's display core takes its display engine from the GPU family
 * (resource_parse_asic_id()), the same family AMDGPU_INFO_DEV_INFO reports:
 * AMDGPU_FAMILY_CI (Bonaire, Hawaii) is DCE 8.0 and AMDGPU_FAMILY_KV (Kaveri,
 * Kabini, Mullins) DCE 8.1 or 8.3. No other family runs DCE 8, and every one of
 * these families does. The only caller has checked that the driver is amdgpu:
 * the ioctl number means something else to another driver. */
static auto HasDce8Display(int fd) -> bool {
  drm_amdgpu_info_device info{};
  drm_amdgpu_info request{};
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  request.return_pointer = reinterpret_cast<uintptr_t>(&info);
  request.return_size = sizeof(info);
  request.query = AMDGPU_INFO_DEV_INFO;
  if (drmIoctl(fd, DRM_IOCTL_AMDGPU_INFO, &request) != 0) {
    return false;
  }
  return info.family == AMDGPU_FAMILY_CI || info.family == AMDGPU_FAMILY_KV;
}

/* Display engines whose cursor plane draws the pointer with artifacts
 * (#279): on DCE 8.3 (AMD Mullins, ASUS X454Y) amdgpu's display core leaves
 * garbage on and around the pointer, where radeon on the same chip draws it
 * clean. There SurfaceFlinger draws the pointer with the other layers. */
static auto HasUnreliableCursorPlane(const std::string &driver, int fd)
    -> bool {
  struct DriverCursorQuirk {
    const char *driver;
    bool (*is_unreliable)(int fd);
  };
  static constexpr std::array<DriverCursorQuirk, 1> kQuirks = {{
      {.driver = "amdgpu", .is_unreliable = HasDce8Display},
  }};
  for (const auto &quirk : kQuirks) {
    if (driver == quirk.driver) {
      return quirk.is_unreliable(fd);
    }
  }
  return false;
}

/* The connector and the card dirs of sysfs live below the device
 * (.../0000:03:00.0/drm/card1/card1-eDP-1): cut at "/drm/" so every path names the PCI device
 * itself and two of them compare equal when they are the same GPU. */
static auto StripDrmNode(std::string path) -> std::string {
  const auto drm = path.find("/drm/");
  if (drm != std::string::npos) {
    path.resize(drm);
  }
  return path;
}

/* The device of a DRM node in sysfs, such as
 * /sys/devices/pci0000:00/0000:00:02.0. Empty when sysfs does not say. */
static auto GetSysfsDevice(dev_t rdev) -> std::string {
  const std::string link = "/sys/dev/char/" + std::to_string(major(rdev)) +
                           ":" + std::to_string(minor(rdev)) + "/device";
  std::array<char, PATH_MAX> path{};
  if (realpath(link.c_str(), path.data()) == nullptr) {
    return {};
  }
  return StripDrmNode(path.data());
}

/* The sysfs device of the GPU that drives the laptop's own panel (eDP, LVDS or
 * DSI connected), the one gralloc allocates on and OpenGL draws with (minigbm's
 * gbm_mesa, pc-gpu-power.sh). Empty without such a panel: a desktop, a VM. */
static auto FindPanelGpu() -> std::string {
  constexpr std::array<const char *, 3> kPatterns = {
      "/sys/class/drm/card*-eDP-*/status",
      "/sys/class/drm/card*-LVDS-*/status",
      "/sys/class/drm/card*-DSI-*/status",
  };
  for (const char *pattern : kPatterns) {
    glob_t found{};
    if (glob(pattern, 0, nullptr, &found) != 0) {
      continue;
    }
    std::string panel_gpu;
    for (size_t i = 0; i < found.gl_pathc && panel_gpu.empty(); i++) {
      const std::string status = found.gl_pathv[i];
      auto file = MakeUniqueFd(open(status.c_str(), O_RDONLY | O_CLOEXEC));
      std::array<char, 16> text{};
      const bool is_connected = file &&
                                read(*file, text.data(), text.size() - 1) > 0 &&
                                strncmp(text.data(), "connected", 9) == 0;
      if (!is_connected) {
        continue;
      }
      std::array<char, PATH_MAX> path{};
      const std::string link = status.substr(0, status.rfind('/')) + "/device";
      if (realpath(link.c_str(), path.data()) != nullptr) {
        panel_gpu = StripDrmNode(path.data());
      }
    }
    globfree(&found);
    if (!panel_gpu.empty()) {
      return panel_gpu;
    }
  }
  return {};
}

auto DrmDevice::CreateInstance(std::string const &path,
                               ResourceManager *res_man, uint32_t index)
    -> std::unique_ptr<DrmDevice> {
  if (!IsKMSDev(path.c_str())) {
    return {};
  }

  auto device = std::unique_ptr<DrmDevice>(new DrmDevice(res_man, index));

  if (device->Init(path.c_str()) != 0) {
    return {};
  }

  return device;
}

DrmDevice::DrmDevice(ResourceManager *res_man, uint32_t index)
    : index_in_dev_array_(index), res_man_(res_man) {
  drm_fb_importer_ = std::make_unique<DrmFbCachedImporter>(*this);
}

// NOLINTBEGIN(readability-function-cognitive-complexity)
auto DrmDevice::Init(const char *path) -> int {
  /* TODO: Use drmOpenControl here instead */
  fd_ = MakeSharedFd(open(path, O_RDWR | O_CLOEXEC));
  if (!fd_) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): Fixme
    ALOGE("Failed to open dri %s: %s", path, strerror(errno));
    return -ENODEV;
  }

  int ret = drmSetClientCap(*GetFd(), DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  if (ret != 0) {
    ALOGE("Failed to set universal plane cap %d", ret);
    return ret;
  }

  /* Drivers without atomic modesetting refuse the cap (EOPNOTSUPP): radeon
   * (every pre-GCN AMD GPU, such as the Radeon HD 5000 and 6000 series, #519)
   * and amdgpu with dc=0. Their screens were left without a display, and the
   * primary one fell back to the 1024x768 headless mode. They are driven with
   * the legacy modeset and page flip ioctls instead. */
  ret = drmSetClientCap(*GetFd(), DRM_CLIENT_CAP_ATOMIC, 1);
  if (ret != 0) {
    is_legacy_kms_ = true;
    ALOGI(
        "%s has no atomic modesetting (%d): legacy KMS, the primary plane "
        "only",
        path, ret);
  }

#ifdef DRM_CLIENT_CAP_WRITEBACK_CONNECTORS
  ret = drmSetClientCap(*GetFd(), DRM_CLIENT_CAP_WRITEBACK_CONNECTORS, 1);
  if (ret != 0) {
    ALOGI("Failed to set writeback cap %d", ret);
  }
#endif

  if (res_man_->UseColorPipeline()) {
    ret = drmSetClientCap(*GetFd(), DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE, 1);
    ALOGW_IF(ret != 0, "Failed to set color pipeline cap %d", ret);
  }

  uint64_t cap_value = 0;
  if (drmGetCap(*GetFd(), DRM_CAP_ADDFB2_MODIFIERS, &cap_value) != 0) {
    ALOGW("drmGetCap failed. Fallback to no modifier support.");
    cap_value = 0;
  }
  HasAddFb2ModifiersSupport_ = cap_value != 0;

  /* The panel's GPU renders. Without a panel, or when sysfs cannot tell, the
   * device counts as the renderer's, as before there was a second GPU to tell
   * apart: only a laptop with its panel on one GPU and a screen on another one
   * copies frames. */
  struct stat card{};
  const auto panel_gpu = FindPanelGpu();
  sysfs_path_ = fstat(*GetFd(), &card) == 0 ? GetSysfsDevice(card.st_rdev)
                                            : std::string();
  is_render_gpu_ = panel_gpu.empty() || sysfs_path_.empty() ||
                   sysfs_path_ == panel_gpu;
  ALOGI_IF(!is_render_gpu_, "%s is not on the GPU of the panel (%s)", path,
           panel_gpu.c_str());

  uint64_t cursor_width = 0;
  uint64_t cursor_height = 0;
  if (drmGetCap(*GetFd(), DRM_CAP_CURSOR_WIDTH, &cursor_width) == 0 &&
      drmGetCap(*GetFd(), DRM_CAP_CURSOR_HEIGHT, &cursor_height) == 0) {
    cap_cursor_size_ = std::pair<uint64_t, uint64_t>(cursor_width,
                                                     cursor_height);
  }

  // The screen shown while the system is prepared is master for a moment at a
  // time; whoever opened the card in that moment has to ask again.
  constexpr int kMasterTries = 40;
  constexpr auto kMasterWait = std::chrono::milliseconds(25);
  drmSetMaster(*GetFd());
  for (int i = 0; i < kMasterTries && drmIsMaster(*GetFd()) == 0; i++) {
    std::this_thread::sleep_for(kMasterWait);
    drmSetMaster(*GetFd());
  }
  if (drmIsMaster(*GetFd()) == 0) {
    ALOGE("DRM/KMS master access required");
    return -EACCES;
  }

  auto res = MakeDrmModeResUnique(*GetFd());
  if (!res) {
    ALOGE("Failed to get DrmDevice resources");
    return -ENODEV;
  }

  min_resolution_ = std::pair<uint32_t, uint32_t>(res->min_width,
                                                  res->min_height);
  max_resolution_ = std::pair<uint32_t, uint32_t>(res->max_width,
                                                  res->max_height);

  for (int i = 0; i < res->count_crtcs; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    auto crtc = DrmCrtc::CreateInstance(*this, res->crtcs[i], i);
    if (crtc) {
      crtcs_.emplace_back(std::move(crtc));
    }
  }

  for (int i = 0; i < res->count_encoders; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    auto enc = DrmEncoder::CreateInstance(*this, res->encoders[i], i);
    if (enc) {
      encoders_.emplace_back(std::move(enc));
    }
  }

  for (int i = 0; i < res->count_connectors; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    auto conn = DrmConnector::CreateInstance(*this, res->connectors[i], i);

    if (!conn) {
      continue;
    }

    if (conn->IsWriteback()) {
      writeback_connectors_.emplace_back(std::move(conn));
    } else {
      connectors_.emplace_back(std::move(conn));
    }
  }

  auto plane_res = MakeDrmModePlaneResUnique(*GetFd());
  if (!plane_res) {
    ALOGE("Failed to get plane resources");
    return -ENOENT;
  }

  for (uint32_t i = 0; i < plane_res->count_planes; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    auto plane = DrmPlane::CreateInstance(*this, plane_res->planes[i]);

    if (plane) {
      planes_.emplace_back(std::move(plane));
    }
  }

  plane_budget_ = FindPlaneBudget(GetName());
  ALOGI_IF(plane_budget_.has_value(),
           "%s: at most %zu planes on one CRTC%s, %zu kept free", path,
           plane_budget_ ? plane_budget_->max_planes_per_crtc : 0,
           plane_budget_ && plane_budget_->cursor_takes_a_plane
               ? ", the cursor plane included"
               : "",
           plane_budget_ ? plane_budget_->planes_kept_free : 0);
  plane_limits_ = FindPlaneLimits(GetName());

  cursor_plane_unreliable_ = HasUnreliableCursorPlane(GetName(), *GetFd());
  ALOGI_IF(cursor_plane_unreliable_,
           "%s: the cursor plane draws the pointer badly on this display "
           "engine, the pointer is drawn with the other layers "
           "(vendor.hwc.drm.cursor_plane=1 uses it anyway)",
           path);

  if (Properties::DropDrmMasterAfterInit()) {
    ALOGI("Dropping drm master.");
    drmDropMaster(*GetFd());
  }

  return 0;
}
// NOLINTEND(readability-function-cognitive-complexity)

auto DrmDevice::RegisterUserPropertyBlob(const void *data, size_t length) const
    -> DrmModeUserPropertyBlobUnique {
  struct drm_mode_create_blob create_blob {};
  create_blob.length = length;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast)
  create_blob.data = (__u64)data;

  auto ret = drmIoctl(*GetFd(), DRM_IOCTL_MODE_CREATEPROPBLOB, &create_blob);
  if (ret != 0) {
    ALOGE("Failed to create mode property blob %d", ret);
    return {};
  }

  return DrmModeUserPropertyBlobUnique(
      new uint32_t(create_blob.blob_id), [this](const uint32_t *it) {
        struct drm_mode_destroy_blob destroy_blob {};
        destroy_blob.blob_id = (__u32)*it;
        auto err = drmIoctl(*GetFd(), DRM_IOCTL_MODE_DESTROYPROPBLOB,
                            &destroy_blob);
        if (err != 0) {
          ALOGE("Failed to destroy mode property blob %" PRIu32 "/%d", *it,
                err);
        }
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        delete it;
      });
}

DrmCrtc *DrmDevice::FindCrtcById(uint32_t id) const {
  for (const auto &crtc : crtcs_) {
    if (crtc->GetId() == id) {
      return crtc.get();
    }
  };

  return nullptr;
}

DrmEncoder *DrmDevice::FindEncoderById(uint32_t id) const {
  for (const auto &enc : encoders_) {
    if (enc->GetId() == id) {
      return enc.get();
    }
  };

  return nullptr;
}

int DrmDevice::GetProperty(uint32_t obj_id, uint32_t obj_type,
                           const char *prop_name, DrmProperty *property) const {
  drmModeObjectPropertiesPtr props = nullptr;

  props = drmModeObjectGetProperties(*GetFd(), obj_id, obj_type);
  if (props == nullptr) {
    ALOGE("Failed to get properties for %d/%x", obj_id, obj_type);
    return -ENODEV;
  }

  bool found = false;
  for (int i = 0; !found && (size_t)i < props->count_props; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    drmModePropertyPtr p = drmModeGetProperty(*GetFd(), props->props[i]);
    if (strcmp(p->name, prop_name) == 0) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      property->Init(GetFd(), obj_id, p, props->prop_values[i]);
      found = true;
    }
    drmModeFreeProperty(p);
  }

  drmModeFreeObjectProperties(props);
  return found ? 0 : -ENOENT;
}

std::string DrmDevice::GetName() const {
  auto *ver = drmGetVersion(*GetFd());
  if (ver == nullptr) {
    ALOGW("Failed to get drm version for fd=%d", *GetFd());
    return "generic";
  }

  std::string name(ver->name);
  drmFreeVersion(ver);
  return name;
}

auto DrmDevice::IsKMSDev(const char *path) -> bool {
  auto fd = MakeUniqueFd(open(path, O_RDWR | O_CLOEXEC));
  if (!fd) {
    return false;
  }

  auto res = MakeDrmModeResUnique(*fd);
  if (!res) {
    return false;
  }

  auto is_kms = res->count_crtcs > 0 && res->count_connectors > 0 &&
                res->count_encoders > 0;

  return is_kms;
}

auto DrmDevice::GetConnectors()
    -> const std::vector<std::unique_ptr<DrmConnector>> & {
  return connectors_;
}

auto DrmDevice::RefreshConnectors()
    -> std::vector<std::unique_ptr<DrmConnector>> {
  std::vector<std::unique_ptr<DrmConnector>> stale_connectors;

  auto res = MakeDrmModeResUnique(*GetFd());
  if (!res) {
    ALOGE("Failed to get DrmDevice resources");
    return stale_connectors;
  }

  // Remove stale connectors (present in connectors_ but not in DRM resources)
  // and transfer their ownership to the returned vector.
  std::set<uint32_t> conn_ids_present;
  for (auto it = begin(connectors_); it != end(connectors_);) {
    auto stale = true;
    for (int i = 0; i < res->count_connectors; ++i) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      if (it->get()->GetId() == res->connectors[i]) {
        stale = false;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        conn_ids_present.insert(res->connectors[i]);
        break;
      }
    }
    if (stale) {
      stale_connectors.emplace_back(std::move(*it));
      it = connectors_.erase(it);
    } else {
      ++it;
    }
  }

  // Add new connectors in DRM resources that are not present in connectors_
  for (int i = 0; i < res->count_connectors; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (conn_ids_present.count(res->connectors[i]) != 0) {
      continue;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    auto conn = DrmConnector::CreateInstance(*this, res->connectors[i], i);
    if (!conn) {
      continue;
    }
    if (!conn->IsWriteback()) {
      connectors_.emplace_back(std::move(conn));
    }
  }

  return stale_connectors;
}

auto DrmDevice::ResetConnectorsAndCrtcs() -> void {
  if (is_legacy_kms_) {
    for (const auto &crtc : crtcs_) {
      const int err = drmModeSetCrtc(*GetFd(), crtc->GetId(), 0, 0, 0, nullptr,
                                     0, nullptr);
      ALOGE_IF(err != 0, "Failed to turn off CRTC %d: %d", crtc->GetId(), err);
    }
    return;
  }
  auto pset = MakeDrmModeAtomicReqUnique();
  if (!pset) {
    ALOGE("Failed to allocate property set");
    return;
  }
  for (const auto &conn : connectors_) {
    if (!conn->GetCrtcIdProperty().AtomicSet(*pset.get(), 0)) {
      ALOGE("Failed to Set Crtc Id Prop to Null for Conn = %d", conn->GetId());
      return;
    }
  }
  for (const auto &crtc : crtcs_) {
    if (!crtc->GetModeProperty().AtomicSet(*pset.get(), 0) ||
        !crtc->GetActiveProperty().AtomicSet(*pset.get(), 0)) {
      ALOGE(
          "Failed to set Mode Property or Active Property to Null for CRTC = "
          "%d",
          crtc->GetId());
      return;
    }
  }
  auto err = drmModeAtomicCommit(*GetFd(), pset.get(),
                                 DRM_MODE_ATOMIC_ALLOW_MODESET, this);
  if (err != 0) {
    ALOGE("Failed to commit pset ret=%d", err);
  }
}

auto DrmDevice::GetPlanes() -> const std::vector<std::unique_ptr<DrmPlane>> & {
  return planes_;
}

auto DrmDevice::GetCrtcs() -> const std::vector<std::unique_ptr<DrmCrtc>> & {
  return crtcs_;
}

auto DrmDevice::GetEncoders()
    -> const std::vector<std::unique_ptr<DrmEncoder>> & {
  return encoders_;
}

class DumbBufferFd : public PrimeFdsSharedBase {
 public:
  SharedFd fd;
};

// NOLINTBEGIN(cppcoreguidelines-avoid-goto)
auto DrmDevice::CreateBufferForModeset(uint32_t width, uint32_t height)
    -> std::optional<BufferInfo> {
  constexpr uint32_t kDumbBufferFormat = DRM_FORMAT_XRGB8888;
  constexpr uint32_t kDumbBufferBpp = 32;

  std::optional<BufferInfo> result;
  void *ptr = MAP_FAILED;
  struct drm_mode_create_dumb create = {
      .height = height,
      .width = width,
      .bpp = kDumbBufferBpp,
      .flags = 0,
  };

  int ret = drmIoctl(*fd_, DRM_IOCTL_MODE_CREATE_DUMB, &create);
  if (ret != 0) {
    ALOGE("Failed to DRM_IOCTL_MODE_CREATE_DUMB %d", errno);
    return {};
  }

  struct drm_mode_map_dumb map = {
      .handle = create.handle,
  };

  auto dumb_buffer_fd = std::make_shared<DumbBufferFd>();

  BufferInfo buffer_info = {
      .width = width,
      .height = height,

      .format = kDumbBufferFormat,
      .pitches = {create.pitch},
      .prime_fds = {-1, -1, -1, -1},
      .modifiers = {DRM_FORMAT_MOD_NONE},

      .color_encoding = BufferColorEncoding::kUndefined,
      .sample_range = BufferSampleRange::kUndefined,
      .blend_mode = BufferBlendMode::kNone,

      .fds_shared = dumb_buffer_fd,
  };

  ret = drmIoctl(*fd_, DRM_IOCTL_MODE_MAP_DUMB, &map);
  if (ret != 0) {
    ALOGE("Failed to DRM_IOCTL_MODE_MAP_DUMB %d", errno);
    goto done;
  }

  ptr = mmap(nullptr, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, *fd_,
             (off_t)map.offset);
  if (ptr == MAP_FAILED) {
    ALOGE("Failed to mmap dumb buffer %d", errno);
    goto done;
  }

  memset(ptr, 0, create.size);

  if (munmap(ptr, create.size) != 0) {
    ALOGE("Failed to unmap dumb buffer: %d", errno);
  }

  ret = drmPrimeHandleToFD(*fd_, create.handle, 0, &buffer_info.prime_fds[0]);
  if (ret != 0) {
    ALOGE("Failed to export dumb buffer as FD: %d", errno);
    goto done;
  }

  dumb_buffer_fd->fd = MakeSharedFd(buffer_info.prime_fds[0]);

  result = buffer_info;

done:
  if (create.handle > 0) {
    struct drm_mode_destroy_dumb destroy = {
        .handle = create.handle,
    };
    drmIoctl(*fd_, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
  }

  return result;
}
// NOLINTEND(cppcoreguidelines-avoid-goto)

}  // namespace android::drm_hwcomposer
