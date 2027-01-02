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
#include <utility>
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
 * register first, then the vendor's driver, then the firmware's ACPI method.
 * An unknown type comes last. */
inline auto RankType(const std::string &type) -> int {
  constexpr std::array<const char *, 3> kTypes = {"raw", "platform",
                                                  "firmware"};
  const auto found = std::find(kTypes.begin(), kTypes.end(), type);
  return static_cast<int>(found - kTypes.begin());
}

/* Stable: backlights of the same type keep their order by name. */
inline void SortByType(const std::string &class_dir,
                       std::vector<RankedBacklight> &backlights) {
  std::vector<std::pair<int, RankedBacklight>> typed;
  for (const auto &backlight : backlights) {
    const auto type = ReadType(class_dir + "/" + backlight.name);
    typed.emplace_back(RankType(type),
                       RankedBacklight{backlight.name,
                                       backlight.reason + ", type " + type});
  }
  std::stable_sort(typed.begin(), typed.end(),
                   [](const auto &a, const auto &b) {
                     return a.first < b.first;
                   });
  backlights.clear();
  for (auto &entry : typed)
    backlights.push_back(std::move(entry.second));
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
 * first, then those of no GPU, each group by name as before; those of
 * another GPU are left out. When none is left, or the GPU is unknown, every
 * backlight comes by name, as before.
 *
 * On such a laptop the panel GPU's own backlights go raw, then platform, then
 * firmware: in discrete-GPU-only mode the _BCM of the discrete GPU's
 * acpi_video can be empty while nouveau's raw nv_backlight reaches the panel
 * (#682). With a single GPU the order by name stays, so a laptop with
 * intel_backlight and acpi_video0 keeps acpi_video0.
 */
inline auto RankBacklights(const std::string &class_dir,
                           const std::string &gpu_device)
    -> std::vector<RankedBacklight> {
  const auto names = backlight_sysfs::ListNames(class_dir);
  if (gpu_device.empty())
    return backlight_sysfs::ByName(names,
                                   "the panel's GPU is unknown: by name");

  std::vector<RankedBacklight> ours;
  std::vector<RankedBacklight> of_no_gpu;
  bool another_gpu_has_one = false;
  for (const auto &name : names) {
    const auto owner = backlight_sysfs::FindOwner(class_dir + "/" + name);
    if (backlight_sysfs::IsBelow(owner, gpu_device))
      ours.push_back({name, "on the panel's GPU"});
    else if (!backlight_sysfs::IsGpu(owner))
      of_no_gpu.push_back({name, "of no GPU"});
    else
      another_gpu_has_one = true;
  }
  if (ours.empty() && of_no_gpu.empty())
    return backlight_sysfs::
        ByName(names, "none on the panel's GPU or of no GPU: by name");

  if (another_gpu_has_one)
    backlight_sysfs::SortByType(class_dir, ours);
  ours.insert(ours.end(), of_no_gpu.begin(), of_no_gpu.end());
  return ours;
}

}  // namespace android
