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
#include <map>
#include <tuple>
#include <vector>

namespace android {

/* A display config as the VRR grouping sees it (#681). */
struct VrrGroupCandidate {
  int32_t id;
  uint32_t group;
  uint32_t width;
  uint32_t height;
  /* The output type: changing it is a mode set, another kind never joins. */
  uint32_t kind;
  float hz;
  /* Neither disabled nor interlaced. */
  bool usable;
};

/*
 * While VRR runs, KMS keeps the fastest mode of a size and a change to another
 * rate of that size within its config group is frame pacing, no mode set
 * (#661). Each usable config gets the group of the fastest usable config of its
 * size and kind; of two at that rate, the first listed leads, as GetVrrMode()
 * picks it. Unusable configs get no entry and keep their group.
 */
inline auto JoinGroupsForVrr(const std::vector<VrrGroupCandidate> &configs)
    -> std::map<int32_t, uint32_t> {
  using Key = std::tuple<uint32_t, uint32_t, uint32_t>;
  std::map<Key, const VrrGroupCandidate *> fastest;
  for (const auto &config : configs) {
    if (!config.usable) {
      continue;
    }
    auto &leader = fastest[Key{config.width, config.height, config.kind}];
    if (leader == nullptr || config.hz > leader->hz) {
      leader = &config;
    }
  }
  std::map<int32_t, uint32_t> groups;
  for (const auto &config : configs) {
    if (config.usable) {
      groups[config.id] = fastest[Key{config.width, config.height, config.kind}]
                              ->group;
    }
  }
  return groups;
}

}  // namespace android
