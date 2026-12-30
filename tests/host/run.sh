#!/bin/sh
# Host tests of header-only helpers (no Android build needed).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
for t in drm_cards plane_zpos backlight_rank vrr_groups; do
  c++ -std=c++20 -Wall -Wextra -Werror -I"$HERE/../.." -o "$OUT/${t}_test" "$HERE/${t}_test.cpp"
  "$OUT/${t}_test"
done
