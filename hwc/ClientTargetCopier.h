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

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "bufferinfo/BufferInfo.h"
#include "compositor/DisplayInfo.h"
#include "compositor/LayerData.h"
#include "hwc/ClientTargetBlitter.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {

class DrmDevice;
class DrmFbImporter;

struct AtomicCommitArgs;

/* Shows the client target on a display of another GPU than the one that
 * renders, such as the HDMI port of a laptop's NVIDIA GPU with the panel on
 * the Intel one. That display cannot scan out the renderer's buffers: its
 * driver refuses their layout, or would move them into its own memory once and
 * never see a new frame. So, as reverse PRIME does, a thread of its own copies
 * each client target into one of a pool of scanout buffers of the display's
 * device and flips the display's plane to it.
 *
 * The composer's present call hands the newest client target over and
 * returns: it never waits for the GPU, the copy or the flip. A frame that
 * arrives while another is copied replaces the one waiting. A buffer is never
 * written while it may be on screen, and a frame that fails to copy leaves the
 * previous one shown.
 *
 * The renderer gets a client target back once the next one is presented, and
 * the copy still reads it. So the present call returns the release fence of
 * the client target before: the fences of its dma-buf, taken as soon as the
 * copy was submitted to the GPU, which include the GPU's read of it. The
 * renderer waits for it before drawing into that buffer again. The call waits
 * for the copy to be submitted (never for it to be done) to have it.
 *
 * The thread copies with the display's GPU (EGL) when it can, else with the
 * CPU. Every other layer of the display goes to client composition. */
class ClientTargetCopier {
 public:
  ClientTargetCopier(DrmDevice &device, DrmFbImporter &importer);
  ~ClientTargetCopier();
  ClientTargetCopier(const ClientTargetCopier &) = delete;
  ClientTargetCopier(ClientTargetCopier &&) = delete;
  auto operator=(const ClientTargetCopier &) = delete;
  auto operator=(ClientTargetCopier &&) = delete;

  enum class Result {
    /* The frame is lost: the buffer cannot be copied. */
    kFailed,
    /* |layer| now holds the framebuffer shown latest, without a fence, for the
     * display's own commit, which has to be reported (NoteCommitted or
     * NoteCommitFailed). */
    kCommit,
    /* The thread's flip is all this frame needs: the plane already shows
     * this copier's buffers and nothing but the client target changed. */
    kFlip,
  };

  /* Hands |layer|'s buffer and acquire fence over to the thread, which copies
   * it and flips the plane |plane_id| (its FB_ID is |fb_property_id|) to the
   * copy. Returns at once. |display_active| says whether the display is on. */
  /* |release_fence| gets the fence the client target before this one is
   * released with, or none when it is free already. */
  auto Present(LayerData &layer, const AtomicCommitArgs &args,
               uint32_t plane_id, uint32_t fb_property_id, bool display_active,
               SharedFd &release_fence) -> Result;

  /* The display changed mode: the thread lets go of the client targets it
   * kept. */
  void Flush();

  /* A framebuffer of the display's device with the size of |bi|, the copy
   * shown latest, for the client layer to be planned onto the display's plane
   * before Present hands it the real copy. Null for a buffer that cannot be
   * copied or while the copy path is not ready. */
  auto GetFb(const BufferInfo &bi) -> std::shared_ptr<DrmFbIdHandle>;

  /* The format a copy of |bi| is scanned out in, for the plane check of the
   * client layer: the plane shows the copy, not the client target. */
  auto GetScanoutFormat(const BufferInfo &bi) -> uint32_t;

  /* The commit of |args| that Present asked for went through, or failed: from
   * now on (or no more) the thread may flip the plane. */
  void NoteCommitted(const AtomicCommitArgs &args);
  void NoteCommitFailed();

 private:
  /* The buffers one size and format of client target is copied into. */
  struct Pool {
    uint64_t id{};
    uint32_t width{};
    uint32_t height{};
    uint32_t src_format{};
    std::vector<ScanoutBuffer> buffers;
  };

  /* What a frame changes besides the client target, to commit when it does. */
  struct Extras {
    std::shared_ptr<HalColorTransforMatrix> color_matrix;
    std::optional<ContentType> content_type;
    std::optional<Colorspace> colorspace;
    std::optional<TransferFunction> transfer_func;
    std::optional<int32_t> min_bpc;
    auto operator==(const Extras &other) const -> bool;
  };

  /* When the copy of a frame has been submitted (or will never be): the
   * fence the client target is released with. */
  struct Release {
    bool done = false;
    SharedFd fence;
  };

  struct Frame {
    BufferInfo bi{};
    SharedFd acquire_fence;
    std::shared_ptr<Pool> pool;
    std::shared_ptr<Release> release;
  };

  /* Five: the one shown, the one flipped to and not yet shown, the latest
   * copied, the one a commit of the display's own is about to show, and one
   * free to copy into. */
  static constexpr size_t kBuffers = 5;
  static constexpr size_t kNone = kBuffers;

  static auto GetExtras(const AtomicCommitArgs &args) -> Extras;

  void RunThread();
  auto IsWorkPending() const -> bool;
  void CopyFrame(Frame &frame);
  /* The frame's client target is not read by the copy any more, or at all.
   * Only the first call of a frame counts. */
  void FinishRelease(const Frame &frame, SharedFd fence);
  static void MarkReleased(const std::shared_ptr<Release> &release,
                           SharedFd fence);
  auto TakeRelease(std::unique_lock<std::mutex> &lock) -> SharedFd;
  auto WaitAcquireFence(const Frame &frame) -> bool;
  auto TakeFreeBuffer(const Pool &pool) -> size_t;
  void FlipLatest();
  auto Flip(uint32_t plane_id, uint32_t fb_property_id, uint32_t fb_id) -> bool;
  void MarkShown(size_t index);
  auto CreatePool(const BufferInfo &bi) -> std::shared_ptr<Pool>;
  auto CreateBuffer(const BufferInfo &bi, uint32_t format, uint64_t pool_id)
      -> std::optional<ScanoutBuffer>;
  void LogStats(std::chrono::steady_clock::time_point now);

  DrmDevice *const device_;
  DrmFbImporter *const importer_;

  /* Guards everything down to "Only the thread". The Mark*, IsWorkPending
   * and CreatePool helpers are called with it held. */
  std::mutex mutex_;
  std::condition_variable wake_;
  std::condition_variable ready_;
  /* A frame's copy was submitted, or skipped. */
  std::condition_variable released_;
  std::thread thread_;
  bool stop_ = false;

  /* Set by the thread once the blitter is chosen. The blitter is then never
   * replaced, and the composer thread only asks it for a format. */
  bool blitter_ready_ = false;
  std::unique_ptr<ClientTargetBlitter> blitter_;

  std::shared_ptr<Pool> pool_;
  /* The pool before the current one, until a commit puts the current one on
   * screen: its framebuffers must outlive their time on screen. */
  std::shared_ptr<Pool> retired_pool_;
  uint64_t pool_count_ = 0;
  /* The buffer holding the latest finished copy, and the two flipped to last
   * (the older one may still be on screen). */
  size_t published_ = kNone;
  /* The one handed to a commit of the display's own, until it is reported. */
  size_t presented_ = kNone;
  std::array<size_t, 2> shown_ = {kNone, kNone};
  /* The published buffer still has to be flipped to. */
  bool flip_due_ = false;

  std::optional<Frame> pending_;
  /* The release of the frame presented last. */
  std::shared_ptr<Release> last_release_;
  /* The thread has to let the blitter go of its client targets. */
  bool flush_ = false;
  uint64_t dropped_ = 0;

  uint32_t plane_id_ = 0;
  uint32_t fb_property_id_ = 0;
  /* A commit of the display's own put the plane and this pool on screen. */
  bool on_screen_ = false;
  std::optional<Extras> committed_extras_;

  /* Only the thread: */
  uint64_t copies_ = 0;
  uint64_t failures_ = 0;
  uint64_t failures_in_a_row_ = 0;
  bool logged_first_ = false;
  std::chrono::steady_clock::time_point stats_since_;
  uint64_t stats_copies_ = 0;
  uint64_t stats_dropped_before_ = 0;
  std::chrono::nanoseconds stats_copy_time_{};
  std::chrono::nanoseconds stats_max_copy_{};
};

}  // namespace android::drm_hwcomposer
