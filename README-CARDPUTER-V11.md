# Muse Gadget on the M5Stack Cardputer v1.1

A community port of the [Muse Gadgets SDK](https://github.com/facebookincubator/muse-gadget-sdk)
to the **M5Stack Cardputer v1.1 (K132-V11)** — the model the official SDK does
not support (it supports the Cardputer ADV only).

This repository is a fork of the official SDK with the v1.1 board support
added. Everything else is upstream; see the upstream [README.md](README.md)
for the SDK in general and [LICENSE](LICENSE) (Apache 2.0) for licensing.

**Status: experimental, hardware-verified on 11 December 2026.** On a real
Cardputer v1.1, pairing, Wi-Fi, push-to-talk voice notes and text replies
were confirmed working. It is a tinkering project, provided as-is, with no
warranty — flashing replaces the factory firmware.

## Which Cardputer do you have?

This port is **only** for the v1.1. The ADV firmware does not run on the
v1.1, and this firmware does not run on the ADV: the keyboard and audio
hardware are different.

| | Cardputer v1.1 (this port) | Cardputer ADV (official) |
|---|---|---|
| SKU | K132-V11 | K132-Adv |
| Module | Stamp-S3A (ESP32-S3, 8 MB flash, **no PSRAM**) | Stamp-S3A (ESP32-S3, 8 MB flash, no PSRAM) |
| 3.5 mm headphone jack | **No** | Yes |
| Keyboard | 74HC138 GPIO matrix scan | TCA8418 I2C controller |
| Audio | NS4168 I2S speaker amp + SPM1423 PDM microphone | ES8311 codec |
| IMU | No | BMI270 |

The quickest check: **if your Cardputer has no 3.5 mm headphone jack, it is
the v1.1** (or the original K132, which this port has not been tested on).
Note that "Stamp-S3A" printed on the module does not tell the models apart —
both the v1.1 and the ADV use it.

Hardware reference: https://docs.m5stack.com/en/core/Cardputer_v1.1

## What works, and the limits

Works (verified on hardware, 11 Dec 2026):

- Display (ST7789V2 240×135) with the Muse avatar and menus
- Keyboard menu navigation and pairing confirmation
- BLE/Wi-Fi setup from the Muse phone app (community devices)
- Push-to-talk voice notes; replies arrive as **text** on the screen
- The Noise control session stays up (`ws=up` in the serial log)

Limits — the same class as the official ADV port, because there is no PSRAM:

- **Text replies only.** No spoken replies: the device cannot hold its own
  voice session, so push-to-talk sends a voice note and the answer scrolls
  as text. Replies may be shortened; the full conversation is in the app.
- No images, no home-network tunnel, no battery telemetry.
- No SD card, IMU, IR or expansion support in the Muse profile.
- Typing chat messages on the keyboard is not supported.
- **Wi-Fi is required.** The AI does not run on the device; it records audio
  and talks to Muse over the internet. Away from home, a phone hotspot
  works well (a handy trick: give the hotspot the same SSID and password as
  your home Wi-Fi and the Cardputer joins it automatically). Public Wi-Fi
  with a browser login page generally does not work.
- Voice notes always go to your **main Muse chat**; there is no chat picker
  on the device.
- Speaker and microphone share **GPIO43** (speaker word-select and mic PDM
  clock), so they can never be enabled at the same time. The firmware
  switches to the microphone on talk press and back to the speaker on
  release (half-duplex audio).

Known cosmetic/log noise: a `GPIO 43 is not usable, maybe conflict with
others` I2S warning at boot (expected, see above) and an audio self-test
reporting a capture rate around 10.2 kHz instead of 16 kHz. Voice notes
were nevertheless transcribed correctly in testing.

## Safety first

- **Back up the original firmware before flashing** (see below) and keep
  the backup outside this repository. Flashing replaces the factory
  software and may affect your warranty. Secure Boot is not enabled, so no
  eFuses are burned and you can restore the backup.
- This uses **community pairing**, which has no manufacturer attestation
  and cannot prevent an active man-in-the-middle attack. Pair on a trusted
  network and only accept your own `MuseGadget-XXXXXX` device.
- Your **SDK token is personal, like a password.** Never commit it, never
  paste it into issues or chats. It belongs only in your local build
  directory's `sdkconfig`, which Git ignores. If it leaks, revoke it and
  create a new one.

## Build and flash

You need:

- A Muse account (18+) with community devices enabled in the Muse app:
  Settings > Devices > allow community devices / developer mode.
- An SDK token from https://gadgets.muse.ai/settings/sdk-tokens
  (it starts with `mgst_`).
- **ESP-IDF v6.0.3** — other versions are unsupported by the upstream SDK.
- A USB-C **data** cable.

Steps, from the `esp32/` directory of this repository:

```sh
# 1. Activate ESP-IDF v6.0.3 (adjust the path to your install)
. ~/esp/esp-idf-v6.0.3/export.sh

# 2. First build — creates build-muse-m5stack-cardputer-v11/
tools/muse/board.sh build cardputer-v11
```

The first build warns that no SDK token is set; that is expected. Then put
your token in the generated config and rebuild:

```sh
# 3. Edit build-muse-m5stack-cardputer-v11/sdkconfig and set:
#    CONFIG_GADGET_SDK_TOKEN="mgst_..."
#    (your own token, locally only — never commit this file)
tools/muse/board.sh build cardputer-v11
```

Before flashing, back up the original 8 MB firmware:

```sh
python -m esptool --chip esp32s3 -p PORT read-flash 0 0x800000 backup-cardputer-v11-originale.bin
```

Keep that file somewhere safe, outside Git. Then flash:

```sh
tools/muse/board.sh flash cardputer-v11 PORT
```

Replace `PORT` with your serial port (for example `/dev/ttyACM0` on Linux;
the Cardputer's native USB is `303a:1001`). If the chip will not enter the
bootloader, use download mode: side power switch off, hold **GO** while
connecting USB, then release GO. After flashing, reset/power-cycle the
device and the Muse avatar should appear.

To watch the serial log (note the `-B` build directory — without it,
`idf.py` configures the wrong default target):

```sh
idf.py -B build-muse-m5stack-cardputer-v11 -p PORT monitor
```

Exit the monitor with `Ctrl+]`. A healthy boot logs
`muse: board: M5Stack Cardputer v1.1`, then `control WebSocket connected`,
`link.register acked`, and heartbeats with `ws=up`.

### Windows + WSL2

Building in WSL2 works well. To reach the USB device from WSL, install
[usbipd-win](https://github.com/dorssel/usbipd-win) on Windows, then from an
administrator PowerShell:

```powershell
usbipd list
usbipd bind --busid <BUSID>
usbipd attach --wsl --busid <BUSID>
```

The Cardputer then appears in WSL as `/dev/ttyACM0`. Keep the project under
your Linux home directory (`~/`), not under `/mnt/c/`.

## Controls

- **Hold Space or GO** — talk (push-to-talk voice note); release to send
- **Esc** (the `` ` `` key) — open/close the menu, or go back
- **`;` / `.`** — menu up / down
- **`,` / `/`** — left / right (change values)
- **Enter** — select, and confirm pairing when prompted
  (a press already held when the prompt appears does not count: release and
  press again)
- The list icon at the bottom-left of the screen is the menu (Esc) hint;
  the microphone icon at the bottom-right is the talk hint.

First-time setup: turn on **Phone setup** on the device, then in the Muse
app find `MuseGadget-XXXXXX`, accept the "not an official device" warning,
give it your Wi-Fi, and confirm on the Cardputer with Enter if asked.

## The session-buffer fix (why this port needed more than drivers)

The first hardware test booted, paired, joined Wi-Fi and even completed the
TLS and WebSocket upgrade to Muse — then looped forever on:

```
E link.noise_ctrl: session buffer alloc failed
... ws=down, reconnecting every few seconds
```

so the gadget could never hold its control session ("can't reach Muse"
when pressing talk). The cause: in `esp32/main/noise_control.cpp`, the
small session buffers for no-PSRAM boards are selected by board lists
(`CARDPUTER_CONTROL_SESSION` and `INBOUND_IN_PLACE`) that named the
Cardputer ADV, the AI Passport and the AtomS3 — but not the new v1.1 board.
The v1.1 therefore tried to allocate the large (~70 KB) session buffers
meant for PSRAM boards, which do not fit in the internal RAM left after
Wi-Fi, TLS and the display.

The fix adds `CONFIG_MUSE_BOARD_M5STACK_CARDPUTER_V11` to both lists, so
the v1.1 uses the same small buffers as the ADV (3 KB outbound scratch,
2 KB control chunks, inbound frames decrypted in place, session buffers
allocated once at boot before the heap fragments). After that, the Noise
handshake completes, `link.register` is acknowledged, and heartbeats show
`ws=up`.

## What this port changes vs. upstream

New files:

- `esp32/components/muse/boards/board_m5stack_cardputer_v11.c` — v1.1 board
  driver: 74HC138 keyboard scan, NS4168/SPM1423 half-duplex audio with the
  GPIO43 switch on talk press/release, ST7789V2 display, GO button.
- `esp32/devices/sdkconfig.muse-m5stack-cardputer-v11` — board overlay
  (ESP32-S3, 8 MB DIO flash, `partitions_muse_8mb.csv`, no PSRAM, no tunnel).

Modified files: board selection in `components/muse/Kconfig` and
`CMakeLists.txt`, the LVGL adapter component list in
`components/muse/idf_component.yml`, the `cardputer-v11` alias in
`tools/muse/board.sh` and `tools/muse/ports.py`, the 5760-byte TCP-window
exception in `cmake/validate_config.cmake`, the session-buffer board lists
in `main/noise_control.cpp`, and board tables/docs in `README.md`,
`AGENTS.md` and `devices/README.md`.

## Contributing / upstream

Issues and improvements are welcome. If this port proves useful, the
cleanest long-term home is upstream in
[facebookincubator/muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk)
as a pull request; this fork keeps the changes in one place meanwhile.

Licensed under the Apache License, Version 2.0 — see [LICENSE](LICENSE).
Muse and the Muse Gadgets SDK are Meta's; this is an unofficial community
port and is not affiliated with or endorsed by Meta or M5Stack.
