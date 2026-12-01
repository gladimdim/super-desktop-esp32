# SUPER DESKTOP ESP32 contributor instructions

- This is an independent ESP-IDF v5.4+ companion firmware for the existing Linux **⚡ SUPER DESKTOP** bridge (`:8759`, protocol v3). Linux owns tmux sessions, harnesses, and pairing approval.
- Do not modify the sibling `../super-desktop` bridge protocol or routes from this repo; ask the user first before proposing any bridge changes.

## Security invariants

- Preserve dynamic SHA-256 leaf certificate fingerprint pinning (`main/sd_client.c` via `crt_bundle_attach` + `mbedtls_ssl_conf_verify`), redirect refusal (`disable_auto_redirect = true`), NVS-only credential storage (`main/sd_store.c`), explicit desktop pairing / TV-code approval (`main/sd_pair_code.c`), and constant-time `X-SD-Key` validation in `main/speak_server.c`.
- During TV code pairing (`POST /api/v1/pair/code`), never implement trust-on-first-use: the leaf certificate seen during the code request/poll must match the SHA-256 `fingerprint` inside the PBKDF2-sealed invitation in constant time (`sd_hex_equal_ct`) before completing `/api/v1/pair`.
- Compile-time `main/sd_cert.h` (generated via `tools/gen_cert.py`) is optional and used only for legacy `CONFIG_SD_PAIR_SECRET` pre-provisioning or migrating an existing legacy NVS token.
- Never introduce unencrypted bridge traffic or automatic prompt replay on reconnect.
- Never commit `sdkconfig`, `main/sd_cert.h`, Wi-Fi passwords, pairing secrets, or `stock.bin`.

## Modules

- `main/sd_store.c` — NVS persistence for `devid`, Wi-Fi credentials, and up to 4 saved PC profiles (`host`, `port`, `fingerprint`, `token`).
- `main/sd_pair_code.c` — PBKDF2-HMAC-SHA256 (100k rounds) + HMAC-SHA256 TV code pairing crypto matching `super-desktop/src/bridge_pair_code.rs`.
- `main/sd_wifi_portal.c` — Temporary SoftAP (`SUPER-DESKTOP-XXXX`) + UDP :53 DNS + HTTP :80 captive portal with 2.4 GHz SSID scan.
- `main/sd_client.c` — Wi-Fi STA/AP orchestration, mDNS `_omarchy-harness._tcp` discovery, dynamic TLS pinning, TV code pairing, polling, prompt & voice upload.
- `main/ui.c` — 5-screen LVGL 9 UI (agent list, quick replies, Setup/PC picker, TV code display, Wi-Fi QR setup).

## Hardware rules (`main/board.h`)

- Target board: Spotpear **ESP32-S3-LCD-1.54 MUMA** (`sp-esp32-s3-1.54-muma`, ESP32-S3R8 with 16 MB flash + 8 MB octal PSRAM, 240×240 ST7789 SPI LCD, ES8311 audio codec).
- Units without a CST816D touch panel run in button-driven UI mode (`BOOT` on `GPIO 0`):
  - **List screen**: `1x` = next row, `2x` = quick replies / open setup, `hold` = voice PTT / open setup
  - **Detail / Quick replies**: `1x` = next reply, `2x` = back to list, `hold` = send reply (or back)
  - **Setup screen**: `1x` = next PC/action, `2x` = back (or rescan), `hold` = select/pair
  - **Pair / Wi-Fi screens**: `2x` or `hold` = cancel
  - **Boot hold**: holding `BOOT` while powering on opens Setup directly
- **Forbidden GPIOs** (never reconfigure or repurpose in drivers/probes):
  - `26–37`: SPI flash & octal PSRAM
  - `19–20`: USB-Serial/JTAG (`/dev/ttyACM0`)
  - `43–44`: UART0 console
  - `3`: `BOARD_PIN_POWER_HOLD` (active-high RTC latch; lowering powers off battery)

## Build & verification

- Native ESP-IDF v5.4 workflow (preferred):
  ```bash
  source ~/.bashrc && . "$IDF_PATH/export.sh"
  IDF_CCACHE_ENABLE=1 idf.py set-target esp32s3
  IDF_CCACHE_ENABLE=1 idf.py build
  ```
- Read-only device probe (safe without modifying flash):
  ```bash
  esptool.py --chip esp32s3 -p /dev/ttyACM0 flash_id
  ```
- Never run `idf.py flash`, `idf.py erase-flash`, `tools/provision.sh`, or `tools/invitation.sh` unless the user explicitly asks to provision or flash the connected board.
