/*
 * Copyright (C) 2021 The Android Open Source Project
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
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)

#include "DrmFbImporter.h"

#include <hardware/gralloc.h>
#include <utils/Trace.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <system_error>

#include "bufferinfo/BufferInfo.h"
#include "bufferinfo/BufferInfoGetter.h"
#include "drm/DrmDevice.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

auto GemHandleTable::Import(int prime_fd) -> std::optional<Imported> {
  const std::lock_guard lock(mutex_);
  GemHandle handle = 0;
  const int err = drmPrimeFDToHandle(*drm_fd_, prime_fd, &handle);
  if (err != 0) {
    ALOGE("Failed to import prime fd %d ret=%d errno=%d", prime_fd, err, errno);
    return std::nullopt;
  }
  const uint32_t other_users = users_[handle]++;
  return Imported{.handle = handle, .other_users = other_users};
}

void GemHandleTable::Release(GemHandle handle) {
  const std::lock_guard lock(mutex_);
  auto user = users_.find(handle);
  if (user == users_.end()) {
    ALOGE("Release of GEM handle %u that was never imported", handle);
    return;
  }
  if (--user->second > 0) {
    return;
  }
  users_.erase(user);

  /* WARNING: TODO(nobody):
   * From Linux side libweston relies on libgbm to get KMS handle and never
   * closes it (handle is closed by libgbm on buffer destruction)
   * Probably we should offer similar approach to users (at least on user
   * request via system properties)
   */
  struct drm_gem_close gem_close{};
  gem_close.handle = handle;
  if (drmIoctl(*drm_fd_, DRM_IOCTL_GEM_CLOSE, &gem_close) != 0) {
    ALOGE("Failed to close gem handle %u, errno: %d", handle, errno);
  }
}

auto DrmFbIdHandle::CreateInstance(BufferInfo *bo, GemHandle first_gem_handle,
                                   std::shared_ptr<GemHandleTable> gem_table,
                                   DrmDevice &drm)
    -> std::shared_ptr<DrmFbIdHandle> {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("Import dmabufs and register FB");

  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): priv. constructor usage
  std::shared_ptr<DrmFbIdHandle> local(new DrmFbIdHandle(std::move(gem_table)));

  local->gem_handles_[0] = first_gem_handle;
  local->imported_handles_.push_back(first_gem_handle);
  int32_t err = 0;

  /* Framebuffer object creation require gem handle for every used plane */
  for (size_t i = 1; i < local->gem_handles_.size(); i++) {
    if (bo->prime_fds[i] <= 0) {
      continue;
    }
    if (bo->prime_fds[i] == bo->prime_fds[0]) {
      local->gem_handles_.at(i) = local->gem_handles_[0];
      continue;
    }
    auto imported = local->gem_table_->Import(bo->prime_fds[i]);
    if (imported) {
      local->gem_handles_.at(i) = imported->handle;
      local->imported_handles_.push_back(imported->handle);
    }
  }

  auto has_modifiers = bo->modifiers[0] != DRM_FORMAT_MOD_NONE &&
                       bo->modifiers[0] != DRM_FORMAT_MOD_INVALID;

  if (!drm.HasAddFb2ModifiersSupport() && has_modifiers) {
    ALOGE("No ADDFB2 with modifier support. Can't import modifier %" PRIu64,
          bo->modifiers[0]);
    local.reset();
    return local;
  }

  /* Create framebuffer object */
  auto add_fb = [&](uint32_t format) {
    if (!has_modifiers) {
      return drmModeAddFB2(*drm.GetFd(), bo->width, bo->height, format,
                           local->gem_handles_.data(), &bo->pitches[0],
                           &bo->offsets[0], &local->fb_id_, 0);
    }
    return drmModeAddFB2WithModifiers(*drm.GetFd(), bo->width, bo->height,
                                      format, local->gem_handles_.data(),
                                      &bo->pitches[0], &bo->offsets[0],
                                      &bo->modifiers[0], &local->fb_id_,
                                      DRM_MODE_FB_MODIFIERS);
  };
  err = add_fb(bo->format);
  /* The kernel refuses a format no plane scans out (EINVAL): Intel before
   * Skylake has no alpha format but the cursor's. DrmPlane::IsValidForLayer
   * puts such a buffer only on the primary plane, the bottom one, where its
   * opaque variant looks the same. */
  const auto opaque = BufferInfoGetter::GetOpaqueDrmFormat(bo->format);
  if (err == -EINVAL && opaque != bo->format) {
    err = add_fb(opaque);
  }
  if (err != 0) {
    /* Expected for a buffer no plane can scan out, such as a YUV video frame
     * on virtio-gpu, which answers ENOENT for any format but XRGB/ARGB (and
     * XBGR/ABGR with virgl): its layer simply stays in client composition.
     * Elsewhere ENOENT means the GEM handle did not exist. Capped, since a
     * video repeats it for every buffer. */
    static std::atomic<uint32_t> failures;
    const uint32_t count = ++failures;
    if (IsLogDue(count)) {
      ALOGE("could not create drm fb %d: %ux%u %c%c%c%c modifier 0x%" PRIx64
            " handle %u (%u failures)",
            err, bo->width, bo->height, bo->format, bo->format >> 8,
            bo->format >> 16, bo->format >> 24, bo->modifiers[0],
            first_gem_handle, count);
    }
    local.reset();
  }

  return local;
}

DrmFbIdHandle::~DrmFbIdHandle() {
  // NOLINTNEXTLINE(misc-const-correctness)
  ATRACE_NAME("Close FB and dmabufs");

  /* Destroy framebuffer object. A failed import never registered one. */
  if (fb_id_ != 0 && drmModeRmFB(*gem_table_->GetFd(), fb_id_) != 0) {
    ALOGE("Failed to rm fb %u", fb_id_);
  }

  /* A plane that lives in the same buffer object as another was imported
   * once per plane; the table closes the handle on the last release. */
  for (const GemHandle handle : imported_handles_) {
    gem_table_->Release(handle);
  }
}

DrmFbIdHandle::DrmFbIdHandle(std::shared_ptr<GemHandleTable> gem_table)
    : gem_table_(std::move(gem_table)) {
}

auto DrmFbCachedImporter::GetOrCreateFbId(BufferInfo *bo)
    -> std::shared_ptr<DrmFbIdHandle> {
  /* TODO: Clean up DrmDevices and DrmFbImporter inter-dependency.
   *
   * DrmFbImporter can outlive DrmDevice which will cause issues when resources
   * are released. Addressing this would require a restructure on how
   * ResourceManager stores DrmDevices and DrmFbImporter to make sure they
   * depend on each other. For now, the GEM handle table holds the DRM fd from
   * the DrmDevice to make sure it is not closed.
   */
  if (!gem_table_) {
    gem_table_ = std::make_shared<GemHandleTable>(drm_->GetFd());
  }

  /* Lookup DrmFbIdHandle in cache first. First handle serves as a cache key. */
  auto first = gem_table_->Import(bo->prime_fds[0]);
  if (!first) {
    return {};
  }

  auto drm_fb_id_cached = drm_fb_id_handle_cache_.find(first->handle);

  if (drm_fb_id_cached != drm_fb_id_handle_cache_.end()) {
    if (auto drm_fb_id_handle_shared = drm_fb_id_cached->second.lock()) {
      /* The cached framebuffer holds the handle already. */
      gem_table_->Release(first->handle);
      return drm_fb_id_handle_shared;
    }
    drm_fb_id_handle_cache_.erase(drm_fb_id_cached);
  }

  /* A framebuffer that is no longer cached still holds the handle: one being
   * destroyed on the commit thread, or another buffer with a plane in this
   * buffer object. Closing the handle with it used to leave the new
   * framebuffer on a dead handle. */
  if (first->other_users > 0) {
    static std::atomic<uint32_t> shared_imports;
    const uint32_t count = ++shared_imports;
    ALOGW_IF(IsLogDue(count),
             "GEM handle %u is shared with %u uncached fb(s), kept open for "
             "the new fb (%u times)",
             first->handle, first->other_users, count);
  }

  /* Cleanup cached empty weak pointers */
  const int minimal_cleanup_size = 128;
  if (drm_fb_id_handle_cache_.size() > minimal_cleanup_size) {
    CleanupEmptyCacheElements();
  }

  /* No DrmFbIdHandle found in cache, create framebuffer object */
  auto fb_id_handle = DrmFbIdHandle::CreateInstance(bo, first->handle,
                                                    gem_table_, *drm_);
  if (fb_id_handle) {
    drm_fb_id_handle_cache_[first->handle] = fb_id_handle;
  }

  return fb_id_handle;
}

}  // namespace android::drm_hwcomposer
