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

# Beken Device SDK

**Experimental:** BLE gadget support is experimental while the Muse apps
gate it.

Muse Gadget firmware for Beken's BK7258, built on Beken's open source Armino
SDK. The first board is Beken's **AI Toy dev board**: two round screens as
the avatar's eyes, three keys, a microphone and a speaker, a camera, a
vibration motor and an accelerometer. Hold a key and talk to Muse; it
answers out loud while its eyes listen, think and speak.

It speaks the **musegadgets** BLE protocol in [`../protocols`](../protocols)
with the same protocol core as the ESP32 SDK, so the Muse app that talks to
the ESP32 and Zephyr gadgets talks to this one. On Wi-Fi it also holds its
own session with your Muse, like the ESP32 Home Link.

> **Note:** This is for experienced developers who are comfortable hacking on
> device firmware and using SDKs.

## The board

Beken's BK7258 AI Toy dev board ("AIDK AI Toy"; model code `AIT1` here). It's
open hardware: Beken publishes its
[schematic](https://docs.bekencorp.com/HW/BK7258/AIDK_AI_TOY_DEV_BOARD_SCH.pdf)
(also on [RiseLink's site](https://docs.riselink.ai/HW/BK7258/AIDK_AI_TOY_DEV_BOARD_SCH.pdf)),
and Digi-Key sells it as
[BK7258-DEV-BOARD](https://www.digikey.com/en/products/detail/riselink-technologies-inc/BK7258-DEV-BOARD/28523198)
(RiseLink Technologies).

| Part | What it is |
|---|---|
| BK7258 | three Arm Cortex-M33 cores (CPU0 runs Beken's Wi-Fi 6 and Bluetooth LE controllers, CPU1 and CPU2 the application), 16 MB PSRAM, 8 MB flash |
| Eyes | two 160x160 round SPI LCDs (GC9D01), left and right, with one backlight |
| Keys | S1, S2 and S3 below the right eye (left to right), and RST |
| Audio | an analog microphone, a class-D amplifier and a speaker connector |
| Camera | a 2 MP DVP camera (GC2145) |
| Motion | an SC7A20H accelerometer, a coin vibration motor, a red and a green LED |
| Storage | 128 MB SD NAND, an MFRC522 NFC reader |
| USB | two USB-C ports: `USB TO UART` (a CH340 bridge to the chip's UART0: flashing, logs, console) and the chip's own USB (a USB disk and console) |
| Power | a Li-ion connector with its charger |

The keys:

| Key | Tap | Hold |
|---|---|---|
| **S2** (middle) | nothing is sent; the eyes bounce | talk to Muse while you hold it |
| **S1** (left) | volume down | 10 s alone: reset: the setup, the saved Wi-Fi networks, the owner's settings (speaker level, clock offset, vibration) and the faces and files on the SD card |
| **S3** (right) | volume up; confirms setup | 2 s while powering on or resetting: SAFE mode |
| **S1 + S3** | | 3 s: power off (S2 or a USB plug-in turns it back on) |

During setup any key confirms a first setup; setting it up again takes S3 (S1
and S2 dismiss the prompt). A press counts only once the prompt is on the
eyes, and only one that began after it got there: a key held from before
confirms nothing until it is released and pressed again.
[`docs/ui.md`](docs/ui.md) has the eyes' states and the screens.

## What it does

- **Push-to-talk.** Hold S2 and talk: the eyes listen, a red dot and the red
  LED show the microphone is live, and the gadget streams your voice to the
  Muse app over Bluetooth LE (SBC, or LC3 when the app asks); Muse's reply
  plays on the speaker while the eyes speak. A press during a reply pauses
  it. [`docs/audio.md`](docs/audio.md).
- **Setup with the Muse app.** Muse Link setup, the same Bluetooth setup the
  Wi-Fi gadgets use: the app finds `MuseGadget-AIT1-XXXXXX` (the end of its
  Bluetooth address), you press a key to confirm, and the app gives it a
  device token pair. On every connection the app checks the token
  (the token proof) without either side sending it.
- **Its own Muse session.** Over Bluetooth the app carries the gadget's own
  session to your Muse, sealed under keys from the token; on Wi-Fi the gadget
  holds that session itself (a Noise session to its Muse VM), as the ESP32
  Home Link does. Either way it registers its commands with your Muse:
  `camera.capture`, `sensors.read`, the display, storage and Home Link
  commands ([`docs/linkcmds.md`](docs/linkcmds.md), [`docs/wifi.md`](docs/wifi.md)).
- **Camera.** Ask Muse to take a picture: the green camera indicator shows on
  the eyes while it captures, and the picture lands in your Muse's files
  ([`docs/camera.md`](docs/camera.md)). `camera.capture` sits behind
  `CONFIG_MG_CAMERA_COMMAND`, off by default as the ESP32's camera options
  are, and on in the AI Toy's defconfig.
- **Motion.** Vibration for the gadget's cues and the app's haptics, the
  accelerometer's orientation, the LEDs, power off ([`docs/motion.md`](docs/motion.md)).
- **Storage.** The SD NAND as a USB disk and for faces played on the eyes,
  the NFC reader ([`docs/storage.md`](docs/storage.md)).
- **Firmware updates** over Bluetooth (MCUmgr SMP, the Muse app's update),
  signed, and checked on the gadget before Beken's bootloader installs them
  ([`docs/ota.md`](docs/ota.md)); a bench build also takes an update by URL
  over Wi-Fi from the console (`ota.url`).
- **Recovery.** A watchdog restarts a gadget whose worker stops; hold S3
  while powering on (or resetting) for about 2 s to enter SAFE mode (Bluetooth
  and the console only, updates over Bluetooth still allowed), and after three
  failed boots in a row it starts in SAFE mode on its own. The chip's ROM UART
  download works whatever the flash holds.
- **Standard services:** Battery, Device Information, a Nordic UART console
  that mirrors the log. On a release build a central that hasn't passed the
  token proof gets only `mg`, `ota?` and the Wi-Fi state there, and the log
  only while the gadget is neither set up nor saving a Wi-Fi network; the SDK
  token goes in on the wired console only.

## What you need

- **The board**, and a USB-C data cable for its `USB TO UART` port.
- **A Linux x86_64 computer** to build (Beken's toolchain and build run
  there), with git, curl, Python 3 and its venv module (`python3-venv` on
  Debian and Ubuntu), CMake, Ninja and make.
- **Beken's flash tool**, BKFIL: the
  [local tool](https://dl.bekencorp.com/tools/bkfil/v4) or the
  [web flasher](https://connect.aclsemi.com/). It is Beken's own closed tool,
  downloaded from Beken, and this repository doesn't pin a version or SHA-256
  for it: nothing here builds or checks it (`tools/bkflash.py` only reads the
  flash, for backups).
- **The Muse app** on your phone, and your
  [Muse Gadgets SDK token](https://gadgets.muse.ai/settings/sdk-tokens).

## Build it

```sh
cd beken
tools/fetch_sdk.sh ~/beken-sdk        # Beken's SDK and toolchain, at the pinned revisions
export BEKEN_SDK_ROOT=~/beken-sdk
tools/build.sh                        # a release build
```

`fetch_sdk.sh` clones Beken's Armino SDK and AI solution at the revisions
[`tools/sdk_pins.sh`](tools/sdk_pins.sh) names, downloads xPack's build of
the Arm GCC release Beken's SDK names (10.3-2021.10, checked against its
SHA-256) and sets up a Python venv with the build scripts' packages, each
checked against the hashes in [`tools/requirements.txt`](tools/requirements.txt).
Nothing of Beken's is copied into this repository, and four small patches
`fetch_sdk.sh` applies change the SDK: the USB device port copied a control
request's data past its buffer when a host sent more than it announced and
omitted the TX interrupt enable on non-EP0 zero-length writes
([`tools/sdk_usb_ep0.patch`](tools/sdk_usb_ep0.patch) fixes both); the camera
driver's work thread wrote into its handle after waking the close that frees
it ([`tools/sdk_camera_close.patch`](tools/sdk_camera_close.patch) writes
first); and the Wi-Fi station fitted every network to whatever access point
took its name, an open one included
([`tools/sdk_wifi_sae_only.patch`](tools/sdk_wifi_sae_only.patch) holds a
WPA3-only network to WPA3 alone and a WPA2 one to WPA2 or better); and lwIP's
ICMP errors quoted 28 bytes of the packet they answer whatever its length
([`tools/sdk_lwip_icmp_quote.patch`](tools/sdk_lwip_icmp_quote.patch) quotes
only what the packet has). `build.sh` builds only that. The build prints the image to flash and the update file:

    IMAGE .../build/bk7258/aitoy_release/package/all-app.bin <sha256> <size>
    SMP   .../aitoy_release-<version>-<build id>.smp.bin <sha256> <size>

Release builds (the default) keep every security check on: the microphone
answers only a phone that passed the token proof, a picture goes only to such
a phone or to your Muse, a firmware update over Bluetooth needs the proof too,
and nothing on a console confirms a setup. `tools/build.sh --bench` builds a
bench image for test rigs: open output, console words that act for a person
(`pair.confirm`, key presses over the cable, the talk key, stored clips) and
updates by URL over Wi-Fi (`ota.url`). Bench images are for bench units only.

## Flash it

**The SD card's files go.** The first boot of this image formats the board's
128 MB SD NAND when no owner is recorded for the card yet, as on a board that
hasn't run this image (`components/aitoy_storage/ait_sd.c`, the owner record
in [`docs/storage.md`](docs/storage.md)). The backup below covers only the
8 MB flash, not the card: copy the card's files off over USB first.

Before you write your own image, back up the board's stock firmware (the
flash also holds the board's RF calibration and MAC address, which images
never touch): BKFIL can read the whole flash, or

```sh
python3 tools/bkflash.py --port /dev/ttyUSB0 dump stock.bin   # then press RST
```

`bkflash.py` reads the flash twice, compares the reads and writes the dump
readable by you only; keep it private, since a set-up board's flash holds its
tokens. To put the stock firmware back, write `stock.bin` with BKFIL at
address 0, the whole file. It also writes back the RF calibration and MAC
address it was read with, so restore a board only from its own dump.

Then flash `all-app.bin` with BKFIL on the `USB TO UART` port at address 0
(press RST when the tool waits for the chip). The image is written whole,
bootloader included. Later images go over the air (Firmware updates, above).

**Update signing.** Update files are signed with ECDSA P-256, and the gadget
installs only files signed with the key its image was built with. By default
that's the committed development key, `dev_signing_key.pem`, which is public
on purpose: anyone can sign an update that a unit built with it accepts. To
ship a product, build with your own key and keep it out of the repository:
`MG_SIGNING_KEY=<key.pem> tools/build.sh`, with `CONFIG_MG_DEV_SIGNING_KEY`
off in your defconfig, so the build stops if it would sign with the
development key ([`docs/ota.md`](docs/ota.md), Signing).

## Set it up

1. **Give it your SDK token**, once, on the `USB TO UART` port's console
   (115200 baud): `ap_cmd sdktoken mgst_...`. It's stored on the board, never
   in the image, and never printed back: `ap_cmd sdktoken?` shows its length
   and a hash prefix.
2. In the Muse app, open **Settings > Devices**, turn on **Allow community
   devices** (under Developer mode) and look for `MuseGadget-AIT1-...`.
3. When the eyes ask, press any key to pair.
4. The app then offers to put the gadget on your Wi-Fi: pick a network
   (2.4 GHz; open, WPA2 or WPA3) and it joins, keeps the network and holds
   its own Muse session from then on. Skip it and the gadget works over
   Bluetooth only.

Setting it up, the first time too, clears the SD card's files and the
settings made before it, as every change of owner does: put faces on the
card after setup ([`docs/storage.md`](docs/storage.md)).

The console's other words (`ap_cmd mg?`, `ap_cmd ota?`, `ap_cmd wifi?`,
`ap_cmd mg.clear` to forget the setup and the card's files) are in
[`AGENTS.md`](AGENTS.md).

## Tests

`python3 tests/host/run.py` runs every component's host tests on Linux with
the host C compiler: the token proof against the protocol's vectors, Link
setup's flash records on a flash that fails on demand, the update engine with
power cuts at every flash write and the Muse apps' update flows, the command path against the protocol's session vectors, the Wi-Fi
session's Noise core, and the eyes, audio, camera, motion and storage cores.
Some take files from Beken's SDK (its cJSON and Mbed TLS) and the Python
packages of its venv, so fetch it first. After a release build
(`tools/build.sh`) the update tests also send its own update file through its
flash layout; with ffmpeg installed the picture decoders are compared with it.
`run.py` lists each skip a suite reports, with its reason.

## License

Apache 2.0. See [`../LICENSE`](../LICENSE), except for these third-party
files, which keep their upstream licenses (the
[repository's License table](../README.md#license) lists them too):

| Path | Upstream | License |
|---|---|---|
| [`components/aitoy_ui/ait_font.c`](components/aitoy_ui/ait_font.c) | [Montserrat](https://github.com/JulietaUla/Montserrat) 6.002 Medium and SemiBold, subsets for the AI Toy's eyes, and [Material Icons](https://github.com/google/material-design-icons) `bluetooth`, `volume_off`, `bolt`, `link`, `check` and `power_settings_new`, generated by [`tools/gen_ait_glyphs.py`](tools/gen_ait_glyphs.py), which names each input file and its SHA-256 | Montserrat: SIL Open Font License 1.1, see [`montserrat-ofl.txt`](../esp32/licenses/montserrat-ofl.txt); Material Icons: Apache-2.0 |
| [`components/mg_wifi/mg_wifi_ca.c`](components/mg_wifi/mg_wifi_ca.c) | 32 root certificates from [Mozilla's CA certificate store](https://wiki.mozilla.org/CA), generated by [`tools/gen_ca_bundle.py`](tools/gen_ca_bundle.py) | MPL-2.0 |
| [`components/aitoy_ui/ait_cam_icon.c`](components/aitoy_ui/ait_cam_icon.c) | [Material Icons](https://github.com/google/material-design-icons) `photo_camera`, generated by [`tools/gen_ait_glyphs.py`](tools/gen_ait_glyphs.py) | Apache-2.0 |

Beken's SDK, solution and toolchain are fetched at build time under their
own licenses (the SDK and solution are Apache 2.0 and ship Beken's Wi-Fi,
Bluetooth and PHY libraries as binaries), and so are the build scripts'
Python packages (`tools/requirements.txt`).
