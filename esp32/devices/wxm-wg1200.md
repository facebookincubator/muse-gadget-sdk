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

# WeatherXM WG1200

![WeatherXM WG1200 running Muse Gadget](images/wxm-wg1200.jpg)

The **WeatherXM WG1200** is the indoor console of the WeatherXM D1 Wi-Fi
Weather Station: a desktop unit with a 4.0-inch 480×480 touchscreen that receives an outdoor
weather-station sensor array over sub-GHz LoRa and sends its readings out over
Wi-Fi. It also carries an indoor barometer and a passive buzzer.

This profile runs Muse's full LVGL avatar UI, touch settings, BLE setup, Wi-Fi
and the home-network tunnel on the WG1200, alongside indoor barometric pressure
(`BMP390`) and outdoor LoRa reception (`SX1262` for `WS1001` and `WS1300`
arrays). Muse reads the outdoor array's temperature, humidity, wind, rain, UV
and solar readings with `sensors.read`, draws `480×480` cards on the console,
and raises buzzer alerts with `wg1200.notify`. It installs with a
non-destructive dual-boot into `ota_1`: the stock WeatherXM firmware and the
station's identity stay on the unit. From Muse, the screen, a 10-second hold of
the top button or the `>boot.weatherxm` serial command boots WeatherXM; over
USB, `tools/wg1200_dualboot.sh boot-weatherxm` and `boot-muse` switch either
way.

Retail WG1200 units boot only images signed with WeatherXM's key, not the
build's `muse-gadget.bin`, which is signed with the SDK's development key. Use
an unfused development unit, or one fused with your own key (see
[Signing and updates](#signing-and-updates)).

- [WeatherXM WG1200 firmware repository](https://github.com/WeatherXM/wg1200-firmware)

## Hardware overview

WG1200 v1.1 PCB:

| Component | Specification |
|---|---|
| **Module** | `ESP32-S3-WROOM-1-N16R8` (ESP32-S3, 2.4 GHz Wi-Fi, BLE) |
| **Memory** | **16 MB QSPI flash** (bootloader expects the partition table at **`0xC000`**), **8 MB octal PSRAM** |
| **Display** | 4.0-inch 480×480 RGB565 LCD (`ST7701S`, 9-bit SPI init), 12 MHz PCLK with 10-line internal DMA bounce buffers (`480×10`) |
| **Touch** | **FT6336U** (`0x48` GX / `0x38` DX, `TP_INT=IO0_6`, `TP_RST=IO0_7`) |
| **Sub-GHz radio** | **Semtech SX1262** on `SPI3_HOST` (`SCLK=41`, `MOSI=48`, `MISO=47`, shared with `ST7701S` 9-bit SPI init pins released after panel init; `NSS=IO0_0`, `RST=IO0_1`, `BUSY=IO0_2`, `DIO1=IO0_3`), receiving outdoor `WS1001` / `WS1300` sensor arrays (`EU868`, `US915`, `AS923`) |
| **Indoor barometer** | **Bosch BMP390** (`0x77`) on `I2C0` (`GPIO39` SDA, `GPIO40` SCL), power-gated and I2C-isolated via `PCA9535 IO1_2` |
| **IO expander** | **`PCA9535PW`** (pin map below) |
| **Audio** | Passive SMD buzzer driven via **`PCA9535 IO1_5`** (square wave over I2C); no speaker or microphone |
| **Buttons** | **`GPIO10`** BOOT, **`GPIO38`** active-low top user button |
| **USB** | Internal USB 2.0 hub exposing **both** native ESP32-S3 USB Serial/JTAG (`303a:1001`) and CH340 UART0 (`1a86:7523`) |
| **Power** | Wall-powered over USB-C; no battery or fuel gauge |
| **Storage** | MicroSD slot (`PCA9535 IO1_3`/`IO1_4`), unused |
| **Secondary MCU** | None (no RP2040) |
| **Boot security** | Retail WG1200 bootloaders enforce **RSA-3072 Secure Boot V2** app verification |

### `PCA9535PW` (`0x20` / `0x39`) pin map

| Line | Net | Direction | Role |
|---|---|---|---|
| `IO0_0` | `LORA_NSS` | Output | SX1262 SPI chip select (active low) |
| `IO0_1` | `LORA_RST` | Output | SX1262 reset (active low) |
| `IO0_2` | `LORA_BUSY` | Input | SX1262 busy |
| `IO0_3` | `LORA_DIO1` | Input | SX1262 interrupt (`DIO1`) |
| `IO0_4` | `LCD_CS` | Output | ST7701S 9-bit SPI chip select (active low) |
| `IO0_5` | `LCD_REST` | Output | ST7701S reset (active low) |
| `IO0_6` | `TP_INT` | Input | FT6336U touch interrupt (active low) |
| `IO0_7` | `TP_REST` | Output | FT6336U touch reset (active low) |
| `IO1_2` | `BMP_PWR_SW` | Output | Active-high power and I2C FET enable for `BMP390` (`0x77`) |
| `IO1_3` | `SD_CS` | Output | MicroSD chip select (held high / deselected) |
| `IO1_4` | `SD_DET` | Input | MicroSD card detect (unused) |
| `IO1_5` | `BUZZER` | Output | Drives `Q7` (`BC817W`) passive buzzer |

## Non-destructive dual-boot layout

Retail WG1200 units keep their factory X.509 certificate, station identity,
encrypted NVS credentials and stock WeatherXM firmware across the first
15.1 MB of flash. [`partitions_wg1200_dualboot.csv`](../partitions_wg1200_dualboot.csv)
preserves every stock partition at its exact offset, installs Muse into
`ota_1` (`0x820000`), and redirects all NVS calls in the Muse build (`--wrap=nvs_*`
in [`wxm_boot_mgr.c`](../components/muse/wxm_boot_mgr.c)) to an isolated 64 KB
`muse_nvs` partition at `0xF21000`:

| Partition | Offset | Size | Role |
|---|---|---|---|
| `bootloader` | `0x000000` | 48 KB | Stock WG1200 2nd-stage bootloader (**untouched**) |
| `partition-table` | `0x00C000` | 4 KB | Stock layout + `muse_nvs` appended at `0xF21000` |
| `esp_secure_cert` | `0x00D000` | 8 KB | Station X.509 identity (**untouched**) |
| `nvs` | `0x00F000` | 16 KB | Encrypted WeatherXM NVS (**untouched**) |
| `otadata` | `0x013000` | 8 KB | Boot selector (`ota_1` = Muse, `ota_0`/`factory` = WeatherXM) |
| `phy_init` | `0x015000` | 4 KB | RF calibration (**untouched**) |
| `factory` | `0x020000` | 4 MB | Stock WeatherXM factory firmware (**untouched**) |
| `ota_0` | `0x420000` | 4 MB | Stock WeatherXM OTA firmware (**untouched**) |
| `ota_1` | `0x820000` | 4 MB | **Muse Gadget firmware** |
| `nvs_key` | `0xC20000` | 4 KB | WeatherXM NVS encryption key (**untouched**) |
| `spiffs` | `0xC21000` | 3 MB | WeatherXM SPIFFS storage (**untouched**) |
| `muse_nvs` | `0xF21000` | 64 KB | **Muse isolated NVS** (Wi-Fi, pairing, SDK token, settings) |

Never run `idf.py flash` or `erase-flash` on a production WG1200: `idf.py flash`
targets `bootloader` (`0x0`) and `factory` (`0x20000`). Both
`tools/muse/board.sh flash wg1200` and `tools/wg1200_dualboot.sh install` write
only `0x00C000`, `0x013000` and `0x820000`, and Muse's over-the-air update is
off on this board (`CONFIG_HOMEHUB_OTA_ENABLED` is unavailable). Before the
first write, every `wg1200_dualboot.sh` command that writes reads the unit's
partition table at `0x00C000`, over the same esptool connection it then writes
with (`tools/wg1200_unit.py`), and stops unless it is the stock table above
(without `muse_nvs`) or the dual-boot one (`boot-muse`: only the dual-boot
one): other ESP32-S3 boards share the WG1200's USB IDs. `install` also checks
that the table it writes is the dual-boot one, and before esptool runs, that
the image it writes (signed, if signing) fits `ota_1`'s 4 MB and the table its
4 KB sector: either one longer would run into `nvs_key` or `esp_secure_cert`.
It reads the unit's boot selector and `ota_1`'s image header too: unless
`ota_1` already holds Muse, it may hold the stock firmware the unit runs, so
`install` writes nothing without a backup of this unit taken with `backup`
(below) that still matches it. With more than one board
attached that could be the WG1200, pass its port or USB serial number
(`tools/muse/board.sh flash wg1200 PORT`).

## Build and flash

### Signing and updates

- Retail WG1200 units enforce RSA-3072 Secure Boot V2 (eFuse) and boot only
  app images signed with WeatherXM's production key, which is not published.
  A build of this source, signed with any other key or unsigned, does not boot
  on them.
- WeatherXM distributes its own signed firmware.
- Unfused development units boot the build's `muse-gadget.bin`, which the build
  signs with the SDK's shared development key (`dev_signing_key.pem`). The app
  requires a signature block on itself at startup, so an unsigned image
  (`muse-gadget-unsigned.bin`) stops there.
- On a unit fused with your own key,
  `WXM_SIGNING_KEY=/path/to/key.pem tools/wg1200_dualboot.sh install` signs the
  image before writing it.
- Every `tools/wg1200_dualboot.sh` command that touches the unit (`backup`,
  `install`, `boot-weatherxm`, `boot-muse`) reads its partition table first, so
  it needs a unit whose ROM download mode still allows flash reads (Secure
  Download Mode does not).
- Muse's over-the-air update is off on this board: from `ota_1` the next
  update slot is `ota_0`.

### Building from source (ESP-IDF v6.0.3)

Activate ESP-IDF v6.0.3 and run commands from `esp32/`.

### 1. Back up critical partitions

Before the first install, save a backup of the low flash, certificates, NVS
and `ota_1` outside version control:

```sh
tools/wg1200_dualboot.sh backup
```

After checking the unit's partition table, this reads eight regions, one
`esptool read_flash` call each, into a new directory named for the UTC time
under `~/.local/share/muse-gadgets/wg1200-backups/`, readable by you alone
(override with `BACKUP_DIR`; it can't be inside the checkout). It never
replaces an earlier backup, and stops at the first read that fails, leaving
that directory with a `.partial` suffix: `low_flash_0x0_to_0x16000.bin`,
`partition-table.bin`, `esp_secure_cert.bin`, `nvs.bin`, `otadata.bin`,
`phy_init.bin`, `nvs_key.bin` and `ota_1.bin` (4 MB, so this read takes the
longest), with the chip's MAC address in `mac.txt` and every file's SHA-256 in
`SHA256SUMS`.

The backup holds everything `install` writes. When `ota_1` doesn't hold Muse,
`install` uses the newest backup made from this chip (its MAC address, saved
in `mac.txt`) whose files match `SHA256SUMS`, whose partition table and
`otadata` are the unit's now, and whose `ota_1.bin` has the same MD5 as the
unit's `ota_1`; with none, it writes nothing. A unit that updated since its
backup needs a new one; an `ota_1` without a valid app image header (erased
or torn by an install or update that stopped) needs none. `install` takes only a whole Muse
Gadget image built for the ESP32-S3 (its header, checksum, SHA-256 and the
signature block after them), writes
the table, then `ota_1`, then the boot selector, and fails rather than reconnect
if the unit drops off mid-write; a write that fails leaves the unit in download
mode, as esptool does. If it stops partway, run it again: after the
table, the same backup still counts; once `ota_1` holds no valid WeatherXM
image header, none is needed. If the unit runs WeatherXM from `ota_1` (its last update went there),
`install` says so: Muse replaces that image, and `boot-weatherxm` then boots
`ota_0` or `factory`.

The script has no restore command. To undo an install, write that backup's
`partition-table.bin`, `otadata.bin` and `ota_1.bin` back to `0x00C000`,
`0x013000` and `0x820000` with `esptool write_flash`, all three together: a
unit with only some of them written back can pass `install`'s backup check
with a selector that isn't the backup's. That leaves Muse's
`muse_nvs` (`0xF21000`, 64 KB: Wi-Fi, pairing, the SDK token) in flash; to
remove them, erase it on the WG1200's port with
`esptool -p PORT erase_region 0xF21000 0x10000` (on a unit with Secure Boot
enabled, esptool refuses the erase unless given `--force`). To restore one
partition, write its file to its offset from the same device's backup. Do not write
`low_flash_0x0_to_0x16000.bin` back routinely on a Secure Boot V2 unit — it
spans the signed bootloader and device identity partitions.

### 2. Build

Set your SDK token in `build-muse-wxm-wg1200/sdkconfig` (see
[`../AGENTS.md`](../AGENTS.md)) or leave it unset in the build and send it over
USB serial after flashing (`>sdk_token=mgst_…`):

```sh
tools/muse/board.sh build wg1200
```

> **Secure Boot V2 note:** Unfused development boards boot
> `build-muse-wxm-wg1200/muse-gadget.bin`, which the build signs with the
> development key. Retail units boot only WeatherXM-signed images (see
> [Signing and updates](#signing-and-updates)).

### 3. Install into `ota_1` and set SDK token

```sh
tools/muse/board.sh flash wg1200
```

While `ota_1` holds the stock firmware, this writes nothing without the backup
from step 1.

If you did not compile `CONFIG_GADGET_SDK_TOKEN` into the local build, send
your token over either USB serial port at 115200 baud:

```sh
printf '>sdk_token=mgst_YOUR_TOKEN\n' > PORT
```

The console replies `@sdk_token ok`, stores the token in `muse_nvs`, and
restarts ready for BLE pairing in the Muse app (**Allow community devices**, under
Settings > Devices > Developer mode).

### 4. Switching between Muse and WeatherXM

- **On screen:** open **Settings > WeatherXM** and tap `ota_0` or `factory`.
- **Top button:** hold the top button (`GPIO38`) for **10 seconds** to boot
  back into WeatherXM without erasing Muse's setup.
- **Over USB:**
  ```sh
  tools/wg1200_dualboot.sh boot-weatherxm
  tools/wg1200_dualboot.sh boot-muse
  ```
  `boot-muse` switches only when `ota_1` holds a whole Muse Gadget image, its
  signature block included (a write cut in its last sector leaves it part erased,
  and the app stops at startup without it). An image signed with two keys whose
  first block was written whole and second lost whole looks like a one-key
  image; a unit that trusts only the second key still refuses to boot it.

### Boot check in QEMU

`tools/qemu_wg1200_boot.py` boots a build in Espressif's ESP32-S3 QEMU
(`qemu-system-xtensa -M esp32s3 -m 8M`; install it with
`python $IDF_PATH/tools/idf_tools.py install qemu-xtensa`). It touches no
hardware. It composes the 16 MB flash as `wg1200_dualboot.sh install` leaves a
unit (the dual-boot table, otadata for `ota_1`, the app at `0x820000`). At
`0x0` it puts the build's own bootloader, where a unit keeps WeatherXM's Secure
Boot V2 bootloader. It keeps UART0's log and checks the boot stage by stage
(`rom`, `bootloader`, `app-loaded`, `app-start`, `app-main`, `muse-init`), with
no panic on the way:

```sh
tools/qemu_wg1200_boot.py --build-dir build-muse-wxm-wg1200 --until app-start

idf.py -B build-muse-wxm-wg1200-qemu -DIDF_TARGET=esp32s3 \
    -DSDKCONFIG=build-muse-wxm-wg1200-qemu/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-wxm-wg1200;devices/sdkconfig.muse-wxm-wg1200-qemu" \
    build
tools/qemu_wg1200_boot.py --build-dir build-muse-wxm-wg1200-qemu
```

The emulator does not run the hardware build past the app's start: built with
QIO flash reads and code run from PSRAM, the app cannot read its own image back
from flash there, so its startup does not find the image's signature. The
second build is the same source with
[`sdkconfig.muse-wxm-wg1200-qemu`](sdkconfig.muse-wxm-wg1200-qemu) (DIO flash,
code kept in flash); it boots into Muse, up to the board driver's look for the
PCA9535 I/O expander, which the emulated machine does not have. That build is
for the emulator only, not for a unit. Neither run is a test of the panel,
touch, LoRa or the radios. `--check-log LOG` checks a saved UART log without
QEMU. The tool accepts an app with no signature block, but refuses one with
part of a signature block, as `install` and `boot-muse` do.

## Controls and commands

- **Top button (`GPIO38`):** short press sleeps or wakes the screen; double
  press toggles BLE setup; hold **5 s and release** to reset Muse pairing and
  Wi-Fi; hold **10 s** to reboot into stock WeatherXM firmware.
- **Touchscreen:** tap **Confirm** to pair; tap to dismiss an image/alert card;
  swipe left from Muse's face to open **Settings** (`Weather`, `WeatherXM`,
  `Wi-Fi`, `Muse`, `Bluetooth`, `Sound`, `Sleep`); swipe down on Muse's face to
  request a `480×480` hourly forecast card scored against live station
  telemetry (its prompt is customizable over the USB console via
  `card.prompt=…`, not Bluetooth, until an unpair or reset, with fallback
  location `CONFIG_MUSE_WG1200_FORECAST_LOCATION` when no station GPS fix is
  cached; an unpair or reset also forgets the cached fix and the day's rain).
- **Gadget commands (`link.register`):**
  - `sensors.read`: indoor `barometric_pressure` (`hPa`) and
    `gateway_temperature` (`C`, console internal temperature)
    from `BMP390`, plus outdoor `WS1001`/`WS1300` LoRa telemetry
    (`outdoor_temperature`, `outdoor_humidity`, `wind_speed`, `wind_gust`,
    `wind_direction`, `rain_rate`, `rain_daily`, `rain_accumulated`,
    `uv_index`, `illuminance`, `solar_irradiance`, `station_battery`,
    `lora_rssi`, `lora_snr`, each with `age_s` or null when the station sent no
    value, and `lora_radio` metadata). Tap
    **LoRa Region** in **Settings > Weather** to cycle `EU868` / `US915` / `AS923`.
  - `display.draw_file` / `display.draw_url` / `display.show_animation`: draws
    `480×480` baseline JPEGs on the screen and wakes it if asleep. When
    combining weather data with LAN cameras over the Home Link tunnel
    (`CONFIG_HOMEHUB_TUNNEL=y`), crop/transcode on the VM to a `480×480`
    baseline JPEG first (ESP32 ROM `tjpgd` rejects progressive JPEGs).
  - `wg1200.notify`: shows a dismissible alert card overlay (`message`,
    optional `title`, `beep_ms` `0–1000`, `duration_s`) with an optional buzzer
    chime.

## Limits and hardware verification

- No microphone or speaker: replies are shown as captions on the `480×480`
  display, and audio alerts use the passive buzzer (`Settings > Sound` mutes
  it).
- Wall-powered over USB-C; there is no internal battery or fuel gauge, and the
  MicroSD slot (`PCA9535 IO1_3`/`IO1_4`) is unused.
- Checked on a retail WG1200 v1.1 unit, running a WeatherXM-signed build of
  this source, paired with an outdoor `WS1001` LoRa sensor array:
  - Cold boot and reboot in `ota_1`, 8 MB octal PSRAM, and both USB ports
    (`303a:1001` USB Serial/JTAG and `1a86:7523` CH340) answering `>status`.
  - Non-destructive switching from `ota_1` to `ota_0` via touchscreen, 10 s
    button hold and `>boot.weatherxm`, with stock WeatherXM station identity
    and NVS preserved.
  - BLE pairing, Wi-Fi, Home Link Noise control session, `device.guide`, and
    the `10.42.0.1` Home Link tunnel (`int=82K/62K dma=74K/62K psram=3491K`).
  - `BMP390` barometric pressure, `SX1262` `EU868` LoRa packet reception and
    GPS fix caching, passive buzzer chirps, `wg1200.notify` cards, and
    `480×480` baseline JPEG rendering via `display.draw_file` while awake and
    asleep.
