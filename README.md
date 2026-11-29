# SUPER DESKTOP — ESP32-S3 client

A small read/write companion for SUPER DESKTOP on the Waveshare
**ESP32-S3-Touch-LCD-1.54** (and the "B50B" clone). It connects directly to the
PC's bridge over Wi-Fi, lists the coding agents with their live status, and can
send a prompt to any of them.

```
ESP32-S3 ── Wi-Fi / TLS (pinned cert) ── SUPER DESKTOP bridge :8759
```

No bridge changes, no cloud, no account. It speaks the existing protocol v3 and
pairs exactly like the Android app.

## What it does

- Pairs once with a one-time invitation from the desktop, then keeps a 90-day
  bearer token in NVS.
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

- List: press = next session, double press = quick replies, hold = talk
  (voice prompt to the selected session, see below).
- Quick replies: press = next reply (`< Back`, `yes`, `continue`, `1`–`3`,
  `no`), hold = send it (or go back).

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

```bash
# one-time: generate the pinned certificate from the running bridge
python3 tools/gen_cert.py

# one-time: an invitation for the device (valid 5 minutes)
./tools/invitation.sh
# -> {"host":"192.168.x.x","port":8759,"fingerprint":"...","secret":"..."}
```

Then:

```bash
. $IDF_PATH/export.sh
idf.py set-target esp32s3
idf.py menuconfig     # "SUPER DESKTOP client": Wi-Fi, host, port, pairing secret
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

The device needs access to `/dev/ttyACM0` (`sudo usermod -aG uucp misha`, then
log out and back in). Hold **BOOT** while plugging in USB if the port is not
detected.

### Docker

```bash
# add yourself once, then log out and back in:
sudo usermod -aG docker,uucp misha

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

## First run

1. Flash with a fresh pairing secret from `tools/invitation.sh`.
2. The device joins the 2.4 GHz Wi-Fi and calls `POST /api/v1/pair`.
3. SUPER DESKTOP shows a pairing request with a 6-digit code. Approve it in
   the desktop UI; the device stores the 90-day token and starts polling.
4. To re-pair or move to another PC: erase NVS (`idf.py erase-flash`) and set a
   new secret.

The ESP32-S3 only has a 2.4 GHz radio. If the PC is on a 5 GHz-only SSID, join a
2.4 GHz SSID that routes to the same LAN, and put that network's IP in
`SD_HOST`.

If the certificate changes, regenerate `main/sd_cert.h` and rebuild. The token
is rejected with `401` and the display shows `unauthorized`; flash a fresh
secret to pair again.

## Security notes

- The bridge's self-signed certificate is the only trust anchor
  (`main/sd_cert.h`); the CN check is skipped because the certificate's SAN is
  `super-desktop.local`, not the LAN IP.
- The bearer token is stored in NVS and can be revoked from SUPER DESKTOP.
- This device can type into your agent terminals, so pair only a device you
  control.
- `main/sd_cert.h` is generated per PC and is gitignored.

## Layout

```
main/board.h       pin map
main/main.c        board bring-up: LCD, touch, LVGL
main/sd_client.c   Wi-Fi, pairing, poll, prompt queue
main/ui.c          LVGL screens: agent list, detail, prompt
main/audio.c       ES8311 microphone and speaker
main/speak_server.c LAN endpoint that plays the harness's spoken answer
tools/sd_voice.py  sd-transcribe / sd-speak (installed by tools/install_voice.sh)
main/sd_cert.h     generated pinned certificate
tools/gen_cert.py  DER -> PEM header
tools/invitation.sh one-time pairing invitation
```
