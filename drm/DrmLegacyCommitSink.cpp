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

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define ATRACE_TAG ATRACE_TAG_GRAPHICS

#include "DrmLegacyCommitSink.h"

#include <poll.h>
#include <sync/sync.h>
#include <utils/Trace.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <atomic>
#include <cerrno>
#include <chrono>

#include "compositor/LayerToPlaneJoiningPlan.h"
#include "drm/DrmConnector.h"
#include "drm/DrmCrtc.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmPlane.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

namespace {

constexpr int kFenceTimeoutMs = 1000;
constexpr auto kFlipTimeout = std::chrono::milliseconds(500);

/* The flip a thread waits for. The commits of every display run under the
 * main lock, so one flip is pending at a time; an event that is not the
 * awaited one (a flip given up on before) is only compared, never followed. */
struct FlipWait {
  const void *token;
  bool done;
};

thread_local FlipWait *tl_flip_wait = nullptr;

void OnPageFlip(int /*fd*/, unsigned int /*sequence*/, unsigned int /*tv_sec*/,
                unsigned int /*tv_usec*/, void *user_data) {
  if (tl_flip_wait != nullptr && tl_flip_wait->token == user_data) {
    tl_flip_wait->done = true;
  }
}

auto IsLayerTransformed(const LayerData &layer) -> bool {
  const auto &transform = layer.pi.transform;
  return transform.hflip || transform.vflip || transform.rotate90;
}

}  // namespace

auto DrmLegacyCommitSink::CreateInstance(DrmDisplayPipeline *pipe)
    -> std::unique_ptr<DrmLegacyCommitSink> {
  return std::unique_ptr<DrmLegacyCommitSink>(new DrmLegacyCommitSink(pipe));
}

auto DrmLegacyCommitSink::FindFrameLayer(const AtomicCommitArgs &args) const
    -> LayerData * {
  if (!args.composition || args.composition->plan.size() != 1) {
    return nullptr;
  }
  return &args.composition->plan.front().layer;
}

/* drm_crtc_init()'s primary plane covers the whole CRTC and does not scale:
 * one layer on it, at the size of the mode, with no transform. */
auto DrmLegacyCommitSink::IsShowable(const AtomicCommitArgs &args) const
    -> bool {
  if (!args.composition || args.composition->plan.empty()) {
    return true;
  }
  const auto &plan = args.composition->plan;
  if (plan.size() != 1 ||
      plan.front().plane->Get() != pipe_->primary_plane->Get()) {
    return false;
  }
  const DrmMode *mode = args.display_mode ? &*args.display_mode
                                          : (mode_ ? &*mode_ : nullptr);
  const LayerData &layer = plan.front().layer;
  if (mode == nullptr || !layer.fb || !layer.bi || IsLayerTransformed(layer)) {
    return false;
  }
  const int32_t width = mode->GetRawMode().hdisplay;
  const int32_t height = mode->GetRawMode().vdisplay;
  const auto &dst = layer.pi.display_frame.i_rect;
  if (dst && (dst->left != 0 || dst->top != 0 || dst->Width() != width ||
              dst->Height() != height)) {
    return false;
  }
  const auto &src = layer.pi.source_crop.f_rect;
  if (src && (src->left != 0.F || src->top != 0.F ||
              src->Width() != static_cast<float>(width) ||
              src->Height() != static_cast<float>(height))) {
    return false;
  }
  return layer.bi->width >= uint32_t(width) &&
         layer.bi->height >= uint32_t(height);
}

bool DrmLegacyCommitSink::TestAtomicCommit(AtomicCommitArgs &args) {
  /* A new mode is always a full modeset: every mode is a config group of its
   * own. */
  if (args.seamless && args.display_mode &&
      !(mode_ && *mode_ == args.display_mode->GetRawMode())) {
    return false;
  }
  return IsShowable(args);
}

std::optional<AtomicCommitResult> DrmLegacyCommitSink::ExecuteAtomicCommit(
    AtomicCommitArgs &args) {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_CALL();

  WaitForFlip();

  if (args.power_mode && *args.power_mode == HwcDisplay::PowerMode::kOff) {
    return TurnOff() ? std::make_optional<AtomicCommitResult>() : std::nullopt;
  }

  if (!IsShowable(args)) {
    ALOGE("Legacy KMS shows one unscaled layer on the primary plane alone");
    return std::nullopt;
  }

  LayerData *layer = FindFrameLayer(args);
  /* Turning the screen on takes a framebuffer: the next frame does it. */
  if (layer == nullptr) {
    const bool new_mode = args.display_mode &&
                          !(mode_ && *mode_ == args.display_mode->GetRawMode());
    if (new_mode) {
      ALOGE("Legacy KMS sets a mode only with a frame to show");
      return std::nullopt;
    }
    return AtomicCommitResult{};
  }

  /* drmModeSetCrtc does not wait for the GPU, and no plane takes the fence. */
  const SharedFd &fence = layer->acquire_fence;
  if (fence && *fence >= 0 && sync_wait(*fence, kFenceTimeoutMs) != 0) {
    ALOGW("Frame not rendered in %d ms (errno %d), shown anyway",
          kFenceTimeoutMs, errno);
  }

  /* IsShowable() found a mode for the layer. */
  const DrmMode mode = args.display_mode ? *args.display_mode : *mode_;
  const bool same_mode = mode_ && *mode_ == mode.GetRawMode();
  if (active_ && same_mode) {
    const int err = PageFlip(*layer);
    if (err == 0) {
      WaitForFlip();
      return AtomicCommitResult{};
    }
    /* A page flip keeps the format: the client target after the dumb buffer
     * of a modeset takes a drmModeSetCrtc (which keeps the mode). */
    if (err != -EINVAL) {
      ALOGE("Page flip failed: %d", err);
      return std::nullopt;
    }
  }

  return SetCrtc(*layer, mode) ? std::make_optional<AtomicCommitResult>()
                               : std::nullopt;
}

auto DrmLegacyCommitSink::TurnOff() -> bool {
  auto *drm = pipe_->device;
  const uint32_t crtc_id = pipe_->crtc->Get()->GetId();
  const int err = drmModeSetCrtc(*drm->GetFd(), crtc_id, 0, 0, 0, nullptr, 0,
                                 nullptr);
  if (err != 0) {
    ALOGE("Failed to turn off CRTC %u: %d", crtc_id, err);
    return false;
  }
  active_ = false;
  shown_fb_.reset();
  flipping_fb_.reset();
  return true;
}

auto DrmLegacyCommitSink::SetCrtc(const LayerData &layer, const DrmMode &mode)
    -> bool {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("LegacySetCrtc");
  auto *drm = pipe_->device;
  const uint32_t crtc_id = pipe_->crtc->Get()->GetId();
  uint32_t connector_id = pipe_->connector->Get()->GetId();
  drmModeModeInfo raw_mode = mode.GetRawMode();
  const int err = drmModeSetCrtc(*drm->GetFd(), crtc_id, layer.fb->GetFbId(), 0,
                                 0, &connector_id, 1, &raw_mode);
  if (err != 0) {
    ALOGE("Failed to set mode %s on CRTC %u: %d", mode.GetName().c_str(),
          crtc_id, err);
    return false;
  }
  active_ = true;
  mode_ = mode;
  shown_fb_ = layer.fb;
  return true;
}

auto DrmLegacyCommitSink::PageFlip(const LayerData &layer) -> int {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("LegacyPageFlip");
  auto *drm = pipe_->device;
  const int err = drmModePageFlip(*drm->GetFd(), pipe_->crtc->Get()->GetId(),
                                  layer.fb->GetFbId(), DRM_MODE_PAGE_FLIP_EVENT,
                                  this);
  if (err != 0) {
    return err;
  }
  /* The kernel took a new flip, so one given up on before is done. */
  if (flipping_fb_) {
    shown_fb_ = std::move(flipping_fb_);
  }
  flipping_fb_ = layer.fb;
  return 0;
}

void DrmLegacyCommitSink::WaitForFlip() {
  if (!flipping_fb_) {
    return;
  }
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("LegacyWaitForFlip");

  const int fd = *pipe_->device->GetFd();
  FlipWait wait{.token = this, .done = false};
  tl_flip_wait = &wait;
  drmEventContext context{};
  context.version = 2;
  context.page_flip_handler = OnPageFlip;

  const auto deadline = std::chrono::steady_clock::now() + kFlipTimeout;
  while (!wait.done) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) {
      break;
    }
    struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
    const int ret = poll(&pfd, 1, static_cast<int>(left.count()));
    if (ret < 0 && errno == EINTR) {
      continue;
    }
    if (ret <= 0) {
      break;
    }
    drmHandleEvent(fd, &context);
  }
  tl_flip_wait = nullptr;

  /* Kept until the flip is done: the framebuffer shown now must not go. */
  if (!wait.done) {
    static std::atomic<uint32_t> late;
    const uint32_t count = ++late;
    ALOGW_IF(IsLogDue(count), "Page flip not done in %lld ms (%u times)",
             static_cast<long long>(kFlipTimeout.count()), count);
    return;
  }
  shown_fb_ = std::move(flipping_fb_);
}

bool DrmLegacyCommitSink::IsActive() const {
  return active_;
}

void DrmLegacyCommitSink::WaitLastFrame() {
  WaitForFlip();
}

}  // namespace android::drm_hwcomposer
