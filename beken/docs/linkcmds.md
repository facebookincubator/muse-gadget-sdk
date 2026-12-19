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

# AI Toy (AIT1) Home Link commands

`components/mg_linkcmds` gives the toy what the ESP32 SDK's Home Link does on
the network, as Muse Gadget commands in the gadget's command table
(`mg_bk_cmd_register`, docs/camera.md "Adding a command"). They run over
Bluetooth and over the toy's Wi-Fi VM session alike (docs/wifi.md). Names,
parameters, result shapes and limits follow the ESP32 Home Link
(`xplat/ble_commands` and the ESP32's `net_discovery.c`, which the toy builds
from where they are, and the ESP32's `image_fetch.c`, `session_image.c`); where
the toy differs, this file says how.

| Command | Timeout | What it does |
|---|---|---|
| `ble.state` | 30 s | the central role, advertising (name, address, interval), Muse's connections, the phone's link, `max_connections` |
| `ble.power` | 30 s | the central role on or off; off closes Muse's connections, and the phone's link and advertising stay |
| `ble.advertise` | 30 s | `interval_ms` 20-10240 sets the advertising interval; `enabled:false` is refused |
| `ble.scan` | 40 s | the devices around, strongest first (100-30000 ms, limit 1-40) |
| `ble.connect` | 45 s | up to 3 connections of Muse's, beside the phone's link |
| `ble.disconnect` | 30 s | closes one of them |
| `ble.discover` | 45 s | services and characteristics (UUID, value handle, properties) |
| `ble.read` | 45 s | by handle, or UUID (and service): hex, and text when printable |
| `ble.write` | 45 s | by handle or UUID; hex or text; with or without response |
| `ble.subscribe` | 75 s | notifications or indications for `duration_ms` (100-60000), `keep` to stay subscribed |
| `device.discover` | 90 s | ARP sweep, mDNS/DNS-SD, SSDP, WS-Discovery, SNMP, NetBIOS and vendor discovery over the toy's Wi-Fi |
| `display.draw_url` | 60 s | an image from an HTTPS URL on the eyes, until dismissed |
| `display.show_image` | 90 s | a JPEG from Muse's files on the eyes for `duration_ms` (1000-60000; 0 until dismissed) |
| `display.show_animation` | 30 s | the picture goes; the toy's own eyes come back |
| `voice.configure` | 30 s | speaker volume 0-100 (stored, reported to the app, shown); without `volume`, reports it |

`device.discover` needs `CONFIG_MG_HOME_TUNNEL` (`projects/aitoy/ap/Kconfig.projbuild`,
on by default as the ESP32's `HOMEHUB_TUNNEL` is). `ble.*` need
`CONFIG_MG_BLE_COMMANDS` and are bench-only (`tools/build.sh --bench`,
`overlay-bench.config`, which sets `CONFIG_MG_AUTOMATION`): the vendor's
prebuilt Bluetooth host archive (`libbluetooth_host_dm_dual_ap.a`) mishandles
malformed replies from a connected device (trusting length fields before
checking them, and a device lookup can write past its table), so a release
build refuses `CONFIG_MG_BLE_COMMANDS=y` until `tools/sdk_pins.sh` moves to a
corrected archive. Built without either, its commands aren't registered and its
console words say so.

## BLE central

The gadget's link to the phone is its main path: nothing here may drop it.

- The AP runs the Armino BLE host as GAP central and GATT client beside the
  phone's peripheral link. Muse may hold up to 3 connections, fewer when the
  controller has less room beside the phone (`max_connections`).
- ble.* and voice.configure queue (4 deep, as the ESP32) onto one task; a full
  queue answers "busy". A call whose time runs out (the invoke's own
  `timeout_ms`, else the command's) while it waits isn't run at all, nor is
  one of Muse's or a Nordic UART line's (a `cmd` call or a `blec` word) whose
  gadget changed owner meanwhile (a re-setup, a Forget, an unpair); a running
  one starts no further step on a device (a connect, pairing, a write or its
  next piece, a subscription) once its time is up or its owner changed, and a
  long write's prepared pieces are then cancelled, never executed. A wired
  console's job runs on.
- The glue shares its GAP and GATT callbacks with the central: an event on
  another connection than the phone's never touches the phone's state.
- Scans and connection attempts use the lowest duty that fits: less while a
  voice turn streams or the phone is connected. Connections ask 30-50 ms,
  latency 0, 5 s supervision, leaving room for the phone's link and audio.
- Reads return at most MTU-1 bytes (the SDK has no read-blob); long writes use
  prepare and execute. Pairing (`secure`) bonds for this boot only.
- `ble.scan` names are what a nearby device advertises, kept as printable
  ASCII and whole UTF-8 characters: control characters (C0 and C1), the
  invisible and bidi format characters (zero widths and joiners, direction
  marks, embeddings, overrides and isolates, line and paragraph separators,
  the BOM, soft hyphens, tags) and a character cut short are dropped.
- `ble.power` off turns off the central role only (the ESP32 powers the radio
  down, which here would cut the phone). The BK7258 has no Wi-Fi/BLE
  coexistence switch: `ble.state` reports `"wifi_first": false`.
- `ble.advertise` can't stop advertising: it is how the Muse app finds the
  toy. A new interval lasts until the next restart.
- Muse's connections close once neither a phone that passed the token proof
  nor the Wi-Fi VM session has been there for 30 s (a central that hasn't
  passed it doesn't count; on a bench build any central does), and at once
  when the gadget's owner changes (a re-setup, a Forget, an unpair); either
  waits for the command running.

## device.discover

The ESP32's `net_discovery.c` itself, built in place over the toy's lwIP
(`cmake/mg_paths.cmake`; `lc_net_bk.c` gives it the station's netif), so its
sources, probes, caps and result shape are the ESP32's: an ARP sweep of up to 1024 hosts around the toy's address, mDNS
for 10 service types, SSDP, WS-Discovery, SNMP sysDescr, NetBIOS node status
and `vendor` (the read-only discovery packets of Kasa, TP-Link, Govee, miIO,
WiZ, LIFX, Yeelight and CS2 devices, and the broadcasts Tuya and Bambu devices
send), within a 256 KB budget; `sources` picks some of them. ARP observations
carry the ESP32's host hints (`maker`, `silent`, `mac_batch`).
`esp32/docs/home-link-network.md` describes the vendor source and the hints.
A source whose query couldn't be sent, or whose socket couldn't be opened or
its port taken, reports itself truncated or failed, and the run isn't
`complete`. While it listens
the vendor source holds UDP 4002, 6666, 6667, 7000 and 2021. One discovery at
a time, on its own task. Without Wi-Fi it answers the ESP32's
`{"ok":false,"error":{"code":"no_network","message":"WiFi not connected"}}`.

## Pictures on the eyes

The eyes are two round 160x160 panels side by side. A picture stands in for
the resting eyes (`aitoy_ui_set_face_source`): the status line and the mic dot
draw over it, and a voice turn shows the drawn eyes meanwhile.

- **Where it goes.** A picture at least 1.5 times as wide as it is tall spans
  both eyes as one 320x160 screen, its left half on the left eye. Anything
  else is fit into 160x160 and shown on both eyes. It keeps its shape on
  black, centered, or from `row` down.
- **JPEG**, baseline or progressive (up to 64 scans, and 16 passes over its
  blocks in all), any sampling, gray or color, restart intervals (one whose
  data ends early leaves the rest of its blocks as they are), decoded as it
  streams in and never held whole, by the toy's own decoder
  (`core/lc_jpeg.c`): at full size, or shrunk 1/2, 1/4 or 1/8 while decoding
  (a scaled IDCT: of each 8x8 block it keeps that many of the lowest
  frequencies), the most that still leaves the eyes' pixels. Memory follows
  the picture's blocks and the size shown, not the file: a 3000x2000
  progressive photo decodes in about 0.6 MB. The budget is the free PSRAM less
  1 MB for the rest of the toy, and every allocation of the decode counts
  against it; the decoder goes a scale smaller until it fits, and takes all its
  memory at the frame header, so a shortage never strikes halfway. A picture
  that doesn't fit even at 1/8 is refused (`out_of_memory`). Arithmetic-coded, 12-bit, lossless and CMYK JPEGs are refused with
  that reason.
- **Raw RGB565**, high byte first: exactly 51200 bytes is 160x160 on both
  eyes; otherwise whole rows 320 pixels wide (640 bytes each) from `row`, 160
  rows at most.
- Decoded aside and shown only once whole: a failed download leaves the eyes
  as they were. The picture goes at `display.show_animation`, a talk turn,
  the end of `duration_ms`, the next picture, or a change of the gadget's
  owner (a re-setup, a Forget, an unpair). `display.show_animation`, a talk
  turn, `dsp clear` or a change of owner also dismiss a picture still
  downloading: its download and its decode stop within half a second,
  whatever they wait for, and it is never shown; its call answers that it was cancelled. A
  call's picture has, in all, what the invoke has left of its time when it
  starts (its own `timeout_ms`, else the command's): the download, the decode
  and putting it up end by then, and a picture whose call ran out is never
  shown. A storage animation (`eyes.play`) that won't stop in time leaves the eyes to
  it, and the call answers busy. Stopping the animation and putting the
  picture up are one step, so no `eyes.play` starts in between, and a picture
  that goes clears only its own face, never an animation started since. One
  picture job at a time, whether Muse or the console starts it.

**display.draw_url** (result `{format,width,height,scale,bytes,ms,eyes}`):
HTTPS over the toy's own Wi-Fi, TLS 1.2 with SNI, 10 s per read, 55 s in all
(each name lookup, the connect, the handshake, the request and the decode
included; less when the invoke's `timeout_ms` leaves less), at most 3
redirects and
never to another scheme; plain `http://` only in automation builds
(`CONFIG_MG_AUTOMATION`). A URL or redirect whose path or query holds a control
character, a space or DEL is refused. The log and `dsp?` show a URL without
its user info, query or fragment, which may carry an access token. The server's chain is verified by
Mbed TLS, its top against the toy's roots (`components/mg_wifi/mg_wifi_ca.c`,
docs/wifi.md "TLS roots"), one root parsed at a time. The User-Agent is
`MuseGadget-AIT1/<version> (+https://github.com/facebookincubator/muse-gadget-sdk)`.
An error page's first paragraph comes back with its HTTP status, as printable
ASCII, in the call's answer only: the log and `dsp?` show the status (a page
may echo what its URL carried). One more try
when the connection let it down (dropped, timed out, refused, HTTP 5xx) and
time is left.

**display.show_image** (result
`{shown_for_ms,width,height,scale,bytes,download_ms,eyes}`): the file comes
from Muse's VM, `GET /fs/raw/<path>` over the gadget's session, in Range
requests of the command path's response size.

**display.draw_file** is built but registered only with `-DLC_DRAW_FILE=1`:
like the ESP32 when it has `display.show_image`, the toy offers only one way
to show a file.

## voice.configure

`volume` 0-100 is stored, reported to the app (`speaker_volume`, as the volume
keys do) and shown ("Volume N"). The result is `{"volume":N}` in the payload.
Only for the owner the call came from: one whose owner changed while it waited
in the queue or ran writes nothing and answers `owner_changed`, whatever it
asked (the level already set, or none), the check, the read and the write in
one hold of the owner lock.

## Not ported

- **face.set** and **device.guide**: on the ESP32 they set a watch face and
  hold its recipe; the toy's face is its two eyes, which the UI already
  drives.

## Console words

On the wired consoles and the Nordic UART line console. In a release build
the Nordic UART takes them only from a central that passed this connection's
token proof: before it, it takes only `mg`, `ota?` and `wifi?` and answers
anything else `@? <word>: proof required`. A Nordic UART line's `blec` and
`dsp url|file` go only for the owner it came under: once the gadget's owner
changed since, they answer `@<word>: the gadget's owner changed since this
line came: refused`, and a picture or BLE job already started ends with that
owner, as Muse's do.

| Word | Answer |
|---|---|
| `lc?` | one line each: registration, `ble`, `net`, `dsp`, volume |
| `ble?` | the central: connections, scans, advertising, the phone's link |
| `blec scan [ms] [name]` | the devices around, strongest first |
| `blec name <address>` | connects, reads its GAP Device Name, disconnects |
| `disc?` | the network and the last discovery |
| `dsp?` | what's shown, the last picture's result, memory and stack |
| `dsp url <url> [row]` | as `display.draw_url`, without Muse |
| `dsp file <path> [ms]` | as `display.show_image` (needs the gadget's session) |
| `dsp clear` | the picture goes |

## Check it

```sh
components/mg_linkcmds/host/run.sh
```

It needs a C compiler, cJSON and Mbed TLS (`tools/host_deps.sh`). It checks
ble.* over a fake central, voice.configure's volume across an owner change,
the HTTP client, the pictures (the JPEGs in
`host/fixtures`: the scale each decodes at and in how much memory, every scale
against the full decode, the full decode against ffmpeg's when ffmpeg is
installed, truncated and failing streams, the cap on scans, raw RGB565), and
the certificate check: the toy's roots, and with openssl whole chains under a
test root (a forged leaf under a genuine intermediate, a cross-signature from
a root it lacks). Real handshakes are the board's check below. With an ARM
toolchain on `PATH` it also checks that no function of the decoder has a stack
frame over 2 KB as the board compiles it, and says when it skipped that.
device.discover is the ESP32's `net_discovery.c`, which the ESP32 host tests
check (`esp32/tests/test_link_discovery.py`).

On the board: `dsp url https://upload.wikimedia.org/wikipedia/commons/thumb/a/a9/Example.jpg/330px-Example.jpg`
shows the picture (`dsp?`: `shown 1`), `ble?` lists the central's state, and
`cmd device.discover` (docs/camera.md) answers with the devices on the LAN
(over the Nordic UART, a release build runs `cmd` only for a central that
passed the token proof on a set-up gadget).

## Known limits

- PNG isn't taken (as on the ESP32, `display.draw_url` takes JPEG and raw
  RGB565).
- The station is IPv4 only: an IPv6 literal URL is refused.
- `display.draw_url` doesn't check a certificate's validity dates: the SDK's
  Mbed TLS is built without `MBEDTLS_HAVE_TIME_DATE`, as the ESP32's is.
- Muse's BLE connections and their bonds don't outlast a restart.
