# OLIGHKER-ESP32-AIO-01-EPD420-4C-MUSE

Display-only firmware for ESP32-WROOM-32E-N4, with 4 MiB flash and no PSRAM.
DEPG0420RYF668F38 panel with a JD79668 controller, 400 × 300 pixels,
black/white/yellow/red, and active-low BUSY. This profile uses the documented
full-refresh mode. [OLIGHKER hardware wiki](https://olighker.com/wiki/4.2_inch_E-Paper_4c_Display)
and [panel datasheet](https://olighker.com/w/images/b/b7/DEPG0420RYF668F38-V2.0.pdf).

| Function | ESP32 GPIO |
| --- | --- |
| Display BUSY / RST / DC / CS | 26 / 17 / 25 / 27 |
| SPI3 SCK / MOSI | 18 / 23 |
| TF CS / MISO | 5 / 19 |
| BOOT / UP / DOWN / MODE | 0 / 14 / 33 / 32 |
| User LED | 2, active high, off on boot |

TF and the panel share SPI3. Insert a FAT32 card before powering on
so the firmware can initialize it before the first display transfer. BOOT
handles pairing. On Today, UP/DOWN cycle through dashboard pages and MODE opens TF files if mounted.

The status screen uses the Muse mascot and shows startup, setup, pairing and
connection status. A successfully mounted card adds a "TF ready - MODE: files" line.
A full panel refresh can take about 20 seconds. After an image is shown, use
`display.show_animation` to restore the status page.

From `esp32/` using ESP-IDF 6.0.3:

```sh
tools/board.sh olighker-esp32-aio-01-epd420-4c-muse build
idf.py -B build-olighker-esp32-aio-01-epd420-4c-muse merge-bin -o OLIGHKER-ESP32-AIO-01-EPD420-4C-MUSE.bin
```

On existing boards, write the updated partition table at `0x10000` and the
standalone app at `0x20000` without an entire flash erase. The NVS, PHY and app
offsets are unchanged. Only the end of the app slot gives way to the
128 KiB `epd_home` snapshot partition. The combined image starts at `0x0` for
initial installation.
Use UART0 at 115200 for logs and initial SDK-token setup. The 4 MiB layout
uses a single app slot. Test the four pure colors, then push a 400 × 300 RGB
baseline JPEG with `display.show_photo`. Verify another image replaces it, and
verify that `display.show_animation` restores the status card. A complete
refresh takes about 20 seconds at room temperature. For Chinese or English text, tables, calendar, time and weather, Muse sends plain
text or structured list rows. The board draws glyphs and rules in solid ink.
The panel refreshes only after decoding completes, so a failed download or
invalid image leaves the previous display visible.

## Today dashboard

After setup Today opens by default, even before the first snapshot. Ask Muse to update it. The 2x2 overview summarizes weather,
agenda, tasks and mail. UP/DOWN cycle through Today and the section pages.
The footer shows the last changed snapshot time and page count.

A normal forecast updates only the Weather tile. While Today is showing, a remote photo, forecast, list or text may replace
it only with preview=true. Use previews for explicit requests to open a
separate view. UP or DOWN brings back Today. Clock-only requests to
display.show_text with HH:MM and an optional date draw a full-size clock.

The board saves one bounded dashboard in NVS after a successful refresh.
It can reopen the dashboard after a restart without Wi-Fi once setup is
complete. Repeating an unchanged snapshot when the overview is visible
skips panel refresh and flash writes. Unpairing or setup reset erases it.

From Today, short MODE opens the TF directory if a card is mounted. Hold
MODE to open a TF photo. In the directory, UP/DOWN turn pages and short
MODE returns to Today or the cached view.
Multi-page text, lists and forecasts can be browsed locally with UP/DOWN.
Short MODE returns to Today.

## Muse lists and LED

Ask Muse for the local forecast to draw up to seven days with native weather
icons, a clock when supplied, temperatures, and rain probability.
Mail lists, schedules, and tasks accept up to eight heading/detail pairs and show five per page.
Two-column tables add solid rules. Email bodies wrap and paginate.
Muse supplies information from the sources you have authorized.

Ask Muse to turn on or turn off LED. Pairing and connectivity are shown on
the e-paper status card.

## TF photos and repeated updates

Ask Muse to show what is on the TF card with `display.list_tf`. The
screen shows ten folder or file names per page, including non-image files.
Indentation indicates folder depth and `[D]` identifies folders. Press
UP/DOWN or ask Muse for another page. Long names are shortened on the screen.

Say "show a photo from the TF card" or hold MODE to find the first readable
baseline RGB JPEG, including photos in nested folders such as `DCIM`.
For a specific photo, `display.draw_tf` accepts a relative path. Photos up to
16 MiB are read in blocks and resized to the panel. PNG, HEIC, PDF and other
formats appear in the tree as filenames. The scan is bounded by time, path
length and nesting depth. The firmware opens files for reading and never
formats the card. Power off before removing or changing it.

Images stream through fixed-size bands. The app does not keep growing image history. With a TF card installed, it
captures the last successfully shown workspace/URL page in a rotating,
fixed-size flash cache. A failed download does not publish a snapshot, and
TF photos never write one. Snapshots are used only in the current boot. It finishes one image before starting another and releases
download or TF-file resources before the panel refresh. A failed or oversized
image leaves the prior page visible. Reuse a dedicated output file in the Muse
workspace if sending many generated images. Direct HTTPS can require more
working memory than the board has when online. Prefer `display.show_photo`
over the existing Muse connection for those images.

## Photo player

Short-press MODE on Today to open the TF file tree. In the tree UP/DOWN turn pages. Hold MODE
to open a photo. In the photo view, UP/DOWN show the previous/next readable
JPEG, wrapping at the ends. Hold MODE again to stop playback and restore the
last non-TF page or the Muse status screen. With an earlier partition layout
or a failed snapshot write, exit returns to the status screen.

Ask Muse to start a TF slideshow, optionally with a dwell time (default 30 s).
The timer is on the hardware. Dwell starts after each full refresh. Stopping
the timer leaves the current photo visible. A new workspace image takes over
the screen and stops playback. A request explicitly about the TF card uses
the local photo player; chat attachments and generated pages use the workspace.

## Low-memory workspace images

Convert photos or composed 400 × 300 pages with
`python tools/olighker_epd4.py image.png display.epd4` (Pillow), put the result
in the Muse workspace, and call `display.show_photo`. E4P1 files
contain a four-byte magic, 30,000 bytes of native 2-bit pixels and a
little-endian CRC32. The device checks the full frame before refresh.
The palette uses estimated panel ink colors and can be regenerated after
measuring a production panel. TF and legacy JPEG use the same board palette.
