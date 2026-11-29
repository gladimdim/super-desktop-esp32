#!/usr/bin/env bash
# Fill the Wi-Fi/host settings into the local sdkconfig. The password is read
# without echo and never printed.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
[[ -f "$root/sdkconfig" ]] || {
    echo "run tools/idf.sh idf.py set-target esp32s3 first" >&2
    exit 1
}

read -rp "Wi-Fi SSID [glad-rog-gt6_2G]: " ssid
"$root/tools/set_config.sh" CONFIG_SD_WIFI_SSID "${ssid:-glad-rog-gt6_2G}"

read -rsp "Wi-Fi password: " password
echo
printf '%s' "$password" | "$root/tools/set_config.sh" CONFIG_SD_WIFI_PASSWORD -
unset password

read -rp "Bridge host [192.168.50.226]: " host
"$root/tools/set_config.sh" CONFIG_SD_HOST "${host:-192.168.50.226}"

echo "sdkconfig updated"
