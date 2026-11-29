#!/usr/bin/env bash
# Set a string value in the local sdkconfig. Use "-" as the value to read it
# from stdin, so secrets never appear in the process list.
#
#   tools/set_config.sh CONFIG_SD_HOST 192.168.50.226
#   printf '%s' "$PASS" | tools/set_config.sh CONFIG_SD_WIFI_PASSWORD -
set -euo pipefail

[[ $# -eq 2 ]] || { echo "usage: $0 KEY VALUE" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
cfg="$root/sdkconfig"
[[ -f "$cfg" ]] || { echo "sdkconfig not found; run tools/idf.sh idf.py set-target esp32s3" >&2; exit 1; }

if [[ $2 == "-" ]]; then
    value=$(cat)
else
    value=$2
fi

SD_KEY=$1 SD_VALUE=$value python3 - "$cfg" <<'PY'
import os
import re
import sys

path = sys.argv[1]
key = os.environ["SD_KEY"]
value = os.environ["SD_VALUE"].replace("\\", "\\\\").replace('"', '\\"')
line = f'{key}="{value}"'

text = open(path).read()
pattern = rf'^{re.escape(key)}=.*$'
if re.search(pattern, text, re.M):
    text = re.sub(pattern, lambda _: line, text, count=1, flags=re.M)
else:
    if text and not text.endswith("\n"):
        text += "\n"
    text += line + "\n"
open(path, "w").write(text)
PY
