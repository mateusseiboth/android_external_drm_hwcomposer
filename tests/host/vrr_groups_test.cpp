// Host test of utils/vrr_groups.h:  tests/host/run.sh
// While VRR runs, KMS keeps the fastest mode of a size and a change to another
// rate of that size is frame pacing, not a mode set (#661). The panel of a ROG
// Flow Z13 (#681) had each of its eight 2560x1600 rates in a group of its own,
// so SurfaceFlinger never left 180 Hz.
#include "utils/vrr_groups.h"

#include <cstdio>

using android::JoinGroupsForVrr;
using android::VrrGroupCandidate;

static int failures = 0;

static void Expect(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    failures++;
  }
}

static VrrGroupCandidate Mode(int32_t id, uint32_t group, uint32_t w,
                              uint32_t h, float hz) {
  return {.id = id,
          .group = group,
          .width = w,
          .height = h,
          .kind = 0,
          .hz = hz,
          .usable = true};
}

int main() {
  /* The Z13's list: 180 Hz preferred, the other rates of the panel's size,
   * scaled modes at 180. */
  const std::vector<VrrGroupCandidate> z13 = {
      Mode(2, 1, 2560, 1600, 180.0F),   Mode(3, 2, 2560, 1600, 60.0F),
      Mode(4, 3, 2560, 1600, 120.02F),  Mode(5, 4, 2560, 1600, 96.0F),
      Mode(9, 8, 2560, 1600, 48.0F),    Mode(10, 9, 1920, 1200, 180.0F),
      Mode(11, 10, 1920, 1080, 180.0F),
  };
  auto groups = JoinGroupsForVrr(z13);
  Expect(groups.at(2) == 1, "180 Hz keeps its group");
  Expect(groups.at(3) == 1 && groups.at(4) == 1 && groups.at(5) == 1 &&
             groups.at(9) == 1,
         "every 2560x1600 rate joins the group of the 180 Hz mode");
  Expect(groups.at(10) == 9 && groups.at(11) == 10,
         "another size keeps its own group");

  /* The fastest mode need not come first, nor be the preferred one. */
  groups = JoinGroupsForVrr(
      {Mode(1, 1, 1920, 1080, 60.0F), Mode(2, 2, 1920, 1080, 144.0F)});
  Expect(groups.at(1) == 2 && groups.at(2) == 2,
         "60 Hz joins the group of 144 Hz");

  /* Interlaced or disabled modes never join, nor lead a group. */
  auto interlaced = Mode(2, 2, 1920, 1080, 120.0F);
  interlaced.usable = false;
  groups = JoinGroupsForVrr({Mode(1, 1, 1920, 1080, 60.0F), interlaced});
  Expect(groups.at(1) == 1, "an unusable faster mode leads nothing");
  Expect(groups.count(2) == 0, "an unusable mode gets no group");

  /* Another output type (HDR through the color pipeline) is a mode set: it
   * never joins. */
  auto hdr = Mode(3, 3, 1920, 1080, 60.0F);
  hdr.kind = 1;
  groups = JoinGroupsForVrr({Mode(1, 1, 1920, 1080, 120.0F), hdr});
  Expect(groups.at(3) == 3, "another output type keeps its group");

  /* Two modes of the same top rate: the first listed leads, as GetVrrMode()
   * picks it. */
  groups = JoinGroupsForVrr(
      {Mode(1, 1, 800, 600, 60.0F), Mode(2, 2, 800, 600, 60.0F)});
  Expect(groups.at(1) == 1 && groups.at(2) == 1,
         "a tie goes to the first listed");

  Expect(JoinGroupsForVrr({}).empty(), "no modes, no groups");

  std::printf(failures ? "vrr_groups: FAILED\n" : "vrr_groups: ok\n");
  return failures ? 1 : 0;
}
