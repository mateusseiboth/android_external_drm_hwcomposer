#!/bin/sh
# Host tests of header-only helpers (no Android build needed).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
c++ -std=c++20 -Wall -Wextra -Werror -I"$HERE/../.." -o "$OUT/drm_cards_test" "$HERE/drm_cards_test.cpp"
"$OUT/drm_cards_test"
c++ -std=c++20 -Wall -Wextra -Werror -I"$HERE/../.." -o "$OUT/vrr_groups_test" "$HERE/vrr_groups_test.cpp"
"$OUT/vrr_groups_test"
