# ideaspark ESP32 1.14-inch ST7789

This profile targets the ideaspark ESP32 board with the integrated 1.14-inch
135x240 ST7789 IPS display, CH340 USB-UART bridge and USB Type-C connector.

## Display wiring

| Signal | GPIO |
|---|---:|
| MOSI | 23 |
| SCLK | 18 |
| CS | 15 |
| DC | 2 |
| RST | 4 |
| Backlight | 32 |
| BOOT button | 0 |

## Apply the display patch

The stock ideaspark backend is written for the 1.9-inch 170x320 panel. Apply
the included patch so the same backend also supports the 1.14-inch 135x240
panel:

```sh
git apply esp32/devices/ideaspark-114-display.patch
```

The patch keeps the 1.9-inch profile intact: 16 MB flash builds keep the
170x320 geometry, while 4 MB builds use 135x240.

## Build

```sh
cd esp32
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.ideaspark_114" build
```

## Flash and monitor

Replace `/dev/ttyUSB0` with your CH340 port (`COMx` on Windows):

```sh
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.ideaspark_114" \
  -p /dev/ttyUSB0 flash monitor
```

## Verify flash size

Before flashing, confirm the real flash size:

```sh
esptool.py --port /dev/ttyUSB0 flash_id
```

If the board reports 8 MB, change `CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y` and
`CONFIG_ESPTOOLPY_FLASHSIZE="4MB"` to `8MB` in
`esp32/devices/sdkconfig.ideaspark_114`.
