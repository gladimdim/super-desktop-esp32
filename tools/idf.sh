#!/usr/bin/env bash
# Run an ESP-IDF command inside the official container.
#
#   tools/idf.sh idf.py set-target esp32s3
#   tools/idf.sh idf.py build
#   tools/idf.sh idf.py -p /dev/ttyACM0 flash
#   tools/idf.sh esptool.py --chip esp32s3 -p /dev/ttyACM0 read_flash 0 0x1000000 stock.bin
#
# Requires the user to be in the "docker" group (and "uucp" for the serial
# device). Override the image with IDF_IMAGE, or force root with IDF_ROOT=1.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
image=${IDF_IMAGE:-espressif/idf:release-v5.4}

opts=(run --rm)
[[ -t 0 ]] && opts+=(-i)
[[ -t 1 ]] && opts+=(-t)
opts+=(-e HOME=/tmp -e IDF_CCACHE_ENABLE=0 -v "$root":/project -w /project)

if [[ -e /dev/ttyACM0 ]]; then
    opts+=(--device /dev/ttyACM0:/dev/ttyACM0 --group-add "$(stat -c %g /dev/ttyACM0)")
fi

if [[ ${IDF_ROOT:-0} != 1 ]]; then
    opts+=(--user "$(id -u):$(id -g)")
fi

exec docker "${opts[@]}" "$image" \
    bash -lc '. "$IDF_PATH/export.sh" >/dev/null 2>&1; exec "$@"' _ "$@"
