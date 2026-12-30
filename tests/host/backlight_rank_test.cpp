// Host test of utils/backlight_rank.h:  tests/host/run.sh
// The panel's backlight is the one on the GPU that drives the panel. On a
// laptop in discrete-GPU-only mode (#682) acpi_video0 belongs to the AMD iGPU,
// which has no panel, and acpi_video1 to the NVIDIA GPU that drives it.
#include "utils/backlight_rank.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

static int failures = 0;

static void Expect(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    failures++;
  }
}

static std::string MakeDir() {
  char tmpl[] = "/tmp/backlight_rank_XXXXXX";
  return mkdtemp(tmpl);
}

static void MakeDirs(const std::string &path) {
  for (size_t i = 1; i <= path.size(); i++) {
    if (i == path.size() || path[i] == '/')
      mkdir(path.substr(0, i).c_str(), 0755);
  }
}

static void Write(const std::string &path, const std::string &text) {
  std::ofstream(path) << text << "\n";
}

static void Link(const std::string &target, const std::string &link) {
  Expect(symlink(target.c_str(), link.c_str()) == 0, link.c_str());
}

// A fake sysfs: <root>/devices/... and <root>/class/backlight/<name> links.
struct FakeSysfs {
  std::string root = MakeDir();
  std::string class_dir = root + "/class/backlight";

  FakeSysfs() {
    MakeDirs(class_dir);
  }

  std::string Gpu(const std::string &pci_path) {
    const std::string dir = root + "/devices/" + pci_path;
    MakeDirs(dir + "/drm/card0");
    return dir;
  }

  // A backlight registered below `parent`, whose "device" link is `device`.
  void Backlight(const std::string &name, const std::string &type,
                 const std::string &parent, const std::string &device) {
    const std::string dir = parent + "/backlight/" + name;
    MakeDirs(dir);
    Write(dir + "/type", type);
    Link(device, dir + "/device");
    Link(dir, class_dir + "/" + name);
  }
};

static std::vector<std::string> Names(const std::vector<android::RankedBacklight> &ranked) {
  std::vector<std::string> names;
  for (const auto &backlight : ranked)
    names.push_back(backlight.name);
  return names;
}

using Names_t = std::vector<std::string>;

static void TestDiscreteOnlyLaptop() {
  FakeSysfs sys;
  const auto amd = sys.Gpu("pci0000:00/0000:00:08.1/0000:06:00.0");
  const auto nvidia = sys.Gpu("pci0000:00/0000:00:01.1/0000:01:00.0");
  sys.Backlight("acpi_video0", "firmware", amd, amd);
  sys.Backlight("acpi_video1", "firmware", nvidia, nvidia);

  Expect(Names(android::RankBacklights(sys.class_dir, nvidia)) == Names_t{"acpi_video1"},
         "#682: the panel's GPU takes acpi_video1, acpi_video0 of the iGPU is skipped");
  Expect(Names(android::RankBacklights(sys.class_dir, amd)) == Names_t{"acpi_video0"},
         "a panel on the iGPU takes acpi_video0");
}

static void TestSingleGpuAcpiVideo() {
  FakeSysfs sys;
  const auto gpu = sys.Gpu("pci0000:00/0000:00:08.1/0000:06:00.0");
  sys.Backlight("acpi_video0", "firmware", gpu, gpu);

  Expect(Names(android::RankBacklights(sys.class_dir, gpu)) == Names_t{"acpi_video0"},
         "a single GPU laptop keeps acpi_video0");
}

static void TestSameGpuKeepsNameOrder() {
  FakeSysfs sys;
  const auto gpu = sys.Gpu("pci0000:00/0000:00:02.0");
  const auto connector = gpu + "/drm/card0/card0-eDP-1";
  MakeDirs(connector);
  sys.Backlight("acpi_video0", "firmware", gpu, gpu);
  sys.Backlight("intel_backlight", "raw", connector, connector);

  const auto ranked = android::RankBacklights(sys.class_dir, gpu);
  Expect(Names(ranked) == (Names_t{"acpi_video0", "intel_backlight"}),
         "backlights of the same GPU keep the order by name of before");
  Expect(!ranked.empty() && !ranked[0].reason.empty(), "the choice says why");
}

static void TestPlatformWhenOnlyAnotherGpuHasOne() {
  FakeSysfs sys;
  const auto amd = sys.Gpu("pci0000:00/0000:00:08.1/0000:06:00.0");
  const auto nvidia = sys.Gpu("pci0000:00/0000:00:01.1/0000:01:00.0");
  const auto wmi = sys.root + "/devices/platform/PNP0C14:00/wmi_bus/nvidia-wmi-ec";
  MakeDirs(wmi);
  sys.Backlight("acpi_video0", "firmware", amd, amd);
  sys.Backlight("nvidia_wmi_ec_backlight", "firmware", wmi, wmi);

  Expect(Names(android::RankBacklights(sys.class_dir, nvidia)) ==
             Names_t{"nvidia_wmi_ec_backlight"},
         "a backlight of no GPU comes before one of another GPU, which is skipped");
}

static void TestAcpiPhysicalNode() {
  FakeSysfs sys;
  const auto gpu = sys.Gpu("pci0000:00/0000:00:01.1/0000:01:00.0");
  const auto other = sys.Gpu("pci0000:00/0000:00:08.1/0000:06:00.0");
  const auto video = sys.root + "/devices/LNXSYSTM:00/LNXSYBUS:00/LNXVIDEO:01";
  MakeDirs(video);
  Link(gpu, video + "/physical_node");
  sys.Backlight("acpi_video0", "firmware", other, other);
  sys.Backlight("acpi_video1", "firmware", video, video);

  Expect(Names(android::RankBacklights(sys.class_dir, gpu)) == Names_t{"acpi_video1"},
         "an ACPI video node counts as its physical PCI device");
}

static void TestOldOrderWithoutAMatch() {
  FakeSysfs sys;
  const auto amd = sys.Gpu("pci0000:00/0000:00:08.1/0000:06:00.0");
  const auto nvidia = sys.Gpu("pci0000:00/0000:00:01.1/0000:01:00.0");
  sys.Backlight("acpi_video0", "firmware", amd, amd);
  sys.Backlight("acpi_video1", "firmware", amd, amd);

  Expect(Names(android::RankBacklights(sys.class_dir, nvidia)) ==
             (Names_t{"acpi_video0", "acpi_video1"}),
         "nothing matches: every backlight by name, as before");
  Expect(Names(android::RankBacklights(sys.class_dir, "")) ==
             (Names_t{"acpi_video0", "acpi_video1"}),
         "the GPU is unknown: every backlight by name, as before");
  Expect(android::RankBacklights(sys.root + "/missing", nvidia).empty(),
         "no backlight class, no backlight");
}

int main() {
  TestDiscreteOnlyLaptop();
  TestSingleGpuAcpiVideo();
  TestSameGpuKeepsNameOrder();
  TestPlatformWhenOnlyAnotherGpuHasOne();
  TestAcpiPhysicalNode();
  TestOldOrderWithoutAMatch();
  std::printf(failures ? "backlight_rank: FAILED\n" : "backlight_rank: ok\n");
  return failures ? 1 : 0;
}
