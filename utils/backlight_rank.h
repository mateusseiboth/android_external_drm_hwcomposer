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

#include <dirent.h>
#include <unistd.h>
#include <climits>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <string>
#include <tuple>
#include <vector>

namespace android {

struct RankedBacklight {
  std::string name;
  /* Why it is where it is, for the log. */
  std::string reason;
};

namespace backlight_sysfs {

inline auto RealPath(const std::string &path) -> std::string {
  std::array<char, PATH_MAX> real{};
  return realpath(path.c_str(), real.data()) != nullptr ? real.data()
                                                        : std::string();
}

/* The device a backlight belongs to: the GPU itself for acpi_video (the GPU's
 * ACPI companion registers it below its PCI device), the connector for a
 * native one (intel_backlight, amdgpu_bl*, nv_backlight), a platform device
 * for a vendor one. An ACPI node without a PCI parent counts as the device it
 * stands for (its physical_node). */
inline auto FindOwner(const std::string &backlight_dir) -> std::string {
  const auto device = RealPath(backlight_dir + "/device");
  const auto physical = RealPath(device + "/physical_node");
  return physical.empty() ? device : physical;
}

inline auto IsBelow(const std::string &path, const std::string &dir) -> bool {
  return !dir.empty() && (path == dir || path.rfind(dir + "/", 0) == 0);
}

/* A GPU, or a connector of one. */
inline auto IsGpu(const std::string &owner) -> bool {
  return owner.find("/drm/") != std::string::npos ||
         access((owner + "/drm").c_str(), F_OK) == 0;
}

inline auto ReadType(const std::string &backlight_dir) -> std::string {
  std::string type;
  std::ifstream(backlight_dir + "/type") >> type;
  return type;
}

/* The order of the kernel's backlight types for a panel: the GPU's own
 * register first, then the vendor's driver, then the firmware's ACPI method. */
inline auto RankType(const std::string &type) -> int {
  constexpr std::array<const char *, 3> kTypes = {"raw", "platform",
                                                  "firmware"};
  const auto found = std::find(kTypes.begin(), kTypes.end(), type);
  return static_cast<int>(found - kTypes.begin());
}

inline auto ListNames(const std::string &class_dir)
    -> std::vector<std::string> {
  std::vector<std::string> names;
  DIR *dir = opendir(class_dir.c_str());
  if (dir == nullptr)
    return names;
  for (dirent *e = readdir(dir); e != nullptr; e = readdir(dir)) {
    const std::string name = e->d_name;
    if (name != "." && name != "..")
      names.push_back(name);
  }
  closedir(dir);
  std::sort(names.begin(), names.end());
  return names;
}

inline auto ByName(const std::vector<std::string> &names, const char *reason)
    -> std::vector<RankedBacklight> {
  std::vector<RankedBacklight> ranked;
  for (const auto &name : names)
    ranked.push_back({name, reason});
  return ranked;
}

}  // namespace backlight_sysfs

/*
 * The backlights of <class_dir> (/sys/class/backlight) to try for a panel on
 * the GPU whose sysfs device is <gpu_device>, best first. A laptop with two
 * GPUs has an acpi_video backlight for each, and the one of the GPU without
 * the panel darkens the panel (#682): the backlights of the panel's GPU come
 * first, then those of no GPU, each raw, then platform, then firmware; those
 * of another GPU are left out. When none is left, or the GPU is unknown,
 * every backlight comes by name, as before.
 */
inline auto RankBacklights(const std::string &class_dir,
                           const std::string &gpu_device)
    -> std::vector<RankedBacklight> {
  const auto names = backlight_sysfs::ListNames(class_dir);
  if (gpu_device.empty())
    return backlight_sysfs::ByName(names,
                                   "the panel's GPU is unknown: by name");

  std::vector<std::tuple<bool, int, RankedBacklight>> kept;
  for (const auto &name : names) {
    const auto dir = class_dir + "/" + name;
    const auto owner = backlight_sysfs::FindOwner(dir);
    const bool is_ours = backlight_sysfs::IsBelow(owner, gpu_device);
    if (!is_ours && backlight_sysfs::IsGpu(owner))
      continue;
    const auto type = backlight_sysfs::ReadType(dir);
    const std::string where = is_ours ? "on the panel's GPU" : "of no GPU";
    kept.emplace_back(!is_ours, backlight_sysfs::RankType(type),
                      RankedBacklight{name, where + ", type " + type});
  }
  if (kept.empty())
    return backlight_sysfs::
        ByName(names, "none on the panel's GPU or of no GPU: by name");

  std::stable_sort(kept.begin(), kept.end(), [](const auto &a, const auto &b) {
    return std::tie(std::get<0>(a), std::get<1>(a)) <
           std::tie(std::get<0>(b), std::get<1>(b));
  });
  std::vector<RankedBacklight> ranked;
  for (auto &entry : kept)
    ranked.push_back(std::move(std::get<2>(entry)));
  return ranked;
}

}  // namespace android
