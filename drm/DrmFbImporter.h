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

#pragma once

#include <drm/drm_fourcc.h>
#include <hardware/gralloc.h>

#include <android-base/thread_annotations.h>

#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "bufferinfo/BufferInfo.h"
#include "utils/fd.h"

#ifndef DRM_FORMAT_INVALID
#define DRM_FORMAT_INVALID 0
#endif

using GemHandle = uint32_t;

namespace android::drm_hwcomposer {

class DrmDevice;

/* The GEM handles of one DRM fd. The kernel hands every import of a dma-buf
 * the handle already open for it, so framebuffers that share a buffer object
 * share the handle: it is closed only when the last of them lets it go.
 * Framebuffers die on the commit thread (DrmAtomicStateManager) while the
 * composer thread imports, so import and close are serialized here. */
class GemHandleTable {
 public:
  struct Imported {
    GemHandle handle;
    /* Framebuffers that already held the handle before this import. */
    uint32_t other_users;
  };

  explicit GemHandleTable(SharedFd drm_fd) : drm_fd_(std::move(drm_fd)) {
  }

  auto Import(int prime_fd) -> std::optional<Imported>;
  void Release(GemHandle handle);

  auto GetFd [[nodiscard]] () const -> const SharedFd & {
    return drm_fd_;
  }

 private:
  const SharedFd drm_fd_;
  std::mutex mutex_;
  std::map<GemHandle, uint32_t> users_ GUARDED_BY(mutex_);
};

// Interface purely for testing/mocking.
class IDrmFbIdHandle {
 public:
  IDrmFbIdHandle() = default;
  virtual ~IDrmFbIdHandle() = default;
  IDrmFbIdHandle(IDrmFbIdHandle &&) = delete;
  IDrmFbIdHandle(const IDrmFbIdHandle &) = delete;
  auto operator=(const IDrmFbIdHandle &) = delete;
  auto operator=(IDrmFbIdHandle &&) = delete;

  virtual auto GetFbId [[nodiscard]] () const -> uint32_t = 0;
};

class DrmFbIdHandle : public IDrmFbIdHandle {
 public:
  /* Takes over |first_gem_handle|, imported from |gem_table|. */
  static auto CreateInstance(BufferInfo *bo, GemHandle first_gem_handle,
                             std::shared_ptr<GemHandleTable> gem_table,
                             DrmDevice &drm) -> std::shared_ptr<DrmFbIdHandle>;

  ~DrmFbIdHandle() override;
  DrmFbIdHandle(DrmFbIdHandle &&) = delete;
  DrmFbIdHandle(const DrmFbIdHandle &) = delete;
  auto operator=(const DrmFbIdHandle &) = delete;
  auto operator=(DrmFbIdHandle &&) = delete;

  auto GetFbId [[nodiscard]] () const -> uint32_t override {
    return fb_id_;
  }

 private:
  explicit DrmFbIdHandle(std::shared_ptr<GemHandleTable> gem_table);

  const std::shared_ptr<GemHandleTable> gem_table_;

  uint32_t fb_id_{};
  std::array<GemHandle, kBufferMaxPlanes> gem_handles_{};
  /* One entry per import from |gem_table_|, released one by one. */
  std::vector<GemHandle> imported_handles_;
};

// Interface for importing a drm framebuffer from a BufferInfo object.
class DrmFbImporter {
 public:
  virtual auto GetOrCreateFbId(BufferInfo *bo)
      -> std::shared_ptr<DrmFbIdHandle> = 0;
  virtual ~DrmFbImporter() = default;
};

// Implementation of DrmFbImporter which caches imported framebuffers and tracks
// their lifetime using std::weak_ptr.
class DrmFbCachedImporter : public DrmFbImporter {
 public:
  explicit DrmFbCachedImporter(DrmDevice &drm) : drm_(&drm) {};
  ~DrmFbCachedImporter() override = default;
  DrmFbCachedImporter(const DrmFbCachedImporter &) = delete;
  DrmFbCachedImporter(DrmFbCachedImporter &&) = delete;
  auto operator=(const DrmFbCachedImporter &) = delete;
  auto operator=(DrmFbCachedImporter &&) = delete;

  auto GetOrCreateFbId(BufferInfo *bo)
      -> std::shared_ptr<DrmFbIdHandle> override;

 private:
  void CleanupEmptyCacheElements() {
    for (auto it = drm_fb_id_handle_cache_.begin();
         it != drm_fb_id_handle_cache_.end();) {
      if (it->second.expired()) {
        it = drm_fb_id_handle_cache_.erase(it);
      } else {
        ++it;
      }
    }
  }

  DrmDevice *const drm_;
  /* Created on the first import: the DrmDevice opens its fd after building
   * this importer. Holding the fd keeps it open for framebuffers that outlive
   * the DrmDevice. */
  std::shared_ptr<GemHandleTable> gem_table_;

  std::map<GemHandle, std::weak_ptr<DrmFbIdHandle>> drm_fb_id_handle_cache_;
};

}  // namespace android::drm_hwcomposer
