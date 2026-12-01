# ⚡ SUPER DESKTOP — ESP32-S3 Client

An independent read/write companion (`gladimdim/super-desktop-esp32`) for the
**⚡ SUPER DESKTOP** Linux server on the Spotpear / Waveshare
**ESP32-S3-LCD-1.54** (`sp-esp32-s3-1.54-muma`). It connects directly to the
PC's bridge over Wi-Fi, lists the coding agents with their live status, and can
send a prompt to any of them.

```
ESP32-S3 ── Wi-Fi / TLS (pinned cert) ── SUPER DESKTOP bridge :8759
```

No bridge changes, no cloud, no account. It speaks the existing protocol v3 and
pairs exactly like the Android app.

## What it does

- Pairs on-device via **mDNS + TV Code Pairing** (or via a one-time invitation
  secret), then keeps up to 4 PC profiles and 90-day bearer tokens in NVS.
- Includes a built-in **SoftAP Wi-Fi Setup QR portal** (`SUPER-DESKTOP-XXXX`)
  so you can set up Wi-Fi and switch between SUPER DESKTOP Linux servers
  without reflashing or needing a USB cable.
- Polls `GET /api/v1/harnesses` every few seconds and shows each agent's name,
  status (working / idle / exited / waiting), model, folder and last prompt.
- Tap an agent to read the details and type a prompt. Prompts are sent with
  `POST /api/v1/harnesses/<id>/keys` (`{"text": ..., "enter": true}`).

## What it does not do (yet)

- Live terminal output (no `WSS /api/v1/harnesses/<id>/stream`).
- Launching or closing agents (`POST /api/v1/harnesses`, `DELETE .../<id>`).
- Files, images, attachments.

## Hardware

The target is the Spotpear ESP32-S3-LCD-1.54 (`sp-esp32-s3-1.54-muma-a`), sold
as "ESP32-S3 AI 1.54inch". Pins follow upstream xiaozhi
`main/boards/spotpear/sp-esp32-s3-1.54-muma`.

| Function | GPIO |
| --- | --- |
| LCD SPI | SCLK 4, MOSI 2, CS 5, DC 47, RST 38 |
| Backlight | 42 (active low) |
| Touch CST816D (I2C1) | SDA 11, SCL 7, RST 6, INT 12 |
| Codec ES8311 (I2C0) | SDA 15, SCL 14 |
| Power hold | 3 (high keeps the board on battery) |
| BOOT button | 0 |

The panel is a 240×240 ST7789 (SPI mode 0, inverted, RGB order).

If no touch controller answers at boot (the unit this was built on has none),
the BOOT button drives the UI:

- **List**: `1x` press = next row (includes `Switch PC / Setup`), `2x` press =
  quick replies (or open setup), `hold` = voice push-to-talk (or open setup).
- **Quick replies**: `1x` press = next reply (`yes`, `continue`, `1`–`3`, `no`,
  `< Back`), `2x` press = back to list, `hold` = send it (or go back).
- **Setup / PC picker**: `1x` press = next saved/LAN PC or action, `2x` press =
  back (or rescan), `hold` = switch PC / start pairing / open Wi-Fi setup.
- **Pair / Wi-Fi setup**: `2x` press or `hold` = cancel.
- **At power-on**: hold `BOOT` while booting to open Setup directly.

## Voice

Hold BOOT on the session list and speak (any language, up to 30 s); release
to send. No bridge change is involved:

1. The device uploads the recording as a WAV with the existing
   `POST /api/v1/harnesses/<id>/attachment-prompt`, together with
   instructions for the harness.
2. The harness runs `sd-transcribe <wav>` (local Whisper `large-v3-turbo` on
   the GPU), does what was asked, then runs
   `sd-speak --to <device>:8760 --key <key> --lang <lang> "<answer>"`.
3. `sd-speak` renders the answer with a local Piper voice and POSTs it to the
   device, which plays it on the speaker.

Install the PC side once with `tools/install_voice.sh` (needs `ffmpeg`; about
2 GB with the CUDA libraries and the Whisper model). The harness needs to be
allowed to run those two commands.

The device's `/speak` endpoint is plain HTTP on the LAN. It only accepts a
32-hex reply key that the device put into one of its last four voice prompts
within the past hour, and it only plays 16 kHz mono 16-bit WAV.

## Build

Requires ESP-IDF 5.1+ (5.4 recommended) with the ESP32-S3 toolchain.

Native ESP-IDF build (standalone — Wi-Fi and PC pairing happen on the device):

```bash
. "$IDF_PATH/export.sh"
IDF_CCACHE_ENABLE=1 idf.py set-target esp32s3
IDF_CCACHE_ENABLE=1 idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

Optional USB pre-provisioning (instead of using the on-device SoftAP + TV code
flow):

```bash
python3 tools/gen_cert.py        # pin local bridge cert in main/sd_cert.h
./tools/provision.sh             # pre-fill Wi-Fi SSID/password + bridge IP
./tools/invitation.sh            # mint 5-minute secret -> CONFIG_SD_PAIR_SECRET
idf.py menuconfig                # optional: "SUPER DESKTOP client" (e.g. CONFIG_SD_GPIO_PROBE)
```

The device needs access to `/dev/ttyACM0` (`sudo usermod -aG uucp "$USER"`, then
log out and back in — or add a `TAG+="uaccess"` udev rule for `idVendor=="303a"`
for immediate desktop session access). Hold **BOOT** while plugging in USB if the
port is not detected.

### Docker

```bash
# add yourself once, then log out and back in:
sudo usermod -aG docker,uucp "$USER"

./tools/idf.sh idf.py set-target esp32s3
./tools/idf.sh idf.py menuconfig
./tools/idf.sh idf.py build
./tools/idf.sh idf.py -p /dev/ttyACM0 flash
```

`tools/idf.sh` runs `espressif/idf:release-v5.4` with the project mounted, the
serial device passed through, and `IDF_CCACHE_ENABLE=0` (the image's ccache
directory is root-owned). It also accepts any other IDF command, for example:

```bash
# back up the stock XiaoZhi firmware before the first flash (16 MB)
./tools/idf.sh esptool.py --chip esp32s3 -p /dev/ttyACM0 \
  read_flash 0 0x1000000 stock.bin
```

## First run & switching PCs

1. **Wi-Fi setup**: if no Wi-Fi credentials are stored yet, the device starts a
   temporary open hotspot (`SUPER-DESKTOP-XXXX`) and shows a Wi-Fi QR code. Scan
   it with your phone (or join it and open `http://192.168.4.1`) to pick your
   2.4 GHz network (and optionally enter a manual bridge IP if mDNS is blocked).
2. **Pick a PC**: once on Wi-Fi, the device scans `_omarchy-harness._tcp` via
   mDNS and lists every SUPER DESKTOP PC on your LAN. Hold `BOOT` on a PC to
   start **TV Code Pairing**.
3. **Pair**: the ESP32 displays a 12-character code (`XXXX-XXXX-XXXX`). On that
   PC in **⚡ SUPER DESKTOP**, open **⚙ → Connections → Add a device → Pair a TV**
   and enter the code. The device verifies the bridge's SHA-256 certificate
   fingerprint inside the sealed invitation and saves the profile to NVS.
4. **Switch to another PC later**: select **`Switch PC / Setup`** at the bottom
   of the agent list (or hold `BOOT` while powering on) to switch among up to 4
   saved PCs, pair a new PC, or re-open Wi-Fi Setup.

The ESP32-S3 only has a 2.4 GHz radio. If the PC is on a 5 GHz-only SSID, join a
2.4 GHz SSID that routes to the same LAN.

If a PC's bridge certificate or token is revoked (`401`), the display shows
`unauthorized` — open `Switch PC / Setup` and re-pair that PC with a fresh TV
code.

## Security notes

- Every saved PC pins its exact 64-hex SHA-256 leaf certificate fingerprint in
  NVS (`crt_bundle_attach` verify hook); redirects are disabled and the CN check
  is skipped because the certificate's SAN is `super-desktop.local`.
- During TV code pairing, the sealed invitation must name the exact leaf
  certificate seen during the code request/poll (`sd_hex_equal_ct`), preventing
  trust-on-first-use MITM.
- Bearer tokens live only in NVS and can be revoked from SUPER DESKTOP.
- This device can type into your agent terminals, so pair only PCs you control.
- Optional `main/sd_cert.h` (for legacy pre-provisioning) is gitignored.

## Layout

```
main/board.h         pin map
main/main.c          board bring-up: LCD, touch, LVGL, optional GPIO probe
main/sd_store.c      NVS storage: device ID, Wi-Fi, up to 4 PC profiles
main/sd_pair_code.c  PBKDF2-HMAC-SHA256 + HMAC-SHA256 TV code pairing crypto
main/sd_wifi_portal.c SoftAP captive portal (DNS + HTTP :80) for Wi-Fi setup
main/sd_client.c     Wi-Fi, mDNS discovery, dynamic TLS pinning, poll & queues
main/ui.c            5-screen LVGL UI (list, quick replies, setup, pair, Wi-Fi QR)
main/audio.c         ES8311 microphone and speaker
main/speak_server.c  LAN endpoint that plays the harness's spoken answer
tools/sd_voice.py    sd-transcribe / sd-speak (installed by tools/install_voice.sh)
tools/gen_cert.py    optional DER -> PEM header for pre-provisioning
tools/invitation.sh  optional one-time pairing invitation
```
