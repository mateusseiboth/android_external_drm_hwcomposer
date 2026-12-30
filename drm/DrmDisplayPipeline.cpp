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

#include "DrmDisplayPipeline.h"

#include <algorithm>

#include "compositor/CompositionPlanner.h"
#include "compositor/LayerData.h"
#include "drm/DrmAtomicCommitSink.h"
#include "drm/DrmConnector.h"
#include "drm/DrmCrtc.h"
#include "drm/DrmDevice.h"
#include "drm/DrmEncoder.h"
#include "drm/DrmPlane.h"
#include "drm/ResourceManager.h"
#include "utils/log.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

static auto TryCreatePipeline(DrmDevice &dev, DrmConnector &connector,
                              DrmEncoder &enc, DrmCrtc &crtc)
    -> std::unique_ptr<DrmDisplayPipeline> {
  /* Check if resources are available */

  auto pipe = std::make_unique<DrmDisplayPipeline>();
  pipe->device = &dev;
  pipe->importer = &dev.GetDefaultFbImporter();

  pipe->connector = connector.BindPipeline(pipe.get());
  pipe->encoder = enc.BindPipeline(pipe.get());
  pipe->crtc = crtc.BindPipeline(pipe.get());

  if (!pipe->connector || !pipe->encoder || !pipe->crtc) {
    return {};
  }

  std::vector<DrmPlane *> primary_planes;

  /* Attach necessary resources */
  auto display_planes = std::vector<DrmPlane *>();
  for (const auto &plane : dev.GetPlanes()) {
    if (plane->IsCrtcSupported(crtc)) {
      switch (plane->GetType()) {
        case DRM_PLANE_TYPE_PRIMARY:
          primary_planes.emplace_back(plane.get());
          break;
        case DRM_PLANE_TYPE_OVERLAY:
        case DRM_PLANE_TYPE_CURSOR:
          break;
        default:
          ALOGE("Unknown type for plane %d", plane->GetId());
          break;
      }
    }
  }

  if (primary_planes.empty()) {
    ALOGE("Primary plane for CRTC %d not found", crtc.GetId());
    return {};
  }

  for (const auto &plane : primary_planes) {
    pipe->primary_plane = plane->BindPipeline(pipe.get());
    if (pipe->primary_plane) {
      break;
    }
  }

  if (!pipe->primary_plane) {
    ALOGE("Failed to bind primary plane");
    return {};
  }

  return pipe;
}

static auto TryCreatePipelineUsingEncoder(DrmDevice &dev, DrmConnector &conn,
                                          DrmEncoder &enc)
    -> std::unique_ptr<DrmDisplayPipeline> {
  /* First try to use the currently-bound crtc */
  auto *crtc = dev.FindCrtcById(enc.GetCurrentCrtcId());
  if (crtc != nullptr) {
    auto pipeline = TryCreatePipeline(dev, conn, enc, *crtc);
    if (pipeline) {
      return pipeline;
    }
  }

  /* Try to find a possible crtc which will work */
  for (const auto &crtc : dev.GetCrtcs()) {
    if (enc.SupportsCrtc(*crtc)) {
      auto pipeline = TryCreatePipeline(dev, conn, enc, *crtc);
      if (pipeline) {
        return pipeline;
      }
    }
  }

  /* We can't use this encoder, but nothing went wrong, try another one */
  return {};
}

auto DrmDisplayPipeline::CreatePipeline(DrmConnector &connector)
    -> std::unique_ptr<DrmDisplayPipeline> {
  auto &dev = connector.GetDev();
  /* Try to use current setup first */
  auto *encoder = dev.FindEncoderById(connector.GetCurrentEncoderId());

  if (encoder != nullptr) {
    auto pipeline = TryCreatePipelineUsingEncoder(dev, connector, *encoder);
    if (pipeline) {
      return pipeline;
    }
  }

  for (const auto &enc : dev.GetEncoders()) {
    if (connector.SupportsEncoder(*enc)) {
      auto pipeline = TryCreatePipelineUsingEncoder(dev, connector, *enc);
      if (pipeline) {
        return pipeline;
      }
    }
  }

  ALOGE("Could not find a suitable encoder/crtc for connector %s",
        connector.GetName().c_str());

  return {};
}

auto DrmDisplayPipeline::GetUsablePlanes() const -> UsablePlanes {
  UsablePlanes pair;
  auto &[planes, cursor] = pair;

  planes.emplace_back(primary_plane);

  /* Legacy KMS (#519) shows only the primary plane: SurfaceFlinger draws the
   * pointer and every other layer into the client target. */
  if (device->IsLegacyKms()) {
    return pair;
  }

  const bool use_overlays = UsesOverlayPlanes();
  const bool use_cursor = UsesCursorPlane();
  for (const auto &plane : device->GetPlanes()) {
    if (plane->IsCrtcSupported(*crtc->Get())) {
      if (plane->GetType() == DRM_PLANE_TYPE_OVERLAY && use_overlays) {
        auto op = plane->BindPipeline(this, true);
        if (op) {
          planes.emplace_back(op);
        }
      } else if (plane->GetType() == DRM_PLANE_TYPE_CURSOR && use_cursor) {
        if (cursor) {
          ALOGW(
              "Encountered multiple cursor planes for CRTC %d. Ignoring "
              "plane %d",
              crtc->Get()->GetId(), plane->GetId());
        } else {
          cursor = plane->BindPipeline(this, true);
        }
      }
    }
  }

  /* Never more planes than the driver blends on one CRTC (#351). The cursor
   * plane is not one of the overlay planes, but where it can take one of the
   * driver's slots (amdgpu's overlay cursor) a slot stays free for it, so a
   * layout on overlay planes never fails because the pointer is shown. The
   * planes the driver wants kept free for other screens stay unused too. The
   * primary plane is always offered. */
  const auto &budget = device->GetPlaneBudget();
  if (budget) {
    const size_t cursor_slot = cursor && budget->cursor_takes_a_plane ? 1 : 0;
    const size_t reserved = cursor_slot + budget->planes_kept_free;
    const size_t max_planes = budget->max_planes_per_crtc > reserved
                                  ? budget->max_planes_per_crtc - reserved
                                  : 1;
    if (planes.size() > max_planes) {
      planes.resize(max_planes);
    }
  }

  return pair;
}

/* A layer the driver refuses on any plane (#351): too little of it on the
 * screen, or scaled beyond what the planes do. Without limits for the driver
 * every layer fits and the test commit decides. */
auto DrmDisplayPipeline::FitsPlaneLimits(
    const LayerData &layer, std::pair<uint32_t, uint32_t> display_size) const
    -> bool {
  const auto &limits = device->GetPlaneLimits();
  if (!limits) {
    return true;
  }

  const auto screen_width = static_cast<int32_t>(display_size.first);
  const auto screen_height = static_cast<int32_t>(display_size.second);
  const IRect dst = layer.pi.display_frame.i_rect.value_or(
      IRect{0, 0, screen_width, screen_height});
  const int32_t visible_width = std::min(dst.right, screen_width) -
                                std::max(dst.left, 0);
  const int32_t visible_height = std::min(dst.bottom, screen_height) -
                                 std::max(dst.top, 0);
  if (visible_width < limits->min_visible_width ||
      visible_height < limits->min_visible_height) {
    return false;
  }

  /* The driver takes whole pixels of the source (16.16 fixed point, the
   * fraction dropped). */
  FRect src{};
  if (layer.pi.source_crop.f_rect) {
    src = *layer.pi.source_crop.f_rect;
  } else if (layer.bi) {
    src = FRect{0, 0, static_cast<float>(layer.bi->width),
                static_cast<float>(layer.bi->height)};
  } else {
    return true;
  }
  const auto src_width = static_cast<int64_t>(src.Width());
  const auto src_height = static_cast<int64_t>(src.Height());
  if (src_width < 1 || src_height < 1) {
    return false;
  }

  auto fits_scale = [&](int64_t from, int64_t to) {
    return to * limits->max_downscale >= from &&
           to <= from * limits->max_upscale;
  };
  /* The display core scales the source as it is, DRM's plane check scales it
   * rotated: a layer turned by 90 degrees must pass both. */
  const bool fits = fits_scale(src_width, dst.Width()) &&
                    fits_scale(src_height, dst.Height());
  if (!layer.pi.transform.rotate90) {
    return fits;
  }
  return fits && fits_scale(src_height, dst.Width()) &&
         fits_scale(src_width, dst.Height());
}

/* ro.vendor.hwc.use_overlay_planes=panel (#351): only the PC's own panel, and
 * only while it is the only display, puts layers on overlay planes. amdgpu's
 * overlay planes can go to any CRTC and take their display pipes from one pool
 * shared by every screen: with a second monitor on AMD Renoir the taskbar of the
 * monitor vanished whenever its screen stood still, and a monitor connected
 * while the panel holds every pipe has none left to light up. A display of
 * another GPU than the renderer shows copies of its client target and cannot
 * scan out the renderer's buffers. */
auto DrmDisplayPipeline::UsesOverlayPlanes() const -> bool {
  switch (Properties::GetOverlayPlanes()) {
    case OverlayPlanes::kOff:
      return false;
    case OverlayPlanes::kOn:
      return true;
    case OverlayPlanes::kPanelOnly:
      return connector->Get()->IsBuiltInPanel() && device->IsRenderGpu() &&
             device->GetResMan().GetAttachedDisplayCount() == 1;
  }
  return false;
}

/* vendor.hwc.drm.cursor_plane (#279): "0" and "1" for a test, else the cursor
 * plane unless the display engine draws the pointer on it with artifacts
 * (amdgpu on DCE 8). Without the cursor plane SurfaceFlinger draws the pointer
 * into the client target. */
auto DrmDisplayPipeline::UsesCursorPlane() const -> bool {
  switch (Properties::GetCursorPlane()) {
    case CursorPlane::kOff:
      return false;
    case CursorPlane::kOn:
      return true;
    case CursorPlane::kAuto:
      return !device->IsCursorPlaneUnreliable();
  }
  return true;
}

DrmConnector *DrmDisplayPipeline::FindWritebackConnectorForPipeline() const {
  for (const auto &wb_connector : device->GetWritebackConnectors()) {
    for (const auto &encoder : device->GetEncoders()) {
      if (wb_connector->SupportsEncoder(*encoder) &&
          encoder->SupportsCrtc(*(crtc->Get()))) {
        return wb_connector.get();
      }
    }
  }
  return nullptr;
}

DrmDisplayPipeline::~DrmDisplayPipeline() = default;

}  // namespace android::drm_hwcomposer
