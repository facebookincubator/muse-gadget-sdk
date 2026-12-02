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
# OLIGHKER-ESP32-AIO-01-EPD420-4C-MUSE

Display-only firmware for ESP32-WROOM-32E-N4, with 4 MiB flash and no
PSRAM. The 400 × 300 DEPG0420RYF668F38 panel uses the JD79668 controller,
active-low BUSY, and black, white, red and yellow ink. The firmware uses
the panel's full-refresh mode.

[OLIGHKER panel wiki](https://olighker.com/wiki/4.2_inch_E-Paper_4c_Display) ·
[Panel datasheet](https://olighker.com/w/images/b/b7/DEPG0420RYF668F38-V2.0.pdf)

| Signal | ESP32 GPIO |
| --- | --- |
| Panel BUSY / RST / DC / CS | 26 / 17 / 25 / 27 |
| SPI3 SCK / MOSI | 18 / 23 |
| BOOT | 0 |
| TF CS, held inactive | 5 |

## Build and install

Use ESP-IDF v6.0.3. From `esp32/`:

```sh
tools/board.sh olighker-esp32-aio-01-epd420-4c-muse build
tools/board.sh olighker-esp32-aio-01-epd420-4c-muse flash-monitor PORT
```

The board also has an entry in the Web Flasher board picker. It uses a
USB-to-UART console at 115200 baud. To pair in Muse, look for
`MuseGadget-Disp-XXXXXX` and press BOOT when the screen prompts for
confirmation. The status screen shows startup, pairing and connection
state.

## Display an image

Use `display.draw_file` for a private workspace file or `display.draw_url`
for a hosted image. Send a baseline JPEG or RGB565 with the high byte
first. A screen-sized 400 × 300 file uses the least scaling and a
workspace file avoids a second TLS connection. Black, white, red and
yellow map directly to ink. Other colors use dithering. The panel shows
the image after a successful full refresh, and `display.show_animation`
restores the status screen.

Hardware smoke test: boot, pair, draw a 400 × 300 baseline JPEG, replace
it with a four-color RGB565 test chart, then restore the status screen.
The controller retains the last completed refresh without power.
