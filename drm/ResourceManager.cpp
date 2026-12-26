/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "ResourceManager.h"

#include <android-base/strings.h>
#include <xf86drmMode.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <sstream>
#include <thread>

#include "backend/BackendManager.h"
#include "bufferinfo/BufferInfoGetter.h"
#include "drm/DrmConnector.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/UEventListener.h"
#include "utils/drm_cards.h"
#include "utils/log.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

ResourceManager::ResourceManager(
    PipelineToFrontendBindingInterface *p2f_bind_interface)
    : frontend_interface_(p2f_bind_interface) {
  uevent_listener_ = UEventListener::CreateInstance();
}

ResourceManager::~ResourceManager() {
  uevent_listener_->StopThread();
}

void ResourceManager::Init() {
  if (initialized_) {
    ALOGE("Already initialized");
    return;
  }

  color_pipeline_enabled_ = Properties::UseColorPipeline();
  force_p3_support_ = Properties::ForceP3Support();
  external_only_ = Properties::UseExternalDisplayOnly();
  internal_held_back_ = false;
  internal_hold_decided_ = false;

  // Could be a valid path or it can have at the end of it the wildcard %
  // which means that it will try open all devices until an error is met.
  std::string path_pattern = Properties::GetDevicePath();
  if (path_pattern.empty()) {
    path_pattern = "/dev/dri/card%";
  }
  if (path_pattern.back() != '%') {
    auto dev = DrmDevice::CreateInstance(path_pattern, this, 0);
    if (dev) {
      drms_.emplace_back(std::move(dev));
    }
  } else {
    path_pattern.resize(path_pattern.size() - 1);
    // Every card<N> that exists, gaps included (UEFI: simpledrm was card0, the GPU is card1).
    // The index is the device's place among the opened ones, not N: it goes into the port of
    // every display (HwcDisplay::GetPort), so into the display IDs that the system keeps the
    // brightness and other display settings under, and N changes between boots (the GPU is card0
    // or card1 depending on when simpledrm lets go of card0).
    for (const auto &card : ListDrmCards(path_pattern)) {
      auto dev = DrmDevice::CreateInstance(card.path, this,
                                           static_cast<uint32_t>(drms_.size()));
      if (dev) {
        drms_.emplace_back(std::move(dev));
      }
    }
  }

  // Ensure that Backends have been initialized before the BackendManager is
  // used.
  BackendManager::GetInstance().InitializeBackends();

  auto display_str = Properties::InternalDisplayNames();
  auto display_names = base::Tokenize(display_str, ",");
  displays_.insert(display_names.begin(), display_names.end());

  scale_with_gpu_ = Properties::ScaleWithGpu();
  ctm_handling_ = Properties::GetCtmHandling();

  if (BufferInfoGetter::GetInstance() == nullptr) {
    auto buffer_info_getter = BackendManager::GetInstance()
                                  .CreateBufferInfoGetter();
    if (!buffer_info_getter) {
      ALOGE("Failed to create BufferInfoGetter");
      return;
    }
    BufferInfoGetter::Init(std::move(buffer_info_getter));
  }

  for (auto &drm : drms_) {
    drm->ResetConnectorsAndCrtcs();
  }

  uevent_listener_->RegisterHotplugHandler([this] {
    const std::unique_lock lock(GetMainLock());
    for (auto &drm : drms_) {
      auto stale_connectors = drm->RefreshConnectors();
      DetachStalePipelines(stale_connectors);
    }
    UpdateFrontendDisplays();
  });

  UpdateFrontendDisplays();

  initialized_ = true;
}

void ResourceManager::DeInit() {
  if (!initialized_) {
    ALOGE("Not initialized");
    return;
  }

  uevent_listener_->RegisterHotplugHandler({});

  DetachAllFrontendDisplays();
  drms_.clear();

  initialized_ = false;
}

const std::set<std::string>& ResourceManager::GetInternalDisplayNames() {
  return displays_;
}

auto ResourceManager::GetTimeMonotonicNs() -> int64_t {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  constexpr int64_t kNsInSec = 1000000000LL;
  return (int64_t(ts.tv_sec) * kNsInSec) + int64_t(ts.tv_nsec);
}

/* Asks the kernel again: a connector's modes are only read by SyncConnectors,
 * which runs after the decision, so the cached ones are still empty on the
 * first look and a monitor connected at boot would never count (#283). */
bool ResourceManager::HasUsableExternal(
    const std::vector<DrmConnector *> &ordered_connectors) {
  return std::any_of(ordered_connectors.begin(), ordered_connectors.end(),
                     [](DrmConnector *conn) {
                       if (!conn->IsExternal()) {
                         return false;
                       }
                       conn->UpdateModes();
                       return conn->IsConnected() && !conn->GetModes().empty();
                     });
}

/* A monitor on USB-C or a dock can show up a moment after the service starts:
 * wait a little for it before giving the primary slot to the panel for good,
 * since SurfaceFlinger cannot change its primary display later. */
bool ResourceManager::WaitForUsableExternal(
    const std::vector<DrmConnector *> &ordered_connectors) {
  constexpr int kAttempts = 12;
  constexpr auto kStep = std::chrono::milliseconds(250);
  for (int i = 0; i < kAttempts; i++) {
    if (HasUsableExternal(ordered_connectors)) {
      return true;
    }
    std::this_thread::sleep_for(kStep);
  }
  return HasUsableExternal(ordered_connectors);
}

/* "Use only the external display" (#283). The built-in panel is not given to
 * the frontend while a monitor is connected, so the monitor takes the primary
 * display (SurfaceFlinger cannot change its primary display while it runs):
 * this is decided once, at the first look at the connectors, and so the monitor
 * has to be connected when the PC starts. When the last monitor goes the panel
 * comes back, whatever the setting says, so the PC is never left with no screen.
 */
bool ResourceManager::UpdateInternalHeldBack(
    const std::vector<DrmConnector *> &ordered_connectors) {
  if (!external_only_) {
    return false;
  }
  if (!internal_hold_decided_) {
    internal_hold_decided_ = true;
    internal_held_back_ = WaitForUsableExternal(ordered_connectors);
    ALOGI("Use only the external display: built-in panel %s",
          internal_held_back_ ? "held back" : "kept, no monitor connected");
  } else if (internal_held_back_ && !HasUsableExternal(ordered_connectors)) {
    ALOGI("Use only the external display: the monitor is gone, built-in panel "
          "back");
    internal_held_back_ = false;
  }
  return internal_held_back_;
}

/* The panel is not driven by anyone while it is held back: the kernel keeps
 * what the boot left on it, so turn it off (and with it its backlight). */
void ResourceManager::TurnOffConnector(DrmConnector &conn) {
  const auto &dpms = conn.GetDpmsProperty();
  if (dpms.GetId() == 0) {
    return;
  }
  const int err = drmModeConnectorSetProperty(*conn.GetDev().GetFd(),
                                              conn.GetId(), dpms.GetId(),
                                              DRM_MODE_DPMS_OFF);
  if (err != 0) {
    ALOGW("Failed to turn off %s: %d", conn.GetName().c_str(), err);
  }
}

void ResourceManager::UpdateFrontendDisplays() {
  auto ordered_connectors = GetOrderedConnectors();
  SyncConnectors(ordered_connectors);
  // A monitor that has no pipeline gives the PC no screen at all: take the
  // built-in panel back and look again.
  if (internal_held_back_ &&
      std::none_of(attached_pipelines_.begin(), attached_pipelines_.end(),
                   [](const auto &p) { return p.first->IsExternal(); })) {
    ALOGW("Use only the external display: no monitor could be attached");
    internal_held_back_ = false;
    SyncConnectors(ordered_connectors);
  }
  PublishPrimaryKind(ordered_connectors);
  frontend_interface_->FinalizeDisplayBinding();
}

/* The primary display is the first one bound and never changes while the
 * service runs. Tell the system if it is a monitor (a desktop PC, or a panel
 * held back by "Use only the external display") or the PC's own panel. */
void ResourceManager::PublishPrimaryKind(
    const std::vector<DrmConnector *> &ordered_connectors) {
  if (primary_kind_published_) {
    return;
  }
  const auto primary = std::find_if(ordered_connectors.begin(),
                                    ordered_connectors.end(),
                                    [this](DrmConnector *conn) {
                                      return attached_pipelines_.count(conn) != 0;
                                    });
  if (primary == ordered_connectors.end()) {
    return;
  }
  primary_kind_published_ = true;
  Properties::SetPrimaryDisplayIsMonitor((*primary)->IsExternal());
}

void ResourceManager::SyncConnectors(
    const std::vector<DrmConnector *> &ordered_connectors) {
  const bool hold_internal = UpdateInternalHeldBack(ordered_connectors);

  for (auto *conn : ordered_connectors) {
    conn->UpdateModes();
    const bool is_held_back = hold_internal && conn->IsInternal();
    if (is_held_back && conn->IsConnected() && !conn->IsVirtual()) {
      TurnOffConnector(*conn);
    }
    auto connected = conn->IsConnected() && !is_held_back;
    auto attached = attached_pipelines_.count(conn) != 0;

    if (connected != attached) {
      ALOGI("%s connector %s", connected ? "Attaching" : "Detaching",
            conn->GetName().c_str());

      if (connected) {
        std::shared_ptr<DrmDisplayPipeline>
            pipeline = BackendManager::GetInstance().CreatePipelineForConnector(
                *conn);
        ALOGE_IF(pipeline == nullptr,
                 "Failed to create pipeline for connector %s",
                 conn->GetName().c_str());
        if (pipeline) {
          frontend_interface_->BindDisplay(pipeline);
          attached_pipelines_[conn] = std::move(pipeline);
        }
      } else {
        auto &pipeline = attached_pipelines_[conn];
        frontend_interface_->UnbindDisplay(pipeline);
        attached_pipelines_.erase(conn);
      }
    }
    if (connected) {
      if (!conn->IsLinkStatusGood())
        frontend_interface_->NotifyDisplayLinkStatus(attached_pipelines_[conn]);

      // If content protection is not enabled anymore, inform frontend so it
      // can terminate HDCP handling for this display.
      if (conn->UpdateContentProtection() &&
          !conn->IsContentProtectionEnabled()) {
        frontend_interface_->NotifyHdcpTermination(attached_pipelines_[conn]);
      }
    }
  }
}

void ResourceManager::DetachStalePipelines(
    const std::vector<std::unique_ptr<DrmConnector>> &stale_connectors) {
  for (const auto &conn : stale_connectors) {
    auto it = attached_pipelines_.find(conn.get());
    if (it != attached_pipelines_.end()) {
      ALOGI("Detaching pipeline for stale connector %s (id=%d)",
            conn->GetName().c_str(), conn->GetId());
      frontend_interface_->UnbindDisplay(it->second);
      attached_pipelines_.erase(it);
    }
  }
}

void ResourceManager::DetachAllFrontendDisplays() {
  for (auto &p : attached_pipelines_) {
    frontend_interface_->UnbindDisplay(p.second);
  }
  attached_pipelines_.clear();
  frontend_interface_->FinalizeDisplayBinding();
}

auto ResourceManager::GetOrderedConnectors() -> std::vector<DrmConnector *> {
  /* Put internal displays first then external to
   * ensure Internal will take Primary slot
   */

  std::vector<DrmConnector *> ordered_connectors;

  for (auto &drm : drms_) {
    for (const auto &conn : drm->GetConnectors()) {
      if (conn->IsInternal()) {
        ordered_connectors.emplace_back(conn.get());
      }
    }
  }

  for (auto &drm : drms_) {
    for (const auto &conn : drm->GetConnectors()) {
      if (conn->IsExternal()) {
        ordered_connectors.emplace_back(conn.get());
      }
    }
  }

  return ordered_connectors;
}

auto ResourceManager::GetVirtualDisplayPipeline()
    -> std::shared_ptr<DrmDisplayPipeline> {
  for (auto &drm : drms_) {
    for (const auto &conn : drm->GetWritebackConnectors()) {
      auto pipeline = DrmDisplayPipeline::CreatePipeline(*conn);
      if (!pipeline) {
        ALOGE("Failed to create pipeline for writeback connector %s",
              conn->GetName().c_str());
      }
      if (pipeline) {
        return pipeline;
      }
    }
  }
  return {};
}

auto ResourceManager::GetWritebackConnectorsCount() -> uint32_t {
  uint32_t count = 0;
  for (auto &drm : drms_) {
    count += drm->GetWritebackConnectors().size();
  }
  return count;
}

}  // namespace android::drm_hwcomposer
