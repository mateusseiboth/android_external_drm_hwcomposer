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

#undef NDEBUG /* Required for assert to work */

#define ATRACE_TAG ATRACE_TAG_GRAPHICS

#include "DrmAtomicStateManager.h"

#include <drm/drm_mode.h>
#include <sync/sync.h>
#include <utils/Trace.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>

#include "compositor/LayerData.h"
#include "compositor/LayerToPlaneJoiningPlan.h"
#include "drm/DrmConnector.h"
#include "drm/DrmCrtc.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmPlane.h"
#include "drm/DrmUnique.h"
#include "drm/ResourceManager.h"
#include "utils/ColorUtil.h"
#include "utils/fd.h"
#include "utils/log.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

/* A frame with layers on overlay planes (#351). */
static auto HasOverlayPlanes(const AtomicCommitArgs &args) -> bool {
  if (!args.composition) {
    return false;
  }
  const auto &plan = args.composition->plan;
  return std::any_of(plan.begin(), plan.end(), [](const auto &joining) {
    return joining.plane &&
           joining.plane->Get()->GetType() == DRM_PLANE_TYPE_OVERLAY;
  });
}

/* A commit that sets a mode or turns the CRTC on or off (#486). */
static auto ChangesCrtc(const AtomicCommitArgs &args) -> bool {
  return args.display_mode.has_value() || args.power_mode.has_value();
}

auto DrmAtomicStateManager::CreateInstance(DrmDisplayPipeline *pipe)
    -> std::unique_ptr<DrmAtomicStateManager> {
  auto dasm = std::unique_ptr<DrmAtomicStateManager>(
      new DrmAtomicStateManager());

  dasm->pipe_ = pipe;
  dasm->thread_ = std::thread(&DrmAtomicStateManager::ThreadFn, dasm.get());

  return dasm;
}

DrmAtomicStateManager::~DrmAtomicStateManager() {
  StopThread();
  thread_.join();
}

void DrmAtomicStateManager::WaitLastFrame() {
  SharedFd present_fence;
  {
    std::lock_guard lock(mutex_);
    present_fence = last_present_fence_;
  }

  if (present_fence) {
    // NOLINTNEXTLINE(misc-const-correctness)
    ATRACE_NAME("WaitPriorFramePresented");

    constexpr int kTimeoutMs = 500;
    const int err = sync_wait(*present_fence, kTimeoutMs);
    if (err != 0) {
      ALOGE("sync_wait(fd=%i) returned: %i (errno: %i)", *present_fence, err,
            errno);
    }

    // Lock again in case the helper thread cleaned this up while sync_waiting.
    std::lock_guard lock(mutex_);
    if (last_present_fence_) {
      CleanupPriorFrameResources();
    }
  }
}

void DrmAtomicStateManager::CleanFailedCommit() {
  // Disable the hw used by the last active composition. This allows us to
  // signal the release fences from that composition to avoid hanging.
  AtomicCommitArgs cl_args{};
  cl_args.composition = std::make_shared<LayerToPlaneJoiningPlan>();
  if (CommitFrame(cl_args, /* test_only */ false)) {
    ALOGE("Failed to clean-up active composition for pipeline %s",
          pipe_->connector->Get()->GetName().c_str());
  }
}

// NOLINTNEXTLINE (readability-function-cognitive-complexity): Fixme
std::optional<AtomicCommitResult> DrmAtomicStateManager::CommitFrame(
    AtomicCommitArgs &args, bool test_only) {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_CALL();

  // Clear args.power_mode if it's a no-op.
  CheckDoubleSettingState(args);

  if (!args.HasInputs()) {
    /* nothing to do */
    return AtomicCommitResult{};
  }

  if (!committed_frame_state_.crtc_active_state) {
    // Force args.power_mode if the display is not active and there are other
    // things to commit.
    args.power_mode = HwcDisplay::PowerMode::kOn;
  }

  auto atomic_request = GetAtomicModeReqForArgs(args);
  if (!atomic_request) {
    ALOGE("Failed to get property set");
    return std::nullopt;
  }

  /* A modeset only for a new mode or the screen going on or off. amdgpu
   * before DCN 3.2 rebuilds every plane of a commit that allows one, waiting
   * for every CRTC's pending flip first: with two screens each page flip took
   * a whole refresh. A commit that still turns out to need one is retried with
   * it below. A seamless commit never gets one before its own fallback: its
   * test decides whether two modes share a config group, and passing it with
   * a modeset allowed put modes in one group that only a full modeset can
   * switch (the "Seamless commit failed" on the next frame rate change). */
  const bool modeset = !args.seamless && (args.display_mode.has_value() ||
                                          args.power_mode.has_value());
  /* A layout on overlay planes that the driver refuses without a modeset goes
   * to the GPU instead (#351): its test fails, so the planner falls back
   * within validateDisplay. With the retry its test passed, and every change
   * of layout then cost a full modeset of the panel at present: a blank
   * screen, and on AMD a reprogrammed display pipe each time. */
  const bool modeset_fallback = !modeset && !args.seamless &&
                                !HasOverlayPlanes(args);
  uint32_t flags = modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0U;
  const int error_buf_max_size = 64;
  char err_buf[error_buf_max_size];
  auto *drm = pipe_->device;

  if (test_only) {
    ATRACE_NAME("TestOnlyCommit");
    auto err = drmModeAtomicCommit(*drm->GetFd(),
                                   atomic_request->property_set.get(),
                                   flags | DRM_MODE_ATOMIC_TEST_ONLY, drm);
    if (err != 0 && modeset_fallback) {
      err = drmModeAtomicCommit(*drm->GetFd(),
                                atomic_request->property_set.get(),
                                DRM_MODE_ATOMIC_ALLOW_MODESET |
                                    DRM_MODE_ATOMIC_TEST_ONLY,
                                drm);
    }

    ALOGV_IF(err != 0, "Test-only seamless=%d ret=%d errno=%d strerror=%s\n",
             args.seamless, err, errno,
             strerror_r(errno, err_buf, error_buf_max_size));
    return err == 0 ? std::make_optional<AtomicCommitResult>() : std::nullopt;
  }

  WaitLastFrame();

  if (TurnVrrOffAlone(args)) {
    atomic_request->new_frame_state.vrr_enabled = false;
  }

  bool nonblock = !args.blocking && !args.power_mode;

  flags |= nonblock ? DRM_MODE_ATOMIC_NONBLOCK : 0U;
  int err = 0;
  {
    ATRACE_NAME((nonblock ? "Commit_nonblock" : "Commit_block"));
    err = drmModeAtomicCommit(*drm->GetFd(), atomic_request->property_set.get(),
                              flags, drm);
  }

  if (err != 0 && modeset_fallback) {
    ATRACE_NAME("ModesetFallbackCommit");
    const int first_errno = errno;
    err = drmModeAtomicCommit(*drm->GetFd(), atomic_request->property_set.get(),
                              flags | DRM_MODE_ATOMIC_ALLOW_MODESET, drm);
    static std::atomic<uint32_t> fallbacks;
    const uint32_t count = ++fallbacks;
    ALOGW_IF(IsLogDue(count),
             "Commit without modeset failed (errno %d), retried allowing one: "
             "ret=%d (%u times)",
             first_errno, err, count);
  }

  if (err != 0 && args.seamless) {
    ALOGE(
        "Seamless commit failed, retrying a full modeset (visual artifacts may "
        "be observed). Error: %s",
        strerror_r(errno, err_buf, error_buf_max_size));

    ATRACE_NAME("SeamlessFallbackFullModesetCommit");

    err = drmModeAtomicCommit(*drm->GetFd(), atomic_request->property_set.get(),
                              flags | DRM_MODE_ATOMIC_ALLOW_MODESET, drm);
  }

  if (err != 0) {
    ALOGE("Failed to commit pset ret=%d errno=%d strerror=%s\n", err, errno,
          strerror_r(errno, err_buf, error_buf_max_size));
    return std::nullopt;
  }

  AtomicCommitResult result;
  result.present_fence = MakeSharedFd(atomic_request->out_fence_address);

  // Store the writeback fence if this operation used a writeback connector
  if (pipe_->writeback_connector && args.writeback_fb) {
    result.writeback_complete_fence = MakeSharedFd(
        atomic_request->wb_fence_address);
  }

  LogVrrChange(committed_frame_state_.vrr_enabled,
               atomic_request->new_frame_state.vrr_enabled);
  committed_frame_state_ = std::move(atomic_request->new_frame_state);

  if (args.display_mode) {
    auto raw_mode = args.display_mode.value().GetRawMode();
    whole_display_rect_.i_rect = {0, 0, raw_mode.hdisplay, raw_mode.vdisplay};
  }

  if (nonblock) {
    {
      const std::lock_guard lock(mutex_);
      last_present_fence_ = result.present_fence;
      frame_objects_.emplace(std::move(atomic_request->used_kms_objects));
      frames_staged_++;
    }
    cv_.notify_all();
  } else {
    const std::lock_guard lock(mutex_);
    last_present_fence_ = {};
    frame_objects_ = {};
    frame_objects_.emplace(std::move(atomic_request->used_kms_objects));
  }

  return result;
}

void DrmAtomicStateManager::CheckDoubleSettingState(
    AtomicCommitArgs &args) const {
  if (args.power_mode) {
    bool is_active = *args.power_mode != HwcDisplay::PowerMode::kOff;
    if (is_active == committed_frame_state_.crtc_active_state) {
      /* Don't set the same state twice */
      args.power_mode.reset();
    }
  }
}

bool DrmAtomicStateManager::SetWriteBackFenceIfNeeded(
    const AtomicCommitArgs &args, AtomicRequest &request) {
  if (!pipe_->writeback_connector || !args.writeback_fb) {
    return true;
  }
  auto *crtc = pipe_->crtc->Get();

  if (!pipe_->writeback_connector->Get()
           ->GetCrtcIdProperty()
           .AtomicSet(*request.property_set, crtc->GetId())) {
    ALOGE("DrmAtomicStateManager: Failed to set writeback CRTC_ID property");
    return false;
  }

  if (!pipe_->writeback_connector->Get()
           ->GetWritebackFbIdProperty()
           .AtomicSet(*request.property_set, args.writeback_fb->GetFbId())) {
    ALOGE("DrmAtomicStateManager: Failed to set writeback FB_ID property");
    return false;
  }

  if (!pipe_->writeback_connector->Get()
           ->GetWritebackOutFenceProperty()
           .AtomicSet(*request.property_set,
                      uint64_t(&request.wb_fence_address))) {
    ALOGE(
        "DrmAtomicStateManager: Failed to set writeback OUT_FENCE_PTR "
        "property");
    return false;
  }

  // Wait on input fence if provided
  if (args.writeback_release_fence) {
    ATRACE_NAME("WritebackFenceWait");
    sync_wait(*args.writeback_release_fence, -1);
  }

  return true;
}

bool DrmAtomicStateManager::SetOutputFence(AtomicRequest &request) {
  auto *crtc = pipe_->crtc->Get();

  return crtc->GetOutFencePtrProperty()
      .AtomicSet(*request.property_set, uint64_t(&request.out_fence_address));
}

bool DrmAtomicStateManager::SetActiveIfNeeded(const AtomicCommitArgs &args,
                                              AtomicRequest &request) {
  if (!args.power_mode) {
    return true;
  }
  auto *crtc = pipe_->crtc->Get();
  auto *connector = pipe_->connector->Get();
  bool active = *args.power_mode != HwcDisplay::PowerMode::kOff;
  request.new_frame_state.crtc_active_state = active;
  if (!crtc->GetActiveProperty().AtomicSet(*request.property_set,
                                           active ? 1 : 0) ||
      !connector->GetCrtcIdProperty().AtomicSet(*request.property_set,
                                                crtc->GetId())) {
    return false;
  }
  if (!active && args.teardown) {
    if (!connector->GetCrtcIdProperty().AtomicSet(*request.property_set, 0) ||
        !crtc->GetModeProperty().AtomicSet(*request.property_set, 0)) {
      return false;
    }
  }

  return true;
}

bool DrmAtomicStateManager::SetDisplayModeIfNeeded(const AtomicCommitArgs &args,
                                                   AtomicRequest &request) {
  if (!args.display_mode) {
    return true;
  }

  auto *drm = pipe_->device;
  auto mode_blob = args.display_mode.value().CreateModeBlob(*drm);

  if (!mode_blob) {
    ALOGE("Failed to create mode_blob");
    return false;
  }

  auto *crtc = pipe_->crtc->Get();
  if (!crtc->GetModeProperty().AtomicSet(*request.property_set, *mode_blob)) {
    return false;
  }
  request.used_kms_objects.blobs.emplace_back(std::move(mode_blob));
  return true;
}

/*
 * Variable refresh (#351) on a sink that can vary it (vrr_capable), while the
 * mode is the fastest of its size: SurfaceFlinger then has no rate to keep, and
 * the panel refreshes when a frame is ready (48 to 180 Hz on a ROG Flow Z13).
 * A slower mode is a rate SurfaceFlinger chose for a video, and with
 * amdgpu.freesync_video those modes are the same timing with a longer vertical
 * blank: VRR stays off and the mode keeps its exact rate. Off with
 * vendor.hwc.drm.vrr=0 or persist.sys.pc.display.vrr=false (Settings).
 *
 * A commit that sets a mode or turns the CRTC on or off leaves VRR off, and the
 * next frame turns it on (#486). amdgpu takes what VRR needs while it is on (a
 * vblank reference, Panel Replay held off) only when VRR goes from off to on
 * on a lit CRTC, for the display stream it has then. Kept on across a modeset,
 * the new stream had VRR with Panel Replay allowed. Kept on across screen off
 * and suspend, amdgpu replayed the off to on step at resume on the dark CRTC
 * (its WARN in amdgpu_dm_handle_vrr_transition, once per resume), and the
 * screen came back with VRR on for a stream amdgpu never set up for it, with
 * Panel Replay not held off: the panel lagged badly after a suspend. VRR also
 * goes off in a commit of its own before such a commit, see TurnVrrOffAlone().
 */
bool DrmAtomicStateManager::SetVrrIfNeeded(const AtomicCommitArgs &args,
                                           AtomicRequest &request) {
  auto *crtc = pipe_->crtc->Get();
  if (!crtc->GetVrrEnabledProperty()) {
    return true;
  }
  /* vrr_capable comes from the EDID of the sink plugged in now: read again at
   * every mode set and whenever the screen turns on. */
  if (args.display_mode || args.power_mode == HwcDisplay::PowerMode::kOn) {
    vrr_capable_ = pipe_->connector->Get()->IsVrrCapable();
    if (vrr_capable_) {
      Properties::SetVrrCapableSeen();
    }
    /* A new mode or sink: whether VRR goes on without a modeset is tested
     * again, see CanTurnVrrOnAlone(). */
    vrr_needs_modeset_ = false;
  }
  if (args.display_mode) {
    const auto &mode = *args.display_mode;
    float fastest = 0.0F;
    for (const auto &other : pipe_->connector->Get()->GetModes()) {
      if (other.SameSize(mode)) {
        fastest = std::max(fastest, other.GetVRefresh());
      }
    }
    constexpr float kSameRateHz = 0.5F;
    vrr_mode_is_fastest_ = mode.GetVRefresh() + kSameRateHz >= fastest;
  }
  bool enabled = !ChangesCrtc(args) && vrr_capable_ && vrr_mode_is_fastest_ &&
                 !vrr_needs_modeset_ && Properties::IsVrrAllowed();
  auto &committed = request.new_frame_state.vrr_enabled;
  if (enabled && !committed.value_or(false) && !CanTurnVrrOnAlone()) {
    vrr_needs_modeset_ = true;
    enabled = false;
  }
  if (committed && *committed == enabled) {
    return true;
  }
  if (!crtc->GetVrrEnabledProperty().AtomicSet(*request.property_set,
                                               enabled ? 1 : 0)) {
    return false;
  }
  committed = enabled;
  return true;
}

/*
 * Whether the driver turns VRR on in a commit without a modeset (#661). A test
 * commit with VRR_ENABLED alone, before the frame that would turn it on. i915
 * refused it with EINVAL on the eDP panel of a ThinkPad P14s Gen 6 (Arrow
 * Lake, display version 14): there VRR turns PSR off, which changes the pipe's
 * set context latency (Wa_14015401596), and a fastset cannot change that. The
 * frame that turned VRR on then went through the modeset fallback, and the
 * next change between 60 and 120 Hz turned it off through the seamless
 * fallback: two full modesets, the panel black for a second or more each time
 * typing woke SurfaceFlinger from its idle rate. VRR then stays off until the
 * next mode set, and the rate changes stay seamless. amdgpu turns VRR on in a
 * page flip.
 */
bool DrmAtomicStateManager::CanTurnVrrOnAlone() {
  auto *crtc = pipe_->crtc->Get();
  auto property_set = MakeDrmModeAtomicReqUnique();
  if (!property_set ||
      !crtc->GetVrrEnabledProperty().AtomicSet(*property_set, 1)) {
    return false;
  }
  auto *drm = pipe_->device;
  if (drmModeAtomicCommit(*drm->GetFd(), property_set.get(),
                          DRM_MODE_ATOMIC_TEST_ONLY, drm) == 0) {
    return true;
  }
  const int refused_errno = errno;
  static std::atomic<uint32_t> refusals;
  const uint32_t count = ++refusals;
  ALOGI_IF(IsLogDue(count),
           "VRR stays off on %s: the driver needs a modeset to turn it on "
           "(errno %d, %u times)",
           pipe_->connector->Get()->GetName().c_str(), refused_errno, count);
  return false;
}

/*
 * Before a commit that sets a mode or turns the CRTC off, VRR goes off in a
 * blocking commit of its own while the CRTC is still lit (#486): amdgpu then
 * drops its vblank reference and the Panel Replay block of the stream it is
 * about to replace. In the same commit as the screen turning off it would not
 * count, since amdgpu keeps the VRR state of a dark CRTC as it was, and resume
 * replayed it. Returns whether VRR is now off.
 */
/*
 * One line each time VRR_ENABLED changes on the screen (#486): a log then shows
 * whether variable refresh was on, which no other part of Android can tell,
 * since SurfaceFlinger and its refresh rate overlay only know the mode's rate.
 * It changes at a mode set, at screen on and off and with the Settings switch.
 */
void DrmAtomicStateManager::LogVrrChange(std::optional<bool> before,
                                         std::optional<bool> after) {
  if (!after || before.value_or(false) == *after) {
    return;
  }
  ALOGI("VRR %s on %s", *after ? "on" : "off",
        pipe_->connector->Get()->GetName().c_str());
}

bool DrmAtomicStateManager::TurnVrrOffAlone(const AtomicCommitArgs &args) {
  auto *crtc = pipe_->crtc->Get();
  if (!ChangesCrtc(args) || !crtc->GetVrrEnabledProperty() ||
      !committed_frame_state_.crtc_active_state ||
      !committed_frame_state_.vrr_enabled.value_or(false)) {
    return false;
  }
  auto property_set = MakeDrmModeAtomicReqUnique();
  if (!property_set ||
      !crtc->GetVrrEnabledProperty().AtomicSet(*property_set, 0)) {
    return false;
  }
  auto *drm = pipe_->device;
  if (drmModeAtomicCommit(*drm->GetFd(), property_set.get(), 0, drm) != 0) {
    ALOGW("Failed to turn VRR off before the mode set: errno %d", errno);
    return false;
  }
  LogVrrChange(committed_frame_state_.vrr_enabled, false);
  committed_frame_state_.vrr_enabled = false;
  return true;
}

bool DrmAtomicStateManager::SetCtmIfNeeded(const AtomicCommitArgs &args,
                                           AtomicRequest &request) {
  auto *crtc = pipe_->crtc->Get();
  if (!args.color_matrix || !crtc->GetCtmProperty()) {
    return true;
  }

  auto *drm = pipe_->device;
  if (drm->GetResMan().UseColorPipeline()) {
    return crtc->GetCtmProperty().AtomicSet(*request.property_set, 0);
  }
  auto drm_color_matrix = ColorUtil::ToColorTransform3x3(args.color_matrix);
  /* The same matrix again: a new blob would still be a color change to the
   * kernel. amdgpu then waits for every CRTC's pending flip before the commit
   * (do_aquire_global_lock), so with two screens each commit took a whole
   * refresh and both ran at half rate. */
  const auto &committed = request.new_frame_state.ctm;
  if (drm_color_matrix && committed &&
      memcmp(drm_color_matrix.get(), committed.get(), sizeof(drm_color_ctm)) ==
          0) {
    return true;
  }
  auto ctm_blob = drm->RegisterUserPropertyBlob(drm_color_matrix.get(),
                                                sizeof(drm_color_ctm));
  if (!ctm_blob) {
    ALOGE("Failed to create CTM blob");
    return false;
  }

  if (!crtc->GetCtmProperty().AtomicSet(*request.property_set, *ctm_blob)) {
    return false;
  }

  request.used_kms_objects.blobs.emplace_back(std::move(ctm_blob));
  request.new_frame_state.ctm = std::move(drm_color_matrix);
  return true;
}

bool DrmAtomicStateManager::SetColorSpaceIfNeeded(const AtomicCommitArgs &args,
                                                  AtomicRequest &request) {
  auto *connector = pipe_->connector->Get();
  if (!args.colorspace || !connector->GetColorspaceProperty()) {
    return true;
  }

  return connector->GetColorspaceProperty()
      .AtomicSet(*request.property_set,
                 connector->GetColorspacePropertyValue(*args.colorspace));
}

bool DrmAtomicStateManager::SetContentTypeIfNeeded(const AtomicCommitArgs &args,
                                                   AtomicRequest &request) {
  auto *connector = pipe_->connector->Get();
  if (!args.content_type || !connector->GetContentTypeProperty()) {
    return true;
  }
  return connector->GetContentTypeProperty().AtomicSet(*request.property_set,
                                                       static_cast<uint64_t>(
                                                           *args.content_type));
}

bool DrmAtomicStateManager::SetContentProtectionIfNeeded(
    const AtomicCommitArgs &args, AtomicRequest &request) {
  auto *connector = pipe_->connector->Get();
  if (!args.content_protection.has_value() ||
      !args.hdcp_content_type.has_value() ||
      !connector->GetContentProtectionProperty() ||
      !connector->GetHdcpContentTypeProperty()) {
    return true;
  }
  if (!connector->GetContentProtectionProperty()
           .AtomicSet(*request.property_set,
                      static_cast<uint64_t>(args.content_protection.value()))) {
    return false;
  }
  return connector->GetHdcpContentTypeProperty()
      .AtomicSet(*request.property_set,
                 static_cast<uint64_t>(args.hdcp_content_type.value()));
}

bool DrmAtomicStateManager::SetHdrMetadataIfNeeded(const AtomicCommitArgs &args,
                                                   AtomicRequest &request) {
  auto *connector = pipe_->connector->Get();
  if (!args.hdr_metadata || !connector->GetHdrOutputMetadataProperty()) {
    return true;
  }

  auto *drm = pipe_->device;
  auto hdr_metadata_blob = drm->RegisterUserPropertyBlob(
      args.hdr_metadata.get(), sizeof(hdr_output_metadata));
  if (!hdr_metadata_blob) {
    ALOGE("Failed to create %s blob",
          connector->GetHdrOutputMetadataProperty().GetName().c_str());
    return false;
  }

  if (!connector->GetHdrOutputMetadataProperty()
           .AtomicSet(*request.property_set, *hdr_metadata_blob)) {
    return false;
  }
  request.used_kms_objects.blobs.emplace_back(std::move(hdr_metadata_blob));

  return true;
}

bool DrmAtomicStateManager::SetMinBpcIfNeeded(const AtomicCommitArgs &args,
                                              AtomicRequest &request) {
  auto *connector = pipe_->connector->Get();
  if (!args.min_bpc || !connector->GetMinBpcProperty()) {
    return true;
  }

  int err = 0;
  uint64_t range_min = 0;
  uint64_t range_max = 0;
  std::tie(err, range_min) = connector->GetMinBpcProperty().RangeMin();
  if (err != 0) {
    return false;
  }

  std::tie(err, range_max) = connector->GetMinBpcProperty().RangeMax();
  if (err != 0) {
    return false;
  }

  // Adjust requested min bpc to be within the property range
  int32_t min_bpc_val = std::max(args.min_bpc.value(),
                                 static_cast<int32_t>(range_min));
  min_bpc_val = std::min(min_bpc_val, static_cast<int32_t>(range_max));
  return connector->GetMinBpcProperty().AtomicSet(*request.property_set,
                                                  min_bpc_val);
}

bool DrmAtomicStateManager::SetCompositionIfNeeded(const AtomicCommitArgs &args,
                                                   AtomicRequest &request) {
  if (!args.composition) {
    return true;
  }

  // Initialize the list of unused planes to all the planes used in the
  // previous frame.
  auto unused_planes = committed_frame_state_.used_planes;
  // Clear the list of planes for the next frame. It will be repopulated below.
  request.new_frame_state.used_planes.clear();

  for (auto &joining : args.composition->plan) {
    DrmPlane *plane = joining.plane->Get();
    LayerData &layer = joining.layer;

    request.used_kms_objects.framebuffers.emplace_back(layer.fb);
    request.new_frame_state.used_planes.emplace_back(joining.plane);

    /* Remove from 'unused' list, since plane is re-used */
    auto &v = unused_planes;
    v.erase(std::remove(v.begin(), v.end(), joining.plane), v.end());

    DrmModeUserPropertyBlobUnique damage_blob;
    auto *crtc = pipe_->crtc->Get();

    DstRectInfo display_rect_info = whole_display_rect_;
    if (args.display_mode) {
      auto raw_mode = args.display_mode.value().GetRawMode();
      display_rect_info.i_rect = {0, 0, raw_mode.hdisplay, raw_mode.vdisplay};
    }

    if (plane->AtomicSetState(*request.property_set, layer, joining.z_pos,
                              crtc->GetId(), display_rect_info,
                              damage_blob) != 0) {
      return false;
    }
    request.used_kms_objects.blobs.emplace_back(std::move(damage_blob));

    auto *drm = pipe_->device;
    if (drm->GetResMan().UseColorPipeline() && plane->HasColorPipeline()) {
      std::shared_ptr<drm_color_ctm_3x4> drm_color_matrix = ColorUtil::
          GamutAdjustIfNeeded(layer.colorspace,
                              args.colorspace.value_or(Colorspace::kDefault),
                              args.color_matrix, color_transform_map_);
      DrmModeUserPropertyBlobUnique ctm_3x4_blob;
      if (drm_color_matrix) {
        ctm_3x4_blob = drm->RegisterUserPropertyBlob(drm_color_matrix.get(),
                                                     sizeof(drm_color_ctm_3x4));
      }

      const auto &[degamma_lut, gamma_lut] = ColorUtil::
          Get1DLutsIfNeeded(layer.transfer_func,
                            args.transfer_func.value_or(
                                TransferFunction::kUnknown),
                            plane->GetDegamma1DLutSize(),
                            plane->GetGamma1DLutSize(), degamma_lut_1d_map_,
                            gamma_lut_1d_map_);
      DrmModeUserPropertyBlobUnique degamma_lut_blob;
      DrmModeUserPropertyBlobUnique gamma_lut_blob;
      if (!degamma_lut.empty()) {
        degamma_lut_blob = drm->RegisterUserPropertyBlob(
            degamma_lut.data(),
            sizeof(drm_color_lut32) * plane->GetDegamma1DLutSize());
      }
      if (!gamma_lut.empty()) {
        gamma_lut_blob = drm->RegisterUserPropertyBlob(
            gamma_lut.data(),
            sizeof(drm_color_lut32) * plane->GetGamma1DLutSize());
      }
      if (plane->AtomicSetColorPipeline(*request.property_set, ctm_3x4_blob,
                                        degamma_lut_blob,
                                        gamma_lut_blob) != 0) {
        return false;
      }
      request.used_kms_objects.blobs.emplace_back(std::move(ctm_3x4_blob));
      request.used_kms_objects.blobs.emplace_back(std::move(gamma_lut_blob));
      request.used_kms_objects.blobs.emplace_back(std::move(degamma_lut_blob));
    }
  }

  // Disable all planes that were used in the previous commit which are no
  // longer being used.
  return std::all_of(unused_planes.begin(), unused_planes.end(),
                     [&request](auto &plane) {
                       return plane->Get()->AtomicDisablePlane(
                                  *request.property_set) == 0;
                     });
}

std::unique_ptr<DrmAtomicStateManager::AtomicRequest>
DrmAtomicStateManager::GetAtomicModeReqForArgs(AtomicCommitArgs &args) {
  ATRACE_CALL();
  auto atomic_request = std::make_unique<AtomicRequest>();
  atomic_request->property_set = MakeDrmModeAtomicReqUnique();
  if (!atomic_request->property_set) {
    ALOGE("Failed to allocate property set");
    return nullptr;
  }

  // Initialize to the current state, and update as needed with the below
  // helpers.
  atomic_request->new_frame_state = committed_frame_state_;

  if (!SetWriteBackFenceIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set writeback fence");
    return nullptr;
  }

  if (!SetOutputFence(*atomic_request)) {
    ALOGE("Failed to set output fence");
    return nullptr;
  }

  if (!SetActiveIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set active");
    return nullptr;
  }

  if (!SetDisplayModeIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set display mode");
    return nullptr;
  }

  if (!SetCtmIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set CTM blob");
    return nullptr;
  }

  if (!SetVrrIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set VRR_ENABLED");
    return nullptr;
  }

  if (!SetColorSpaceIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set color space");
    return nullptr;
  }

  if (!SetContentTypeIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set content type");
    return nullptr;
  }

  if (!SetContentProtectionIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set Content Protection and HDCP Content Type");
    return nullptr;
  }

  if (!SetHdrMetadataIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set HDR metadata");
    return nullptr;
  }

  if (!SetMinBpcIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set min BPC");
    return nullptr;
  }
  if (!SetCompositionIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set composition");
    return nullptr;
  }

  return atomic_request;
}

void DrmAtomicStateManager::StopThread() {
  {
    const std::lock_guard lock(mutex_);
    exit_thread_ = true;
  }
  cv_.notify_all();
}

void DrmAtomicStateManager::ThreadFn() {
  int tracking_at_the_moment = -1;

  for (;;) {
    SharedFd present_fence;

    {
      std::unique_lock lk(mutex_);
      base::ScopedLockAssertion lock_assertion(mutex_);
      cv_.wait(lk);

      if (exit_thread_)
        break;

      if (frames_staged_ <= tracking_at_the_moment)
        continue;

      tracking_at_the_moment = frames_staged_;

      present_fence = last_present_fence_;
      if (!present_fence)
        continue;
    }

    {
      // NOLINTNEXTLINE(misc-const-correctness)
      ATRACE_NAME("AsyncWaitForBuffersSwap");
      constexpr int kTimeoutMs = 500;
      auto err = sync_wait(*present_fence, kTimeoutMs);
      if (err != 0) {
        ALOGE("sync_wait(fd=%i) returned: %i (errno: %i)", *present_fence, err,
              errno);
      }
    }

    {
      const std::lock_guard lk(mutex_);
      if (exit_thread_)
        break;

      /* If resources is already cleaned-up by main thread, skip */
      if (tracking_at_the_moment > frames_tracked_)
        CleanupPriorFrameResources();
    }
  }

  ALOGI("DrmAtomicStateManager thread exit");
}

void DrmAtomicStateManager::CleanupPriorFrameResources() {
  assert(frames_staged_ - frames_tracked_ == 1);
  assert(last_present_fence_);
  assert(frame_objects_.size() > 1);

  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("CleanupPriorFrameResources");
  frames_tracked_++;
  frame_objects_.pop();
  last_present_fence_ = {};
}

bool DrmAtomicStateManager::TestAtomicCommit(AtomicCommitArgs &args) {
  auto result = CommitFrame(args, /* test_only */ true);
  return result.has_value();
}

std::optional<AtomicCommitResult> DrmAtomicStateManager::ExecuteAtomicCommit(
    AtomicCommitArgs &args) {
  auto result = CommitFrame(args, /* test_only */ false);
  if (result) {
    return result;
  }

  ALOGE("Composite failed for pipeline %s",
        pipe_->connector->Get()->GetName().c_str());
  CleanFailedCommit();
  return std::nullopt;
}

bool DrmAtomicStateManager::IsActive() const {
  return committed_frame_state_.crtc_active_state;
}

}  // namespace android::drm_hwcomposer
