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

#include <cstdint>
#include <functional>
#include <memory>

#include "bufferinfo/BufferInfo.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {

class DrmFbIdHandle;

/* A buffer of the display's GPU that is scanned out: a dumb buffer, which is
 * the memory the display engine of every KMS driver can read. */
struct ScanoutBuffer {
  std::shared_ptr<DrmFbIdHandle> fb;
  uint8_t *pixels{};
  uint32_t pitch{};
  /* Of the pool the buffer belongs to, to drop what a blitter keeps per
   * buffer when the pool is replaced. */
  uint64_t pool_id{};
  /* Holds the dumb buffer's prime fd (LINEAR) and its mapping. */
  BufferInfo bi{};
};

/* How a client target (linear, in the renderer's memory) reaches a scanout
 * buffer of the display's GPU. One instance lives on the copy thread and is
 * only used there. */
class ClientTargetBlitter {
 public:
  ClientTargetBlitter() = default;
  virtual ~ClientTargetBlitter() = default;
  ClientTargetBlitter(const ClientTargetBlitter &) = delete;
  ClientTargetBlitter(ClientTargetBlitter &&) = delete;
  auto operator=(const ClientTargetBlitter &) = delete;
  auto operator=(ClientTargetBlitter &&) = delete;

  virtual auto GetName() const -> const char * = 0;

  /* DRM format of the scanout buffers that receive |src|. */
  virtual auto GetDestinationFormat(const BufferInfo &src) const
      -> uint32_t = 0;

  /* Called once the copy is submitted to the GPU, before it is done, with the
   * fence of every use of |src| so far (the GPU's read of it included), or
   * none when the copy has no such fence: whoever draws into |src| next has to
   * wait for it. */
  using SubmittedFn = std::function<void(SharedFd)>;

  /* Copies |src|, rendered by now, into |dst|; false leaves |dst| unfinished
   * and not to be shown. Returns once the pixels are there. */
  virtual auto Blit(const BufferInfo &src, const ScanoutBuffer &dst,
                    const SubmittedFn &on_submitted) -> bool = 0;

  /* Lets go of every client target the blitter kept, so none stays alive
   * after the renderer freed it. */
  virtual void Flush() {
  }
};

/* Whether a client target can be blitted at all: linear, 32 bits per pixel. */
auto IsBlittable(const BufferInfo &bi) -> bool;

/* The CPU copy, for when the display's GPU has no EGL. */
auto CreateCpuBlitter() -> std::unique_ptr<ClientTargetBlitter>;

/* The display's GPU copies: it samples the client target and draws it into the
 * scanout buffer. Null, after logging why, when EGL cannot be set up on the
 * render node of the DRM device |drm_fd|. Must be called on the thread that
 * will blit. */
auto CreateEglBlitter(int drm_fd) -> std::unique_ptr<ClientTargetBlitter>;

/* The best blitter there is for the display's device: EGL, else the CPU. */
auto CreateBlitter(int drm_fd) -> std::unique_ptr<ClientTargetBlitter>;

}  // namespace android::drm_hwcomposer
