#!/bin/bash
# Fork (Dune Weaver Manager): fonts for the Home dashboard page (page_home.c).
# New files beside the app fonts (tools/gen_fonts.sh), so upstream font changes
# never conflict: Material Icons Round glyphs for the tiles, larger weather
# icons, and Outfit SemiBold digits for the clock and readings.
# Requires node (npx lv_font_conv). Sources (OFL / Apache 2.0):
#   MaterialIconsRound-Regular.otf  github.com/google/material-design-icons/font
#   Outfit-SemiBold.ttf             github.com/Outfitio/Outfit-Fonts/fonts/ttf
# Usage: tools/gen_dash_fonts.sh <folder with those two files>
set -euo pipefail
cd "$(dirname "$0")/.."
SRC=${1:?folder with MaterialIconsRound-Regular.otf and Outfit-SemiBold.ttf}
OUT=src/ui/fonts

# Keep in step with the DASH_ICONS table in src/ui/pages/page_home.c.
ICONS='0xe0f0,0xe8ac,0xe332,0xe286,0xec20,0xe32d,0xf076,0xe65f,0xe037,0xe034,0xe837,0xe935,0xe872,0xe430,0xef44,0xe42d,0xe3dd,0xf1ad,0xeb3b,0xebdb,0xe3c7,0xefd8,0xe002,0xe9e4,0xe798,0xea0b,0xe1a4,0xea35,0xef4a,0xe7fd,0xe8b5,0xe019'
WEATHER='0xe430,0xef44,0xe42d,0xe3dd,0xf1ad,0xeb3b,0xebdb,0xe3c7,0xefd8,0xe002'
DIGITS='0x20,0x25,0x2B-0x3A,0xB0'   # space % + , - . / 0-9 : and the degree sign
# Readings: any sensor state, so printable ASCII plus what gen_fonts.sh's LATIN has
VALUES='0x20-0x7E,0xB0,0xB7,0x2013-0x2014,0x2018-0x2019,0x201C-0x201D,0x2022,0x2026'

icons() { npx --yes lv_font_conv --no-compress --bpp 4 --size "$1" \
    --font "$SRC/MaterialIconsRound-Regular.otf" -r "$2" --format lvgl -o "$OUT/$3.c"; echo "generated $OUT/$3.c"; }
text() { npx --yes lv_font_conv --no-compress --bpp 4 --size "$1" \
    --font "$SRC/Outfit-SemiBold.ttf" -r "$2" --format lvgl -o "$OUT/$3.c"; echo "generated $OUT/$3.c"; }

# 800x480 panels (CrowPanel 5.0 / 7.0, Waveshare 5 / 7): the Manager's own
# preview sizes (its canvas IS 800x416), so the two read the same
icons 28 "$ICONS" dash_icons_28
icons 48 "$WEATHER" dash_weather_48
text 48 "$DIGITS" dash_num_48
text 30 "$VALUES" dash_val_30
# 1024x600 (Waveshare 5B): x1.3, the ratio of the two tab areas
icons 36 "$ICONS" dash_icons_36
icons 62 "$WEATHER" dash_weather_62
text 62 "$DIGITS" dash_num_62
text 40 "$VALUES" dash_val_40
