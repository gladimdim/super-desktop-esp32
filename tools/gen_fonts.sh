#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FONT_TTF="${FONT_TTF:-/usr/share/fonts/noto/NotoSans-Medium.ttf}"
RANGES="0x20-0x7F,0xA0,0xAB,0xB0,0xB7,0xBB,0x2013-0x2014,0x2018-0x2019,0x201C-0x201D,0x2022,0x2026,0x2116,0x0400-0x045F,0x0490-0x0491"

if [[ ! -f "$FONT_TTF" ]]; then
  echo "Font file not found: $FONT_TTF" >&2
  exit 1
fi

for sz in 10 12 14 20; do
  npx --yes lv_font_conv \
    --no-compress \
    --no-prefilter \
    --bpp 4 \
    --size "$sz" \
    --font "$FONT_TTF" \
    -r "$RANGES" \
    --format lvgl \
    --lv-include lvgl.h \
    --lv-font-name "sd_font_${sz}" \
    --force-fast-kern-format \
    -o "$REPO_ROOT/main/sd_font_${sz}.c"
done
