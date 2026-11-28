/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "HwcBufferCache.h"

#include <utility>

#include "drm/DrmFbImporter.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

HwcBufferCache::HwcBufferCache(ImporterCallback importer)
    : importer_(std::move(importer)) {
}

void HwcBufferCache::SetSlot(int32_t slot_id,
                             const std::optional<BufferInfo>& bi) {
  if (bi == std::nullopt) {
    slots_.erase(slot_id);
    return;
  }
  slots_[slot_id] = {
      .bi = bi.value(),
      .fb = {},
  };
  /* No log on failure: the importer returns nullptr in headless mode, and
   * DrmFbCachedImporter logs the DRM error itself. */
  ImportFb(slots_[slot_id]);
}

std::optional<BufferInfo> HwcBufferCache::GetBufferInfo(int32_t slot_id) {
  auto* slot_entry = GetSlot(slot_id);
  if (slot_entry == nullptr) {
    return std::nullopt;
  }
  return slot_entry->bi;
}

/* A buffer no plane can scan out (YUV on virtio-gpu) fails every time:
 * retry on the 2nd, 4th, 8th... use, then every 64th, instead of every frame.
 * The use right after SetSlot, which just tried, is the 1st. */
static bool IsImportRetryDue(uint32_t uses) {
  constexpr uint32_t kMaxBackoff = 64;
  if (uses > kMaxBackoff) {
    return uses % kMaxBackoff == 0;
  }
  return uses > 1 && (uses & (uses - 1)) == 0;
}

std::shared_ptr<DrmFbIdHandle> HwcBufferCache::GetFb(int32_t slot_id) {
  auto* slot_entry = GetSlot(slot_id);
  if (slot_entry == nullptr) {
    return nullptr;
  }
  if (slot_entry->fb == nullptr &&
      IsImportRetryDue(++slot_entry->uses_without_fb)) {
    ImportFb(*slot_entry);
    ALOGI_IF(slot_entry->fb != nullptr,
             "Framebuffer of layer %p slot %d imported on retry %u", this,
             slot_id, slot_entry->uses_without_fb);
  }
  return slot_entry->fb;
}

void HwcBufferCache::Clear() {
  slots_.clear();
}

bool HwcBufferCache::ImportFb(BufferSlot& slot) const {
  if (slot.fb == nullptr) {
    slot.fb = importer_(slot.bi);
  }
  return slot.fb != nullptr;
}

HwcBufferCache::BufferSlot* HwcBufferCache::GetSlot(int32_t slot_id) {
  auto it = slots_.find(slot_id);
  if (it == slots_.end()) {
    return nullptr;
  }
  return &it->second;
}

}  // namespace android::drm_hwcomposer
