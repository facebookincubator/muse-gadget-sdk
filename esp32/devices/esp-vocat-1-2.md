<!-- Copyright (c) Meta Platforms, Inc. and affiliates. SPDX-License-Identifier: Apache-2.0 -->

# Espressif ESP-VoCat v1.2 (experimental)

Use the `esp-vocat-1.2` build alias for the original Espressif board marked v1.2 with
an ESP32-S3-WROOM-1-N16R16VA, 16 MB flash and 16 MB octal PSRAM. Native
USB Serial/JTAG uses the same 303A:1001 USB ID as other ESP32-S3 boards.
Check the silkscreen and identify the USB port before writing flash. Make
and verify a complete 16 MB backup of the factory flash first.

From `esp32/` with ESP-IDF v6.0.3 active:

```sh
tools/muse/board.sh build esp-vocat-1.2
```

The legacy alias `vocat-1.2` selects the same build. Choose the revision
from the mainboard silkscreen.

The build uses the shared 16 MB partition table and requires octal PSRAM.
Set your SDK token in `build-muse-esp-vocat-1-2/sdkconfig` before building
firmware for use with Muse. See [the ESP32 build instructions](../README.md).

Hold either head pad or the on-screen microphone to talk. Each pad has its
own press and release edges. Holding either pad keeps a pad-initiated
recording open. For pairing, tap the on-screen Confirm control or press BOOT.
The pads cannot confirm pairing or a software update. Use the physical power
button to shut down.

## Hardware comparison

| Area | Upstream OSTB EchoEar-2ST | Reference fork | Espressif v1.2 and this port |
| --- | --- | --- | --- |
| Flash / PSRAM | 16 MB / 8 MB octal measured | Detects v1.0 or v1.2 at runtime | 16 MB DIO flash / 16 MB octal PSRAM. Select v1.2 at build time to avoid driving the wrong pins. |
| QSPI panel and backlight | CLK 8, data 4/5/6/7, CS 3, reset 9 active low, backlight 41 | Same ST77916 panel data on its VoCat pin map | CLK 18, data 46/13/11/12, CS 14, DC 45, reset 47 active high, backlight 44. LCD/SD power 9 active low. Shares upstream's 360×360 panel sequence and LVGL display path at 40 MHz. The BSP uses 80 MHz. |
| I²C and touchscreen | SCL/SDA 11/12, touch at `0x15`, polled directly | SCL/SDA 1/2, touch at `0x15`, interrupt-gated register reads | SCL/SDA 1/2, GPIO10 active-low interrupt. Uses Espressif's CST816S driver and reads after the interrupt and until release. |
| Audio | ES8311/ES7210. I²S MCLK/BCLK/WS/DOUT/DIN 10/15/16/14/13, amp 18 | Same codecs, v1.2 powers codecs on GPIO48 | I²S 42/40/39/41/3, amp 15 active high, codec supply 48 active high. Shares duplex audio initialization and MIC1/MIC2 mixing. |
| Battery | Unverified and disabled | Reads BQ27220 voltage, current and charge percentage | BQ27220 at `0x55` on the shared bus. Uses the SDK's read-only gauge helper and reports unknown when readings are unavailable. USB host detection and charging current are the available external-power indicators. |
| Local input | On-screen microphone and Confirm | BOOT and both pads are multiplexed into one talk button | BOOT GPIO0 and two independently debounced pads on GPIO6/7. Pad events enter push-to-talk after key-only confirmation checks. |
| Optional hardware | SD and IMU unverified | SD, IMU, and AEC omitted | Espressif's BSP provides one-bit SDMMC. The schematic shows the BMI270 and analog echo reference. See follow-up below. |

The [shared EchoEar driver](../components/muse/boards/board_echoear.c) uses the
existing Espressif panel and codec components and the same panel register
sequence as the official BSP. Dedicated board code handles power enables,
interrupt-driven touchscreen reads, the battery gauge and pad/BOOT inputs
because those connections differ from the OSTB hardware. The full Espressif
BSP would take over I²C, audio, display and LVGL initialization already owned
by Muse.

The reference fork uses larger LVGL bands with a DMA staging buffer, parallel
software drawing, PSRAM instruction and read-only data placement, altered
Wi-Fi buffers and light-sleep tuning. The baseline keeps upstream EchoEar's
double-buffered ten-line DMA path and current shared memory and power
settings. Audio codec power stays on after startup. Measure DMA headroom,
display throughput and battery drain on the device before tuning these.

### Sources

[Espressif BSP](https://github.com/espressif/esp-bsp/tree/658b037c76e34661f87e3b9789edf15e367644eb/bsp/esp_vocat),
[v1.2 schematic](https://dl.espressif.com/AE/esp-dev-kits/ESP-VoCat_SCH_V1_2.pdf),
[v1.2 user guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp-vocat/user_guide_v1.2.html),
[fork hardware commit](https://github.com/ledienbien-ai/muse-gadget-sdk/commit/6c579d37047b81eef07b2506c94311e652ee9d1d),
[fork pad commit](https://github.com/ledienbien-ai/muse-gadget-sdk/commit/313e018d6a2c1cfa6f209d214c62683dc2aea5ef).

## Follow-up after hardware bring-up

- **microSD** uses one-bit SDMMC, with CLK/CMD/D0 on GPIO16/38/17. The
  active-low GPIO9 supply also powers the LCD. Keep it on across mount and
  unmount. The slot has no card-detect GPIO, so insertion and removal need
  to be handled through mount and polling behavior.
- **BMI270** can use the SDK's BMI270 driver used by the M5Stack StopWatch on the existing I²C
  bus at the schematic's `0x68` address. Verify startup behavior and axes
  relative to the display before enabling motion gestures.
- **Dual microphones and AEC.** The baseline configures ES7210 MIC1 and
  MIC2 as stereo and mixes them to mono for Muse. Verify channel order and
  both levels on hardware. Muse has optional software AEC for open-mic
  sessions with a configurable playback delay. Using the board's analog
  playback reference on ES7210 MIC3 would
  require a separate multi-slot capture configuration and reference routing.
- **Wake word.** Muse already provides the optional `MUSE_WAKEWORD=1`
  overlay. Validate its memory use, idle power and sensitivity on VoCat after
  the base mic and audio path are checked.

The port has no on-device validation yet. After backing up the factory
image, check PSRAM detection, a cold boot on USB and on battery, panel
reset and touch, both pad edges, BOOT and Confirm, battery readings and
charge indication, and playback and capture on both microphones.
