<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# ESP32 Device SDK

Flash this open source firmware onto any ESP32-compatible board to connect
Muse to your home Wi-Fi. On boards with the home-network tunnel, Muse can reach
the devices you already own and anything you build with a local HTTP API.

Then hack on it: add a display, a button, or support for a board we haven't
tried yet, and build your own Muse gadget.

For optional software H.264 home-avatar playback on S3/P4, reusable pixel packs
and white-background removal, see the [avatar rendering overview](docs/avatar-rendering.md).
The [S3 2.06 fixes and validation](docs/avatar-validation-s3-206.md) explain the
memory profile required on that board.

> **Note:** Built by hackers, for hackers, just for fun. Flashing custom
> firmware can brick boards and void warranties. Proceed at your own risk!

## What you need

- **An ESP32 board.** The quickest start is the **ESP32-C5 DevKitC-1**, which
  works as-is with its built-in status light and BOOT button. The other boards
  that already work are listed [below](#boards).
- **A USB cable that carries data**, not just power.
- **A computer** running macOS or Linux.
- **An SDK token** from [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens)
  (Account > SDK tokens). Every gadget needs one to pair, including ones you
  build for yourself. Read the [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms)
  before you use it.
- **The Muse app** on your phone, to set up the device once it's flashed.

## Get going with Muse Code

The fastest way to build is to let [Muse Code](https://developer.meta.com/ai/lp/muse-code/)
do it. Install it:

```sh
curl -fsSL https://dev.meta.ai/install.sh | sh
```

Then plug in your board, and start Muse Code from this directory:

```sh
git clone https://github.com/meta/muse-gadget-sdk
cd muse-gadget-sdk/esp32
muse --disable-sandbox
```

The first time, Muse Code asks you to trust the workspace and sign in.
`--disable-sandbox` lets it reach your board's USB serial port and download
the ESP-IDF toolchain. You still approve each command before it runs. Then ask:

> Build this firmware for my ESP32-C5 DevKitC-1 and flash it.

Muse Code reads [`AGENTS.md`](AGENTS.md), which has everything needed to set up
the toolchain, build for your board, flash it, and read its logs. From there,
keep going:

> Watch the serial log and tell me when it's ready to pair.

> I have a Waveshare ESP32-S3 AMOLED board. Build the UI for it.

> Add support for my board. It's an ESP32-S3 with 16 MB flash, a button on
> GPIO 0 and no PSRAM.

> Make the status light half as bright.

Other coding agents work too. Any agent that reads `AGENTS.md` can build and
flash from this repository. Flashing needs access to your board's USB serial
port, so if your agent runs in a sandbox, let it run the flash and monitor
commands outside the sandbox.

## Or do it yourself

### 1. Install ESP-IDF v6.0.3

This firmware is built with Espressif's ESP-IDF, **version 6.0.3**. Other
versions aren't supported. If you already have it installed, skip ahead.

Espressif's v6 guides lead with their new installer (EIM). These steps use the
`install.sh` setup instead, which v6.0.3 still supports. On macOS, install the
prerequisites first with `brew install cmake ninja dfu-util python3`. On Linux,
follow
[Espressif's prerequisites](https://docs.espressif.com/projects/esp-idf/en/v6.0.3/esp32c5/get-started/linux-macos-setup-legacy.html#for-linux-users).
Then:

```sh
git clone -b v6.0.3 --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf-v6
~/esp/esp-idf-v6/install.sh esp32c5,esp32s3,esp32c6,esp32
. ~/esp/esp-idf-v6/export.sh
```

Run the last line in every new terminal you build from.

To move an existing clone from an earlier v6.0 release, run
`git fetch --tags && git checkout v6.0.3 && git submodule update --init --recursive`
in it, then its `install.sh` again. Delete each build directory's generated
`sdkconfig` afterwards (see Configuration gotchas in `AGENTS.md`).

### 2. Build

Put your SDK token in its own file outside the repository, readable only by
you: `~/.config/muse-gadgets/sdkconfig.sdk_token` (directory 0700, file
0600), holding one line, `CONFIG_GADGET_SDK_TOKEN="mgst_…"`. Never put it in
a build directory's `sdkconfig`, in `idf.py menuconfig` or in a file in the
repository. Then, from this directory:

```sh
idf.py -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;$HOME/.config/muse-gadgets/sdkconfig.sdk_token" build
```

This builds for the ESP32-C5 DevKitC-1. The firmware lands in
`build/muse-gadget.bin`. For another board, use its command or setup page
from [Boards](#boards): `tools/board.sh` and `tools/muse/board.sh` add the
file to every build when it's there (`MUSE_SDK_TOKEN_FRAGMENT` names another
file), mask the token in their output, and replace the token a build
directory was configured with when the file's differs. A build by hand keeps
the token its directory was configured with: after changing the file, delete
the `CONFIG_GADGET_SDK_TOKEN` line from its `sdkconfig`. An image built with
the token holds it: don't share the image or its build directory.

A build without a token can get one later over serial: send the line
`>sdk_token=mgst_…` on the board's console, and it stores the token in NVS,
answers `@sdk_token ok` and restarts with it. A stored token takes precedence
over the build's. The [web flasher](../web-flasher/README.md) does this for
you after installing.

Muse records a gadget's SDK token when the gadget pairs, and nowhere else. If
you change the token on a paired gadget, or revoke the one it paired with,
pair it again: hold the button for 5 seconds, then pair it in the Muse app.
Until then it keeps the token it paired with, and once that token is revoked it
can't reach Muse. The boot log warns when the gadget is paired with a token
other than its current one.

### 3. Flash

Plug in the board. For the DevKitC-1 build in `build/`, flash it with:

```sh
idf.py -p /dev/cu.usbmodem1101 flash monitor
```

Replace the port with your board's. On macOS, `ls /dev/cu.usb*` lists the
connected ports; on Linux, look for `/dev/ttyACM*` or `/dev/ttyUSB*`, and if
you can't open it, add yourself to the `dialout` group (`uucp` on some
distributions) and log in again. The monitor shows the device's log; press
`Ctrl-]` to quit. If flashing can't connect, hold **BOOT**, tap **RESET**,
release **BOOT**, and try again.

Flash any other board as [`devices/README.md`](devices/README.md) and its
setup page say, and read them before the first flash: some boards need a backup
or an erase first (the SenseCAP Watcher's factory data, the AI Passport's stock
layout), and some have their own installer.

Reflashing keeps your pairing and Wi-Fi settings. To start a DevKitC-1
completely fresh, run `idf.py -p PORT erase-flash` first.

### 4. Set it up with Muse

In the Muse app, turn on **Allow community devices** under **Settings >
Devices > Developer mode**, then add the device (**Settings > Devices > Add
Device**, the **+** icon in the top right).
It shows up as `MuseGadget-XXXXXX`. On boards with a status light, breathing
orange means ready for setup and breathing blue means the app is waiting for
button confirmation.
When the device asks you to confirm, briefly press its pairing button. On
display boards, follow the on-screen prompt instead: it may show a pairing code
to enter in the app, or ask you to press the button.

The CrowPanel Advance has no RGB status light, so the color guide below does
not apply to it. Use the display and its BOOT button for setup.

| Status light | What it means |
|---|---|
| Orange | Starting up, or the Muse app is connected for setup |
| Orange, breathing | Ready for setup |
| Blue, breathing | Press the button to confirm pairing |
| Blue | Joining Wi-Fi and connecting to Muse |
| Green | Connected |
| Yellow, blinking | Reconnecting |
| Purple | Not paired |
| Red, blinking | Something went wrong: check the log |
| Purple, blinking | Pair the device again: its VM no longer accepts it |
| Yellow, slow breathing | Unlock your VM in the app |
| Red, slow blink, or two or three short flashes | The VM refused the device, or failed its security check |

To reset the device and set it up again, hold the button for 5 seconds.

On the experimental EchoEar-2ST, press the screen to confirm pairing; after
pairing, hold the screen microphone to record and release it to send. See
[EchoEar setup](devices/echoear-setup.md#ostb-echoear-2st) for its controls and validation limits.
On the ESP-VoCat v1.2, use the on-screen Confirm control to pair,
and hold the screen microphone or the front pad to talk. See
[VoCat setup](devices/echoear-setup.md#espressif-esp-vocat-v12).

Pairing requires an explicit press on the device, and every setup creates
a fresh encrypted session. Because these are community devices, pairing has no
manufacturer verification and can't prevent an active man-in-the-middle
attack. Set it up on a network you trust.

If nothing comes back from Muse, the device reconnects on its own: after about
65 seconds when its tunnel pings go unanswered, or after 150 seconds of
silence. Boards with PSRAM keep a short history of Wi-Fi, session and tunnel
outages, which Muse reads with `device.health`. After a silent drop, the device
checks the internet by opening a TCP connection to 1.1.1.1 (then 8.8.8.8) on
port 443; it sends no data.

## Wi-Fi setup from a phone

On the Waveshare S3-18, builds with `CONFIG_MUSE_WIFI_PORTAL=y` can
[add Wi-Fi from a phone](docs/wifi-portal.md) using a temporary hotspot.
Confirm the network name on the gadget before joining. The on-screen
keyboard remains available.

## Per-network proxy

For Wi-Fi networks that require a proxy, open **Settings → Wi-Fi → Configure
Proxy** beneath the saved network. Select **Off**, **Manual: HTTP CONNECT** or
**Manual: SOCKS5**, enter the server and port, optionally enter a username and
password, then tap **Save**. The device confirms the NVS write and reconnects
when editing the active network. Other remembered networks keep their own
settings. Proxy servers are host names or unbracketed IP literals (127 bytes
maximum), with a port from 1 to 65535. Authentication fields accept up to 63
bytes each; HTTP Basic user names cannot contain a colon.

The serial equivalent works on headless boards too; send each command as one
line followed by a newline, using the exact saved SSID:

```text
>wifi_proxy={"ssid":"Office","proxy":{"type":"http","host":"proxy.example","port":8080,"username":"user","password":"example"}}
>wifi_proxy={"ssid":"Office"}
>wifi_proxy={"ssid":"Office","proxy":{"type":"off"}}
```

Use `"type":"socks5"` for SOCKS5. The status command shows the protocol,
server, port, authentication presence and whether a write is pending; credentials
are omitted. Full UI boards answer `saving` and then `saved` (or a storage
error) after the keeper writes and reads back the value. Headless boards answer
`saved` after readback; the change applies to subsequent cloud connections.

The encrypted BLE `provision_v2` object optionally accepts the same `proxy`
object. An absent field preserves the saved setting for that SSID, unless the
network changed between secured and not (open or OWE now, or the reverse): a
proxy stays with the network it was set up for, so that one gets none. An
explicit `{"type":"off"}` clears it. Invalid fields produce `error_invalid_proxy` before
Wi-Fi or credentials change. The Muse phone app needs its own change to send
this field. An `api_url`, `api_url_v2` or `noise_host` other than the Muse
app's produces `error_invalid_host`, also before anything changes, unless the
build sets `CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS` (development only).

Link's WSS channel, the full UI's Noise channel and cloud API token/VM requests
use the proxy. HTTP CONNECT and SOCKS5 negotiate a TCP tunnel before TLS;
cloud hostname and certificate verification remain enabled. SOCKS5 resolves
cloud hostnames at the proxy. A refused or unreachable proxy fails the
connection. LAN tunnel/discovery traffic keeps its existing direct sockets;
with `CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS`, cloud endpoint overrides using
loopback/private IP literals, single-label names, `localhost` or `.local` names
also connect directly.

Proxy credentials share the remembered network's NVS storage and reset/forget
lifecycle. Firmware predating proxy support ignores the added fields; rewriting
a network on that firmware may discard its proxy settings, and once proxies
make the saved-network list longer than it reads, it drops the other saved
networks. Proxy authentication travels in plaintext to the selected proxy,
while the cloud session remains protected by TLS. PAC/Automatic mode,
TLS-to-proxy and app configuration UI are follow-ups. OTA, image downloads and
diagnostic uploads keep their existing direct paths.

## USB settings in a browser

The [web flasher](../web-flasher/README.md#device-settings)'s Device settings
card reads a connected board's settings over USB and changes its screen
brightness, screen sleep, speaker volume, speaker on/off and microphone gain.
It works on boards with the full UI, using their existing console commands.

## Boards

The experimental [My Muse avatar source](docs/avatar-sources.md) can sync the
paired Muse's current still image on supported LVGL/PSRAM builds. It is off by
default and adds a runtime choice between Built-in and My Muse in Settings.

On LVGL touch-screen boards with speaker audio, drag up or down on the main
avatar or its background to raise or lower volume. A temporary percentage
appears above a vertical filled bar while dragging; lifting your finger saves
the setting, then the indicator briefly holds and fades away. Dragging through
three quarters of the screen height covers the full 0–100 range. Horizontal
swipes still open Settings. Buttons, reply paging, Settings, wake touches and
image/video views retain their existing controls. Reaching 0% mutes the speaker
immediately; increasing volume unmutes it and restores the speaker icon.
The gesture is unavailable on boards without touch or speaker audio and on
the separate FreeInk UI.

Boards marked UI run the full on-screen UI: an animated avatar, push-to-talk and
settings. Audio and image support vary by board, so check the feature table in
[`devices/`](devices). The others show status on a light, a ring or a simple
status screen. The experimental reSpeaker XVF3800 profile shows its status on the
board's 12-LED ring, which the XVF3800 drives over I2C.

| Board | What you get | Build it |
|---|---|---|
| ESP32-C5 DevKitC-1 | Status light and button | `idf.py build` |
| ESP32-C6 devkit without PSRAM | Status light and button | `tools/board.sh c6-nopsram build` |
| Espressif ESP32-S3-DevKitC-1 | Status light and button | `tools/board.sh espressif-s3-devkitc-1 build` |
| ideaspark ESP32 with 1.9" display | Status on screen, images | `tools/board.sh ideaspark build` |
| [OLIGHKER-ESP32-AIO-01-EPD420-4C-MUSE](devices/olighker-esp32-aio-01-epd420-4c-muse.md) | Four-color e-paper status and images | `tools/board.sh olighker-esp32-aio-01-epd420-4c-muse build` |
| Waveshare ESP32-C6-LCD-1.47 | Status on screen, images | `tools/board.sh waveshare-c6-lcd-147 build` |
| ESP32-2432S028 Cheap Yellow Display (experimental) | Status on screen, images | `tools/board.sh esp32-2432s028 build` |
| ESP32-C3 with 0.42" OLED | Status and agent name as text | `tools/board.sh c3-oled-042 build` |
| M5Stack CoreMatrix | Status and 1-bit images on a 16×16 white LED matrix, and a button | `tools/board.sh m5stack-corematrix build` |
| Seeed SenseCAP Indicator | Status on a 4" screen, images | `tools/board.sh sensecap-indicator build` |
| Waveshare ESP32-S3-1.54inch-ePaper V2 | Status on a 1.54" e-paper, black and white | `tools/board.sh waveshare-s3-epaper-154 build` |
| Waveshare ESP32-S3-ePaper-1.54G | Status on a 1.54" e-paper, four colours, push-to-talk | `tools/board.sh waveshare-s3-epaper-154g build` |
| Seeed reTerminal E1001 | Status on a 7.5" e-paper, black and white images | `tools/board.sh reterminal-e1001 build` |
| Seeed reTerminal E1002 | Status on a 7.3" e-paper, six-colour images | `tools/board.sh reterminal-e1002 build` |
| Seeed reTerminal E1002, daily wake | The same, on battery: deep sleep outside a morning window (`docs/power/reterminal-e1002-daily-wake.md`) | `tools/board.sh reterminal-e1002-daily build` |
| Seeed reTerminal E1003 | Status on a 10.3" e-paper, black and white images | `tools/board.sh reterminal-e1003 build` |
| Seeed reTerminal Sticky (experimental) | 3.97" portrait e-paper UI on FreeInk, touch, PDM voice notes, battery, SD and SHT40 | `tools/board.sh reterminal-sticky build` |
| Seeed reTerminal Sticky Link status (experimental) | 3.97" e-paper status screen and SHT40 only; no Muse UI | `tools/board.sh reterminal-sticky-link build` |
| Home Assistant Voice Preview Edition | Status on the LED ring, push-to-talk, volume dial | `tools/board.sh home-assistant-voice build` |
| Seeed reSpeaker Lite with XIAO ESP32-S3 (experimental) | Single RGB LED, BOOT push-to-talk; 16 kHz XMOS I2S required | [Setup](devices/seeed-respeaker-lite.md) |
| Seeed reSpeaker XVF3800 with XIAO ESP32-S3 (experimental) | 12-LED ring, BOOT push-to-talk, opt-in "Hey Muse" wake word; 16 kHz I2S-slave XMOS 1.0.9 baseline | [Setup](devices/seeed-respeaker-xvf3800.md) |
| FutureProofHomes Satellite1 (experimental) | 24-LED ring status, action push-to-talk, opt-in "Hey Muse" wake word; 48 kHz I2S | [Setup](devices/satellite1.md) |
| Waveshare ESP32-S3-Touch-AMOLED-1.75C | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-AMOLED-1.75 | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-LCD-1.85B | UI, touch, settings; push-to-talk and images (unverified) | `tools/muse/board.sh build 185b` |
| Waveshare ESP32-S3-Touch-LCD-1.85C | UI, touch, push-to-talk, settings, images | `tools/muse/board.sh build 185c` |
| Waveshare ESP32-S3-Touch-LCD-1.9 | UI, touch, push-to-talk, settings, images (unverified) | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-AMOLED-2.16 | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-AMOLED-2.06 | UI, touch, push-to-talk, settings, images (unverified) | [S3 2.06 setup](devices/waveshare-s3-206.md) |
| Waveshare ESP32-S3-Touch-AMOLED-1.43C | UI, push-to-talk, settings, images (touch, mics and battery unverified) | [1.43C notes](devices/README.md#waveshare-esp32-s3-touch-amoled-143c) |
| Espressif ESP-Mosaico (experimental) | UI, touch, AI-button push-to-talk, settings, battery; builds with ESP-IDF master and installs through Vibe Mode | [Setup](devices/README.md#espressif-esp-mosaico-experimental) |
| OSTB EchoEar-2ST (experimental) | UI, touch microphone and pairing confirmation, local audio | [EchoEar setup](devices/echoear-setup.md#ostb-echoear-2st) |
| Espressif ESP-VoCat v1.2 (experimental) | UI, screen and front-pad push-to-talk, on-screen Confirm, local audio, battery telemetry | [ESP-VoCat v1.2 setup](devices/echoear-setup.md#espressif-esp-vocat-v12) |
| Espressif ESP32-S3-BOX-3 | UI, touch, push-to-talk, settings, images | [BOX-3 setup](devices/esp32-s3-box-3.md) |
| ALIENTEK ATK-DNESP32S3-BOX V1.1 | UI, push-to-talk, two-key menu, images | `tools/muse/board.sh build atk-box`, see [setup](devices/atk-dnesp32s3-box.md) |
| ALIENTEK ATK-DNESP32S3-BOX2 (experimental) | UI, push-to-talk, menu, speaker and power keys, turns over with the box (battery unverified) | `tools/muse/board.sh build atk-box2`, see [setup](devices/atk-dnesp32s3-box2.md) |
| AIPI Lite | UI, push-to-talk, two-button menu, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-C6-Touch-AMOLED-1.8 | UI, push-to-talk with text replies | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-AMOLED-1.8 | UI, touch, push-to-talk, settings, images (unverified) | `tools/muse/board.sh build s3-18` |
| Waveshare ESP32-C6-Touch-AMOLED-2.06 | UI, touch, push-to-talk with text replies | `tools/muse/board.sh build c6-206` |
| Waveshare ESP32-C6-Touch-AMOLED-1.8, BLE only | UI, push-to-talk to the Muse app over BLE, no Wi-Fi | `tools/muse/board.sh build c6ble` |
| Seeed SenseCAP Watcher | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack Cardputer ADV (experimental) | UI, GO/Space push-to-talk with text replies, Esc/Enter/arrow menu controls | `tools/muse/board.sh build cardputer-adv` |
| M5Stack Cardputer v1.1 (experimental) | UI, GO/Space push-to-talk with text replies, Esc/Enter/arrow menu controls | `tools/muse/board.sh build cardputer-v11` |
| M5Stack AtomS3 + Atomic Voice Base (experimental) | UI, front-button push-to-talk, voice notes with text replies | `tools/muse/board.sh build atoms3` |
| M5Stack StickS3 | UI, push-to-talk, two-button menu, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack StopWatch | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack TriviaPOD (experimental) | UI, touch, push-to-talk, settings; sleep, wake and battery unverified | `tools/muse/board.sh build triviapod` |
| [Seeed Wio Tracker L2 (IPS, experimental)](devices/seeed-wio-tracker-l2.md) | Touch UI, U/B push-to-talk, ES8311 speaker and ES7243E mic (hardware verification pending) | `tools/muse/board.sh build l2` |
| [Seeed XIAO ESP32-S3 1.47 Touch Display](devices/seeed-xiao-s3-147.md) | UI, USR1 push-to-talk, touch, settings, images; PDM mic, no speaker | `tools/muse/board.sh build xiao147` |
| Seeed XIAO AMOLED Display, 2.05" module (experimental) | UI, ENTER push-to-talk, touch, settings, images | `tools/muse/board.sh build xiao-amoled-205` |
| Seeed XIAO AMOLED Display, 1.75" round module (experimental) | UI, ENTER push-to-talk, touch, settings, images | `tools/muse/board.sh build xiao-amoled-175` |
| Seeed XIAO AMOLED Display, 2.16" square module (experimental) | UI, ENTER push-to-talk, touch, settings, images | `tools/muse/board.sh build xiao-amoled-216` |
| M5Stack CoreS3 | UI, touch, PWR push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack CoreS3 Lite | UI, touch, PWR push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack Stack-Chan | UI, touch, PWR push-to-talk, settings, images, pan/tilt head and base LEDs | `tools/muse/board.sh build stackchan`, see [setup](devices/m5stack-stackchan.md) |
| Guition JC3248W535 | UI, touch, settings, images, speaker; push-to-talk with an added PDM or I2S mic | `tools/muse/board.sh build jc3248w535` |
| Waveshare ESP32-S3-Touch-LCD-7 | UI, touch, settings, images; no built-in audio | `tools/muse/board.sh build lcd7` |
| Waveshare ESP32-S3-Touch-LCD-1.28 | UI, touch, settings, images; no built-in audio | `tools/muse/board.sh build lcd128` |
| Waveshare ESP32-S3-Touch-LCD-3.49 V2 | UI, touch, push-to-talk, settings, images | `tools/muse/board.sh build lcd349` |
| Waveshare ESP32-S3-Touch-LCD-1.46 (also 1.46B, 1.46C) | UI, touch, hold-the-face or BOOT push-to-talk, settings, images | `tools/muse/board.sh build 146` |
| Waveshare ESP32-S3-Touch-AMOLED-1.43 | UI, touch, settings, images; no built-in audio | `tools/muse/board.sh build 143` |
| LilyGO T-Display-S3 AMOLED 1.75 | UI, touch, settings; text replies, no audio | `tools/muse/board.sh build lilygo175` |
| LilyGO T-Embed CC1101 | UI, rotary encoder menu, knob push-to-talk, side button, PDM mic and MAX98357A speaker | `tools/muse/board.sh build tembed-cc1101` |
| Waveshare ESP32-P4-WIFI6-Touch-LCD-3.5 | 3.5 inch touch UI, push-to-talk, settings, images; Wi-Fi and BLE on its C6 | [Setup](devices/waveshare-p4-lcd35.md) |
| Waveshare ESP32-P4-WIFI6-Touch-LCD-4.3 (experimental) | 4.3 inch touch UI, push-to-talk, settings, images; Wi-Fi and BLE on its C6 | [Setup](devices/waveshare-p4-lcd43.md) |
| SpotPear ESP32-AI-1.28 v1.0 (experimental) | Round UI, BOOT push-to-talk, MAX98357A speaker and NP0557 mic | `tools/muse/board.sh build spotpear` |
| VIEWE SmartRing-Plus | UI, round touch, on-screen mic, settings, images | `tools/muse/board.sh build smartring-plus` |
| M5Stack StickC Plus2 | UI, push-to-talk, two-button menu, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Elecrow CrowPanel Advance 4.3 V1.3 | UI, touch, BOOT push-to-talk, settings, speaker and mic, images | `tools/muse/board.sh build crowpanel-43` |
| M5Stack Core2 (v1.0) | UI, push-to-talk on the touch strip, touch menu, images | `tools/muse/board.sh build core2` |
| Freenove FNK0104B | UI, touch, BOOT push-to-talk, settings, images | `tools/muse/board.sh build fnk0104b` |
| VN ESP32-S3 1.83-inch NV3023 | UI, BOOT push-to-talk, Vol+/Vol- menu, images | `tools/muse/board.sh build vn183` |
| FoloToy AI Passport (experimental) | UI, push-to-talk with text replies, three-button menu | `tools/muse/board.sh build ai-passport` |
| Deotaland RoRoLee | UI, BOOT push-to-talk, VOL-/VOL+ menu, images | `tools/muse/board.sh build rorolee` |
| Waveshare ESP32-S3-Touch-LCD-3.5 | Status on screen, images | `tools/board.sh waveshare-s3-lcd-35 build` |
| Waveshare ESP32-S3-Touch-LCD-3.5 (UI) | UI, touch, BOOT push-to-talk, settings, images | `tools/muse/board.sh build s3lcd35` |
| DFRobot UNIHIKER K10 | UI, A push-to-talk, B menu, RGB status LEDs | [K10 setup](devices/dfrobot-unihiker-k10.md), `tools/muse/board.sh build k10` |
| WeatherXM WG1200 | 4" 480×480 touch UI, text replies, buzzer, BMP390 + SX1262 LoRa weather sensors, images, dual-boot | [WG1200 setup](devices/wxm-wg1200.md), `tools/muse/board.sh build wg1200` |
| OpenGND S1 | UI, touch, knob push-to-talk, volume crown, battery | `tools/muse/board.sh build opengnd-sku01` |
| Waveshare ESP32-S3-RLCD-4.2 | UI on a 4.2" reflective LCD, BOOT push-to-talk, musegadgets BLE audio; voice unverified | `tools/muse/board.sh build rlcd42` |

See [`devices/`](devices) for each board's hardware, features, and product
page.

`tools/board.sh BOARD [build|flash|monitor|flash-monitor] [PORT]` builds each
board in its own `build-<board>` directory with the right chip and settings.
Boards that support images can show pictures Muse sends them:
`tools/image_for_display.py` prepares a picture for the screen size.

Boards without PSRAM, like the classic ESP32 and the ESP32-C6, run without the
home-network tunnel, which needs more memory than they have. Muse can still
reach the device and control it.

## Cable screen mirror

Full Muse LVGL builds can mirror their screen and controls over the console
cable with `MUSE_MIRROR=1`. See [the mirror guide](docs/mirror.md) for building
the opt-in firmware, starting the desktop viewer, and saving captures.

## Power characterization

Start at [Power profiling](docs/power/README.md). Read the
[PPK2 rules](docs/power/ppk2.md) before any PPK2 use; the SenseCAP Watcher has
its own [USB-free procedure](docs/power/sensecap-watcher.md). The opt-in
power-test image runs an autonomous, timestamped peripheral sweep after USB
is removed; one PPK2 process keeps source power continuous through reconnect.
Battery isolation and USB-charger backfeed protection are required before
output is enabled. Diagnostic figures are not production application profiles.

To profile another board or device, follow the
[porting recipe](docs/power/README.md): labelled PPK2 capture for anything the
PPK2 can power, or the board-neutral `CONFIG_MUSE_POWER_TEST` autonomous sweep.
Implement the [board hook header](components/muse/boards/muse_power_test_board.h)
and board-owned matrices; no core rename is needed. The shared host CLI is
[`tools/power/power_sweep.py`](tools/power/power_sweep.py). Its analyzer uses the
firmware-reported board name, with `--device` as an override and Watcher as the
legacy-only fallback.

## Hack and extend it

Every board's settings live in a small `devices/sdkconfig.<board>` file loaded
on top of `sdkconfig.defaults`. To add a board, copy the closest one and change
the chip, button pin, status light, and flash size.
[`devices/README.md`](devices/README.md#add-a-board) covers the details, or ask
Muse Code to do it for you.

To apply a reusable pixel-art appearance without writing a renderer for each
avatar, enable the experimental [data-only pixel-avatar path](docs/pixel-avatars.md).
The [shared converter](../avatar_pixel/README.md) compiles images into bounded
sprite packs; one local renderer supplies generic reactions. New packs do not
require a firmware rebuild. Inputs and generated personal assets stay private.
For a flat white source backdrop, optional [local background matting](docs/avatar-background.md)
keeps normal rendering and the original cache intact while compositing a foreground mask.

To put your own avatar on a board's screen, plug in the board and run
`python3 tools/muse/avatar.py`. It asks your Muse to redraw its avatar as the
board's pixel avatar, checks the result, then builds and flashes it. Your avatar
stays out of git. See [`tools/muse/AVATAR_RECIPE.md`](tools/muse/AVATAR_RECIPE.md)
for how it works and for boards that need the manual steps.

To give Muse a command of its own, such as reading a sensor or switching a
relay, advertise it in `link.register` and handle it in `main/app.c`.
[`AGENTS.md`](AGENTS.md#adding-a-command) walks through it. Going the other
way, your code can ask the VM for the chat history, or read and write files
in the user's home on the VM, over Link's session, on every board:
[`AGENTS.md`](AGENTS.md#requests-to-muses-vm-from-your-code) has the routes
and limits.

To show your phone's camera on a board's screen, build it with
`MUSE_VIDEO=1 tools/muse/board.sh build <board>` and run Muse Gadgets Test
([Android](../android/musegadgetstest), [iPhone](../ios/musegadgetstest)) on a phone on the
same Wi-Fi, then open Phone camera on the board: the phone encodes H.264 or
VP8, the board decodes and draws it, 30 fps on the round 466 px boards. [`../protocols/VIDEO.md`](../protocols/VIDEO.md) explains how, and
[`AGENTS.md`](AGENTS.md#video-from-a-phone) which boards can.

[`../protocols/DEVICE.md`](../protocols/DEVICE.md) says how a gadget describes
itself to Muse: its family, its model and its usage guide.
[`../protocols/ERROR_REPORT.md`](../protocols/ERROR_REPORT.md) says what a
board tells Muse after it crashed, and how to turn that off.

To let Muse run a small app of its own on a board's screen,
build it with `MUSE_APPS=1 tools/muse/board.sh build <board>`: Muse writes a
WebAssembly app on its VM, and the board's `app.run` command loads it and runs
it in place of the face, with LVGL widgets, the buttons and touch, the chat
and the board's sensors (apps API 1.3, [`components/muse_apps/sdk/api/`](components/muse_apps/sdk/api/README.md),
or LVGL 9.6's own API, [`LVGL.md`](components/muse_apps/sdk/LVGL.md)).
`app.install` keeps an app on the board, for its launcher (Apps, in Settings).
[`components/muse_apps/sdk/README.md`](components/muse_apps/sdk/README.md) shows how to write one and how to ask Muse
for one, and [`AGENTS.md`](AGENTS.md#webassembly-apps) how it works.

To work on the UI without a board, use the
[`simulator/`](simulator/README.md) desktop preview. It runs the production UI
and avatar renderer in a 412 x 412 SenseCAP Watcher window, supports mouse and
keyboard input, and can render scripted screenshots without a display server.

On full-size LVGL displays at least 400 pixels wide, turning the speaker off
shows replies in the original pixel caption font at twice its normal size
(always on such boards without a speaker; not on boards with rim controls,
such as the StopWatch). The text is centred beneath the smaller avatar;
turning the speaker back on restores the compact captions. Live-call captions keep the latest whole words
visible when the larger text fills the reading area.

On PSRAM boards with the LVGL touchscreen UI, Muse's text-option questions
open a scrollable picker. Tap one answer to send it as a follow-up message;
the subsequent reply uses the normal caption path. The picker stays inside
round displays, and repeated taps cannot submit the same question twice.
See [reply option selection](docs/reply-option-selection.md) for supported
prompts, USB diagnostics, validation, and the current server limitation on
synchronizing selected-button state with the phone.

To start a voice note by saying "Hey Muse" instead of holding the talk
button, build a board that has PSRAM and the LVGL UI (not e-paper) with
`MUSE_WAKEWORD=1 tools/muse/board.sh build|flash <board>`; it has run on
the SenseCAP Watcher and the ESP32-S3-BOX-3. Then turn listening on at the
device: **Sound > Wake word** in Settings, the quick menu's **Wake word** row
on button boards, or `>wake.on` over serial. The web flasher's images don't
include it. While listening, the microphone stays powered when the screen
sleeps, so battery life is much shorter.
[`components/muse_wakeword/README.md`](components/muse_wakeword/README.md)
has the details and costs.

On the screenless reSpeaker XVF3800 the profile compiles the wake word in,
and listening is turned on over USB: the web flasher's Device settings, or
`wake.on` on the console (its [setup guide](devices/seeed-respeaker-xvf3800.md) has the details).

The wake word (off by default; on the full UI no board overlay enables it) runs its model
with the ExecuTorch runtime and ESP-NN delegate
and TensorFlow Lite Micro's microfrontend, which come from the ESP
Component Registry only into builds with `MUSE_WAKEWORD_ENABLE`;
[`docs/executorch.md`](docs/executorch.md) says how the pins are updated,
and [`components/muse_wakeword/models/README.md`](components/muse_wakeword/models/README.md)
describes the model.

Replies from Muse are text: push-to-talk sends your voice note, Muse
transcribes it and answers in writing, and boards with a screen show the
answer as captions (Voice PE and reSpeaker Lite replies show up in the Muse app).
A talk press counts once it has been held 250 ms (the hold contract), timed
from the press itself, on a lit screen or a dark one.
From the key- or touch-down the mic records into a 400 ms pre-roll (360 ms on
the Cardputers ADV and v1.1 and the AI Passport) with the red mic ring on, so the first
words are kept, and boards with a vibration motor buzz once the press counts.
A shorter press is a tap: nothing is sent, and the screen hints "Hold to talk"
(a tap on the home screen's hold region plays the happy animation instead).
The check measures duration, not whether speech is present. A press that
interrupts a reply is judged by how long it was held before its release; with
live voice calls, such a tap starts a call on boards other than the StopWatch.
The SenseCAP Watcher's wheel posts a press only once it has been held 300 ms (a
shorter click sleeps), already past the threshold. On boards without PSRAM the
pre-roll goes up in short bursts between mic reads, so capture doesn't stall
behind it.

Two things you can change:

- **Shorter answers.** Ask for them in the message itself, such as "Answer in
  one sentence."
- **Spoken answers.** Send each reply's text to a text-to-speech API of your
  choice and play the audio it returns. On boards with PSRAM, `start_tts` in
  [`components/muse/muse_chat_session.cpp`](components/muse/muse_chat_session.cpp)
  is the spot: it has the reply text, and the MP3 decoder, speaker and volume
  are already wired up there.

To talk with Muse live instead (experimental), turn on "Live voice calls with
Muse" under Muse in `idf.py menuconfig` (`CONFIG_MUSE_REALTIME_VOICE`). It's
offered on boards with the full UI and PSRAM and on the Voice PE, reSpeaker
Lite and reSpeaker XVF3800. The DevKitC-1 and other boards without a mic and
speaker don't have it, and builds without it don't change. With it on:

- **StopWatch:** hold yellow to talk or interrupt playback; release to let Muse
  answer without ending the call. A capture tail of up to 120 ms preserves the
  last syllable. Tap blue to hang up. Yellow is the talk button and blue the
  speaker button (mute outside a call) with live calls and on the Muse Gadgets
  BLE builds; the Wi-Fi build without live calls talks on blue and mutes on
  yellow. Red stays power. Use **Settings > Sound > Voice notes** for
  the old note-and-text mode. Interrupting playback does not cancel detached
  background work, whose results may arrive later.
- **Other boards:** tap the talk button to start a call, press again to hang up;
  holding still sends a voice note. The mic is off while Muse talks, except on
  the Voice PE when its audio chip reports echo cancellation. ESP32-S3 boards
  with enough PSRAM can opt into [software echo cancellation](docs/software-aec.md)
  to allow hands-free interruption during playback.
- When you hang up, the "Call ended" message clears ten seconds after it is
  first on show (a screen that was covered, by Settings say, shows it whole on
  return). A new message replaces it immediately and keeps its own display time.
- A call also ends when Muse ends it, after 45 seconds of quiet (not counting
  time Muse is still working on something), or after 15 minutes. Muse may not
  hang up by itself when it says goodbye: press to end the call. If the
  connection drops mid-call, the gadget ends that call on Muse when it
  reconnects (not after a power loss or restart: Muse ends it a minute or so
  later, unless the platform keeps it with
  `CONFIG_MUSE_REALTIME_VOICE_SAVED_CALL`).
- On the Voice PE, the mute switch hangs up, and nothing the mic picked up
  after it went on is sent.
- Muse doesn't say hello unless you turn that on
  (`CONFIG_MUSE_REALTIME_VOICE_GREETING`).
- The Muse VM has to accept voice calls from the gadget.

A few things worth knowing:

- Your SDK token ships inside the firmware, or sits in NVS if you set it over
  serial, so treat it as an identifier rather than a password. If it leaks,
  revoke it on gadgets.muse.ai, generate a new one, and rebuild or send the
  new one over serial.
- **We strongly recommend enabling NVS encryption** if your board supports it.
  NVS stores Wi-Fi/proxy credentials and device tokens in flash; without encryption,
  anyone with physical access to the board can read them. Enable it with
  `CONFIG_HOMEHUB_NVS_ENCRYPTION` in `idf.py menuconfig` (under "ESP32 Device
  SDK"). The encryption key is derived from an HMAC key in eFuse, which is
  generated automatically on first boot if the eFuse block is available.
- Builds are version `999.0.0`. Over-the-air updates are off by default; the
  boards that run the full on-screen UI turn them on. Change it with
  `CONFIG_HOMEHUB_OTA_ENABLED` in `idf.py menuconfig`, and set a version with
  `idf.py -DPROJECT_VER=1.0.0 build`.
- Each build keeps its generated settings in its build directory
  (`build/sdkconfig`). If you change `sdkconfig.defaults` or a board file,
  delete the build directory so the change takes effect.
- Builds are signed with the included development key and never turn on
  Secure Boot, so you can reflash your board as often as you like.
- **Talk over BLE instead of Wi-Fi.** With `CONFIG_MUSE_GADGET_BLE_AUDIO`
  (on in the gadget profiles of the Waveshare S3 1.75C and the SenseCAP
  Watcher, `tools/muse/board.sh build s3-gadget` / `watcher-gadget`, the C6's
  BLE-only build and the BLE video builds; the web flasher's images of those
  boards are Wi-Fi Muse builds without it), the device also speaks the musegadgets BLE
  protocol in [`../protocols`](../protocols): an app that connects and turns on
  push-to-talk gets your voice as SBC or LC3 audio, and the rest still goes to
  Muse over Wi-Fi. The Muse app sets the gadget up with Link setup (a press
  of the talk button confirms it), then proves on each connection that it
  holds the gadget's token (the token proof); the BLE link itself isn't
  encrypted. With
  `CONFIG_MUSE_GADGET_BLE_STANDALONE` a board is a BLE gadget only, with Wi-Fi
  off (the Waveshare C6 has a build for it), and `tools/mg_ble_client.py` tests
  a gadget from your computer, setup included: on full-UI boards built for
  the bench (`MUSE_BENCH=1`) `>pair.confirm` on the USB console presses the
  button for it (`tools/mg_confirm.py`), so tests run unattended. A set-up
  gadget can be set up again from the app without forgetting it first. The app can also play audio on a full-UI board's
  speaker over BLE (`tools/mg_ble_client.py play` tries it). See
  [`components/muse_gadget_ble`](components/muse_gadget_ble/README.md).

### Toggle voice-note recording

Boards with a talk button normally record while it is held. For hands-free
recording, set `CONFIG_MUSE_REALTIME_VOICE=n` and
`CONFIG_MUSE_VOICE_NOTE_TOGGLE=y` in the build's `sdkconfig` or enable the
option in `idf.py menuconfig`. The optional
[`sdkconfig.muse-voice-note-toggle`](devices/sdkconfig.muse-voice-note-toggle)
overlay can be loaded after the Muse and board overlays.

Press the talk button once to record, release it and speak, then press again
to send. Releasing the first press does not send the note. A press that wakes
the display only wakes it. A note shorter than 500 ms isn't sent ("Record a
longer note"), and the normal 15-second limit still applies. While a note
records, the other buttons don't open the menu or sleep the screen. Replies
use the existing text-caption path. This option does not add TTS or
enable live voice calls, and is off by default for every board. It isn't
available on the SenseCAP Watcher (a short wheel click sleeps) or on
e-paper boards with the FreeInk UI.

### Latest reply on the Waveshare 1.75C

With `CONFIG_MUSE_LATEST_REPLY` (on by default for the 1.75C), swipe right
from Main to reread the latest answer received by the gadget. Scroll vertically;
swipe left to return. The same three bottom dots indicate Latest reply, Main,
and Settings on all three screens. The reader uses the main screen's pixel
caption font. While reading, a floating
**New reply ↓** button scrolls smoothly to the top of a newer answer. Returning
from Main preserves the displayed answer and its scroll position. Completed
messages from one gadget turn are joined together.

The answer survives screen sleep and clears on reboot. Empty or failed requests
keep the preceding answer. This is local reply retention, not server chat history.
The combined answer is capped at 32 KiB, ending in `...` if cut.
It uses PSRAM: eight 32 KiB receiver slots, a 32 KiB saved answer, a 32 KiB display
snapshot, plus LVGL layout memory. The new-reply animation temporarily needs
one extra 32 KiB snapshot while both answers are on screen. It does not write
conversation text to flash.
Screenshot builds also accept `>ui=reply`, `>ui.reply=down`, and `>ui.reply=new`
on the USB console for repeatable on-device checks. `>ui.reply=test-long` replaces
the saved answer with an oversized synthetic reply; `>ui.reply=end` scrolls to
the end to check truncation. These commands are disabled in normal builds.

## Tests

The tests run on your computer, with no board attached:

```sh
python3 -m unittest discover -s tests -p 'test_*.py'
```

To run each module in its own process under the freeze watchdog, as CI does, put
`python3 tools/stuck_watch.py --` in front. A module that runs well past its usual
time (1800 s until it has 5 passing runs on this computer) is stopped and
reported as STUCK, with what it was waiting on, instead of hanging the run.

Run `idf.py build` once first so the downloaded components are in place.
The loopback proxy/TLS tests also use the OpenSSL CLI and development library
(`openssl` with `pkg-config` on macOS; `openssl libssl-dev pkg-config` on Debian
or Ubuntu). They compile the production transport with a host ESP-TLS substitute
using real TLS, verify SNI/certificates, and exercise HTTP/SOCKS5 handshakes,
authentication, refusals, timeouts and direct local connections.

Two crypto tests are skipped unless the host has what they need. Install the
host Mbed TLS library (`brew install mbedtls pkgconf` on macOS,
`apt-get install libmbedtls-dev pkg-config` on Debian or Ubuntu), and run the
tests from a terminal where you ran ESP-IDF's `export.sh`, which sets
`IDF_PATH`. The last line of the output shows `skipped=` if any were left out.

## Community

Meet other hackers who are building and customizing Muse gadgets in our
community [Discord](https://discord.gg/3bhjCkZdd6). Get inspired, support each
other, and share what you make.

## License

The ESP32 Device SDK is licensed under the Apache License, Version 2.0, found
in [`LICENSE`](../LICENSE), except for these third-party files, which keep
their upstream licenses:

- [`components/minimp3/include/minimp3.h`](components/minimp3), the MP3
  decoder, is CC0-1.0. See [`components/minimp3/LICENSE`](components/minimp3/LICENSE).
  One table row is ours: [`components/minimp3/README.md`](components/minimp3/README.md) says which.
- [`components/muse/muse_icons_gen.h`](components/muse/muse_icons_gen.h), the
  Muse Gadgets standard icons (Call, Speaker, mic and the rest), are Google's
  Material Icons glyphs, Apache-2.0, generated from the Material Icons set.
- [`main/pixel_font.c`](main/pixel_font.c), the Adafruit GFX font, is
  BSD-2-Clause, as its header says.
- [`tests/vectors/lvgl/transform_rows_9.6.0.c`](tests/vectors/lvgl/transform_rows_9.6.0.c)
  and [`image_area_9.6.0.c`](tests/vectors/lvgl/image_area_9.6.0.c), LVGL
  9.6.0's image-transform row walks and `lv_image_buf_get_transformed_area`,
  kept verbatim as the fixtures for
  [`cmake/lvgl_transform_fix.cmake`](cmake/lvgl_transform_fix.cmake), are MIT
  and retain LVGL's notice.
- [`tests/vectors/lvgl/draw_buf_9.6.0.c`](tests/vectors/lvgl/draw_buf_9.6.0.c),
  [`snapshot_9.6.0.c`](tests/vectors/lvgl/snapshot_9.6.0.c) and
  [`display_9.6.0.c`](tests/vectors/lvgl/display_9.6.0.c), LVGL 9.6.0's
  `src/draw/lv_draw_buf.c`, `src/draw/snapshot/lv_snapshot.c` and
  `src/display/lv_display.c`, kept verbatim as the fixtures for
  [`cmake/lvgl_draw_buf_fix.cmake`](cmake/lvgl_draw_buf_fix.cmake), are MIT and
  retain LVGL's notice.
- [`components/muse/boards/echoear_display_init.h`](components/muse/boards/echoear_display_init.h),
  the ST77916 panel initialization table from 78/xiaozhi-esp32, is MIT, as its
  retained upstream notice says.
- [`main/epd_ssd1677.c`](main/epd_ssd1677.c), the reTerminal Sticky SSD1677
  and SSD2677 driver based on the Seeed-reTerminal-E10xx-Firmware refresh
  sequences (the Sticky's Link status profile), is MIT and retains the source's
  copyright and license notice.
- [`components/muse/eink/freeink_idf_shim/SPI.h`](components/muse/eink/freeink_idf_shim/SPI.h),
  FreeInk's ESP-IDF `SPI.h` with two accessors added, is MIT and retains
  FreeInk's notice.
- [`main/uc8179_gray4_lut.h`](main/uc8179_gray4_lut.h) adapts the Seeed_GFX2
  UC8179 four-gray waveforms and retains the MIT license and copyright notice.
- [`main/epd_it8951.c`](main/epd_it8951.c), the reTerminal E1003 IT8951
  driver with command framing and one-bit and four-bit modes adapted from Seeed_GFX2, is
  MIT and retains the source's copyright and license notice.
- The SSD1681 initialization sequence and waveform LUT in
  [`main/epd_ssd1681.c`](main/epd_ssd1681.c), the Waveshare 1.54" V2
  e-paper driver, are from Waveshare's XiaoZhi V2 source for the board
  (78/xiaozhi-esp32 with Waveshare's board), which is MIT. See
  [`devices/licenses/xiaozhi-esp32.txt`](devices/licenses/xiaozhi-esp32.txt).
- The ST7789 tuning table in
  [`components/muse/boards/board_atk_dnesp32s3_box2.c`](components/muse/boards/board_atk_dnesp32s3_box2.c),
  from 78/xiaozhi-esp32's ATK-DNESP32S3-BOX2 board, is MIT. See
  [`devices/licenses/xiaozhi-esp32.txt`](devices/licenses/xiaozhi-esp32.txt).
- The ST77916 initialization sequence in
  [`components/muse/boards/waveshare_s3_185c/st77916_init_185c.h`](components/muse/boards/waveshare_s3_185c/st77916_init_185c.h),
  from 78/xiaozhi-esp32's Waveshare ESP32-S3-Touch-LCD-1.85C board, is MIT.
  See [`devices/licenses/xiaozhi-esp32.txt`](devices/licenses/xiaozhi-esp32.txt).
- The JD9853A initialization sequence in
  [`components/muse/boards/board_seeed_xiao_s3_147.c`](components/muse/boards/board_seeed_xiao_s3_147.c),
  adapted from Seeed-Studio/Seeed_GFX2, is MIT. See
  [`devices/licenses/Seeed_GFX2.txt`](devices/licenses/Seeed_GFX2.txt).
- The GC9107 initialization sequence in
  [`components/muse/boards/board_m5stack_atoms3.c`](components/muse/boards/board_m5stack_atoms3.c),
  from M5GFX's `Panel_GC9107` (LovyanGFX), is FreeBSD. See
  [`devices/licenses/LovyanGFX.txt`](devices/licenses/LovyanGFX.txt).
- The NV3031B initialization sequence in
  [`components/muse/boards/board_seeed_wio_tracker_l2.c`](components/muse/boards/board_seeed_wio_tracker_l2.c),
  from LovyanGFX's `Panel_NV3031B`, is FreeBSD. See
  [`devices/licenses/LovyanGFX.txt`](devices/licenses/LovyanGFX.txt).
- The AXS15231B initialization sequence in
  [`components/muse/boards/board_guition_jc3248w535.c`](components/muse/boards/board_guition_jc3248w535.c),
  Arduino_GFX 1.4.9's `axs15231b_init_operations`, is BSD-2-Clause. See
  [`devices/licenses/Arduino_GFX.txt`](devices/licenses/Arduino_GFX.txt).
- The pitch stall protection in
  [`components/muse/boards/board_m5stack_stackchan.c`](components/muse/boards/board_m5stack_stackchan.c),
  adapted from M5Stack's StackChan firmware (`hal_servo.cpp`), is MIT. See
  [`devices/licenses/StackChan.txt`](devices/licenses/StackChan.txt).
- [`components/esp_lcd_gc9107`](components/esp_lcd_gc9107), Espressif's GC9107
  panel driver 2.0.0 from the ESP Component Registry with one change to build
  on ESP-IDF 6, is Apache-2.0 under Espressif's copyright. See
  [`components/esp_lcd_gc9107/license.txt`](components/esp_lcd_gc9107/license.txt).
- [`components/muse/boards/viewe_smartring_display_init.h`](components/muse/boards/viewe_smartring_display_init.h),
  the SmartRing-Plus panel initialization table from VIEWE's BSP, is
  Apache-2.0 under VIEWE's copyright, as its header says.
- [`components/muse/boards/waveshare_s3_185b_init.h`](components/muse/boards/waveshare_s3_185b_init.h),
  the Waveshare 1.85B panel initialization tables from Waveshare's BSP, is
  Apache-2.0, as its header says.
- [`components/muse/boards/waveshare_s3_rlcd42_init.h`](components/muse/boards/waveshare_s3_rlcd42_init.h),
  the Waveshare RLCD-4.2 panel initialization sequence from Waveshare's
  example for the board, is Apache-2.0, as its header says.
- The CO5300 initialization sequence in
  [`components/muse/boards/board_esp_mosaico.c`](components/muse/boards/board_esp_mosaico.c),
  the vendor init from Espressif's ESP-Mosaico BSP, is Apache-2.0 under
  Espressif's copyright, as the file's header says.
- The ST7701 initialization table in
  [`components/muse/boards/board_waveshare_p4_lcd43.c`](components/muse/boards/board_waveshare_p4_lcd43.c),
  from Waveshare's BSP for the board (`waveshare/esp32_p4_wifi6_touch_lcd_4_3`
  1.0.1), is Apache-2.0, as the comment above it says.
- [`components/muse/fonts/`](components/muse/fonts/), the caption and
  button-menu fonts, are subsets of GNU Unifont (SIL OFL 1.1, or GPL-2.0+ with
  the font embedding exception; see
  [`LICENSE-unifont.txt`](components/muse/fonts/LICENSE-unifont.txt)), Noto
  Sans SC (SIL OFL 1.1; see
  [`LICENSE-noto-cjk.txt`](components/muse/fonts/LICENSE-noto-cjk.txt)) and
  Montserrat Medium (SIL OFL 1.1), and its `fonts/type/` subsets of Montserrat
  Medium and SemiBold (SIL OFL 1.1; see
  [`LICENSE-montserrat.txt`](components/muse/fonts/LICENSE-montserrat.txt)); see its README.
- [`components/muse/fonts/muse_font_emoji_16.c`](components/muse/fonts/muse_font_emoji_16.c),
  the captions' emoji (`CONFIG_MUSE_EMOJI`), are 190 Twemoji v16.0.1 graphics
  by Twitter, Inc, jdecked and other contributors, scaled to 16 px: CC-BY 4.0.
  See [`components/muse/fonts/LICENSE-twemoji.txt`](components/muse/fonts/LICENSE-twemoji.txt)
  and its README.
- [`main/fonts/epaper_154g_caption_font.h`](main/fonts/epaper_154g_caption_font.h),
  the Waveshare 1.54G's reply font, is a subset of GNU Unifont 16.0.04 (SIL OFL
  1.1, or GPL-2.0+ with the font embedding exception); see
  [`main/fonts/README.md`](main/fonts/README.md) and
  [`LICENSE-unifont.txt`](components/muse/fonts/LICENSE-unifont.txt).
- [`components/muse/eink/fonts/`](components/muse/eink/fonts/), the e-ink UI's
  fonts, are subsets of Montserrat (SIL OFL 1.1), unscii (public domain) and
  Font Awesome 5 Free (SIL OFL 1.1); see its README.
- [`../xplat/tinyh264/src`](../xplat/tinyh264), the H.264 decoder built by
  [`components/tinyh264`](components/tinyh264), is the
  Android Open Source Project's (via udevbe/tinyh264), Apache-2.0 under its
  copyright. See [`LICENSE`](../xplat/tinyh264/LICENSE).
- [`../xplat/libvpx_vp8/src`](../xplat/libvpx_vp8), the VP8 decoder built by
  [`components/libvpx_vp8`](components/libvpx_vp8), is
  libvpx v1.16.0's, trimmed: BSD-3-Clause under the WebM Project authors'
  copyright, with Google's patent grant. See
  [`LICENSE`](../xplat/libvpx_vp8/LICENSE) and
  [`PATENTS`](../xplat/libvpx_vp8/PATENTS).
- libwebp v1.6.0's WebP decoder, built in with the opt-in avatar sync
  (`CONFIG_MUSE_AVATAR_SYNC`) from a pinned archive fetched at build time
  ([`cmake/avatar_webp.cmake`](cmake/avatar_webp.cmake)), is BSD-3-Clause
  under Google's copyright, with Google's patent grant. See
  [`licenses/libwebp.txt`](licenses/libwebp.txt).
- libopus 1.6.1's CELT encoder and decoder, built in with the opt-in Opus over
  musegadgets BLE (`CONFIG_MUSE_GADGET_BLE_OPUS`) from the release archive
  fetched at build time and checked against its SHA-256
  ([`components/libopus/opus_config.cmake`](components/libopus/opus_config.cmake)),
  are BSD-3-Clause under Xiph.Org's and the other contributors' copyright,
  with the patent licenses its `COPYING` names. See
  [`licenses/libopus.txt`](licenses/libopus.txt).
- [`components/muse_wakeword/models/hey_muse.pte`](components/muse_wakeword/models),
  the opt-in wake word model, was trained for this SDK on public-domain, CC0
  and CC BY data; [`ATTRIBUTION.md`](components/muse_wakeword/models/ATTRIBUTION.md)
  credits it as CC BY requires.
- [`../xplat/libsbc`](../xplat/libsbc), the SBC codec built by
  [`components/libsbc`](components/libsbc) for the BLE gadgets
  (`components/muse_gadget_ble`), is Google's libsbc, Apache-2.0
  under Google's copyright. See [`LICENSE`](../xplat/libsbc/LICENSE).
- [`../xplat/liblc3`](../xplat/liblc3), the LC3 codec built by
  [`components/liblc3`](components/liblc3) for the same BLE gadgets, is Google's liblc3, Apache-2.0
  under Google's copyright. See [`LICENSE`](../xplat/liblc3/LICENSE).
- [`../xplat/lc3fx`](../xplat/lc3fx), the fixed-point LC3 codec built by
  [`components/liblc3`](components/liblc3) for chips without an FPU, is a
  derivative of Google's liblc3, Apache-2.0. See
  [`LICENSE`](../xplat/lc3fx/LICENSE).

- [`tests/vectors/esp_lvgl_adapter/pause_0.6.4.c`](tests/vectors/esp_lvgl_adapter/pause_0.6.4.c),
  `esp_lv_adapter_pause()` from espressif/esp_lvgl_adapter 0.6.4 (a test
  input for its pause fix, `cmake/esp_lvgl_adapter_fix.cmake`), is Apache-2.0
  under Espressif's copyright, as its header says.
- [`tests/vectors/esp_lvgl_adapter/touch_read_0.6.4.c`](tests/vectors/esp_lvgl_adapter/touch_read_0.6.4.c),
  `lvgl_touch_read()` from espressif/esp_lvgl_adapter 0.6.4 (a test input for
  its interrupt-mode touch fix, `cmake/esp_lvgl_adapter_fix.cmake`), is
  Apache-2.0 under Espressif's copyright, as its header says.
- [`tests/vectors/h264/regress/`](tests/vectors/h264/regress), the tinyh264
  regression corpus, holds frames of an x264 encode of Big Buck Bunny
  (c) 2008 Blender Foundation, CC BY 3.0; see its
  [`README.md`](tests/vectors/h264/regress/README.md).
- [`../xplat/mg_link_setup/third_party/micro-ecc`](../xplat/mg_link_setup/third_party/micro-ecc),
  the P-256 code that `tests/test_muse_passcode.py` builds with
  `xplat/mg_link_setup`'s builtin crypto backend (the firmware doesn't build
  it), is kmackay/micro-ecc at `541b3a78`, BSD-2-Clause under Kenneth
  MacKay's copyright. See
  [`LICENSE.txt`](../xplat/mg_link_setup/third_party/micro-ecc/LICENSE.txt).

- The OLIGHKER [`card_font.h`](main/boards/olighker-esp32-aio-01-epd420-4c-muse/card_font.h)
  and [`epd420_cjk.bin`](main/boards/olighker-esp32-aio-01-epd420-4c-muse/epd420_cjk.bin)
  are Montserrat Regular and Noto Sans SC subsets, respectively. Both use
  the SIL Open Font License 1.1. See [Montserrat](licenses/montserrat-ofl.txt)
  and [Noto Sans SC](licenses/LICENSE-noto-sans-sc.txt).

ESP-IDF components fetched at build time (into `managed_components/`) are
under their own licenses. For the opt-in wake word these are the ExecuTorch
runtime with its ESP-NN delegate (`pytorch/executorch`: BSD-3-Clause and
others, see its `LICENSE`), `espressif/esp-nn` (Apache-2.0) and
`esphome/esp-micro-speech-features`, TensorFlow Lite Micro's microfrontend
(Apache-2.0; its kissfft files BSD-3-Clause); builds without the wake word
don't fetch them.
