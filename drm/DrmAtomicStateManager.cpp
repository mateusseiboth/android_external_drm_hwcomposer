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

/* Both set and the same timing (#661). */
static auto SameMode(const std::optional<DrmMode> &a,
                     const std::optional<DrmMode> &b) -> bool {
  return a && b && *a == b->GetRawMode();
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

  if (!test_only) {
    WaitLastFrame();
    /* Both commit before the request is built, which starts from what they
     * leave committed (#486, #661). */
    TurnVrrOffAlone(args);
    FollowVrrSwitch(args);
    /* Another mode family: VRR gets a new try where it was refused. */
    if (args.display_mode && !args.seamless &&
        !SameMode(args.vrr_mode, committed_frame_state_.vrr_mode)) {
      vrr_refused_ = false;
    }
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

  /* A driver that refuses VRR even within a mode set gets the same mode set
   * with VRR off, the fallback for it (#661). */
  if (err != 0 && modeset &&
      atomic_request->new_frame_state.vrr_enabled.value_or(false)) {
    ALOGW("Mode set with VRR on refused on %s (errno %d): VRR stays off",
          pipe_->connector->Get()->GetName().c_str(), errno);
    vrr_refused_ = true;
    atomic_request = GetAtomicModeReqForArgs(args);
    if (!atomic_request) {
      return std::nullopt;
    }
    err = drmModeAtomicCommit(*drm->GetFd(), atomic_request->property_set.get(),
                              flags, drm);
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

  NoteVrrChange(committed_frame_state_.vrr_enabled,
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

/*
 * Variable refresh (#351, #661) on a sink that can vary it (vrr_capable).
 *
 * VRR_ENABLED changes only in a commit that sets a mode or turns the CRTC on
 * or off, the way ChromeOS sets it, never in a page flip. i915 counts every
 * change of it as a mode change (intel_vrr_check_modeset), and a fastset can
 * take it only where nothing else moves: on the eDP panel of a ThinkPad P14s
 * Gen 6 (Arrow Lake, display version 14) VRR turns PSR off, which changes the
 * pipe's set context latency (Wa_14015401596), so VRR on or off needed a full
 * modeset there. Toggled around each change between 60 and 120 Hz, that was
 * two modesets, the panel black for a second or more each time typing woke
 * SurfaceFlinger from its idle rate.
 *
 * A mode set with VRR wanted runs the config group's fastest mode of that
 * size (args.vrr_mode) with VRR on in the same commit. While VRR is on, a
 * seamless change within that group sets no mode: KMS keeps the fastest mode,
 * SurfaceFlinger paces its frames at the rate it picked, and the panel
 * refreshes when a frame is ready. A rate change is then frame pacing alone,
 * on every driver, and amdgpu's freesync_video rates for a video are paced the
 * same way instead of turning VRR off.
 *
 * Off with vendor.hwc.drm.vrr=0 or persist.sys.pc.display.vrr=false
 * (Settings), see FollowVrrSwitch(). A driver that refuses VRR even within a
 * mode set gets the same mode set with VRR off, and VRR stays off until the
 * switch or the mode changes.
 */
bool DrmAtomicStateManager::WantsVrr(const KmsState &state) const {
  return state.vrr_capable && state.vrr_mode && state.requested_mode &&
         state.vrr_mode->SameSize(*state.requested_mode) && !vrr_refused_ &&
         Properties::IsVrrAllowed();
}

auto DrmAtomicStateManager::PlanModeAndVrr(const AtomicCommitArgs &args,
                                           KmsState &state) const
    -> ModeAndVrr {
  ModeAndVrr plan;
  const bool has_vrr = static_cast<bool>(
      pipe_->crtc->Get()->GetVrrEnabledProperty());
  if (args.display_mode) {
    state.requested_mode = args.display_mode;
    state.vrr_mode = args.vrr_mode;
    /* vrr_capable comes from the EDID of the sink plugged in now. */
    state.vrr_capable = has_vrr && pipe_->connector->Get()->IsVrrCapable();
    if (state.vrr_capable) {
      Properties::SetVrrCapableSeen();
    }
  }
  if (args.power_mode == HwcDisplay::PowerMode::kOff) {
    if (has_vrr) {
      plan.vrr = false;
    }
    return plan;
  }
  const bool full = (args.display_mode && !args.seamless) ||
                    args.power_mode == HwcDisplay::PowerMode::kOn;
  if (full) {
    const bool vrr = has_vrr && WantsVrr(state);
    const auto &mode = vrr ? state.vrr_mode : state.requested_mode;
    if (args.display_mode || !SameMode(mode, state.kms_mode)) {
      plan.mode = mode;
    }
    if (has_vrr) {
      plan.vrr = vrr;
    }
    return plan;
  }
  if (!args.display_mode) {
    return plan;
  }
  /* A seamless change while VRR is on: within the group of the mode KMS runs,
   * KMS keeps it and only the frame pacing changes. */
  const bool vrr_on = state.vrr_enabled.value_or(false);
  if (vrr_on && SameMode(state.vrr_mode, state.kms_mode)) {
    return plan;
  }
  plan.mode = args.display_mode;
  /* Out of that group VRR cannot stay on: the commit fails as a seamless one
   * on a driver that needs a modeset for it, and the seamless fallback below
   * makes it a mode set. */
  if (vrr_on) {
    plan.vrr = false;
  }
  return plan;
}

bool DrmAtomicStateManager::SetDisplayModeIfNeeded(const ModeAndVrr &plan,
                                                   AtomicRequest &request) {
  if (!plan.mode) {
    return true;
  }

  auto *drm = pipe_->device;
  auto mode_blob = plan.mode->CreateModeBlob(*drm);

  if (!mode_blob) {
    ALOGE("Failed to create mode_blob");
    return false;
  }

  auto *crtc = pipe_->crtc->Get();
  if (!crtc->GetModeProperty().AtomicSet(*request.property_set, *mode_blob)) {
    return false;
  }
  request.used_kms_objects.blobs.emplace_back(std::move(mode_blob));
  request.new_frame_state.kms_mode = plan.mode;
  return true;
}

bool DrmAtomicStateManager::SetVrrIfNeeded(const ModeAndVrr &plan,
                                           AtomicRequest &request) {
  if (!plan.vrr) {
    return true;
  }
  auto &committed = request.new_frame_state.vrr_enabled;
  if (committed && *committed == *plan.vrr) {
    return true;
  }
  if (!pipe_->crtc->Get()
           ->GetVrrEnabledProperty()
           .AtomicSet(*request.property_set, *plan.vrr ? 1 : 0)) {
    return false;
  }
  committed = plan.vrr;
  return true;
}

/*
 * One line each time VRR_ENABLED changes on the screen (#486): a log then shows
 * whether variable refresh was on, which no other part of Android can tell,
 * since SurfaceFlinger and its refresh rate overlay only know the mode's rate.
 * It changes at a mode set, at screen on and off and with the Settings switch.
 * The vsync thread reads it too (VSyncWorker, #681).
 */
void DrmAtomicStateManager::NoteVrrChange(std::optional<bool> before,
                                          std::optional<bool> after) {
  if (after) {
    vrr_active_->store(*after);
  }
  if (!after || before.value_or(false) == *after) {
    return;
  }
  ALOGI("VRR %s on %s", *after ? "on" : "off",
        pipe_->connector->Get()->GetName().c_str());
}

/*
 * Before a mode set or the screen turning off, VRR goes off in a blocking
 * commit of its own while the CRTC is still lit, where the driver takes that
 * without a modeset (#486). amdgpu then drops its vblank reference and the
 * Panel Replay block of the stream it is about to replace, and sets them up
 * again for the new stream when the mode set turns VRR back on: its commit
 * tail turns the new stream's vblank on (manage_dm_interrupts) right before
 * it handles the VRR off to on step. Kept on across the mode set, the new
 * stream had VRR with Panel Replay allowed and lagged badly. In the same
 * commit as the screen turning off it would not count, since amdgpu keeps the
 * VRR state of a dark CRTC as it was, and resume replayed it. A driver that
 * needs a modeset for it (i915, #661) gets the change within the mode set
 * itself.
 */
void DrmAtomicStateManager::TurnVrrOffAlone(const AtomicCommitArgs &args) {
  auto *crtc = pipe_->crtc->Get();
  const bool full = (args.display_mode && !args.seamless) ||
                    args.power_mode.has_value();
  if (!full || !crtc->GetVrrEnabledProperty() ||
      !committed_frame_state_.crtc_active_state ||
      !committed_frame_state_.vrr_enabled.value_or(false)) {
    return;
  }
  auto property_set = MakeDrmModeAtomicReqUnique();
  if (!property_set ||
      !crtc->GetVrrEnabledProperty().AtomicSet(*property_set, 0)) {
    return;
  }
  auto *drm = pipe_->device;
  if (drmModeAtomicCommit(*drm->GetFd(), property_set.get(), 0, drm) != 0) {
    const int refused_errno = errno;
    static std::atomic<uint32_t> refusals;
    const uint32_t count = ++refusals;
    ALOGI_IF(IsLogDue(count),
             "VRR goes off within the mode set on %s: the driver needs a "
             "modeset for it (errno %d, %u times)",
             pipe_->connector->Get()->GetName().c_str(), refused_errno, count);
    return;
  }
  NoteVrrChange(committed_frame_state_.vrr_enabled, false);
  committed_frame_state_.vrr_enabled = false;
}

/*
 * The Settings switch (or vendor.hwc.drm.vrr) changed while the screen is on:
 * a blocking commit allowing a modeset turns VRR on or off, with the mode KMS
 * then runs (#661). Off, that is the rate SurfaceFlinger picked. It is the
 * only change of VRR outside a mode set the screen asked for, and it comes
 * from the person, once.
 */
void DrmAtomicStateManager::FollowVrrSwitch(const AtomicCommitArgs &args) {
  const bool allowed = Properties::IsVrrAllowed();
  const bool changed = vrr_allowed_.has_value() && *vrr_allowed_ != allowed;
  vrr_allowed_ = allowed;
  auto *crtc = pipe_->crtc->Get();
  if (!changed || ChangesCrtc(args) || !crtc->GetVrrEnabledProperty() ||
      !committed_frame_state_.crtc_active_state) {
    return;
  }
  vrr_refused_ = false;
  auto &state = committed_frame_state_;
  const bool vrr = WantsVrr(state);
  if (vrr == state.vrr_enabled.value_or(false)) {
    return;
  }
  const auto &mode = vrr ? state.vrr_mode : state.requested_mode;
  auto property_set = MakeDrmModeAtomicReqUnique();
  if (!property_set ||
      !crtc->GetVrrEnabledProperty().AtomicSet(*property_set, vrr ? 1 : 0)) {
    return;
  }
  auto *drm = pipe_->device;
  DrmModeUserPropertyBlobUnique mode_blob;
  if (mode && !SameMode(mode, state.kms_mode)) {
    mode_blob = mode->CreateModeBlob(*drm);
    if (!mode_blob ||
        !crtc->GetModeProperty().AtomicSet(*property_set, *mode_blob)) {
      return;
    }
  }
  if (drmModeAtomicCommit(*drm->GetFd(), property_set.get(),
                          DRM_MODE_ATOMIC_ALLOW_MODESET, drm) != 0) {
    ALOGW("VRR %s on %s refused: errno %d", vrr ? "on" : "off",
          pipe_->connector->Get()->GetName().c_str(), errno);
    vrr_refused_ = vrr;
    return;
  }
  NoteVrrChange(state.vrr_enabled, vrr);
  state.vrr_enabled = vrr;
  if (mode_blob) {
    state.kms_mode = mode;
  }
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

/* The max bpc this commit sets (#754): Settings > Display's choice within
 * the property's range, else the value the driver started with. None where
 * the connector has no "max bpc" or the commit is not a mode set. */
auto DrmAtomicStateManager::PlanMaxBpc(const AtomicCommitArgs &args) const
    -> std::optional<uint64_t> {
  const auto &property = pipe_->connector->Get()->GetMaxBpcProperty();
  if (!property) {
    return std::nullopt;
  }

  auto [min_err, range_min] = property.RangeMin();
  auto [max_err, range_max] = property.RangeMax();
  if (min_err != 0 || max_err != 0) {
    return std::nullopt;
  }
  Properties::SetMaxBpcRangeSeen(static_cast<int>(range_min),
                                 static_cast<int>(range_max));

  /* i915 and amdgpu refuse a changed max bpc without ALLOW_MODESET, so a
   * change in Settings takes effect at the next mode set (restart, screen
   * reconnect or resolution change), never on a normal frame. */
  const bool modeset = !args.seamless && (args.display_mode.has_value() ||
                                          args.power_mode.has_value());
  if (!modeset) {
    return std::nullopt;
  }

  const int wanted = Properties::MaxBpc();
  if (wanted <= 0) {
    return property.GetValue();
  }
  return std::clamp(static_cast<uint64_t>(wanted), range_min, range_max);
}

bool DrmAtomicStateManager::SetMaxBpcIfNeeded(const AtomicCommitArgs &args,
                                              AtomicRequest &request) {
  const auto max_bpc = PlanMaxBpc(args);
  if (!max_bpc) {
    return true;
  }
  auto *connector = pipe_->connector->Get();
  return connector->GetMaxBpcProperty().AtomicSet(*request.property_set,
                                                  *max_bpc);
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
  /* A min above the max set in the same commit makes it fail (#754). */
  if (const auto max_bpc = PlanMaxBpc(args)) {
    min_bpc_val = std::min(min_bpc_val, static_cast<int32_t>(*max_bpc));
  }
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

  const ModeAndVrr plan = PlanModeAndVrr(args, atomic_request->new_frame_state);
  if (!SetDisplayModeIfNeeded(plan, *atomic_request)) {
    ALOGE("Failed to set display mode");
    return nullptr;
  }

  if (!SetCtmIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set CTM blob");
    return nullptr;
  }

  if (!SetVrrIfNeeded(plan, *atomic_request)) {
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
  if (!SetMaxBpcIfNeeded(args, *atomic_request)) {
    ALOGE("Failed to set max BPC");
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

auto DrmAtomicStateManager::GetVrrActiveFlag() const
    -> std::shared_ptr<const std::atomic<bool>> {
  return vrr_active_;
}

bool DrmAtomicStateManager::IsActive() const {
  return committed_frame_state_.crtc_active_state;
}

}  // namespace android::drm_hwcomposer
