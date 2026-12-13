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

#include "ClientTargetCopier.h"

#include <drm_fourcc.h>
#include <sync/sync.h>
#include <sys/mman.h>
#include <utils/Trace.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstring>
#include <utility>

#include "drm/DrmAtomicCommitSink.h"
#include "drm/DrmDevice.h"
#include "drm/DrmFbImporter.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

namespace {

constexpr uint32_t kBytesPerPixel = 4;
constexpr int kFenceTimeoutMs = 1000;
constexpr auto kReadyTimeout = std::chrono::seconds(3);
/* Longest Present waits for the copy of the frame before to be submitted
 * (not done): it runs on the thread that presents every display. */
constexpr auto kSubmitTimeout = std::chrono::milliseconds(20);
constexpr auto kStatsPeriod = std::chrono::seconds(2);
constexpr auto kFlipRetry = std::chrono::milliseconds(1);
constexpr int kFlipRetries = 200;

auto ToMs(std::chrono::nanoseconds time) -> double {
  return std::chrono::duration<double, std::milli>(time).count();
}

void LogNotBlittable(const BufferInfo &bi) {
  static std::atomic<uint32_t> failures;
  const uint32_t count = ++failures;
  ALOGE_IF(IsLogDue(count),
           "Client target %ux%u %c%c%c%c modifier 0x%" PRIx64
           " is not linear RGB, no copy for a display of another GPU (%u "
           "times)",
           bi.width, bi.height, bi.format, bi.format >> 8, bi.format >> 16,
           bi.format >> 24, bi.modifiers[0], count);
}

/* A dumb buffer lives on in its prime fd and its mapping, after its handle
 * was destroyed. */
class DumbBufferMapping : public PrimeFdsSharedBase {
 public:
  DumbBufferMapping() = default;
  DumbBufferMapping(const DumbBufferMapping &) = delete;
  DumbBufferMapping(DumbBufferMapping &&) = delete;
  auto operator=(const DumbBufferMapping &) = delete;
  auto operator=(DumbBufferMapping &&) = delete;

  ~DumbBufferMapping() override {
    if (addr != MAP_FAILED) {
      munmap(addr, size);
    }
  }

  SharedFd fd;
  void *addr = MAP_FAILED;
  size_t size = 0;
};

}  // namespace

auto ClientTargetCopier::Extras::operator==(const Extras &other) const -> bool {
  return color_matrix == other.color_matrix &&
         content_type == other.content_type && colorspace == other.colorspace &&
         transfer_func == other.transfer_func && min_bpc == other.min_bpc;
}

auto ClientTargetCopier::GetExtras(const AtomicCommitArgs &args) -> Extras {
  return {
      .color_matrix = args.color_matrix,
      .content_type = args.content_type,
      .colorspace = args.colorspace,
      .transfer_func = args.transfer_func,
      .min_bpc = args.min_bpc,
  };
}

ClientTargetCopier::ClientTargetCopier(DrmDevice &device,
                                       DrmFbImporter &importer)
    : device_(&device), importer_(&importer) {
  thread_ = std::thread(&ClientTargetCopier::RunThread, this);
  /* The first frame needs to know the scanout format, which the blitter
   * decides. EGL takes a moment to start. */
  std::unique_lock lock(mutex_);
  ready_.wait_for(lock, kReadyTimeout, [this]() { return blitter_ready_; });
}

ClientTargetCopier::~ClientTargetCopier() {
  {
    const std::lock_guard lock(mutex_);
    stop_ = true;
  }
  wake_.notify_all();
  thread_.join();
}

auto ClientTargetCopier::GetScanoutFormat(const BufferInfo &bi) -> uint32_t {
  const std::lock_guard lock(mutex_);
  return blitter_ready_ && blitter_ ? blitter_->GetDestinationFormat(bi)
                                    : bi.format;
}

auto ClientTargetCopier::GetFb(const BufferInfo &bi)
    -> std::shared_ptr<DrmFbIdHandle> {
  if (!IsBlittable(bi)) {
    LogNotBlittable(bi);
    return {};
  }
  const std::lock_guard lock(mutex_);
  if (!blitter_ready_) {
    return {};
  }
  const bool pool_fits = pool_ && pool_->width == bi.width &&
                         pool_->height == bi.height &&
                         pool_->src_format == bi.format;
  if (!pool_fits && !CreatePool(bi)) {
    return {};
  }
  if (published_ == kNone) {
    return {};
  }
  return pool_->buffers[published_].fb;
}

auto ClientTargetCopier::Present(LayerData &layer, const AtomicCommitArgs &args,
                                 uint32_t plane_id, uint32_t fb_property_id,
                                 bool display_active, SharedFd &release_fence)
    -> Result {
  if (!layer.bi) {
    static std::atomic<uint32_t> no_bi;
    const uint32_t count = ++no_bi;
    ALOGE_IF(IsLogDue(count), "Client target has no buffer info (%u times)",
             count);
    return Result::kFailed;
  }
  const BufferInfo &bi = layer.bi.value();
  if (!IsBlittable(bi)) {
    LogNotBlittable(bi);
    return Result::kFailed;
  }

  std::unique_lock lock(mutex_);
  if (!blitter_ready_) {
    static std::atomic<uint32_t> early;
    const uint32_t count = ++early;
    ALOGW_IF(IsLogDue(count),
             "Frame skipped: the copy path of the display is not ready (%u "
             "times)",
             count);
    return Result::kFailed;
  }

  const bool plane_changed = plane_id != plane_id_ ||
                             fb_property_id != fb_property_id_;
  plane_id_ = plane_id;
  fb_property_id_ = fb_property_id;
  on_screen_ = on_screen_ && !plane_changed && display_active;

  auto pool = pool_;
  const bool pool_fits = pool && pool->width == bi.width &&
                         pool->height == bi.height &&
                         pool->src_format == bi.format;
  if (!pool_fits) {
    pool = CreatePool(bi);
    if (!pool) {
      return Result::kFailed;
    }
  }

  release_fence = TakeRelease(lock);
  if (pending_) {
    MarkReleased(pending_->release, {});
    dropped_++;
  }
  auto release = std::make_shared<Release>();
  last_release_ = release;
  pending_ = Frame{.bi = bi,
                   .acquire_fence = layer.acquire_fence,
                   .pool = pool,
                   .release = release};
  layer.acquire_fence = {};
  wake_.notify_one();

  const bool changes_only_client_target = !args.display_mode &&
                                          !args.power_mode &&
                                          !args.hdr_metadata &&
                                          !args.content_protection &&
                                          !args.hdcp_content_type &&
                                          !args.writeback_fb &&
                                          committed_extras_ == GetExtras(args);
  if (on_screen_ && changes_only_client_target) {
    return Result::kFlip;
  }

  presented_ = published_;
  layer.fb = pool->buffers[published_].fb;
  return Result::kCommit;
}

void ClientTargetCopier::MarkReleased(
    const std::shared_ptr<Release> &release, SharedFd fence) {
  if (!release || release->done) {
    return;
  }
  release->done = true;
  release->fence = std::move(fence);
}

void ClientTargetCopier::FinishRelease(const Frame &frame, SharedFd fence) {
  {
    const std::lock_guard lock(mutex_);
    MarkReleased(frame.release, std::move(fence));
  }
  released_.notify_all();
}

auto ClientTargetCopier::TakeRelease(std::unique_lock<std::mutex> &lock)
    -> SharedFd {
  auto last = std::move(last_release_);
  last_release_.reset();
  if (!last) {
    return {};
  }
  released_.wait_for(lock, kSubmitTimeout, [&last]() { return last->done; });
  ALOGW_IF(!last->done,
           "The copy of the frame before was not submitted in %d ms: its "
           "client target is released without a fence",
           int(kSubmitTimeout.count()));
  return last->fence;
}

void ClientTargetCopier::Flush() {
  {
    const std::lock_guard lock(mutex_);
    flush_ = true;
  }
  wake_.notify_one();
}

void ClientTargetCopier::NoteCommitted(const AtomicCommitArgs &args) {
  {
    const std::lock_guard lock(mutex_);
    on_screen_ = true;
    committed_extras_ = GetExtras(args);
    MarkShown(presented_);
    presented_ = kNone;
    retired_pool_.reset();
    flip_due_ = published_ != kNone && published_ != shown_[0];
  }
  wake_.notify_one();
}

void ClientTargetCopier::NoteCommitFailed() {
  const std::lock_guard lock(mutex_);
  on_screen_ = false;
  presented_ = kNone;
}

void ClientTargetCopier::MarkShown(size_t index) {
  if (index == kNone || index == shown_[0]) {
    return;
  }
  shown_[1] = shown_[0];
  shown_[0] = index;
}

auto ClientTargetCopier::IsWorkPending() const -> bool {
  return stop_ || flush_ || pending_.has_value() || (flip_due_ && on_screen_);
}

void ClientTargetCopier::RunThread() {
  pthread_setname_np(pthread_self(), "drmhwc-copy");
  auto blitter = CreateBlitter(*device_->GetFd());
  ALOGI("Client target copy path of a display of another GPU: %s",
        blitter->GetName());
  {
    const std::lock_guard lock(mutex_);
    blitter_ = std::move(blitter);
    blitter_ready_ = true;
  }
  ready_.notify_all();
  stats_since_ = std::chrono::steady_clock::now();

  std::unique_lock lock(mutex_);
  while (true) {
    wake_.wait(lock, [this]() { return IsWorkPending(); });
    if (stop_) {
      return;
    }
    std::optional<Frame> frame = std::move(pending_);
    pending_.reset();
    const bool flush = std::exchange(flush_, false);
    lock.unlock();
    if (flush) {
      blitter_->Flush();
    }
    if (frame) {
      CopyFrame(*frame);
      /* Whatever way the copy ended, the client target is free of it. */
      FinishRelease(*frame, {});
    }
    FlipLatest();
    lock.lock();
  }
}

auto ClientTargetCopier::WaitAcquireFence(const Frame &frame) -> bool {
  if (!frame.acquire_fence || *frame.acquire_fence < 0) {
    return true;
  }
  if (sync_wait(*frame.acquire_fence, kFenceTimeoutMs) == 0) {
    return true;
  }
  ALOGE("Client target not rendered in %d ms (errno %d), frame skipped",
        kFenceTimeoutMs, errno);
  return false;
}

/* Any buffer that is neither shown, nor about to be, nor waiting for a
 * commit: writing it cannot be seen. kNone when the pool is not the current
 * one any more. */
auto ClientTargetCopier::TakeFreeBuffer(const Pool &pool) -> size_t {
  const std::lock_guard lock(mutex_);
  if (pool_.get() != &pool) {
    return kNone;
  }
  for (size_t index = 0; index < pool.buffers.size(); index++) {
    const bool busy = index == published_ || index == presented_ ||
                      index == shown_[0] || index == shown_[1];
    if (!busy) {
      return index;
    }
  }
  return kNone;
}

void ClientTargetCopier::CopyFrame(Frame &frame) {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("Copy client target to the display's GPU");

  if (!WaitAcquireFence(frame)) {
    failures_++;
    return;
  }
  const size_t index = TakeFreeBuffer(*frame.pool);
  if (index == kNone) {
    return;
  }

  const auto started = std::chrono::steady_clock::now();
  const ScanoutBuffer &target = frame.pool->buffers[index];
  const auto submitted = [this, &frame](SharedFd fence) {
    FinishRelease(frame, std::move(fence));
  };
  if (!blitter_->Blit(frame.bi, target, submitted)) {
    failures_++;
    failures_in_a_row_++;
    ALOGE_IF(IsLogDue(uint32_t(failures_)),
             "Copy of the client target failed, the previous frame stays "
             "(%" PRIu64 " failures, %" PRIu64 " in a row)",
             failures_, failures_in_a_row_);
    return;
  }
  failures_in_a_row_ = 0;
  const auto took = std::chrono::steady_clock::now() - started;

  {
    const std::lock_guard lock(mutex_);
    if (pool_ == frame.pool) {
      published_ = index;
      flip_due_ = true;
    }
  }

  ALOGI_IF(!logged_first_,
           "First client target copy (%s): %ux%u %c%c%c%c pitch %u to %c%c%c%c "
           "pitch %u of the display's GPU, %.1f ms",
           blitter_->GetName(), frame.bi.width, frame.bi.height,
           frame.bi.format, frame.bi.format >> 8, frame.bi.format >> 16,
           frame.bi.format >> 24, frame.bi.pitches[0], target.bi.format,
           target.bi.format >> 8, target.bi.format >> 16,
           target.bi.format >> 24, target.pitch,
           ToMs(std::chrono::duration_cast<std::chrono::nanoseconds>(took)));
  logged_first_ = true;

  copies_++;
  stats_copies_++;
  const auto took_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      took);
  stats_copy_time_ += took_ns;
  stats_max_copy_ = std::max(stats_max_copy_, took_ns);
  LogStats(std::chrono::steady_clock::now());
}

/* Every few seconds while frames flow: what the copy costs and how many frames
 * were replaced by a newer one before it began. */
void ClientTargetCopier::LogStats(std::chrono::steady_clock::time_point now) {
  const auto elapsed = now - stats_since_;
  if (elapsed < kStatsPeriod) {
    return;
  }
  uint64_t dropped = 0;
  {
    const std::lock_guard lock(mutex_);
    dropped = dropped_;
  }
  const double seconds = std::chrono::duration<double>(elapsed).count();
  ALOGI(
      "Client target copy (%s): %.1f frames/s, copy avg %.1f ms max %.1f ms, "
      "%.1f frames/s dropped, %" PRIu64 " failed in all",
      blitter_->GetName(), double(stats_copies_) / seconds,
      ToMs(stats_copy_time_) / double(std::max<uint64_t>(stats_copies_, 1)),
      ToMs(stats_max_copy_), double(dropped - stats_dropped_before_) / seconds,
      failures_);
  stats_since_ = now;
  stats_copies_ = 0;
  stats_dropped_before_ = dropped;
  stats_copy_time_ = {};
  stats_max_copy_ = {};
}

void ClientTargetCopier::FlipLatest() {
  uint32_t plane_id = 0;
  uint32_t fb_property_id = 0;
  uint32_t fb_id = 0;
  size_t index = kNone;
  {
    const std::lock_guard lock(mutex_);
    if (!flip_due_ || !on_screen_ || published_ == kNone || !pool_) {
      return;
    }
    flip_due_ = false;
    index = published_;
    plane_id = plane_id_;
    fb_property_id = fb_property_id_;
    fb_id = pool_->buffers[index].fb->GetFbId();
  }

  const bool flipped = Flip(plane_id, fb_property_id, fb_id);

  const std::lock_guard lock(mutex_);
  if (flipped) {
    MarkShown(index);
    return;
  }
  /* The display's own next commit puts the plane right again. */
  on_screen_ = false;
}

/* Only the framebuffer of the plane changes, which is a page flip. The commit
 * does not wait for the flip, so a flip still pending from before makes it
 * fail with EBUSY, and it is tried again a moment later. */
auto ClientTargetCopier::Flip(uint32_t plane_id, uint32_t fb_property_id,
                              uint32_t fb_id) -> bool {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("Flip to the copy");

  auto *request = drmModeAtomicAlloc();
  if (request == nullptr) {
    return false;
  }
  drmModeAtomicAddProperty(request, plane_id, fb_property_id, fb_id);

  int err = 0;
  for (int attempt = 0; attempt < kFlipRetries; attempt++) {
    const int ret = drmModeAtomicCommit(*device_->GetFd(), request,
                                        DRM_MODE_ATOMIC_NONBLOCK, nullptr);
    err = ret == 0 ? 0 : (ret == -1 ? errno : -ret);
    if (err != EBUSY) {
      break;
    }
    std::this_thread::sleep_for(kFlipRetry);
  }
  drmModeAtomicFree(request);

  static std::atomic<uint32_t> failures;
  if (err != 0) {
    const uint32_t count = ++failures;
    ALOGE_IF(IsLogDue(count),
             "Flip of plane %u to framebuffer %u failed: %s (%u times)",
             plane_id, fb_id, strerror(err), count);
  }
  return err == 0;
}

auto ClientTargetCopier::CreatePool(const BufferInfo &bi)
    -> std::shared_ptr<Pool> {
  auto pool = std::make_shared<Pool>();
  pool->id = ++pool_count_;
  pool->width = bi.width;
  pool->height = bi.height;
  pool->src_format = bi.format;
  const uint32_t format = blitter_->GetDestinationFormat(bi);
  for (size_t i = 0; i < kBuffers; i++) {
    auto buffer = CreateBuffer(bi, format, pool->id);
    if (!buffer) {
      return nullptr;
    }
    pool->buffers.emplace_back(std::move(*buffer));
  }
  ALOGI("Pool of %zu scanout buffers %ux%u %c%c%c%c for the display's GPU",
        kBuffers, bi.width, bi.height, format, format >> 8, format >> 16,
        format >> 24);

  /* The old pool stays until a commit shows the new one. */
  retired_pool_ = pool_;
  pool_ = pool;
  /* A new size of client target: the old ones are not needed any more. */
  flush_ = true;
  wake_.notify_one();
  published_ = 0;
  presented_ = kNone;
  shown_ = {kNone, kNone};
  flip_due_ = false;
  on_screen_ = false;
  if (pending_) {
    MarkReleased(pending_->release, {});
  }
  pending_.reset();
  return pool;
}

auto ClientTargetCopier::CreateBuffer(const BufferInfo &bi, uint32_t format,
                                      uint64_t pool_id)
    -> std::optional<ScanoutBuffer> {
  const int fd = *device_->GetFd();
  struct drm_mode_create_dumb create = {
      .height = bi.height,
      .width = bi.width,
      .bpp = kBytesPerPixel * 8,
      .flags = 0,
  };
  if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
    ALOGE("Failed to create a %ux%u dumb buffer: %s", bi.width, bi.height,
          strerror(errno));
    return std::nullopt;
  }

  auto mapping = std::make_shared<DumbBufferMapping>();
  struct drm_mode_map_dumb map = {.handle = create.handle};
  int prime_fd = -1;
  bool ok = drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0;
  if (ok) {
    mapping->addr = mmap(nullptr, create.size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, static_cast<off_t>(map.offset));
    mapping->size = create.size;
    ok = mapping->addr != MAP_FAILED;
  }
  ok = ok && drmPrimeHandleToFD(fd, create.handle, DRM_CLOEXEC, &prime_fd) == 0;
  const int err = errno;
  mapping->fd = MakeSharedFd(prime_fd);

  /* The prime fd and the mapping keep the buffer. */
  struct drm_mode_destroy_dumb destroy = {.handle = create.handle};
  drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);

  if (!ok) {
    ALOGE("Failed to map or export a dumb buffer: %s", strerror(err));
    return std::nullopt;
  }
  /* Black, until the first copy. */
  memset(mapping->addr, 0, mapping->size);

  ScanoutBuffer buffer{
      .pixels = static_cast<uint8_t *>(mapping->addr),
      .pitch = create.pitch,
      .pool_id = pool_id,
      .bi =
          {
              .width = bi.width,
              .height = bi.height,
              .format = format,
              .pitches = {create.pitch},
              .prime_fds = {prime_fd, -1, -1, -1},
              .modifiers = {DRM_FORMAT_MOD_LINEAR},
              .color_encoding = BufferColorEncoding::kUndefined,
              .sample_range = BufferSampleRange::kUndefined,
              .blend_mode = BufferBlendMode::kNone,
              .fds_shared = mapping,
          },
  };
  /* The importer logs why when the device refuses the format. */
  buffer.fb = importer_->GetOrCreateFbId(&buffer.bi);
  if (!buffer.fb) {
    return std::nullopt;
  }
  return buffer;
}

}  // namespace android::drm_hwcomposer
