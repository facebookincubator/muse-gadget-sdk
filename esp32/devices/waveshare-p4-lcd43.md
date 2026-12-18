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

# Waveshare ESP32-P4-WIFI6-Touch-LCD-4.3 (experimental)

The P4 runs Muse on the 480×800 ST7701 panel over 2-lane MIPI-DSI, with GT911 touch, an ES8311 for the
speaker and an ES7210 for the two mics. The onboard ESP32-C6 provides Wi-Fi and BLE over ESP-Hosted SDIO,
wired as on the [3.5](waveshare-p4-lcd35.md). The console is UART0 on the CH343 USB bridge (`1a86:55d3`).

Pins come from Waveshare's schematic (PCB Rev1.2) and their
[examples](https://github.com/waveshareteam/ESP32-P4-WIFI6-Touch-LCD-4.3), whose `docs/HARDWARE.md`
checks the two against each other. The board file drives the panel, touch and codecs itself: Waveshare's
BSP pins LVGL 9.5.0 and `esp_lvgl_adapter` 0.8 or later, which the rest of Muse doesn't use.

**Status:** runs on a board with P4 silicon v3.2: the UI draws smoothly and takes touch, it pairs and stays
connected to Muse, and voice turns work from BOOT and from the screen's microphone. Wi-Fi and BLE need the
C6 on ESP-Hosted 2.12.13 (below).

## Buttons and power

The edge buttons are RESET, BOOT and POWER. BOOT (GPIO35) is push-to-talk, and so is the microphone on the
screen.

POWER switches the board's 5 V rail through its own latch. Nothing connects it to the P4, so the firmware
can't see a press or power the board off, and Settings has no Power off.

The LiPo connector (BAT) charges through an ETA6098. Its charge status goes only to test point TP1, and no
USB sense reaches the P4. The battery's voltage reaches GPIO20 through a 200K/100K divider, and Muse shows a
percentage estimated from it. Muse can't tell USB from battery on this board, so on USB the percentage
reads the charging cell (near 100%), with no charging mark. With no cell fitted, the charger holds the
battery line at a steady 4.2 V, so USB alone also reads 100%. Low battery shows a warning, but Muse can't
switch the board off.

## Build

Activate ESP-IDF **v6.0.3** with the `esp32p4` tools installed:

```sh
tools/muse/board.sh build p4lcd43
```

Or directly:

```sh
idf.py -B build-muse-waveshare-p4-lcd43 -DIDF_TARGET=esp32p4 -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-waveshare-p4-lcd43" build
```

The overlay targets P4 silicon v3.x and uses only the first 16 MB of the 32 MB flash. The silicon notes on
the [3.5's page](waveshare-p4-lcd35.md#build) apply here too.

## C6 coprocessor

As on the 3.5, the C6 needs an ESP-Hosted 2.12 slave with Wi-Fi and BLE over SDIO: see
[the 3.5's C6 notes](waveshare-p4-lcd35.md#c6-coprocessor) for the update. The C6's own UART and IO9 are on
header P1 (TX, RX, IO9, GND).

We updated a C6 that reported 0.0.0 this way, with the example's partition method: the 2.12.13 image goes
in `components/ota_partition/slave_fw_bin/`, the example is built with the same ESP-Hosted SDIO settings as
the overlay (slot 1, 4-bit, reset GPIO54) and `esp_hosted` pinned to 2.12.13, and the P4 sends the image on
its next boot. Flash Muse again afterwards; the example's app overwrites Muse's NVS partition, so erase it
(`esptool erase-region 0x11000 0xC000`) before the reflash.

## Still to check on hardware

- The battery voltage against a meter.
- Backlight enable on GPIO33 (through R32, which Waveshare's code doesn't drive).
