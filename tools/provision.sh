#!/usr/bin/env bash
# Fill the Wi-Fi/host settings into the local sdkconfig. The password is read
# without echo and never printed.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
cfg="$root/sdkconfig"
[[ -f "$cfg" ]] || {
    echo "sdkconfig not found; run 'idf.py set-target esp32s3' (or 'tools/idf.sh idf.py set-target esp32s3') first" >&2
    exit 1
}

read_cfg() {
    local key=$1
    python3 - "$cfg" "$key" <<'PY'
import re, sys
text = open(sys.argv[1]).read()
m = re.search(rf'^{re.escape(sys.argv[2])}="(.*)"$', text, re.M)
if m:
    print(m.group(1).replace('\\"', '"').replace('\\\\', '\\'))
PY
}

default_ssid=$(read_cfg CONFIG_SD_WIFI_SSID)
default_host=$(read_cfg CONFIG_SD_HOST)
if [[ -z "$default_host" ]]; then
    default_host=$(ip route get 1.1.1.1 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i=="src") {print $(i+1); exit}}' || true)
fi

if [[ -n "$default_ssid" ]]; then
    read -rp "Wi-Fi SSID (2.4 GHz) [$default_ssid]: " ssid
    ssid=${ssid:-$default_ssid}
else
    read -rp "Wi-Fi SSID (2.4 GHz): " ssid
fi
[[ -n "$ssid" ]] || { echo "Wi-Fi SSID cannot be empty" >&2; exit 1; }
"$root/tools/set_config.sh" CONFIG_SD_WIFI_SSID "$ssid"

read -rsp "Wi-Fi password: " password
echo
printf '%s' "$password" | "$root/tools/set_config.sh" CONFIG_SD_WIFI_PASSWORD -
unset password

if [[ -n "$default_host" ]]; then
    read -rp "Bridge host [$default_host]: " host
    host=${host:-$default_host}
else
    read -rp "Bridge host: " host
fi
[[ -n "$host" ]] || { echo "Bridge host cannot be empty" >&2; exit 1; }
"$root/tools/set_config.sh" CONFIG_SD_HOST "$host"

echo "sdkconfig updated"
