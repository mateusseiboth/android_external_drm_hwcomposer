// Host test of utils/drm_cards.h:  tests/host/run.sh
// The DRM devices to open are the card<N> nodes that exist, in number order. Under UEFI simpledrm
// takes card0 and hands the screen to the GPU driver, which then registers as card1: there is a gap.
#include "utils/drm_cards.h"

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
  char tmpl[] = "/tmp/drm_cards_XXXXXX";
  return mkdtemp(tmpl);
}

static void Touch(const std::string &path) { std::ofstream(path).put('x'); }

int main() {
  std::string dir = MakeDir();
  for (const char *name : {"card1", "card10", "card3", "renderD128", "by-path", "cardX"})
    Touch(dir + "/" + name);

  auto cards = android::ListDrmCards(dir + "/card");
  Expect(cards.size() == 3, "three card nodes");
  Expect(cards.size() == 3 && cards[0].path == dir + "/card1" && cards[0].index == 1, "card1 first");
  Expect(cards.size() == 3 && cards[1].path == dir + "/card3" && cards[1].index == 3, "card3 second");
  Expect(cards.size() == 3 && cards[2].path == dir + "/card10" && cards[2].index == 10, "card10 last");

  Expect(android::ListDrmCards(dir + "/missing/card").empty(), "no directory, no cards");

  std::printf(failures ? "drm_cards: FAILED\n" : "drm_cards: ok\n");
  return failures ? 1 : 0;
}
