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

# EchoEar and ESP-VoCat v1.2 setup (experimental)

The OSTB EchoEar-2ST and Espressif ESP-VoCat v1.2 share a round touchscreen,
an ST77916 display, and ES8311/ES7210 audio. They use different pins and firmware
profiles. Check the board marking before building or flashing.

- [OSTB EchoEar-2ST](#ostb-echoear-2st)
- [Espressif ESP-VoCat v1.2](#espressif-esp-vocat-v12)
- [Build](#build), [Controls](#controls), [Backup and flash](#recovery-preparation), [Validation](#validation)

## OSTB EchoEar-2ST

The measured unit has an ESP32-S3 rev. 0.2, 16 MB quad flash in DIO mode, and
8 MB octal PSRAM at 80 MHz. Check the actual hardware because the measured
configuration differs from the generic N32R8 box label.

LVGL polls single-finger packets from register 2 with a 20 ms I²C transfer
timeout. The decoder rejects multi-touch and out-of-range coordinates. Touch
release or loss ends push-to-talk. The overlay sets GPIO0, but the board
produces no GPIO button events, so the five-second button reset gesture is
unavailable. Battery telemetry, IMU, and SD support are unverified and disabled.

## Espressif ESP-VoCat v1.2

This profile targets boards marked **v1.2** on the mainboard silkscreen with
an ESP32-S3-WROOM-1-N16R16VA, 16 MB DIO flash, and 16 MB octal PSRAM.
Select the v1.2 profile at build time to drive the correct pins.

LVGL reads the CST816S after a touch interrupt and continues polling through
release. I²C transfers use a 20 ms timeout. The driver preserves the last
touch state during a 100 ms retry window. If reads continue to fail, LVGL
treats the gesture as a lost press and discards the pending tap.

The BQ27220 uses the shared read-only gauge helper, which reports unknown
when a reading is unavailable. USB host detection and charging current are
the available external-power indicators.

## Hardware map

Both profiles use the [shared EchoEar driver](../components/muse/boards/board_echoear.c),
a 1.85-inch 360×360 RGB565 ST77916 panel at 40 MHz, and native USB Serial/JTAG
with VID:PID `303A:1001`. Both use ES8311 at `0x18` for output and ES7210 at
`0x40` for MIC1/MIC2 stereo capture, which Muse mixes to mono. I²C addresses
are 7-bit.

| Function | OSTB EchoEar-2ST | Espressif ESP-VoCat v1.2 |
|---|---|---|
| QSPI panel | CS GPIO3, CLK GPIO8, D0/D1/D2/D3 GPIO4/5/6/7 | CS GPIO14, CLK GPIO18, DC GPIO45, D0/D1/D2/D3 GPIO46/13/11/12 |
| Display reset | GPIO9, active low | GPIO47, active high |
| Backlight | GPIO41, noninverted PWM at 20 kHz | GPIO44, noninverted PWM at 20 kHz |
| LCD/SD supply | — | GPIO9, active low |
| Shared I²C | SCL GPIO11, SDA GPIO12 | SCL GPIO1, SDA GPIO2 |
| Touch at `0x15` | Direct polling at 400 kHz. GPIO42 interrupt is unused. | CST816S at 100 kHz, active-low interrupt on GPIO10 |
| Audio I²S | MCLK/BCLK/WS/DOUT/DIN GPIO10/15/16/14/13 | MCLK/BCLK/WS/DOUT/DIN GPIO42/40/39/41/3 |
| Speaker amplifier and codec supply | Amp GPIO18 | Amp GPIO15 and codec supply GPIO48, both active high |
| Power | Physical bottom button | Physical bottom button |
| Battery gauge | — | BQ27220 at `0x55` |
| IMU | — | BMI270 at `0x68`, in Apps builds |
| Head pads and BOOT | — | Front GPIO7, rear GPIO6, recessed BOOT GPIO0 for recovery |

The public xiaozhi-esp32 ESP-VoCat source supplies the 184-command ST77916
initialization table. The sequence matches the original EchoEar unit, and
the GPIO map above supplies its variant wiring. The shared table retains the
MIT notice of Shenzhen Xinzhi Future Technology Co., Ltd. and Project
Contributors. [Public ESP-VoCat source](https://github.com/78/xiaozhi-esp32/blob/0d576d3d4c049c6f55eaf879725dc23e516511b4/main/boards/espressif/esp-vocat/esp_vocat.cc),
[panel table](../components/muse/boards/echoear_display_init.h)

Muse uses the existing Espressif panel and codec components and the BSP panel
sequence. The Espressif BSP drives the panel at 80 MHz. Both Muse profiles
use the shared double-buffered ten-line DMA path at 40 MHz. VoCat codec power
stays on after startup. [Espressif BSP](https://github.com/espressif/esp-bsp/tree/658b037c76e34661f87e3b9789edf15e367644eb/bsp/esp_vocat)

The VoCat reference fork detects v1.0 and v1.2 at runtime, multiplexes BOOT
and both pads into one talk button, and uses larger display bands, a DMA
staging buffer, parallel rendering, PSRAM code and read-only data placement,
and different Wi-Fi and light-sleep settings. Its gauge reports voltage,
current and charge percentage. Measure DMA headroom, display throughput
and battery drain on the device before tuning these settings.
[Reference hardware commit](https://github.com/ledienbien-ai/muse-gadget-sdk/commit/6c579d37047b81eef07b2506c94311e652ee9d1d),
[reference pad commit](https://github.com/ledienbien-ai/muse-gadget-sdk/commit/313e018d6a2c1cfa6f209d214c62683dc2aea5ef)

## Build

Activate **ESP-IDF v6.0.3** and run the command for your board from `esp32/`.

| Board | Build command | Legacy alias | Build directory |
|---|---|---|---|
| OSTB EchoEar-2ST | `tools/muse/board.sh build ostb-echoear-2st` | `echoear` | `build-muse-ostb-echoear-2st/` |
| Espressif ESP-VoCat v1.2 | `tools/muse/board.sh build esp-vocat-1.2` | — | `build-muse-esp-vocat-1-2/` |

Both builds target `esp32s3` and use the 16 MB `partitions_muse.csv` layout.
The helper loads `sdkconfig.defaults`, then `devices/sdkconfig.muse`, then
`devices/sdkconfig.muse-ostb-echoear-2st` or
`devices/sdkconfig.muse-esp-vocat-1-2`. Set the SDK token in your board's
`sdkconfig` before building firmware for use with Muse. Build the profiles
one at a time because they share `managed_components/` and `dependencies.lock`.
[SDK build instructions](../README.md#2-build)

For a manual build, set `profile` to `ostb-echoear-2st` or `esp-vocat-1-2`
and use the corresponding defaults:

```sh
profile=ostb-echoear-2st
out="build-muse-$profile"
idf.py -B "$out" -DIDF_TARGET=esp32s3 -DSDKCONFIG="$out/sdkconfig" \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-$profile" build
```

### Optional VoCat builds

```sh
MUSE_APPS=1 tools/muse/board.sh build esp-vocat-1.2
MUSE_WAKEWORD=1 tools/muse/board.sh build esp-vocat-1.2
```

- **BMI270.** The Apps profile exposes `accel`, `gyro`, `steps` and
  `orientation`. Open `orientation` for roll, pitch, relative yaw and a unit
  quaternion. The chip stays idle until an app opens one of these devices.
  With the screen facing you and the ears at 12 o’clock, +X points right,
  +Y toward the ears, and +Z out of the glass.
- **Capacitive touch.** Declare `capacitive_touch` in the app manifest and find
  it with `dev_find("capacitive_touch")`. Open at `0` for events alone, or at
  up to `50` Hz for events and slider readings. Readings contain `touched`
  and `position` in percent, from 0 at pad A (VoCat front) to 100 at pad B (rear). Use the
  position only while `touched` is set.
  The app receives `EV_DEV_EVENT` for `pad_a_press`, `pad_a_release`,
  `pad_b_press`, `pad_b_release`, `swipe_a_to_b`, and
  `swipe_b_to_a`. A contact is a button, one swipe, or a drag.
  A hold sends button-down after 350 ms of steady pressure and button-up on lift.
  A stationary tap sends both edges on lift. A one-way flick lasting up to 300 ms
  sends one swipe after 40 ms clear. Slow passes and reversals stream position. Lift to start another gesture.
  Tap **Close** at
  the top of the screen to return the controls to the system.
  The [Capacitive Touch Test app](../components/muse_apps/sdk/examples/capacitive_touch_test.c)
  shows a dot that follows the estimated position and displays the latest event.
  VoCat reads both pads on one scan. Presses and position follow the raw
  count's rise above its per-pad hardware benchmark. At boot, 32 consecutive
  quiet paired scans verify benchmark stability and estimate noise. Keep both
  pads clear at startup. The first weak rise freezes the idle baseline. A
  contact the hardware benchmark absorbs for 15 s ends, and its level becomes
  the baseline. Raw rise
  above that baseline, after subtracting boot noise, is divided by each pad's
  gain. The shared policy uses 12.5% of gain to freeze, 25% for contact,
  and 50% for a button. A pad needs 60% of the combined signal to dominate.
  Movement needs a rising opposite pad and a 15-point shift. A flick needs
  a change of dominance and at least 25 points of travel.
  Board gains, controller thresholds, charge cycles (2000), and measurement
  interval (5000 µs) are in `vocat_touch_profile.h`. The observed two-pad
  rate was about 46 Hz. App publication is independently rate-limited.
  Enable `MUSE_VOCAT_TOUCH_TRACE` in a diagnostic build
  to log sequence, microseconds, raw A/B, smoothed A/B, benchmark A/B,
  gesture state, estimated position (0–10000), and an emitted-event bitmask
  (bits follow the event order above), and calibration-ready flag for scan replay.
  Diagnostics also log periodic scan intervals and sequence gaps. From `esp32/`
  run `python3 tools/muse/replay_vocat_touch.py scans.csv > comparison.csv`
  to compare recorded events with this firmware on a host with a C compiler.
- **Wake word.** The wake-word build uses the existing “Hey Muse” overlay.
  Check both microphone levels before testing recognition and idle power.

## Controls

- In the Muse app, select `MuseGadget-XXXXXX` and enter any displayed pairing
  code. When the confirmation prompt appears, tap **Confirm** on the device.
- Hold the on-screen microphone to record and release it to send. On VoCat,
  hold the front pad for push-to-talk when no app owns `capacitive_touch`.
  A front-pad press also wakes the screen.
  Swipe front to back to raise volume one step, or back to front to lower it.
  A swipe changes volume only while the screen is on and no pairing, update
  or passcode prompt is up.
- On EchoEar, a build with native Wi-Fi realtime voice
  (`CONFIG_MUSE_REALTIME_VOICE=y`) uses the on-screen microphone to start a
  hands-free call. Tap it once when the board is awake and the session is
  ready, then tap it again to hang up.
- Open Settings on the touchscreen. Use the physical bottom button to shut
  down. Both profiles omit software power-off.
- On VoCat, the recessed BOOT key is for recovery. Builds with
  `CONFIG_MUSE_BOOTGUARD` also use it to enter and leave SAFE mode.

## Recovery preparation

The USB ID is shared by both boards and other Espressif devices. Identify the
hardware and its serial port before flashing. Use the board aliases in
[Build](#build) for port selection and avatar setup. If several USB boards
are connected, supply the intended port explicitly.

Keep a verified 16 MB original flash backup outside Git. The first command
enters the ROM loader and resets the device. Replace `PORT` with your port,
and choose a backup file name that identifies your exact unit.

```sh
BK=~/.local/share/muse-gadgets/backups && install -d -m 700 "$BK"   # flash backups: 0600 in a 0700 directory
(umask 077; python -m esptool --chip esp32s3 -p PORT --after no-reset read-flash 0 0x1000000 "$BK/echoear-original.bin")
python -m esptool --chip esp32s3 -p PORT --before no-reset --after no-reset verify-flash 0 "$BK/echoear-original.bin"
```

Keep the device in the loader between reading and verifying. Booting the app
can change saved settings and invalidate the comparison. The backup contains
private device state, so keep it and its checksums outside the repository.
Restore the full backup at offset zero to recover the original flash layout.

After verifying the backup, run the flash command for your board from `esp32/`.
The helper writes and verifies the generated firmware regions.

**OSTB EchoEar-2ST**

```sh
tools/muse/board.sh flash ostb-echoear-2st PORT
```

**Espressif ESP-VoCat v1.2**

```sh
tools/muse/board.sh flash esp-vocat-1.2 PORT
```

## Validation

### EchoEar-2ST validation

The original port was tested on the measured unit. Pairing confirmation,
touch alignment, recording, playback, touch wake, and reconnect all worked.
Home-network tunneling, image delivery and OTA still need hardware checks.

The original ESP-IDF v6.0.1 EchoEar binary was `0x211000` bytes in a
`0x400000`-byte slot, with about 48% free. The EchoEar, AIPI and default C5
builds passed, the EchoEar overlay settings applied, and 223 host tests passed
without skips. The UI simulator built with warnings treated as errors and
passed its headless CTest. Host input tests cover packet bounds, rapid taps,
lost touch and pairing confirmation without recording.

### VoCat v1.2 validation

The front and rear pads and orientation stream have been exercised on a VoCat.
A touchscreen push-to-talk test recorded and sent a voice note and played the
reply before the 20 ms transfer timeout was added. Remaining hardware checks
include fault recovery during touch, cold boot on battery, the touchscreen
Close control, pairing confirmation, charge indication, and capture on each
microphone individually.

### VoCat hardware follow-up

- **microSD.** The BSP uses one-bit SDMMC with CLK/CMD/D0 on GPIO16/38/17.
  Keep the shared active-low GPIO9 supply on across mount and unmount. The slot
  has no card-detect GPIO, so mount and polling behavior must handle insertion
  and removal.
- **Audio.** The shared stereo path mixes MIC1 and MIC2. Verify channel order
  and both levels before tuning. Muse has optional software echo cancellation
  for open-mic sessions with a configurable playback delay. Using the analog
  playback reference on ES7210 MIC3 requires a separate multi-slot capture and
  reference path.

## Board references

- OSTB EchoEar-2ST [product page](https://docs.yishierniao.cn/details/ai/echoear-2st/product.html)
  and [user guide](https://docs.yishierniao.cn/details/ai/echoear-2st/user_guide.html).
- ESP-VoCat v1.2 [user guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp-vocat/user_guide_v1.2.html)
  and [schematic](https://dl.espressif.com/AE/esp-dev-kits/ESP-VoCat_SCH_V1_2.pdf).
