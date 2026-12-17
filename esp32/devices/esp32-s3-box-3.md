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

# Espressif ESP32-S3-BOX-3

This profile runs Muse's avatar, touch settings, push-to-talk, spoken replies,
images, BLE setup, Wi-Fi, and home-network tunnel on the **BOX-3**. It is not
a profile for the original ESP32-S3-BOX or BOX-Lite.

Hardware initialization uses the pinned `espressif/esp-box-3` 3.2.0 BSP. Its
[source](https://github.com/espressif/esp-bsp/tree/master/bsp/esp-box-3) supplies
the pin map and detects the ST7789/TT21100 and ILI9341/GT911 display revisions.
The main unit has 16 MB flash, 16 MB octal PSRAM, a 320×240 touch LCD, ES8311
speaker codec and ES7210 microphone ADC.

## Build on Windows

Use an **ESP-IDF v6.0.3** PowerShell environment. The repository requires this
version; a 5.5 environment is not supported. From the repository's `esp32`
directory, define the profile arguments once. Your SDK token (from
**gadgets.muse.ai → Account → SDK tokens**) comes from its protected fragment,
`~/.config/muse-gadgets/sdkconfig.sdk_token` outside the repository
([`../AGENTS.md`](../AGENTS.md), Muse Gadgets SDK token), added last, and the
build goes outside the tree:

```powershell
$b = "$env:USERPROFILE\.cache\muse-gadgets\builds\build-muse-espressif-box-3"
$box3Args = @(
    '--no-hints', '-B', $b,
    '-DIDF_TARGET=esp32s3',
    "-DSDKCONFIG=$b\sdkconfig",
    "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-espressif-box-3;$env:USERPROFILE\.config\muse-gadgets\sdkconfig.sdk_token"
)
idf.py @box3Args build
```

The build directory's `sdkconfig` and the compiled firmware hold the token:
keep them private, and never put it in the board overlay or menuconfig. A
build directory keeps the token it was first built with, so after you change
the fragment use a new one. To build without a token, leave the fragment's
path off the end of `-DSDKCONFIG_DEFAULTS`: that is useful for compilation
checks, but is not a completed pairing setup.

The firmware is `muse-gadget.bin` in `$b`. Flashing also needs the bootloader
and partition table from that directory; use `idf.py` with the same arguments
instead of writing just the app at an assumed offset.

On Linux/macOS, after activating ESP-IDF v6.0.3:

```sh
tools/muse/board.sh build box3
```

The helper adds the fragment too, and builds in a private directory outside
the tree (it prints it). Builds for different boards share
`managed_components/` and `dependencies.lock`; do not run them concurrently.

## Flash and pair

Connect a data cable to the main unit's USB-C connector. List ports without
resetting the device:

```powershell
python -m serial.tools.list_ports -v
```

The native ESP32-S3 USB Serial/JTAG device normally has VID:PID `303A:1001`.
Other Espressif boards share that ID; identify the BOX-3's port before flashing.
Replace `COM7` below with that port. To retain the factory firmware, make a
full flash backup before the first Muse flash:

```powershell
python tools\flash_backup.py box3 --chip esp32s3 -p COM7 0 0x1000000   # %LOCALAPPDATA%\muse-gadgets\backups\box3-MAC.bin
if ($LASTEXITCODE -ne 0) { throw "No new backup (see above): don't flash yet." }
idf.py @box3Args -p COM7 flash monitor
```

Store the backup outside version control. Flashing replaces the factory
firmware and its partition layout. If the port is absent or flashing cannot
connect, hold BOOT/CONFIG, tap RESET, release BOOT/CONFIG, and check ports again.
Exit the monitor with **Ctrl+]**.

Pair `MuseGadget-XXXXXX` in the Muse app, provide Wi-Fi credentials, and press
BOOT/CONFIG to confirm when prompted. Once connected, hold BOOT/CONFIG to
record a voice message and release it to send. Settings use the touchscreen.

## Controls and limits

- BOOT/CONFIG (GPIO0): pairing confirmation, push-to-talk and wake from sleep.
- The hardware microphone mute button cuts ADC power and its data output.
  The port reads its active-low status on GPIO1 and reinitializes the ES7210
  after unmuting; it also boots while muted. A short settling interval after
  unmute is discarded. The button is not reassigned as a menu button.
- The capacitive home button is not integrated; use touch settings.
- Power off puts the ESP32 into deep sleep and disables the backlight and
  speaker amplifier. It cannot disconnect USB power; dock peripherals may
  stay powered. BOOT/CONFIG or RESET wakes it.
- Dock sensors, SD card, IR, battery telemetry, and wake-word detection are
  not integrated. Voice uses the SDK's existing push-to-talk processing.

## Hardware verification

Booting, display, touch, BLE pairing and audio capture have been checked on a
BOX-3. Complete these checks before treating the port as fully hardware-tested:

1. Boot reports the BOX-3 board name and PSRAM, without panics or reset loops.
2. The display has correct colors/orientation and touch aligns at all corners.
3. BLE pairing, button confirmation and Wi-Fi reconnect work.
4. Push-to-talk records intelligible audio, spoken replies play, volume and
   microphone gain work, and the hardware mute button silences capture.
   Unmuting must restore speech without RESET; also test booting while muted.
5. Images and settings work while the network session remains connected.
6. Screen timeout, touch/button wake, power off and BOOT/CONFIG wake work.
