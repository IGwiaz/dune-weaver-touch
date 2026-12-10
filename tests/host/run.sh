#!/bin/sh
# Host test for the fork's /dwm/ API (src/net/dwm_api.c, and the dashboard
# model behind it, src/app/dash.c): builds it with the
# system compiler against stand-ins for ESP-IDF and runs it on a temp "card".
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$here/../.."
card="$(mktemp -d)"
out="$(mktemp -d)/dwm_api_test"
# -Os and the stricter format checks: the firmware builds optimised, where GCC
# finds truncations it can't see at -O0
cc -std=gnu11 -Os -Wall -Wextra -Werror -Wno-unused-parameter -Wformat-truncation=2 -Wshadow \
   -DSDCARD_MOUNT="\"$card\"" -DBOARD_CROWPANEL_ADV_5 \
   -I"$here/inc" -I"$repo/src" -I"$repo/sim/vendor" \
   "$here/dwm_api_test.c" "$repo/src/net/dwm_api.c" "$repo/src/app/dash.c" "$repo/src/app/alert_msg.c" \
   "$repo/sim/vendor/cJSON.c" -o "$out"
"$out"
status=$?
rm -rf "$card" "$(dirname "$out")"
exit $status
