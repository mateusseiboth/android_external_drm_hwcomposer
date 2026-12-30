// Host test of utils/plane_zpos.h:  tests/host/run.sh
// Planes are stacked from the bottom with absolute zpos values the driver accepts. amdgpu's primary
// plane has an immutable zpos (3 on DCN 2.1) and its overlays a range 0..254: an overlay given 1 is
// an underlay, hidden under the opaque primary (#351, status icons flicker on a Renoir panel).
#include "utils/plane_zpos.h"

#include <cstdio>
#include <optional>

using android::PlaneZpos;
using android::ZposStack;

static int failures = 0;

static void Expect(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    failures++;
  }
}

static PlaneZpos Immutable(uint32_t id, uint64_t value) {
  return {.has_zpos = true, .immutable = true, .min = value, .max = value, .plane_id = id};
}

static PlaneZpos Mutable(uint32_t id, uint64_t min, uint64_t max) {
  return {.has_zpos = true, .immutable = false, .min = min, .max = max, .plane_id = id};
}

static PlaneZpos NoZpos(uint32_t id) {
  return {.has_zpos = false, .immutable = false, .min = 0, .max = 0, .plane_id = id};
}

static bool Is(std::optional<uint64_t> got, uint64_t want) { return got && *got == want; }

int main() {
  {
    // amdgpu DCN 2.1: primary immutable 3, overlays 0..254, cursor immutable 255.
    ZposStack stack;
    Expect(Is(stack.Place(Immutable(31, 3)), 3), "amdgpu primary keeps its immutable 3");
    Expect(Is(stack.Place(Mutable(37, 0, 254)), 4), "amdgpu first overlay above the primary: 4");
    Expect(Is(stack.Place(Mutable(43, 0, 254)), 5), "amdgpu second overlay: 5");
    Expect(Is(stack.Place(Immutable(49, 255)), 255), "amdgpu cursor keeps 255");
  }
  {
    // i915 (skl+): zpos immutable per plane, primary 0, sprites 1..N, cursor N+1.
    ZposStack stack;
    Expect(Is(stack.Place(Immutable(31, 0)), 0), "i915 primary 0");
    Expect(Is(stack.Place(Immutable(40, 1)), 1), "i915 sprite 1");
    Expect(Is(stack.Place(Immutable(49, 2)), 2), "i915 sprite 2");
    Expect(Is(stack.Place(Immutable(58, 3)), 3), "i915 cursor 3");
  }
  {
    // A driver with a mutable range starting above 0 (the old "+ min" case): the minimum is used.
    ZposStack stack;
    Expect(Is(stack.Place(Mutable(1, 2, 10)), 2), "range 2..10: bottom plane gets 2");
    Expect(Is(stack.Place(Mutable(2, 2, 10)), 3), "range 2..10: next plane gets 3");
  }
  {
    // nouveau without blending: immutable primary 0, every overlay 1, cursor 255. Equal values
    // stack by plane id (drm_atomic_normalize_zpos), so a later overlay with the same value fits.
    ZposStack stack;
    Expect(Is(stack.Place(Immutable(10, 0)), 0), "nouveau primary 0");
    Expect(Is(stack.Place(Immutable(11, 1)), 1), "nouveau overlay 1");
    Expect(Is(stack.Place(Immutable(12, 1)), 1), "nouveau second overlay 1, higher plane id");
    Expect(Is(stack.Place(Immutable(13, 255)), 255), "nouveau cursor 255");
  }
  {
    // virtio-gpu: no zpos property; the values are not written, the order stays.
    ZposStack stack;
    Expect(Is(stack.Place(NoZpos(5)), 0), "no zpos: bottom 0");
    Expect(Is(stack.Place(NoZpos(6)), 1), "no zpos: next 1");
  }
  {
    // A plane that can only go below the planes already placed is refused, the stack unchanged.
    ZposStack stack;
    Expect(Is(stack.Place(Immutable(31, 3)), 3), "primary 3");
    Expect(!stack.Place(Immutable(32, 1)), "immutable 1 under the primary refused");
    Expect(!stack.Place(Immutable(30, 3)), "immutable 3 with a lower plane id refused");
    Expect(!stack.Place(Mutable(33, 0, 3)), "range 0..3 cannot go above 3: refused");
    Expect(Is(stack.Place(Mutable(34, 0, 254)), 4), "a refused plane does not move the stack");
  }
  {
    // The bottom layer on an overlay (primary unused): the range minimum.
    ZposStack stack;
    Expect(Is(stack.Place(Mutable(37, 0, 254)), 0), "overlay as the bottom plane: 0");
  }

  std::printf(failures ? "plane_zpos: FAILED\n" : "plane_zpos: ok\n");
  return failures ? 1 : 0;
}
