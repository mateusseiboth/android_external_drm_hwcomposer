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

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

namespace android {

struct DrmCard {
  std::string path;
  int index;
};

/*
 * The DRM nodes "<prefix><N>" that exist (prefix "/dev/dri/card"), in number order. Numbers can have
 * gaps: under UEFI simpledrm takes card0 and, once the GPU driver takes the screen over, the GPU is
 * card1 while card0 is gone.
 */
inline std::vector<DrmCard> ListDrmCards(const std::string &prefix) {
  const auto slash = prefix.rfind('/');
  const std::string dir = slash == std::string::npos ? "." : prefix.substr(0, slash);
  const std::string name_prefix = prefix.substr(slash == std::string::npos ? 0 : slash + 1);
  std::vector<DrmCard> cards;
  DIR *d = opendir(dir.c_str());
  if (d == nullptr)
    return cards;
  for (dirent *e = readdir(d); e != nullptr; e = readdir(d)) {
    const std::string name = e->d_name;
    if (name.size() <= name_prefix.size() || name.compare(0, name_prefix.size(), name_prefix) != 0)
      continue;
    const std::string number = name.substr(name_prefix.size());
    if (!std::all_of(number.begin(), number.end(), [](unsigned char c) { return std::isdigit(c); }))
      continue;
    cards.push_back({dir + "/" + name, std::atoi(number.c_str())});
  }
  closedir(d);
  std::sort(cards.begin(), cards.end(),
            [](const DrmCard &a, const DrmCard &b) { return a.index < b.index; });
  return cards;
}

}  // namespace android
