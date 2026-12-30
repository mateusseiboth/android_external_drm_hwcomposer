#!/bin/sh
# Host tests of header-only helpers (no Android build needed).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
for test in drm_cards_test backlight_rank_test; do
  c++ -std=c++20 -Wall -Wextra -Werror -I"$HERE/../.." -o "$OUT/$test" "$HERE/$test.cpp"
  "$OUT/$test"
done
