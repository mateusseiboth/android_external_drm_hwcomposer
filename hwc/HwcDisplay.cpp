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

#define ATRACE_TAG ATRACE_TAG_GRAPHICS

#include "HwcDisplay.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <sstream>
#include <sync/sync.h>

#include <ui/ColorSpace.h>
#include <ui/GraphicTypes.h>
#include <utils/Trace.h>

#include "backend/BackendManager.h"
#include "compositor/CompositionPlanner.h"
#include "compositor/DisplayInfo.h"
#include "compositor/FlatteningController.h"
#include "compositor/HdcpController.h"
#include "compositor/LayerToPlaneJoiningPlan.h"
#include "drm/DrmAtomicStateManager.h"
#include "drm/DrmConnector.h"
#include "drm/DrmCrtc.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmHwc.h"
#include "drm/DrmPlane.h"
#include "drm/VSyncWorker.h"
#include "hwc/HwcLayer.h"
#include "stats/DisplayConfigurationResultReporter.h"
#include "stats/DisplayHotplugConnectModeDetectedAtomReporter.h"
#include "stats/Stats.h"
#include "utils/ColorUtil.h"
#include "utils/EdidWrapper.h"
#include "utils/SysfsBacklightController.h"
#include "utils/backlight_rank.h"
#include "utils/log.h"
#include "utils/properties.h"
#include "utils/vrr_groups.h"

using ColorGamut = ::android::ColorSpace;

namespace android::drm_hwcomposer {

using FlattenReason = CompositionPlanner::FlattenReason;

namespace {

constexpr auto kFlatteningTimeout = 1s;
constexpr auto kHdcpRetryTimeout = 1s;

bool float_equals(float a, float b) {
  const float epsilon = 0.001F;
  return std::abs(a - b) < epsilon;
}

bool TransformHasOffsetValue(const float *matrix) {
  for (int i = 12; i < 14; i++) {
    if (!float_equals(matrix[i], 0.F)) {
      return true;
    }
  }
  return false;
}

}  // namespace

auto HwcDisplay::GetDisplayName() const -> std::string {
  std::ostringstream stream;
  if (IsInHeadlessMode()) {
    stream << "null-display";
  } else {
    stream << "display-" << GetPipe().connector->Get()->GetId();
  }
  return stream.str();
}

auto HwcDisplay::GetDisplayConfigs() const -> std::vector<HwcDisplayConfig> {
  std::vector<HwcDisplayConfig> filtered_configs;
  for (const auto &[_, config] : configs_.hwc_configs) {
    if (config.disabled) {
      continue;
    }

    filtered_configs.emplace_back(config);
  }

  return filtered_configs;
}

HwcDisplay::HwcDisplay(DisplayHandle handle, bool is_virtual, DrmHwc *hwc)
    : hwc_(hwc), handle_(handle), is_virtual_(is_virtual), client_layer_(this) {
  // Create writeback layer for both virtual displays and potential readback
  // operations
  writeback_layer_ = std::make_unique<HwcLayer>(this);

  identity_color_matrix_ = std::make_shared<HalColorTransforMatrix>(
      kIdentityMatrix);

  display_mode_reporter_ = DisplayHotplugConnectModeDetectedAtomReporter::
      Create();
  config_result_reporter_ = DisplayConfigurationResultReporter::Create();
}

void HwcDisplay::SetColorTransformMatrix(
    const std::array<float, 16> &color_transform_matrix) {
  color_transform_is_identity_ = std::equal(color_transform_matrix.begin(),
                                            color_transform_matrix.end(),
                                            kIdentityMatrix.begin(),
                                            float_equals);
  ctm_has_offset_ = false;

  if (IsInHeadlessMode())
    return;

  if (color_transform_is_identity_) {
    SetColorMatrixToIdentity();
    return;
  }

  ctm_has_offset_ = TransformHasOffsetValue(color_transform_matrix.data());
  color_matrix_ = std::make_shared<HalColorTransforMatrix>(
      color_transform_matrix);
}

void HwcDisplay::SetColorMatrixToIdentity() {
  ctm_has_offset_ = false;
  color_matrix_ = identity_color_matrix_;
  color_transform_is_identity_ = true;
}

HwcDisplay::~HwcDisplay() {
  Deinit();
};

auto HwcDisplay::GetConfig(ConfigId config_id) const
    -> const HwcDisplayConfig * {
  auto config_iter = configs_.hwc_configs.find(config_id);
  if (config_iter == configs_.hwc_configs.end()) {
    return nullptr;
  }

  if (config_iter->second.disabled) {
    return nullptr;
  }

  return &config_iter->second;
}

auto HwcDisplay::GetCurrentConfig() const -> const HwcDisplayConfig * {
  return GetConfig(configs_.active_config_id);
}

auto HwcDisplay::GetLastRequestedConfig() const -> const HwcDisplayConfig * {
  return GetConfig(staged_mode_config_id_.value_or(configs_.active_config_id));
}

const HwcDisplayConfig *HwcDisplay::GetNextConfig() const {
  if (staged_mode_config_id_ &&
      staged_mode_change_time_ <= vsync_worker_->GetNextVsyncTimestamp(
                                      ResourceManager::GetTimeMonotonicNs())) {
    return GetLastRequestedConfig();
  }
  return GetCurrentConfig();
}

void HwcDisplay::SetOutputType(OutputType hdr_output_type) {
  switch (hdr_output_type) {
    case OutputType::kHdr10: {
      SetHdrOutputMetadata(ui::Hdr::HDR10);
      min_bpc_ = 8;
      colorspace_ = Colorspace::kBt2020Rgb;
      transfer_func_ = TransferFunction::kPq;
      break;
    }
    case OutputType::kSystem: {
      std::vector<ui::Hdr> hdr_types;
      GetEdid()->GetSupportedHdrTypes(hdr_types);
      if (!hdr_types.empty()) {
        SetHdrOutputMetadata(hdr_types.front());
        min_bpc_ = 8;
        colorspace_ = Colorspace::kBt2020Rgb;
        transfer_func_ = TransferFunction::kPq;
        break;
      }
      [[fallthrough]];
    }
    case OutputType::kInvalid:
      [[fallthrough]];
    case OutputType::kSdr:
      [[fallthrough]];
    default:
      hdr_metadata_ = std::make_shared<hdr_output_metadata>();
      min_bpc_ = 6;
      colorspace_ = Colorspace::kDefault;
      transfer_func_ = TransferFunction::kUnknown;
  }
}

HwcDisplay::ConfigError HwcDisplay::SetConfig(ConfigId config) {
  ATRACE_CALL();

  const HwcDisplayConfig *new_config = GetConfig(config);
  if (new_config == nullptr) {
    ALOGE("Could not find active mode for %u", config);
    return ConfigError::kBadConfig;
  }
  if (IsInHeadlessMode()) {
    configs_.active_config_id = config;
    return ConfigError::kNone;
  }

  ALOGV("Create modeset commit.");
  if (hwc_->GetResMan().UseColorPipeline())
    SetOutputType(new_config->output_type);

  // Create atomic commit args for a blocking modeset. There's no need to do a
  // separate test commit, since the commit does a test anyways.
  std::optional<LayerData> modeset_layer_data = GetModesetLayerData(new_config);
  AtomicCommitArgs commit_args = CreateModesetCommit(new_config,
                                                     modeset_layer_data);
  commit_args.blocking = true;
  if (!ExecuteAtomicCommit(commit_args)) {
    ALOGE("Blocking config %u (%s) failed: the display stays on its mode",
          config, new_config->mode.GetName().c_str());
    /* KMS kept the mode in use, so its output settings stay too. */
    const HwcDisplayConfig *current_config = GetCurrentConfig();
    if (current_config != nullptr && hwc_->GetResMan().UseColorPipeline()) {
      SetOutputType(current_config->output_type);
    }
    return HwcDisplay::ConfigError::kConfigFailed;
  }

  ALOGV("Blocking config succeeded.");
  configs_.active_config_id = config;
  staged_mode_config_id_.reset();
  vsync_worker_->SetVsyncPeriodNs(new_config->mode.GetVSyncPeriodNs());
  if (client_target_copier_) {
    client_target_copier_->Flush();
  }
  // set new vsync period
  return ConfigError::kNone;
}

auto HwcDisplay::QueueConfig(ConfigId config, int64_t desired_time,
                             QueuedConfigTiming *out_timing) -> ConfigError {
  const HwcDisplayConfig *new_config = GetConfig(config);
  if (!new_config) {
    ALOGE("Could not find active mode for %u", config);
    return ConfigError::kBadConfig;
  }

  const HwcDisplayConfig *current_config = GetCurrentConfig();
  if (!current_config || current_config->group_id != new_config->group_id) {
    return ConfigError::kSeamlessNotAllowed;
  }
  if (vrr_groups_joined_ &&
      current_config->tested_group_id != new_config->tested_group_id &&
      !IsVrrRunning()) {
    return RouteJoinedChangeWithoutVrr(*new_config);
  }

  // Estimate the timestamp of the next vsync after the desired time.
  int64_t next_vsync = vsync_worker_->GetNextVsyncTimestamp(desired_time);

  // Request a refresh from the client one vsync period before the estimated
  // timestamp.
  out_timing->refresh_time_ns = next_vsync -
                                current_config->mode.GetVSyncPeriodNs();
  out_timing->new_vsync_time_ns = next_vsync;

  // Queue the config change timing to be consistent with the requested
  // refresh time.
  staged_mode_change_time_ = out_timing->refresh_time_ns;
  staged_mode_config_id_ = config;

  if (current_config && !IsInHeadlessMode() &&
      hwc_->GetResMan().UseColorPipeline()) {
    SetOutputType(current_config->output_type);
  }

  // Enable vsync events until the mode has been applied.
  vsync_worker_->SetVsyncTimestampTracking(true);

  return ConfigError::kNone;
}

auto HwcDisplay::ValidateStagedComposition() -> std::vector<ChangedLayer> {
  if (validated_composition_.has_value()) {
    ALOGE("%s: Previously validated composition was not presented", __func__);
    validated_composition_.reset();
  }

  if (IsInHeadlessMode()) {
    return {};
  }

  if (layers_.empty()) {
    ALOGV("No layers to validate.");
    return {};
  }

  /* In current drm_hwc design in case previous frame layer was not validated as
   * a CLIENT, it is used by display controller (Front buffer). We have to store
   * this state to provide the CLIENT with the release fences for such buffers.
   */
  for (auto &l : layers_) {
    l.second.SetPriorBufferScanOutFlag(l.second.GetValidatedType() !=
                                       CompositionType::kClient);
  }

  // Notify the flattening controller of a new frame.
  if (layers_.size() <= 1) {
    flatcon_->DisableFlattening();
  } else {
    flatcon_->NewFrame();
  }

  validated_composition_.emplace(
      client_only_next_frame_
          ? CompositionPlanner::GetFlattenedComposition(
                GetOrderLayersByZPos(), FlattenReason::kValidateFailed)
          : pipeline_->planner->ValidateDisplay(this));
  client_only_next_frame_ = false;

  // Iterate through the layers to find which layers actually changed.
  std::vector<ChangedLayer> changed_layers;
  for (auto &[id, layer] : layers_) {
    // Set the validated type
    auto it = validated_composition_->composition_types.find(&layer);
    ALOGE_IF(it == validated_composition_->composition_types.end(),
             "Backend did not composite layer %" PRId64 "", id);
    if (it != validated_composition_->composition_types.end()) {
      layer.SetValidatedType(it->second);
    }
    if (layer.IsTypeChanged()) {
      changed_layers.emplace_back(id, layer.GetValidatedType());
    }
  }

  return changed_layers;
}

auto HwcDisplay::GetDisplayBoundsMm() -> std::pair<int32_t, int32_t> {
  if (IsInHeadlessMode()) {
    return {configs_.mm_width, -1};
  }

  const auto bounds = GetEdid()->GetBoundsMm();
  if (bounds.first > 0 || bounds.second > 0) {
    return bounds;
  }

  ALOGE("Failed to get display bounds for d=%d\n", int(handle_));
  // mm_width and mm_height are unreliable. so only provide mm_width to avoid
  // wrong dpi computations or other use of the values.
  return {configs_.mm_width, -1};
}

auto HwcDisplay::AcceptValidatedComposition() -> void {
  for (auto &[_, layer] : layers_) {
    layer.AcceptTypeChange();
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto HwcDisplay::PresentStagedComposition(
    std::optional<int64_t> desired_present_time, SharedFd &out_present_fence,
    std::vector<ReleaseFence> &out_release_fences) -> bool {
  ATRACE_CALL();

  if (IsInHeadlessMode()) {
    return true;
  }

  if (layers_.empty()) {
    ALOGV("No layers to present.");
    return true;
  }

  CompositionAttributes attributes{.display_handle = handle_};
  CompositionStats stats{};
  ++stats.total_frames;
  stats.layer_count += layers_.size();

  // With multiple displays configured at different refresh rates,
  // desired_present_time can be up to almost 2 vsync periods away for the
  // slower display. WaitLastFrame() should be called before
  // WaitForPresenttime(), otherwise  can lead to a situation where hwc sleeps
  // for up to 1.25 vsync period and blocks viable presents in SurfaceFlinger.
  GetPipe().atomic_commit_sink->WaitLastFrame();

  uint32_t vperiod_ns = GetCurrentVsyncPeriodNs();
  if (desired_present_time && vperiod_ns != 0) {
    // DRM atomic uAPI does not support specifying that a commit should be
    // applied to some future vsync. Until such uAPI is available, sleep in
    // userspace until the next expected vsync time is consistent with the
    // desired present time.
    WaitForPresentTime(desired_present_time.value(), vperiod_ns);
  }

  // Check if validation was performed and update related stats. Otherwise
  // populate the composition types now.
  if (validated_composition_.has_value()) {
    attributes.validation_result = validated_composition_->flatten_reason ==
                                           FlattenReason::kValidateFailed
                                       ? ValidationResult::kFailure
                                       : ValidationResult::kSuccess;
    attributes.flatten_reason = validated_composition_->flatten_reason;
    if (validated_composition_->flatten_reason ==
        FlattenReason::kValidateFailed) {
      ++stats.failed_kms_validate;
    } else if (validated_composition_->flatten_reason ==
               FlattenReason::kStaticScene) {
      ++stats.frames_flattened;
    }
    if (validated_composition_->cursor_plane_validated.has_value()) {
      if (validated_composition_->cursor_plane_validated.value()) {
        ++stats.cursor_plane_frames;
      } else {
        ++stats.failed_kms_cursor_validate;
      }
    }
  } else {
    attributes.validation_result = ValidationResult::kSkip;
    validated_composition_ = CompositionPlanner::ValidatedComposition{};
    for (const auto &[id, layer] : layers_) {
      validated_composition_->composition_types
          .emplace(&layer, layer.GetValidatedType());
    }
  }

  bool has_client = false;
  bool has_plane_layers = false;
  for (const auto &[id, layer] : layers_) {
    stats.total_pixops += layer.GetPixOps();
    switch (layer.GetValidatedType()) {
      case CompositionType::kClient:
        has_client = true;
        stats.gpu_pixops += layer.GetPixOps();
        break;
      case CompositionType::kDevice:
      case CompositionType::kCursor:
        has_plane_layers = true;
        ++stats.used_plane_count;
        break;
      case CompositionType::kSolidColor:
        break;
      case CompositionType::kInvalid:
        ALOGE("Invalid layer type: %d",
              static_cast<int>(layer.GetValidatedType()));
        break;
      // Occlusion is achieved by dropping the layer.
      case CompositionType::kDeviceOccluded:
        break;
    }
  }

  if (has_client) {
    ++stats.used_plane_count;
  }

  if (!CommitStagedComposition(out_present_fence)) {
    attributes.present_failed = true;
    ++stats.failed_kms_present;
    comp_stats_[attributes] += stats;
    /* The client target of this frame lacks the layers meant for planes, and a
     * failed commit may have cleared the screen: SurfaceFlinger composes the
     * next frame whole, right away. A frame that fails without planes does not
     * ask again, so this never loops. */
    if (has_plane_layers) {
      CompositionPlanner::CompositionTypeMap types;
      for (const auto &[id, layer] : layers_) {
        types.emplace(&layer, layer.GetValidatedType());
      }
      pipeline_->planner->OnPresentFailed(this, types);
      client_only_next_frame_ = true;
      hwc_->SendRefreshEventToClient(handle_);
    }
    return false;
  }

  attributes.present_failed = false;
  comp_stats_[attributes] += stats;

  // Reset the hdr output metadata blobs so we don't apply it repeatedly.
  hdr_metadata_.reset();

  ++frame_no_;

  if (!out_present_fence) {
    return true;
  }

  /* The fence of a display that shows copies is a release, not a vsync. */
  if (!client_target_copier_) {
    vsync_worker_->AddLastPresentFence(out_present_fence);
  }

  for (auto &l : layers_) {
    if (l.second.GetPriorBufferScanOutFlag()) {
      out_release_fences.emplace_back(l.first, out_present_fence);
    }
  }

  return true;
}

auto HwcDisplay::GetRawEdid() -> std::vector<uint8_t> {
  if (IsInHeadlessMode()) {
    return {};
  }

  auto *connector = GetPipe().connector->Get();
  auto blob = connector->GetEdidBlob();
  if (!blob || blob->length == 0) {
    return {};
  }
  const uint8_t *edid_data = static_cast<uint8_t *>(blob->data);
  return {edid_data, edid_data + blob->length};
}

auto HwcDisplay::GetPort() const -> uint8_t {
  if (IsInHeadlessMode()) {
    return 0;
  }

  auto *connector = GetPipe().connector->Get();

  constexpr uint8_t kDrmDeviceBitShift = 5U;
  constexpr uint8_t kDrmDeviceBitMask = 0xE0;
  constexpr uint8_t kConnectorBitMask = 0x1F;
  const auto kDrmIdx = static_cast<uint8_t>(
      connector->GetDev().GetIndexInDevArray());
  const auto kConnectorIdx = static_cast<uint8_t>(
      connector->GetIndexInResArray());
  return (((kDrmIdx << kDrmDeviceBitShift) & kDrmDeviceBitMask) |
          (kConnectorIdx & kConnectorBitMask));
}

auto HwcDisplay::GetDisplayType() const -> DisplayType {
  if (is_virtual_) {
    return kVirtual;
  }

  if (IsInHeadlessMode()) {
    return kInternal;
  }

  /* Primary display should be always internal,
   * otherwise SF will be unhappy and will crash
   */
  if (handle_ == kPrimaryDisplay) {
    return kInternal;
  }

  auto displays = hwc_->GetResMan().GetInternalDisplayNames();
  if (!displays.empty()) {
    std::string name = GetPipe().connector->Get()->GetName();
    const bool is_internal = (displays.find(name) != displays.end());
    return is_internal ? kInternal : kExternal;
  }

  if (GetPipe().connector->Get()->IsInternal())
    return kInternal;

  ALOGW_IF(!GetPipe().connector->Get()->IsExternal(),
           "Connector type is neither internal nor external.");
  return kExternal;
}

void HwcDisplay::SetVsyncCallbacksEnabled(bool enabled) {
  // Enabling vsync callbacks for a virtual display succeeds with no effect.
  if (!vsync_worker_) {
    ALOGE_IF(!is_virtual_, "Invalid VSyncWorker. Did HwcDisplay::Init fail?");
    return;
  }

  vsync_event_en_ = enabled;
  std::optional<VSyncWorker::VsyncTimestampCallback> callback = std::nullopt;
  if (vsync_event_en_) {
    DrmHwc *hwc = hwc_;
    DisplayHandle id = handle_;
    // Callback will be called from the vsync thread.
    callback = [hwc, id](int64_t timestamp, uint32_t period_ns) {
      hwc->SendVsyncEventToClient(id, timestamp, period_ns);
    };
  }
  vsync_worker_->SetTimestampCallback(std::move(callback));
}

bool HwcDisplay::IsDozeSupported() const {
  if (IsInHeadlessMode()) {
    return false;
  }
  return BackendManager::GetInstance().IsDozeSupported(
      GetPipe().device->GetName());
}

bool HwcDisplay::IsDozeSuspendSupported() const {
  if (IsInHeadlessMode()) {
    return false;
  }
  return BackendManager::GetInstance().IsDozeSuspendSupported(
      GetPipe().device->GetName());
}

bool HwcDisplay::IsSuspendSupported() const {
  if (IsInHeadlessMode()) {
    return false;
  }
  return BackendManager::GetInstance().IsSuspendSupported(
      GetPipe().device->GetName());
}

HwcDisplay::Error HwcDisplay::SetPowerMode(PowerMode mode) {
  // Check support before headless because VTS expects headless mode to not
  // support these.
  if (mode == PowerMode::kDoze && !IsDozeSupported()) {
    return HwcDisplay::Error::kUnsupported;
  }
  if (mode == PowerMode::kDozeSuspend && !IsDozeSuspendSupported()) {
    return HwcDisplay::Error::kUnsupported;
  }
  if (mode == PowerMode::kSuspend && !IsSuspendSupported()) {
    return HwcDisplay::Error::kUnsupported;
  }

  if (IsInHeadlessMode()) {
    return HwcDisplay::Error::kNone;
  }
  bool enabled = mode != PowerMode::kOff;

  // If the request is to enable the display, the CRTC is not active, and an
  // active config is set, try to reconfigure the pipeline with SetConfig.
  if (enabled) {
    if (GetPipe().atomic_commit_sink->IsActive()) {
      return HwcDisplay::Error::kNone;
    }

    const HwcDisplayConfig *last_requested_config = GetLastRequestedConfig();
    if (last_requested_config) {
      if (SetConfig(last_requested_config->id) != ConfigError::kNone) {
        ALOGE("Failed to set config to re-enable display after teardown.");
        return HwcDisplay::Error::kBadParameter;
      }
    }
  }

  // Set the display active state.
  AtomicCommitArgs a_args{};
  a_args.blocking = true;
  a_args.power_mode = mode;
  if (!enabled) {
    a_args.teardown = true;
  }

  const bool commit_success = ExecuteAtomicCommit(a_args).has_value();
  ALOGE_IF(!commit_success, "Failed to set display active: %s.",
           enabled ? "enabled" : "disabled");
  // If setting to |enabled|, log the error and return true. The next frame
  // update will try to set it to active again.
  if (!commit_success && !enabled) {
    return HwcDisplay::Error::kBadParameter;
  }
  return HwcDisplay::Error::kNone;
}

bool HwcDisplay::GetDisplayEnabled() const {
  if (IsInHeadlessMode()) {
    return true;
  }

  return GetPipe().atomic_commit_sink->IsActive();
}

void HwcDisplay::SetPipeline(std::shared_ptr<DrmDisplayPipeline> pipeline) {
  Deinit();

  pipeline_ = std::move(pipeline);

  if (pipeline_ != nullptr || handle_ == kPrimaryDisplay) {
    bool success = Init();
    ALOGE_IF(!success, "Failed to init HwcDisplay after setting pipeline.");
    hwc_->ScheduleHotplugEvent(handle_, DrmHwc::kConnected);
    if (pipeline_) {
      LogModesOnHotplug();
    }
  } else {
    hwc_->ScheduleHotplugEvent(handle_, DrmHwc::kDisconnected);
  }
}

void HwcDisplay::Teardown() {
  Deinit();
  pipeline_.reset();
}

void HwcDisplay::Deinit() {
  if (pipeline_ != nullptr) {
    AtomicCommitArgs a_args{};
    a_args.composition = std::make_shared<LayerToPlaneJoiningPlan>();
    ExecuteAtomicCommit(a_args);
    a_args.composition = {};
    a_args.power_mode = PowerMode::kOff;
    a_args.teardown = true;
    ExecuteAtomicCommit(a_args);

    validated_composition_.reset();
    flatcon_.reset();
    hdcpcon_.reset();
    backlight_controller_.reset();
    /* No flip may land after the teardown. */
    client_target_copier_.reset();
    client_target_converter_.reset();
  }

  if (vsync_worker_) {
    vsync_worker_->StopThread();
    vsync_worker_ = {};
  }
}

bool HwcDisplay::Init() {
  if (!is_virtual_) {
    vsync_worker_ = VSyncWorker::CreateInstance(pipeline_);
    if (!vsync_worker_) {
      ALOGE("Failed to create event worker for d=%d\n", int(handle_));
      return false;
    }
  }

  if (!IsInHeadlessMode()) {
    auto flatcbk = (struct FlatConCallbacks){
        .trigger = [this]() { hwc_->SendRefreshEventToClient(handle_); }};
    flatcon_ = std::make_unique<FlatteningController>(handle_, flatcbk,
                                                      kFlatteningTimeout);

    if (IsHdcpPropertyPresent()) {
      ALOGI("HDCP properties found on display %d", int(handle_));
      auto hdcpconcbks = (struct HdcpConCallbacks){
          .notify_hdcp_status =
              [this](std::optional<HdcpContentType> level) {
                hwc_->SendHdcpLevelsChangedEventToClient(handle_, level);
              },
          .trigger_retry_frame =
              [this]() { hwc_->SendRefreshEventToClient(handle_); }};
      hdcpcon_ = std::make_unique<HdcpController>(&GetPipe(), hdcpconcbks,
                                                  kHdcpRetryTimeout);
    }

#if HAS_LIBDISPLAY_INFO
    auto edid = LibdisplayEdidWrapper::Create(
        pipeline_->connector->Get()->GetEdidBlob());
    if (edid) {
      edid_wrapper_ = std::move(edid);
    } else {
      ALOGW("Failed to create a LibdisplayInfo parser.");
    }
#endif

    // Attempt to initialize backlight. The laptop panel's backlight belongs to
    // the internal connector only: an external monitor (HDMI, DisplayPort) that
    // took it too made every brightness and power change of the monitor set the
    // panel's backlight, with a state of its own, and the panel flickered.
    // The panel's own is the one of the GPU that drives it (#682).
    auto backlights = pipeline_->connector->Get()->IsInternal()
                          ? RankBacklights("/sys/class/backlight",
                                           pipeline_->device->GetSysfsPath())
                          : std::vector<RankedBacklight>();
    for (const auto &backlight : backlights) {
      backlight_controller_ = SysfsBacklightController::CreateInstanceFromName(
          backlight.name);
      if (backlight_controller_) {
        ALOGI("Associated backlight %s with display %d (%s)",
              backlight.name.c_str(), static_cast<int>(handle_),
              backlight.reason.c_str());
        break;
      }
    }
  }

  // A screen of a PC or VM without a 3D GPU (hyperv_drm, vboxvideo, cirrus)
  // scans out XRGB8888 alone, not the RGBA client target.
  client_target_scanned_out_ = false;
  // A screen of another GPU than the one that renders (the HDMI port of a
  // laptop's discrete GPU, with the panel on the integrated one) shows copies
  // of the client target instead. The copies are flipped with atomic commits:
  // a legacy KMS driver (#519) takes the CPU's copy of a client target it
  // cannot scan out (ClientTargetConverter::CreateForRefused) instead.
  if (!is_virtual_ && !IsInHeadlessMode() &&
      !pipeline_->device->IsRenderGpu() && !pipeline_->device->IsLegacyKms()) {
    client_target_copier_ = std::make_unique<
        ClientTargetCopier>(*pipeline_->device, *pipeline_->importer);
    ALOGI(
        "Display %d is on another GPU than the renderer: it shows copies of "
        "its client target",
        static_cast<int>(handle_));
  } else if (!is_virtual_ && !IsInHeadlessMode()) {
    client_target_converter_ = ClientTargetConverter::CreateIfNeeded(
        *pipeline_->device, *pipeline_->importer,
        *pipeline_->primary_plane->Get());
  }

  HwcLayer::LayerProperties lp;
  lp.blend_mode = BufferBlendMode::kPreMult;
  client_layer_.SetLayerProperties(lp);

  SetColorMatrixToIdentity();

  if (is_virtual_) {
    configs_.GenFakeMode(virtual_disp_width_, virtual_disp_height_);
    pipeline_->writeback_connector = pipeline_->connector;
  } else if (IsInHeadlessMode()) {
    configs_.GenFakeMode(0, 0);
  } else if (!configs_.Init(*pipeline_->connector->Get())) {
    return false;
  }

  /* No VRR until the config groups are known: the seamless tests that make
   * them run with VRR off (#661). */
  config_groups_ready_ = false;
  vrr_groups_joined_ = false;
  if (SetConfig(configs_.preferred_config_id) !=
      HwcDisplay::ConfigError::kNone) {
    return false;
  }

  /* The modes of a virtual connector (virtio-gpu in a VM) are made up by the
   * host, and a full modeset freezes its output: keep each in a group of its
   * own, so a video's frame rate never switches them. */
  /* A headless display has no pipeline: the primary one becomes headless when its pipeline goes
   * away (ResourceManager::DeInit as SurfaceFlinger dies), so ask for the connector only after. */
  if (IsInHeadlessMode()) {
    return true;
  }
  const auto *connector = GetPipe().connector->Get();
  const bool panel = connector->IsInternal() && !connector->IsVirtual();
  if (panel) {
    SetConfigGroupsForActiveConfig();
  }
  config_groups_ready_ = true;
  const auto tested_configs = configs_.hwc_configs;
  vrr_groups_joined_ = panel && JoinConfigGroupsForVrr();
  SetVrrModeAfterGroups();
  if (vrr_groups_joined_ && !IsVrrRunning()) {
    ALOGI("Display %d: VRR did not come on, the config groups stay as tested",
          static_cast<int>(handle_));
    configs_.hwc_configs = tested_configs;
    vrr_groups_joined_ = false;
  }
  return true;
}

/*
 * The seamless test puts two modes in one group only where the driver changes
 * between them without a modeset. On a ROG Flow Z13 (amdgpu, #681) every other
 * rate of the 2560x1600 panel ended in a group of its own, the rates amdgpu
 * adds with freesync_video too, so SurfaceFlinger never left 180 Hz: it only
 * lowered its render rate, and Chrome kept the GPU composing the whole panel
 * 180 times a second.
 *
 * While VRR runs that test does not apply: within the group of the mode KMS
 * runs, a rate change sets no mode, it is frame pacing (PlanModeAndVrr). So
 * where VRR can come on, every rate of a size joins the group of the fastest
 * mode of that size, and SurfaceFlinger can take the panel to 60 Hz for a
 * video or when idle. Init() keeps the join only if VRR then came on, and
 * RouteJoinedChangeWithoutVrr() covers VRR going off later.
 */
auto HwcDisplay::JoinConfigGroupsForVrr() -> bool {
  if (!GetPipe().crtc->Get()->GetVrrEnabledProperty() ||
      !GetPipe().connector->Get()->IsVrrCapable() ||
      !Properties::IsVrrAllowed()) {
    return false;
  }
  std::vector<VrrGroupCandidate> candidates;
  for (auto &[id, config] : configs_.hwc_configs) {
    config.tested_group_id = config.group_id;
    const auto &raw = config.mode.GetRawMode();
    candidates.push_back({
        .id = id,
        .group = config.group_id,
        .width = raw.hdisplay,
        .height = raw.vdisplay,
        .kind = static_cast<uint32_t>(config.output_type),
        .hz = config.mode.GetVRefresh(),
        .usable = !config.disabled && !config.IsInterlaced(),
    });
  }
  size_t joined = 0;
  for (const auto &[id, group] : JoinGroupsForVrr(candidates)) {
    auto &config = configs_.hwc_configs[id];
    joined += static_cast<size_t>(config.group_id != group);
    config.group_id = group;
  }
  if (joined == 0) {
    return false;
  }
  configs_.SanitizeGroups();
  ALOGI("Display %d: %zu modes join the group of the fastest mode of their size, "
        "VRR changes their rate without a mode set",
        static_cast<int>(handle_), joined);
  return true;
}

/*
 * A rate change within a group joined for VRR (#681) while VRR is off: the
 * Settings switch turned it off, or the screen is off. It would be a mode set,
 * which SurfaceFlinger expects only across groups. Back to the fastest mode of
 * the size, on a lit screen, it is one full mode set (SetConfig, through
 * kSeamlessNotAllowed), and the panel then runs as it did before the join; any
 * other change is refused for now and SurfaceFlinger keeps the rate in use.
 */
auto HwcDisplay::RouteJoinedChangeWithoutVrr(
    const HwcDisplayConfig &new_config) const -> ConfigError {
  const auto vrr_mode = GetVrrMode(new_config);
  const bool to_fastest = vrr_mode && *vrr_mode == new_config.mode.GetRawMode();
  if (to_fastest && GetPipe().atomic_commit_sink->IsActive()) {
    return ConfigError::kSeamlessNotAllowed;
  }
  return ConfigError::kSeamlessNotPossible;
}

auto HwcDisplay::IsVrrRunning() const -> bool {
  const auto flag = GetPipe().atomic_commit_sink->GetVrrActiveFlag();
  return flag && flag->load();
}

/*
 * Where variable refresh runs for a config (#661): the fastest mode of its
 * size, when that mode is in the config's group, so SurfaceFlinger moves
 * between them seamlessly. KMS then keeps that mode with VRR on, and a rate
 * SurfaceFlinger picks within the group is frame pacing. None when the fastest
 * mode of that size is in another group: a slower mode there is a rate picked
 * through a full mode set, and it keeps its exact timing with VRR off.
 */
auto HwcDisplay::GetVrrMode(const HwcDisplayConfig &config) const
    -> std::optional<DrmMode> {
  if (!config_groups_ready_ || config.IsInterlaced()) {
    return std::nullopt;
  }
  float fastest_hz = 0.0F;
  for (const auto &[id, other] : configs_.hwc_configs) {
    if (!other.disabled && !other.IsInterlaced() &&
        other.mode.SameSize(config.mode)) {
      fastest_hz = std::max(fastest_hz, other.mode.GetVRefresh());
    }
  }
  constexpr float kSameRateHz = 0.5F;
  for (const auto &[id, other] : configs_.hwc_configs) {
    if (!other.disabled && !other.IsInterlaced() &&
        other.group_id == config.group_id && other.mode.SameSize(config.mode) &&
        other.mode.GetVRefresh() + kSameRateHz >= fastest_hz) {
      return other.mode;
    }
  }
  return std::nullopt;
}

/*
 * The first mode set ran before the config groups were known, with VRR off.
 * Where the sink can vary its refresh and the switch allows it, the same
 * config is set again: KMS takes the group's fastest mode with VRR on in that
 * commit (#661). amdgpu takes it without a modeset, the mode being the same.
 */
void HwcDisplay::SetVrrModeAfterGroups() {
  const auto *config = GetCurrentConfig();
  if (config == nullptr || !GetVrrMode(*config) ||
      !GetPipe().crtc->Get()->GetVrrEnabledProperty() ||
      !GetPipe().connector->Get()->IsVrrCapable() ||
      !Properties::IsVrrAllowed()) {
    return;
  }
  if (SetConfig(config->id) != ConfigError::kNone) {
    ALOGW("Display %d: setting its config again with VRR failed",
          static_cast<int>(handle_));
  }
}

std::optional<PanelOrientation> HwcDisplay::getDisplayPhysicalOrientation()
    const {
  if (IsInHeadlessMode()) {
    // The pipeline can be nullptr in headless mode, so return the default
    // "normal" mode.
    return PanelOrientation::kModePanelOrientationNormal;
  }

  const DrmDisplayPipeline &pipeline = GetPipe();
  if (pipeline.connector == nullptr || pipeline.connector->Get() == nullptr) {
    ALOGW(
        "No display pipeline present to query the panel orientation property.");
    return {};
  }

  return pipeline.connector->Get()->GetPanelOrientation();
}

auto HwcDisplay::CreateLayer(ILayerId new_layer_id) -> bool {
  if (layers_.count(new_layer_id) > 0)
    return false;

  layers_.emplace(new_layer_id, HwcLayer(this));

  return true;
}

auto HwcDisplay::DestroyLayer(ILayerId layer_id) -> bool {
  auto count = layers_.erase(layer_id);
  return count != 0;
}

auto HwcDisplay::GetColorModes() -> std::vector<ColorMode> {
  if (IsInHeadlessMode() || !hwc_->GetResMan().UseColorPipeline()) {
    return {ColorMode::kNative};
  }

  std::vector<ColorMode> modes;
  GetEdid()->GetColorModes(modes);

  if (GetPipe().connector->Get()->IsInternal() &&
      hwc_->GetResMan().ForceP3Support()) {
    const bool already_has_p3 = std::find_if(modes.begin(), modes.end(),
                                             [](ColorMode m) {
                                               return m == ColorMode::kDciP3 ||
                                                      m ==
                                                          ColorMode::kDisplayP3;
                                             }) != modes.end();

    if (!already_has_p3) {
      modes.emplace_back(ColorMode::kDciP3);
      modes.emplace_back(ColorMode::kDisplayP3);
    }
  }

  if (modes.empty()) {
    modes.emplace_back(ColorMode::kNative);
  }
  return modes;
}

void HwcDisplay::SetColorMode(ColorMode mode) {
  colorspace_ = ColorUtil::ToColorspace(mode);
}

void HwcDisplay::GetHdrCapabilities(std::vector<ui::Hdr> *types,
                                    float *max_luminance,
                                    float *max_average_luminance,
                                    float *min_luminance) {
  if (IsInHeadlessMode() || !hwc_->GetResMan().UseColorPipeline()) {
    return;
  }

  // Return HDR caps only when we have the ability to set HDR
  DrmDisplayPipeline &pipeline = GetPipe();
  if (pipeline.connector == nullptr || pipeline.connector->Get() == nullptr ||
      !pipeline.connector->Get()->GetHdrOutputMetadataProperty()) {
    return;
  }

  GetEdid()->GetHdrCapabilities(*types, max_luminance, max_average_luminance,
                                min_luminance);
}

auto HwcDisplay::IsHdcpPropertyPresent() -> bool {
  if (IsInHeadlessMode()) {
    return false;
  }
  if (!GetPipe().connector->Get()->GetContentProtectionProperty() ||
      !GetPipe().connector->Get()->GetHdcpContentTypeProperty()) {
    return false;
  }
  return true;
}

auto HwcDisplay::StartHdcp() -> bool {
  /*
   * Client can request to start Hdcp
   * If Client requests to start Hdcp, internal state is set to kDesired
   * else the state stays as Undesired
   * Since the HDCP Content and Content Protection prop are optional
   * We need to make sure the connector has these properties else
   * return a false to indicate that the request to start/stop
   * HDCP cannot be completed.
   */
  if (hdcpcon_ == nullptr) {
    ALOGE(
        "Client requested HDCP, but HDCP properties not available on that "
        "display");
    return false;
  }
  ALOGI("Client requested to start HDCP");
  hdcpcon_->Start();
  return true;
}

auto HwcDisplay::StopHdcp() -> bool {
  /*
   * Client or Kernel can Terminate Hdcp
   * If Client or kernel requests to terminate hdcp, internal state is set to
   * Undesired Since the HDCP Content and Content Protection prop are optional
   * We need to make sure the connector has these properties else
   * return a false to indicate that the request to start/stop
   * HDCP cannot be completed.
   */
  if (hdcpcon_ == nullptr) {
    ALOGE(
        "Client requested HDCP, but HDCP properties not available on that "
        "display");
    return false;
  }
  // Client or Kernel requested HDCP termination. Only act if HDCP is currently
  // enabled.
  if (hdcpcon_ &&
      hdcpcon_->GetHdcpState() == HdcpController::HdcpState::kEnabled) {
    ALOGI(" Client or Kernel requested to terminate HDCP");
    hdcpcon_->Terminate();
  }
  return true;
}

AtomicCommitArgs HwcDisplay::CreateModesetCommit(
    const HwcDisplayConfig *config,
    const std::optional<LayerData> &modeset_layer) {
  AtomicCommitArgs args{};

  args.color_matrix = color_matrix_;
  args.content_type = content_type_;
  args.colorspace = colorspace_;
  args.transfer_func = transfer_func_;
  args.hdr_metadata = hdr_metadata_;
  args.min_bpc = min_bpc_;

  std::vector<LayerData> composition_layers;
  if (modeset_layer) {
    composition_layers.emplace_back(modeset_layer.value());
  }

  if (composition_layers.empty()) {
    ALOGW("Attempting to create a modeset commit without a layer.");
  }

  args.display_mode = config->mode;
  args.vrr_mode = GetVrrMode(*config);
  args.power_mode = PowerMode::kOn;
  args.composition = LayerToPlaneJoiningPlan::
      CreateLayerToPlaneJoiningPlan(GetPipe(), std::move(composition_layers));
  ALOGW_IF(!args.composition, "No composition for blocking modeset");

  return args;
}

std::optional<AtomicCommitResult> HwcDisplay::ExecuteAtomicCommit(
    AtomicCommitArgs &a_args) const {
  auto commit_result = GetPipe().atomic_commit_sink->ExecuteAtomicCommit(
      a_args);

  // Log successful modesets (seamless and full), including doze, and teardowns.
  if (a_args.display_mode || a_args.power_mode || a_args.teardown) {
    const bool blocking = a_args.blocking || a_args.power_mode.has_value() ||
                          a_args.teardown;
    LogConfigResult(blocking, commit_result.has_value());
  }

  return commit_result;
}

void HwcDisplay::WaitForPresentTime(int64_t present_time,
                                    uint32_t vsync_period_ns) {
  const int64_t current_time = ResourceManager::GetTimeMonotonicNs();
  int64_t next_vsync_time = vsync_worker_->GetNextVsyncTimestamp(current_time);

  int64_t vsync_after_present_time = vsync_worker_->GetNextVsyncTimestamp(
      present_time);
  int64_t vsync_before_present_time = vsync_after_present_time -
                                      vsync_period_ns;

  // Check if |present_time| is closer to the expected vsync before or after.
  int64_t desired_vsync = (vsync_after_present_time - present_time) <
                                  (present_time - vsync_before_present_time)
                              ? vsync_after_present_time
                              : vsync_before_present_time;

  // Don't sleep if desired_vsync is before or nearly equal to vsync_period of
  // the next expected vsync.
  const int64_t quarter_vsync_period = vsync_period_ns / 4;
  if ((desired_vsync - next_vsync_time) < quarter_vsync_period) {
    return;
  }

  // Sleep until 75% vsync_period before the desired_vsync.
  int64_t sleep_until = desired_vsync - (quarter_vsync_period * 3);

  ATRACE_NAME("WaitForPresentTime");

  // NOLINTBEGIN
  std::stringstream oss;
  oss << "current_time: " << current_time
      << " next_vsync_time: " << next_vsync_time << " (rel "
      << ((next_vsync_time - current_time) / 1000000.00) << "ms)"
      << " desired_vsync: " << desired_vsync << " (rel "
      << ((desired_vsync - current_time) / 1000000.00) << "ms)"
      << " vsync_period_ns: " << vsync_period_ns
      << " sleep_until: " << sleep_until << " (rel "
      << ((sleep_until - current_time) / 1000000.00) << "ms)";
  ATRACE_INSTANT(oss.str().c_str());
  // NOLINTEND

  struct timespec sleep_until_ts{};
  constexpr int64_t kOneSecondNs = 1LL * 1000 * 1000 * 1000;
  sleep_until_ts.tv_sec = int(sleep_until / kOneSecondNs);
  sleep_until_ts.tv_nsec = int(sleep_until -
                               (sleep_until_ts.tv_sec * kOneSecondNs));
  clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &sleep_until_ts, nullptr);
}

uint32_t HwcDisplay::GetCurrentVsyncPeriodNs() const {
  const HwcDisplayConfig *config = GetCurrentConfig();
  if (config == nullptr) {
    return 0;
  }
  return config->mode.GetVSyncPeriodNs();
}

bool HwcDisplay::TestComposition(
    CompositionPlanner::ValidatedComposition &composition) const {
  ATRACE_CALL();

  if (IsInHeadlessMode()) {
    return true;
  }
  auto a_args = CreateFrameUpdateCommit(composition);
  if (!a_args) {
    return false;
  }
  if (GetPipe().atomic_commit_sink->TestAtomicCommit(*a_args)) {
    // Put the composition plan into the newly-validated composition. Its owner
    // is responsible for keeping it alive until commit.
    composition.composition_plan = a_args->composition;
    return true;
  }
  return false;
}

std::optional<AtomicCommitArgs> HwcDisplay::CreateFrameUpdateCommit(
    const CompositionPlanner::ValidatedComposition &composition) const {
  if (IsInHeadlessMode()) {
    ALOGE("%s: Display is in headless mode, should never reach here", __func__);
    return AtomicCommitArgs{};
  }

  AtomicCommitArgs a_args;
  a_args.color_matrix = color_matrix_;
  a_args.content_type = content_type_;
  a_args.colorspace = colorspace_;
  a_args.transfer_func = transfer_func_;
  a_args.hdr_metadata = hdr_metadata_;
  a_args.min_bpc = min_bpc_;

  if (staged_mode_config_id_ &&
      staged_mode_change_time_ <= ResourceManager::GetTimeMonotonicNs()) {
    const auto *staged_config = GetConfig(staged_mode_config_id_.value());
    if (staged_config == nullptr) {
      return std::nullopt;
    }

    a_args.display_mode = staged_config->mode;
    a_args.vrr_mode = GetVrrMode(*staged_config);
    a_args.seamless = true;
  }

  auto hdcp_state = hdcpcon_ ? hdcpcon_->GetHdcpState()
                             : HdcpController::HdcpState::kUndesired;
  if (hdcp_state == HdcpController::HdcpState::kDesired) {
    ALOGI("Requesting HDCP to be enabled with Content Type 1");
    a_args.content_protection = ContentProtection::kDesired;
    a_args.hdcp_content_type = HdcpContentType::kType1;
  }
  if (hdcp_state == HdcpController::HdcpState::kRetry) {
    ALOGI("Retrying HDCP to be enabled with Content Type 0");
    a_args.content_protection = ContentProtection::kDesired;
    a_args.hdcp_content_type = HdcpContentType::kType0;
  }

  // Use the cached plan, and update the client target buffer if needed.
  if (composition.composition_plan != nullptr) {
    const auto &client_z_order = composition.composition_plan->client_z_order;
    // Client target buffer may be updated since the composition was validated,
    // so get the latest LayerData.
    if (client_z_order.has_value()) {
      /* A client target without a framebuffer (failed import) skips the
       * frame instead of committing a plane without one. */
      if (!client_layer_.IsLayerUsableAsDevice()) {
        return std::nullopt;
      }
      composition.composition_plan->plan[client_z_order.value()]
          .layer = GetClientLayerDataForPlane();
    }
    a_args.composition = composition.composition_plan;
  } else {
    // Construct a new composition plan.
    a_args.composition = CreateLayerToPlaneJoiningPlan(
        composition.composition_types);
  }

  if (!a_args.composition) {
    static std::atomic<uint32_t> no_plan;
    const uint32_t count = ++no_plan;
    ALOGE_IF(IsLogDue(count),
             "No commit: no plan for the layers of display %d (%u times)",
             static_cast<int>(handle_), count);
    return std::nullopt;
  }

  // CTM will be applied by the client, don't apply DRM CTM
  const bool all_client_layers = a_args.composition->client_z_order
                                     .has_value() &&
                                 a_args.composition->plan.size() == 1;
  if (all_client_layers &&
      hwc_->GetResMan().GetCtmHandling() == CtmHandling::kDrmOrGpu) {
    a_args.color_matrix = identity_color_matrix_;
  }

  // CTM with offset cannot be processed by CTM prop
  if (ctm_has_offset_ && !hwc_->GetResMan().UseColorPipeline()) {
    a_args.color_matrix = identity_color_matrix_;
  }

  if (pipeline_->writeback_connector) {
    if (!writeback_layer_->IsLayerUsableAsDevice()) {
      ALOGE("Writeback layer not usable by DRM/KMS - no valid buffer set");
      return std::nullopt;
    }
    a_args.writeback_fb = writeback_layer_->GetLayerData().fb;
    a_args.writeback_release_fence = writeback_layer_->GetLayerData()
                                         .acquire_fence;
  }
  return a_args;
}

std::unique_ptr<LayerToPlaneJoiningPlan>
HwcDisplay::CreateLayerToPlaneJoiningPlan(
    const CompositionPlanner::CompositionTypeMap &composition_types) const {
  std::optional<uint32_t> client_z_order;
  std::map<uint32_t, const HwcLayer *> z_map;
  std::optional<LayerData> cursor_layer = std::nullopt;
  for (const auto &[_, layer] : layers_) {
    auto it = composition_types.find(&layer);
    CompositionType type = it != composition_types.end()
                               ? it->second
                               : CompositionType::kInvalid;
    switch (type) {
      case CompositionType::kDevice:
        z_map.emplace(layer.GetZOrder(), &layer);
        break;
      case CompositionType::kCursor:
        if (!cursor_layer.has_value()) {
          cursor_layer = layer.GetLayerData();
        } else {
          ALOGW("Detected multiple cursor layers");
          z_map.emplace(layer.GetZOrder(), &layer);
        }
        break;
      case CompositionType::kClient:
        // Place it at the z_order of the lowest client layer
        client_z_order = std::min(client_z_order.value_or(UINT32_MAX),
                                  layer.GetZOrder());
        break;
      case CompositionType::kDeviceOccluded:
        // Occluded layers are neither client nor device composited. Since they
        // are not visible, their absence should not have an impact on the
        // correctness of the displayed frame.
        break;
      case CompositionType::kSolidColor:
        // Skip solid color layers
        continue;
      case CompositionType::kInvalid:
        ALOGE("Invalid layer type: %d", static_cast<int>(type));
        continue;
    }
  }

  if (client_z_order.has_value()) {
    z_map.emplace(client_z_order.value(), &client_layer_);
    if (!client_layer_.IsLayerUsableAsDevice()) {
      /* This may be normally triggered on validation of the first frame
       * containing CLIENT layer. At this moment client buffer is not yet
       * provided by the CLIENT.
       * This may be triggered once in HwcLayer lifecycle in case FB can't be
       * imported. For example when non-contiguous buffer is imported into
       * contiguous-only DRM/KMS driver.
       */
      return nullptr;
    }
  }

  ALOGW_IF(z_map.empty() && !cursor_layer.has_value(), "Empty composition");

  std::vector<LayerData> composition_layers;
  std::optional<LayerData> copied_client;

  // now that they're ordered by z, add them to the composition
  for (const auto &[_, layer] : z_map) {
    if (!layer->IsLayerUsableAsDevice()) {
      return nullptr;
    }
    composition_layers.emplace_back(layer == &client_layer_
                                        ? GetClientLayerDataForPlane()
                                        : layer->GetLayerData());
    /* A display of another GPU scans out a copy of the client target, in the
     * copy's format: the plane is checked against that one. */
    if (client_target_copier_ && layer == &client_layer_ &&
        composition_layers.back().bi) {
      copied_client = composition_layers.back();
      auto &bi = composition_layers.back().bi.value();
      bi.format = client_target_copier_->GetScanoutFormat(bi);
    }
  }
  auto composition = LayerToPlaneJoiningPlan::
      CreateLayerToPlaneJoiningPlan(GetPipe(), std::move(composition_layers),
                                    cursor_layer);
  if (composition) {
    composition->client_z_order = client_z_order;
    for (auto &joining : composition->plan) {
      if (copied_client && joining.layer.fb == copied_client->fb) {
        joining.layer = copied_client.value();
      }
    }
  }
  return composition;
}

namespace {
auto MergeFences(const SharedFd &first, const SharedFd &second) -> SharedFd {
  if (!first || *first < 0) {
    return second;
  }
  if (!second || *second < 0) {
    return first;
  }
  const int merged = sync_merge("drmhwc-present+release", *first, *second);
  return merged < 0 ? first : MakeSharedFd(merged);
}
}  // namespace

bool HwcDisplay::CommitStagedComposition(SharedFd &out_present_fence) {
  ATRACE_CALL();

  if (IsInHeadlessMode()) {
    ALOGE("%s: Display is in headless mode, should never reach here", __func__);
    return true;
  }

  if (!validated_composition_.has_value()) {
    ALOGE("%s: No composition is staged. Cannot commit.", __func__);
    return false;
  }

  auto a_args = CreateFrameUpdateCommit(validated_composition_.value());
  const auto &types = validated_composition_->composition_types;
  const bool has_client = std::any_of(types.begin(), types.end(),
                                      [](const auto &type) {
                                        return type.second ==
                                               CompositionType::kClient;
                                      });
  // |validated_composition_| can safely be reset now. |a_args| holds its own
  // pointer to the plan which will remain in scope until the commit is finished
  // (successfully or not).
  validated_composition_.reset();

  if (!a_args) {
    /* Only this frame is lost: the client target slot retries its import
     * (HwcBufferCache::GetFb), and a new buffer is imported afresh. */
    if (has_client && !client_layer_.IsLayerUsableAsDevice()) {
      static std::atomic<uint32_t> skipped;
      const uint32_t count = ++skipped;
      ALOGW_IF(IsLogDue(count),
               "Frame skipped: client target has no fb (%u times)", count);
    }
    ALOGE("Failed to create AtomicCommitArgs for frame composition.");
    return false;
  }

  if (client_target_converter_ && !ConvertClientTarget(*a_args)) {
    return false;
  }

  /* What the client target before this one is released with: the copy of it
   * has been submitted, and the renderer waits for it before drawing into it
   * again. */
  SharedFd release_fence;
  auto copy_result = ClientTargetCopier::Result::kCommit;
  if (client_target_copier_) {
    copy_result = PresentClientTarget(*a_args, release_fence);
    if (copy_result == ClientTargetCopier::Result::kFailed) {
      return false;
    }
  }

  /* The copy thread shows the frame: the commit and its vsync pacing are not
   * needed, and the only fence is the release of the client target before. */
  if (copy_result == ClientTargetCopier::Result::kFlip) {
    out_present_fence = release_fence;
    return true;
  }

  auto result = ExecuteAtomicCommit(*a_args);
  if (!result) {
    if (client_target_copier_) {
      client_target_copier_->NoteCommitFailed();
    }
    ALOGE("Failed to commit the frame composition.");
    return false;
  }
  if (client_target_copier_) {
    client_target_copier_->NoteCommitted(*a_args);
  }
  out_present_fence = MergeFences(result->present_fence, release_fence);
  ApplyCommitChanges(*a_args, *result);
  return true;
}

ClientTargetCopier::Result HwcDisplay::PresentClientTarget(
    AtomicCommitArgs &a_args, SharedFd &release_fence) {
  const auto &client_fb = client_layer_.GetLayerData().fb;
  if (!a_args.composition || !client_fb) {
    return ClientTargetCopier::Result::kCommit;
  }
  for (auto &joining : a_args.composition->plan) {
    if (joining.layer.fb != client_fb) {
      continue;
    }
    const auto *plane = joining.plane->Get();
    const bool active = GetPipe().atomic_commit_sink->IsActive();
    return client_target_copier_->Present(joining.layer, a_args,
                                          plane->GetId(),
                                          plane->GetFbPropertyId(), active,
                                          release_fence);
  }
  return ClientTargetCopier::Result::kCommit;
}

auto HwcDisplay::ImportClientTargetFb(BufferInfo &bi)
    -> std::shared_ptr<DrmFbIdHandle> {
  if (client_target_copier_) {
    return client_target_copier_->GetFb(bi);
  }
  if (client_target_converter_) {
    return client_target_converter_->GetFb(bi);
  }
  auto fb = GetPipe().importer->GetOrCreateFbId(&bi);
  if (fb) {
    client_target_scanned_out_ = true;
    return fb;
  }
  if (client_target_scanned_out_ || is_virtual_) {
    return nullptr;
  }
  // Never scanned out as it is: a screen with no 3D GPU behind it, such as
  // VirtualBox's VMSVGA with 3D off.
  client_target_converter_ = ClientTargetConverter::CreateForRefused(
      *pipeline_->device, *pipeline_->importer,
      *pipeline_->primary_plane->Get(), bi);
  return client_target_converter_ ? client_target_converter_->GetFb(bi)
                                  : nullptr;
}

LayerData HwcDisplay::GetClientLayerDataForPlane() const {
  LayerData data = client_layer_.GetLayerData();
  if (client_target_converter_ && data.bi && data.fb) {
    data.bi->format = ClientTargetConverter::kScanoutFormat;
    data.fb = client_target_converter_->GetShownFb();
  }
  return data;
}

bool HwcDisplay::ConvertClientTarget(AtomicCommitArgs &a_args) {
  const auto shown = client_target_converter_->GetShownFb();
  if (!a_args.composition || !shown) {
    return true;
  }
  for (auto &joining : a_args.composition->plan) {
    if (joining.layer.fb == shown) {
      return client_target_converter_->Convert(client_layer_.GetLayerData(),
                                               joining.layer);
    }
  }
  return true;
}

void HwcDisplay::ApplyCommitChanges(const AtomicCommitArgs &a_args,
                                    const AtomicCommitResult &result) {
  writeback_complete_fence_ = result.writeback_complete_fence;
  if (a_args.display_mode) {
    // Get the vsync period before updating active_config_id.
    uint32_t prev_vperiod_ns = GetCurrentVsyncPeriodNs();
    vsync_worker_->SetVsyncTimestampTracking(false);
    uint32_t last_vsync_ts = vsync_worker_->GetLastVsyncTimestamp();
    if (last_vsync_ts != 0) {
      hwc_->SendVsyncPeriodTimingChangedEventToClient(handle_,
                                                      last_vsync_ts +
                                                          prev_vperiod_ns);
    }

    // If staged_mode_config_id_ is nullopt that indicates a logic error.
    ALOGE_IF(!staged_mode_config_id_,
             "a_args.display_mode is set but staged_mode_config_id_ is not.");
    // Update the active_config_id and update the vsync period for the
    // VsyncWorker.
    configs_.active_config_id = staged_mode_config_id_.value_or(
        configs_.active_config_id);
    staged_mode_config_id_.reset();
    vsync_worker_->SetVsyncPeriodNs(a_args.display_mode->GetVSyncPeriodNs());
  }

  if (a_args.hdcp_content_type.has_value() ||
      a_args.content_protection.has_value()) {
    hdcpcon_->Requested();
  }
}

size_t HwcDisplay::GetNumAvailablePlanes() const {
  return pipeline_->GetUsablePlanes().first.size();
}

std::shared_ptr<BindingOwner<DrmPlane>> HwcDisplay::GetCursorPlane() const {
  return pipeline_->GetUsablePlanes().second;
}

bool HwcDisplay::IsCursorPlaneOff() const {
  return !pipeline_->UsesCursorPlane();
}

bool HwcDisplay::CtmByGpu() const {
  if (color_transform_is_identity_)
    return false;

  if (hwc_->GetResMan().UseColorPipeline())
    return false;

  if (GetPipe().crtc->Get()->GetCtmProperty() && !ctm_has_offset_)
    return false;

  if (hwc_->GetResMan().GetCtmHandling() == CtmHandling::kDrmOrIgnore)
    return false;

  return true;
}

bool HwcDisplay::ForcedScalingWithGpu() const {
  return hwc_->GetResMan().ForcedScalingWithGpu();
}

bool HwcDisplay::IsOutsidePlaneLimits(const HwcLayer *layer) const {
  if (!pipeline_) {
    return false;
  }
  return !pipeline_->FitsPlaneLimits(layer->GetLayerData(), GetSize());
}

bool HwcDisplay::IsWritebackSupported() {
  if (IsInHeadlessMode()) {
    return false;
  }

  return !is_virtual_ &&
         pipeline_->FindWritebackConnectorForPipeline() != nullptr;
}

bool HwcDisplay::SetWritebackEnabled(bool enabled) {
  if (IsInHeadlessMode()) {
    return false;
  }

  // Handle Disable
  if (!enabled) {
    pipeline_->writeback_connector = nullptr;
    return true;
  }

  // Handle Enable
  if (pipeline_->writeback_connector != nullptr) {
    return true;
  }

  auto *wb_connector = pipeline_->FindWritebackConnectorForPipeline();
  if (!wb_connector) {
    ALOGE("HwcDisplay: No writeback connector found");
    return false;
  }
  auto bound_connector = wb_connector->BindPipeline(pipeline_.get());
  if (!bound_connector) {
    ALOGE("HwcDisplay: Failed to bind writeback connector");
    return false;
  }
  pipeline_->writeback_connector = bound_connector;
  return true;
}

SharedFd HwcDisplay::GetWritebackBufferFence() {
  if (!writeback_complete_fence_) {
    ALOGE("HwcDisplay: No readback fence available for display");
    return nullptr;
  }

  return std::move(writeback_complete_fence_);
}

std::vector<const HwcLayer *> HwcDisplay::GetOrderLayersByZPos() const {
  std::vector<const HwcLayer *> ordered_layers;
  ordered_layers.reserve(layers_.size());

  for (const auto &[handle, layer] : layers_) {
    ordered_layers.emplace_back(&layer);
  }

  std::sort(std::begin(ordered_layers), std::end(ordered_layers),
            [](const HwcLayer *lhs, const HwcLayer *rhs) {
              // Cursor layers should always have highest zpos.
              if ((lhs->GetSfType() == CompositionType::kCursor) !=
                  (rhs->GetSfType() == CompositionType::kCursor)) {
                return rhs->GetSfType() == CompositionType::kCursor;
              }

              return lhs->GetZOrder() < rhs->GetZOrder();
            });

  return ordered_layers;
}

// Display primary values are coded as unsigned 16-bit values in units of
// 0.00002, where 0x0000 represents zero and 0xC350 represents 1.0000.
static uint64_t ToU16ColorValue(float in) {
  constexpr float kPrimariesFixedPoint = 50000.F;
  return static_cast<uint64_t>(kPrimariesFixedPoint * in);
}

void HwcDisplay::SetHdrOutputMetadata(ui::Hdr type) {
  hdr_metadata_ = std::make_shared<hdr_output_metadata>();
  hdr_metadata_->metadata_type = 0;
  auto *m = &hdr_metadata_->hdmi_metadata_type1;
  m->metadata_type = 0;

  switch (type) {
    case ui::Hdr::HDR10:
      m->eotf = 2;  // PQ
      break;
    case ui::Hdr::HLG:
      m->eotf = 3;  // HLG
      break;
    default:
      ALOGW("HDR type %d is not supported.", static_cast<int>(type));
      return;
  }

  // Most luminance values are coded as an unsigned 16-bit value in units of 1
  // cd/m2, where 0x0001 represents 1 cd/m2 and 0xFFFF represents 65535 cd/m2.
  std::vector<ui::Hdr> types;
  float hdr_luminance[3]{0.F, 0.F, 0.F};
  GetEdid()->GetHdrCapabilities(types, &hdr_luminance[0], &hdr_luminance[1],
                                &hdr_luminance[2]);
  m->max_display_mastering_luminance = m->max_cll = static_cast<uint64_t>(
      hdr_luminance[0]);
  m->max_fall = static_cast<uint64_t>(hdr_luminance[1]);
  // The min luminance value is coded as an unsigned 16-bit value in units of
  // 0.0001 cd/m2, where 0x0001 represents 0.0001 cd/m2 and 0xFFFF
  // represents 6.5535 cd/m2.
  m->min_display_mastering_luminance = static_cast<uint64_t>(hdr_luminance[2] *
                                                             10000.F);

  auto gamut = ColorGamut::BT2020();
  auto primaries = gamut.getPrimaries();
  m->display_primaries[0].x = ToU16ColorValue(primaries[0].x);
  m->display_primaries[0].y = ToU16ColorValue(primaries[0].y);
  m->display_primaries[1].x = ToU16ColorValue(primaries[1].x);
  m->display_primaries[1].y = ToU16ColorValue(primaries[1].y);
  m->display_primaries[2].x = ToU16ColorValue(primaries[2].x);
  m->display_primaries[2].y = ToU16ColorValue(primaries[2].y);

  auto whitePoint = gamut.getWhitePoint();
  m->white_point.x = ToU16ColorValue(whitePoint.x);
  m->white_point.y = ToU16ColorValue(whitePoint.y);
}

bool HwcDisplay::NeedsClientLayerUpdate() const {
  return std::any_of(layers_.begin(), layers_.end(), [](const auto &pair) {
    const auto &layer = pair.second;
    return layer.GetSfType() == CompositionType::kClient ||
           layer.GetValidatedType() == CompositionType::kClient;
  });
}

std::optional<LayerData> HwcDisplay::GetModesetLayerData(
    const HwcDisplayConfig *new_config) {
  const uint32_t new_width = new_config->mode.GetRawMode().hdisplay;
  const uint32_t new_height = new_config->mode.GetRawMode().vdisplay;

  const HwcDisplayConfig *active_config = GetCurrentConfig();
  if (client_layer_.IsLayerUsableAsDevice() && active_config &&
      // Reuse the client layer only when the CRTC is already active. After a
      // teardown (power-off), the cached buffer may contain stale content that
      // we do not want to rescan on modeset.
      GetPipe().atomic_commit_sink->IsActive() &&
      active_config->mode.GetRawMode().hdisplay == new_width &&
      active_config->mode.GetRawMode().vdisplay == new_height) {
    ALOGV("Use existing client_layer for config.");
    return GetClientLayerDataForPlane();
  }

  ALOGV("Allocate modeset buffer.");
  std::optional<BufferInfo>
      modeset_buffer = GetPipe().device->CreateBufferForModeset(new_width,
                                                                new_height);
  if (!modeset_buffer)
    return std::nullopt;

  auto modeset_layer = std::make_unique<HwcLayer>(this);
  modeset_layer->SetLayerProperties({
      .buffer = std::optional<HwcLayer::Buffer>({
          .bi = modeset_buffer.value(),
          .fb = GetPipe().importer->GetOrCreateFbId(&modeset_buffer.value()),
          .fence = {},
      }),
      .blend_mode = BufferBlendMode::kNone,
  });

  return modeset_layer->GetLayerData();
}

void HwcDisplay::SetConfigGroupsForActiveConfig() {
  const auto *active_config = GetCurrentConfig();
  if (!active_config) {
    ALOGW("Could not fetch active config for config group assignment.");
    return;
  }

  const std::optional<LayerData> modeset_layer_data = GetModesetLayerData(
      active_config);
  /* One line with the modes the driver refused to change to without a
   * modeset, and its errno: the reason a rate sits in a group of its own
   * (#681). */
  std::string refused;
  for (auto &[_, config] : configs_.hwc_configs) {
    AtomicCommitArgs commit_args = CreateModesetCommit(&config,
                                                       modeset_layer_data);
    commit_args.seamless = true;
    if (pipeline_->atomic_commit_sink->TestAtomicCommit(commit_args)) {
      config.group_id = active_config->group_id;
      continue;
    }
    const int test_errno = errno;
    refused += " " + config.mode.GetName() + " (errno " +
               std::to_string(test_errno) + ")";
  }
  ALOGI_IF(!refused.empty(), "Display %d: no seamless change from %s to:%s",
           static_cast<int>(handle_), active_config->mode.GetName().c_str(),
           refused.c_str());

  configs_.SanitizeGroups();
}

std::pair<uint32_t, uint32_t> HwcDisplay::GetSize() const {
  const auto *config = GetNextConfig();
  if (config == nullptr) {
    return std::make_pair(0, 0);
  }
  return std::make_pair(config->mode.GetRawMode().hdisplay,
                        config->mode.GetRawMode().vdisplay);
}

auto HwcDisplay::SetBrightness(float brightness) -> bool {
  if (!HasBacklight()) {
    return false;
  }
  return backlight_controller_->SetBrightness(
      brightness >= 0.0F ? std::optional<float>(brightness) : std::nullopt);
}

void HwcDisplay::LogModesOnHotplug() {
  if (!display_mode_reporter_) {
    return;
  }

  const HwcDisplay::DisplayType display_type = GetDisplayType();
  if (display_type != HwcDisplay::DisplayType::kInternal &&
      display_type != HwcDisplay::DisplayType::kExternal) {
    return;
  }

  using ModeAtom = DisplayHotplugConnectModeDetectedAtomReporter::Atom;
  std::vector<ModeAtom> submitted_atoms;
  for (const auto &[id, hwc_mode] : configs_.hwc_configs) {
    const DrmMode &mode = hwc_mode.mode;
    const drmModeModeInfo &raw_mode = mode.GetRawMode();
    const bool is_preferred = (raw_mode.type & DRM_MODE_TYPE_PREFERRED) != 0;

    constexpr float kMmPerInch = 25.4;
    const auto [width_mm, height_mm] = GetDisplayBoundsMm();
    int32_t dpi_x = -1;
    if (width_mm > 0) {
      dpi_x = static_cast<int32_t>(
          lround((static_cast<float>(raw_mode.hdisplay) * kMmPerInch) /
                 static_cast<float>(width_mm)));
    }
    int32_t dpi_y = dpi_x;
    if (height_mm > 0) {
      dpi_y = static_cast<int32_t>(
          lround((static_cast<float>(raw_mode.vdisplay) * kMmPerInch) /
                 static_cast<float>(height_mm)));
    }

    using AtomDisplayType = DisplayHotplugConnectModeDetectedAtomReporter::
        DisplayType;
    const ModeAtom atom =
        {.display_handle = handle_,
         .resolution_x = raw_mode.hdisplay,
         .resolution_y = raw_mode.vdisplay,
         .refresh_rate = static_cast<int32_t>(lround(mode.GetVRefresh())),
         .dpi_x = dpi_x,
         .dpi_y = dpi_y,
         .display_type = display_type == HwcDisplay::DisplayType::kInternal
                             ? AtomDisplayType::kInternal
                             : AtomDisplayType::kExternal,
         .is_preferred = is_preferred};

    if (std::find(submitted_atoms.begin(), submitted_atoms.end(), atom) !=
        submitted_atoms.end()) {
      continue;
    }

    display_mode_reporter_->PushAtom(atom);
    submitted_atoms.push_back(atom);
  }
}

void HwcDisplay::LogConfigResult(bool blocking, bool success) const {
  if (!config_result_reporter_) {
    return;
  }

  DisplayConfigurationResultReporter::DisplayType
      display_type = DisplayConfigurationResultReporter::DisplayType::
          kUnspecified;
  switch (GetDisplayType()) {
    case HwcDisplay::DisplayType::kInternal:
      display_type = DisplayConfigurationResultReporter::DisplayType::kInternal;
      break;
    case HwcDisplay::DisplayType::kExternal:
      display_type = DisplayConfigurationResultReporter::DisplayType::kExternal;
      break;
    default:
      display_type = DisplayConfigurationResultReporter::DisplayType::
          kUnspecified;
      break;
  }

  const DisplayConfigurationResultReporter::Atom atom{
      .display_handle = handle_,
      .success = success,
      .is_seamless = !blocking,
      .display_type = display_type,
  };
  config_result_reporter_->PushAtom(atom);
}

}  // namespace android::drm_hwcomposer
