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

# Video streaming to a gadget: how it works and why

A phone streams H.264 (or VP8, below) to a gadget with a display; the
gadget decodes it and draws it. This is the design note for anyone changing that path: the phone
side (Muse Gadgets Test, for Android in `../android/musegadgetstest` and for iPhone in
`../ios/musegadgetstest`: the same app, class for class), the wire (the frame format and,
for Wi-Fi, the messages below) and the ESP32 side
(`../xplat/tinyh264`, `components/muse/muse_video.c` and its
transports). It says what each choice buys, how it was measured, and how to
check a change.

| Where | What |
|---|---|
| this file, Wi-Fi | the Wi-Fi protocol: discovery, messages, credits |
| `../android/musegadgetstest/README.md` | the Android app (Android Studio or Gradle), its extras and flow control |
| `../ios/musegadgetstest/README.md` | the iPhone app (Xcode), its launch arguments |
| `../xplat/tinyh264/README.md` | the decoder and its bit-exact optimizations |
| `../xplat/libvpx_vp8/README.md` | the VP8 decoder, the same |
| `../esp32/components/muse_vstream` | the receive ring and frame format every transport shares |
| `../esp32/components/muse/muse_video.c` | decode, pacing and drawing on the ESP32 |
| `../esp32/components/muse/muse_video_wifi.c` | the Wi-Fi transport (TCP and mDNS) |

## The pieces

```
phone: camera -> crop, scale, mask -> H.264 encoder -> frames --+
                                                                 | transport (Wi-Fi: TCP)
gadget: ring (muse_vstream) <- transport's receive task <--------+
        -> decode task (tinyh264, one band per core) -> two picture slots
        -> show task: YUV to RGB565, scaled, straight to the panel
```

The decoder and the drawing don't know what carried the frames. A
transport owns a ring (`muse_vstream_t`), writes what it receives into it,
and gives `muse_video` a `muse_video_transport_t`: how to report room
(credits) after each frame, ask for a keyframe, end a stream, and ask its
client to start or stop when the user opens or closes the view. Wi-Fi is
the transport here (`muse_video_wifi.c`); another adds its own ring and callbacks and calls `muse_video_begin()` the
same way. One stream plays at a time; a second transport asking while one
streams hears busy.

## The budget

- **The decoder has 20-30 ms a frame.** A software H.264 decoder on a
  240-320 MHz MCU, with the pictures in PSRAM. Over Wi-Fi this, not the
  link, sets the bitrate and the picture size: the link carries several
  times what the decoder can use.
- **Small pictures.** 240x240 on the round 466 px panels (Waveshare S3
  1.75C, M5Stack StopWatch) and 208x208 on the SenseCAP Watcher's 412,
  shown two times upscaled so the picture covers the circle (the 2x
  square's corners, hidden by the round mask, take the crop, so the picture fills
  the circle); up to 480x480 on the ESP-Mosaico (ESP32-S31, two cores at
  320 MHz). A client that sends 232 or 200 for the round boards (which leave
  black slivers on the flat edges) gets the picture's edge pixels extended
  into the sliver.

So the stream is H.264 constrained baseline (the only profile the small
decoders take), 24-30 fps, with every byte that doesn't reach the viewer's
eye removed before it is encoded, and every frame's worth of buffering
counted as latency.

## Frames

Every transport carries the same stream: frames, each an 8-byte header
then one access unit in Annex B form (start codes; SPS and PPS before every
keyframe), or for VP8 one frame as libvpx writes it (what an IVF file holds,
without IVF's headers):

| Bytes | Field |
|---|---|
| 1 | magic `0x56` (`V`) |
| 1 | flags: bit 0 keyframe |
| 2 | frame number, little-endian, from 0 at the stream's start, wrapping |
| 4 | access unit length, little-endian, not counting the header |

With two **bands** (below), the access unit is the top band's `uint32` LE
length and access unit, then the bottom band's access unit to the end of
the frame. Each band is its own H.264 stream of the picture's width and
the band's height, a multiple of 16 lines, coded independently, so the
gadget decodes them at once on its two cores. A keyframe has every band an
IDR picture.

The gadget's ring (`muse_vstream.c`) takes the bytes as they come and
hands the decoder one whole frame at a time. A damaged header makes it
search for the next one (a header is believed when a start code follows it,
or for VP8 a frame tag that fits the frame and, on a keyframe, the sync
code; with two bands, a top band length that fits, then the top band's
start code, or both VP8 bands' tags). Every frame is checked in the band
layout `start` gave, which the decoder then splits it by. The frame after
a gap is marked so the decoder drops it unless it's a keyframe, and asks
for one.

## Wi-Fi

The phone and the gadget are on the same network (a gadget running Home
Link has joined it already). The gadget (`CONFIG_MUSE_VIDEO_WIFI`) listens
on TCP port 7766 (`CONFIG_MUSE_VIDEO_WIFI_PORT`) and, while its Phone
camera view is open, announces itself over mDNS as `_musevideo._tcp`,
instance name its BLE name (`MuseGadget-A1B2C3`), with TXT `version=1`,
`width`, `height` and `round` (its display): a client browses for it
until it appears (or connects to an address it knows). One client at a time; a client that vanished is
dropped by TCP keepalive (about 11 s). See Trust below for who may
connect and when.

Each message on the connection is one of:

- **a control message:** `0x4A` (`J`), a `uint16` LE length, then that
  many bytes of a JSON object with a `"type"`;
- **a frame** (client to gadget only), starting with its `0x56` magic.

Messages, in the order they usually come:

| Type | From | Fields | Meaning |
|---|---|---|---|
| `hello` | gadget, on connect | `version` (1), `name`, `codecs` (`["h264"]`, `["h264","vp8"]` with `CONFIG_MUSE_VIDEO_VP8`), `display` {`width`, `height`, `round`}, `max` {`width`, `height`, `fps`}, `suggested` {`width`, `height`, `fps`, `kbps`}, `buffer` (ring bytes), `max_playout_ms`, `max_bands`, `band_split_pct` | what it decodes and shows, and the stream it suggests |
| `want` | gadget | `on` | the user opened (true) or left (false) the Phone camera view; sent again after `hello` while the view is open. A client answers true with `start` only when its user started a stream to this gadget (the apps never start on `want` alone), false by stopping |
| `start` | client | `codec` (`"h264"` or, where hello lists it, `"vp8"`), `width`, `height` (the picture after cropping), `fps`, `kbps`, optional `playout_ms`, `bands` | starts a stream (replacing one that's on) |
| `buffer` | gadget | `free`, `received`, `shown`, `dropped`, `decode_ms`, optional `last_frame`, `last_age_ms` | credits and progress: after a start, and after each frame the decoder takes |
| `error` | gadget | `for` (`"start"`), `reason` (`closed`, `busy`, `invalid`, `unsupported`) | the start was refused. `closed`: the Phone camera view isn't open, wait for `want`; `busy` (the screen still waking, another stream on): try again in a second; `invalid`: a value out of range or past `max` |
| `keyframe` | gadget | | make the next frame a keyframe (a frame lost, damaged or too big) |
| `stop` | either | | the stream ends; the gadget stops decoding at once |
| `status` | client | | asks for a `buffer` now; the apps also send it every 4 s while not streaming, to show they're still there |

Unknown types and fields are ignored, so either side can add some.

**Credits.** `received` counts the frame bytes that have reached the ring
since the start, modulo 2^32 (the client extends it against what it has
sent), and `free` is the ring's room when the message was sent.
The client keeps what it has sent but the gadget hasn't received under
`free`: `sent - received + next <= free`. TCP would hold it back anyway
(the gadget stops reading when the ring is full), but bytes waiting in
socket buffers are latency. For a live source it also starts a frame only
while what the gadget hasn't decoded (`sent - received` plus
`buffer - free`) is under about 3.5 frames, and skips camera frames
otherwise.

**Latency echo.** `last_frame` and `last_age_ms` say which frame the panel
finished drawing last and how long ago, so the phone measures
capture-to-shown per frame (`LatencyMeter.java`).

**Playout delay.** With `playout_ms` (at most `max_playout_ms`) the gadget
shows frame N at the first frame's arrival + `playout_ms` + N frame
periods, so frames that arrive unevenly (a keyframe that takes several
frame times) still show evenly; a frame later than its time shows at once
and moves the schedule. For pre-recorded clips; live sources leave it 0.

**Power.** While a stream is on the gadget keeps Wi-Fi out of modem sleep
(`muse_wifi_keep_awake()`): asleep, the access point holds every packet
for the next beacon, up to 100 ms of extra latency and jitter.

### Trust

The port is not authenticated or encrypted: anything on the network can
connect, and anything on the network can answer mDNS as a gadget. These
are the transport's rules, which a gadget's port and the apps follow; both
ends treat what they receive as untrusted and limit what a stranger gets:

- **A stream only while someone is looking.** The gadget takes `start`
  only while the Phone camera view is open on it (`error` `closed`
  otherwise), so nobody else can wake its screen, draw on it, keep its
  radio out of sleep or silence its BLE.
  `CONFIG_MUSE_VIDEO_WIFI_START_ANYTIME` lifts this for automated benches.
- **Announced only while someone is looking.** The port's mDNS service
  goes up when the view opens (once the network is up) and comes down when
  it closes; a bench build that takes starts at any time
  (`CONFIG_MUSE_VIDEO_WIFI_START_ANYTIME`) announces it always.
- **Refusals slow a client down.** After 3 starts refused in a row
  (`closed`, `invalid` or `unsupported`) the port stops looking at starts
  for 1 s and answers each `busy`, as a board that can't take one does
  (a stream that's on stays on);
  each refusal after a pause doubles it, up to 30 s. A start that's taken,
  the view opening or a new connection ends it. A `busy` for the board's
  own state isn't counted.
- **One client, kept.** A connection must send a whole message within
  5 s; a new connection is turned away while the client has sent
  something in the last 10 s (the apps' `status` every 4 s keeps their
  place), and replaces it only once it has gone quiet. A client that
  stops reading (a send gives up after 300 ms) is dropped.
- **Sizes are the stream's.** `start` values out of range, or past
  `max`, are `invalid`. A frame longer than 64 KB closes the connection.
  The decoders are told the stream's size before they see a byte, and
  refuse an H.264 sequence parameter set or a VP8 keyframe for a larger
  picture (nothing is allocated for it; for H.264 the picture after frame
  cropping, the coded size bounded to that plus an encoder's padding), and
  tinyh264 refuses sizes whose
  arithmetic would overflow. Drawing reads only rows the decoder has
  finished and the decoded picture holds, and writes exactly each piece
  the panel driver hands it: every colour converter writes its
  destination's rows and no more, and two bands meet on the converter's
  own row unit, whatever heights their pictures decode to (two bands make
  the stream's height: the top band whole macroblocks, the bottom one
  cropped to the stream or whole macroblocks). Pictures being drawn are
  never freed under the show task (the decoder waits for both before any access unit with
  a parameter set or an IDR slice, which may switch to another parameter
  set sent earlier, and before a VP8 keyframe; a band that doesn't start
  with a start code is one NAL unit to the decoder, so its first byte
  counts). `esp32/tests/test_video_untrusted.py`
  checks these, the drawing at every band seam and scale on the real
  decoder's pictures with guard bytes after every piece.
- **A peer can't resize the connection under what's queued.** lwIP sizes
  each new segment from the peer's maximum-segment-size option and the
  largest window it has advertised, and doesn't rebuild what is already
  queued: a peer that lowers either reaches an assertion in lwIP's writer and
  the gadget reboots — from any LAN peer, because the port writes its hello
  before a client has said anything. The firmware refuses a segment carrying
  that option outside the handshake, and ignores a window that wouldn't leave
  room for the queued tail (`esp32/main/lwip_hooks/tcp_resize_guard.h`,
  `esp32/tests/test_lwip_tcp_options.py`); it applies to every TCP connection
  the gadget has, not just this port.
- **Damage doesn't stick.** Each frame decodes on its own: a picture the
  decoder couldn't finish is dropped, never carried into the next frame,
  and a keyframe always repairs the decoder. Once a keyframe has decoded,
  the stream's size and profile are locked: a sequence parameter set for
  another is refused, a parameter set that changes the stream's own (same
  id) is taken only beside a keyframe, and after a decode error the last
  keyframe's parameter sets come back. A lost frame (a jump in the frame
  header's number, or a gap in a slice's frame_num where the stream
  doesn't allow gaps, which the decoder takes as an error) waits for a
  keyframe instead of decoding against a missing reference: the gadget
  asks for one (request_keyframe) at once, then at most every 300 ms while
  it waits. A picture that reaches no output is an error, never a NULL
  read (damaged parameter sets can lead to one in tinyh264's
  `h264bsdDecode`).
- **The apps** clamp what `hello` claims (sizes, rates, buffer) before
  sizing encoders and buffers from it, and take launch options (Android
  intent extras, iOS's `musegadgetscamera://` URLs) only in debug builds,
  and start a stream only on the user's own start for that connection, never
  on a `want` alone: a stranger's `want` starts nothing.

What that leaves: someone on the network while the view is open can show
their own video instead of the phone's, and anyone on it can see the
video, which isn't encrypted. Whoever answers as the gadget gets the stream
the user started, including a peer that advertises the gadget's name while
the real gadget's view is closed. Use it on networks you trust. Over BLE
(below) the stream rides the gadget's Muse link, which is neither bonded
nor encrypted (only speaker gadgets bond), and its L2CAP channel asks for
no security: on a set-up gadget a stream needs the connection's token
proof (`mgcommands.h`, Token proof), which a relay in range can forward
(its known limit), and a nearby sniffer can read the video. The sizes and
the decoders are guarded the same way.

## BLE (mgcommands)

The same frames also go over the musegadgets BLE protocol
(`mgcommands.h`, `mg_command_stream_video`), to gadgets without Wi-Fi or
with BLE only, such as BLE builds of the StopWatch and the ESP-Mosaico.
On the ESP32 it is a second `muse_video_transport_t` over the same ring and
decoder.

### The budget

Everything below follows from three numbers:

- **The link carries 400-870 kb/s.** BLE GATT on 2M PHY with 251-byte link
  packets, a 15 ms interval and no peripheral latency. An S22 sends 3-6
  packets per connection event; that, not the interval, is the ceiling
  (7.5 ms and 30 ms both carry less). It halves with a bad antenna
  position or distance: always note where the phone and gadget were when
  you quote a number.
- **The decoder has 20-30 ms a frame.** A software H.264 decoder on a
  240-320 MHz MCU, with the picture in PSRAM.
- **Small pictures.** 240x240 (StopWatch, shown two times upscaled and
  cropped to the round 466 px panel), or 240x240 that a gadget's GPU scales
  to a larger round panel.

So the stream is H.264 constrained baseline (the only profile the small
decoders take), at 200-650 kb/s, 24-30 fps, with every byte that doesn't
reach the viewer's eye removed before it is encoded.

### On the wire

- **Frames:** an 8-byte frame header (`MG_VIDEO_FRAME_HEADER_LEN`) then
  one Annex B access unit (or one VP8 frame), split anywhere into Write
  Without Response on Data.
- **VP8:** a gadget that decodes it lists `mg_data_type_video_vp8` (25)
  beside H.264 (24) in `capability_codecs`; the client names it as the
  start's codec, and the stream's Data is then type 25 (change_data_type
  25 to come back to it from audio).
- **Write size: min(495, ATT_MTU - 3).** At the ATT MTU of 247 a stream
  asks for (Link, below) that is 244 bytes, one full 251-byte link packet.
  On a link with a larger MTU, 495 + 3 (ATT) + 4 (L2CAP) = 502 = two full
  251-byte link packets, and a 512-byte write needs a third, 17-byte
  packet, which costs nearly a whole packet's airtime: measured on such a
  link, ~20% less throughput on an S22 (509 vs 418 kb/s raw; 341 vs
  275 kb/s of video with two-way audio). Muse Gadgets Test writes up to
  495 (`--ei wmax` overrides).
- **Credits:** the client keeps bytes in flight under the gadget's free
  buffer (buffer_update) and under about 120 ms of video (`air`, 3 KB at
  a 15 ms interval): Android completes a Write Without Response once its
  own stack has queued it, so writing further ahead only adds latency.
- **Link:** a stream asks for 2M PHY, 251-byte packets (DLE), ATT MTU
  exactly 247 (a full 244 B write in one link-layer packet at DLE 251),
  a 15 ms interval and **latency 0**. Gadgets idle at latency 10 or more
  for power; a stream (video, audio playback or a throughput test) must
  drop it or the gadget listens to only a few events a second (one at
  latency 10 measured 14 kb/s phone-to-gadget).
- **Audio beside video** shares Data, switched with change_data_type on
  Control (in order with the Data writes). SBC (60 B per 8 ms) and LC3
  (40 B per 10 ms at 32 kb/s) both fit beside 30 fps video.
- An LE L2CAP channel is offered (`l2cap_psm`) but measured slower than
  GATT on an S22 (~680 vs ~870 kb/s).

### Latency and quality

The gadget echoes in buffer_update the last frame it drew and how long ago
(`mg_stream_video_buffer_update`'s optional trailing fields; the ESP32's
transport-neutral core keeps them but its BLE transport doesn't send them yet), so the app measures
capture-to-shown latency per frame from a gadget that sends them.
`android/musegadgetstest/tools/livebench` plays raw clips through the app's
camera path and scores what the gadget shows at its panel. On a 240 px
gadget with a GPU-scaled 360 px round panel, 250 kb/s fixed, the xiph 4CIF
soccer, crew, city and ice clips (high motion), before -> after these
changes: latency 500-535 ms -> 58-67 ms median (ice, which never backed
up, 133 -> 58), panel error (MSE inside the circle) -36 to -70%, the
gadget's decode time 25-31 -> 14-15 ms. The real camera on a still scene:
196 -> 133 ms median, 306 -> 151 ms p90, at 229 instead of 376 kb/s; what
is left is mostly the camera (~70 ms from its sensor timestamp to the app;
noise reduction or edge enhancement off, the record template or two image
buffers instead of three made no difference).

### Measured over BLE

| | StopWatch (ESP32-S3) |
|---|---|
| picture | 232x232 when measured (240x240 covers the round panel: Small pictures, above), two times upscaled |
| camera | 30 fps, 450-620 kb/s, decode 24-27 ms |
| clips | 24 fps, no late frames at 200 ms playout |
| with two-way audio | 30 fps + SBC down + LC3 up, no drops |

## Encoding the camera (live)

`CameraStreamer.java`, per frame:

1. **Camera2 frame, center-cropped and scaled for the panel** to the size
   the gadget suggests. A gadget that upscales the picture to its panel
   blurs it, so `PanelScaler` downscales with the least-squares best filter
   for what the panel ends up showing (a 6-tap sharpening filter), rather
   than a box: +0.2-0.7 dB at the panel for the same bits (`--ei pf 0`: the
   2x2 box).
2. **Round-display mask.** On a round display the corners are never seen.
   The phone blacks out only the 4x4 luma blocks wholly outside the circle
   plus 3 px (an upscale reads past the edge, and black there showed as
   dark specks along the rim), not the pixel-exact circle: a mask edge on
   the encoder's 4x4 transform grid costs ~10% fewer bits for the same
   picture inside the circle. Flat black blocks cost almost nothing.
3. **x264 on the phone when the build has it, else the phone's hardware
   encoder.** x264 (`X264.java`, `jni/`; GPL, so it is not in this
   repository: the app's README says how to add it) runs `fast`,
   zerolatency, constrained baseline, one reference, no B frames, no
   lookahead, deblocking off (the gadget's decoder runs ~30% fewer
   instructions; at the panel within 0.1-0.3 dB of deblocked), VBV of
   200 ms: 0.4-2 dB better than the phone's hardware encoder at the same
   bitrate, ~4 ms a frame on a Galaxy S22. The hardware path
   (`MediaCodec`): constrained baseline, CBR, `KEY_LATENCY` 1, no B
   frames, SPS/PPS before every sync frame.
4. **Intra refresh, not periodic keyframes.** A keyframe is 5-8 times a P
   frame. `KEY_INTRA_REFRESH_PERIOD` spreads a stripe of intra macroblocks
   over every frame, refreshing the whole picture every 3 s. A real
   keyframe comes only when the gadget asks for one.
5. **Adaptive bitrate.** Once a second: back off when the link or the
   decoder falls behind (camera frames skipped, the send gate holding
   frames, decode time near the frame period); creep up after calm
   seconds, to at most 5/4 of the gadget's suggestion. 30 fps and low
   latency first, quality second.
6. **Live buffering: frames are skipped, not queued.** Every frame's worth
   of video waiting anywhere is a frame period of latency. The phone keeps
   what the gadget hasn't decoded within ~3.5 frames and what waits on the
   phone within ~2 frames; past that it skips a camera frame, never an
   encoded one, so the encoder's reference chain never breaks. The gadget
   helps from its side by not drawing a frame that a newer, already decoded
   one replaces.

## Encoding clips (pre-recorded video)

A clip (Muse Gadgets Test's samples: a few seconds of the Blender Foundation's
open movies, fetched when first played, `SampleClips.java`) is decoded
once, area-averaged to the gadget's size, masked to its circle and encoded
ahead of time (`ClipStreamer.java`): twice through one encoder, a keyed
loop (an IDR, then P frames) and a steady loop of P frames that follows on
from either, so a loop wraps without a keyframe; a keyed loop goes out
again every few loops, or when the gadget asks. Past 240 px x264 encodes
them with lookahead and macroblock-tree rate control, and a VBV that holds
any 300 ms to the clip's rate plus 2%. Four bitrates form the clips'
ladder: encoded frames can't be skipped, so a link that falls behind steps
down a level rather than playing in slow motion. Clips ask for a 200 ms
playout delay (300 for big pictures), so the IDR, a few frame times on the
link, never shows late.

## Decoding on the ESP32

`tinyh264` (AOSP h264bsd via udevbe/tinyh264), with bit-exact changes
(406 test streams match upstream and ffmpeg byte for byte): an inlined bit
reader, coefficient clears only for coded blocks, a faster start code
search, and deblocking per macroblock while the pixels are in cache
(15-37% less PSRAM traffic); and, outside what clean streams reach, error
recovery (each access unit on its own, kept parameter sets: Trust, above).
`CONFIG_MUSE_VIDEO_DECODER_IRAM` puts its hot
code in IRAM: about 44 KB, which on the S3 comes out of the heap a Wi-Fi
and UI build needs, so it's off there and the decoder runs from cache.

`muse_video.c`:

- **Two picture slots and two tasks.** The decode task (first core) takes
  a frame, claims a free slot and hands it to the show task before it
  decodes; the show task (the UI core) draws picture N while N + 1
  decodes.
- **Draw while decoding.** The decoder reports rows as they become final
  (`h264bsdSetProgress`), and the show task draws them as they come: the
  top of the picture is on the panel while the bottom is still decoding
  (received-to-shown 49 -> 30 ms on the StopWatch).
- **Straight to the panel.** LVGL is paused while video plays;
  `muse_lcd_bands_frame` sets one window for the frame and sends it as
  Memory Write / Write Continue pieces, each converted from YUV
  (`muse_yuv.c`, the S3's SIMD in `muse_yuv_pie.S`, the S31's in
  `muse_yuv_pie_s31.S`) and scaled straight into a free DMA buffer while
  the one before is on the wire: two times (232 to 464, or 240 to 480
  cropped to a round 466 px panel), 3/2 (320 to 480), one to one, or any
  other factor.
- **Playout pacing** (clips): the decoder works up to a frame ahead and the
  show task keeps the time, so a slow frame borrows the time a quick one
  left.
- **Late live frames are skipped.** A live picture that's late, or whose
  successor is already decoded whole, isn't drawn (it's still decoded: the
  next one predicts from it).
- **Tearing effect.** On panels whose TE line is wired (the Waveshare
  1.75C and 1.75, GPIO13; the ESP-Mosaico, GPIO43) each frame starts at a
  moment its write stays clear of the panel's scan, so it shows no tear
  line (`muse_lcd_bands_set_te`). A whole 466 px frame takes 26 ms to write,
  longer than the panel's 16.8 ms refresh, so it can start only in the
  first 6 ms or so of a scan: at most 29.8 fps, and live pictures reach the
  panel 20-25 ms later than unsynchronised ones (51-61 ms from in to shown
  on the 1.75C instead of about 31; 0.35% of frames still meet the scan).
- **Bands, one per core.** On chips fast enough for big pictures (the
  S31) the bottom band decodes on the UI core while the top decodes on the
  first; the gadget asks for uneven bands (`band_split_pct` 60) because the
  UI core also converts and sends.

## VP8

VP8 is the second codec: no patent pool charges royalties for it, and
libvpx, its reference code, is BSD-3-Clause with the WebM project's patent
grant. A gadget built with `CONFIG_MUSE_VIDEO_VP8` (on with
`CONFIG_MUSE_VIDEO`) lists it in hello, and the client picks it in start
(Muse Gadgets Test: the Codec row, `--es codec vp8` on Android, `-codec vp8` on iPhone). Frames, bands, credits
and keyframe requests work as with H.264; two bands are two VP8 streams.

- **Decoder:** libvpx v1.16.0's (`../xplat/libvpx_vp8`), C only
  and trimmed, with bit-exact speed-ups (one-pass sub-pixel prediction,
  early-out loop filters, skipped zero DC blocks, an inlined bool decoder,
  and on the S3 bilinear prediction on its SIMD) and the same row progress
  as tinyh264, so drawing starts before the frame is done. It matches stock
  libvpx byte for byte on 933 test streams. Four frame buffers in PSRAM
  (0.55 MB at 240 px, 1.8 MB at 480), about 45 KB of flash.
- **Encoder:** libvpx on the phone (`jni/build_vpx.sh`, not in this
  repository: it builds your libvpx checkout), its good-quality mode with no
  lag, version 1 (bilinear prediction: cheap to decode), no loop filter, one
  thread (two cost 4-15% more bits at 232 px). Up to 240 px cpu-used 1 and
  every motion vector, about 19 ms a frame on a Galaxy S22 core; past it
  cpu-used 2 and motion vectors with at most one fractional component
  (`jni/libvpx_mg.py`), two bands encoded side by side. Clips: the same, VBR
  inside a 300 ms buffer.
- **Against H.264** (the x264 settings above), bench clips (xiph.org's crew,
  soccer, city, ice), BD-rate at the same PSNR: at 480 px -37%, -10%, +1%,
  -20%; at 232 px -24%, -4%, +14%, -5%. Decode in QEMU (S31 base ISA, 480 px,
  600 kb/s): 6.0 M instructions a frame against tinyh264's 7.5 M; 1.8 M
  against 2.7 M at 240 px.
- **On the Waveshare S3 1.75C over Wi-Fi** (the default build: decoders
  from flash; 232 px at the suggested 1000 kb/s, fixed; the same clips
  through `tools/livebench`, two passes each, Galaxy S22):

  | | H.264 (x264) | VP8 |
  |---|---|---|
  | decode, mean of crew / soccer / city / ice | 34 / 33 / 32 / 23 ms | 24 / 24 / 25 / 20 ms |
  | capture to shown, median | 146 / 110 / 129 / 69 ms | 77 / 75 / 82 / 67 ms |
  | encoded picture (PSNR at the panel's size) | 37.18 / 35.65 / 32.25 / 39.07 dB | 37.43 / 35.61 / 32.15 / 39.08 dB |

  At the same bitrate the pictures match (within 0.25 dB), but tinyh264
  needs more than a frame period at 1000 kb/s, so frames queue and the
  latency doubles; VP8 decodes inside it. At 350 kb/s (decoders in IRAM)
  VP8 took 13-15 ms against tinyh264's 13-20.

## Sizes and bitrates

**ESP32-S3** (Waveshare S3 1.75C, 240 MHz, octal PSRAM, the decoder from
cache): 232 px, shown two times upscaled. A Galaxy S22 a few metres from the
board on the same access point, x264, the xiph 4CIF soccer and crew clips
looped through the camera path (`tools/livebench`, 20 s each, fixed
bitrate). PSNR is what the panel shows inside the circle, a skipped frame
counting as the one before it still on screen:

| kb/s | decode, ms | frames skipped | frame in to shown, median | PSNR soccer / crew |
|---|---|---|---|---|
| 600 | 21-23 | 0-4 of 600 | 59-66 ms | 34.0 / 34.8 dB |
| 800 | 24-25 | 3 | 66-71 ms | 33.6 / 35.8 dB |
| 1000 | 25-27 | 0-10 | 69-77 ms | 35.2 / 35.9 dB |
| 1500 | 31-33 | 13-31 | 99-144 ms | 33.1 / 34.3 dB |
| 2000 | 34-37 | 58-82 | 163-181 ms | 28.2 / 31.3 dB |

So the S3 suggests 1000 kb/s: about 1 dB over 600 at 30 fps; past that the
decoder falls behind, frames are skipped and the latency climbs. The camera
itself, adaptive bitrate, settles at 1000-1150 kb/s, 28-30 fps, 155 ms from
the sensor to the panel (90 of them in the phone's camera and encoder, 60 on
the link and the board). The decode task takes 75-80% of the first core and
the panel's sends about 25% of the second. With BLE advertising beside the
stream (before the radio hold above), the same 1000 kb/s run showed 22-26
fps with 110-140 ms on the link, and the camera's adaptive bitrate fell to
its 200 kb/s floor.

**ESP-Mosaico** (ESP32-S31; build `MUSE_VIDEO=1 tools/muse/board.sh build
mosaico`, `esp32/devices/README.md`): one decoder can't keep 480 px at 30 fps
(QEMU instruction counts: 10.3 M instructions a frame at 600 kb/s, 12-13 M
at the 95th percentile), so the picture goes as two bands, each its own
480 px wide H.264 stream from its own x264 at a share of the bitrate. With
60/40 bands both decode in 22-24 ms. Panel PSNR (RGB, against the 480 px
source; crew / soccer, 150 frames, 30 fps):

| picture | 400 kb/s | 500 kb/s | 600 kb/s |
|---|---|---|---|
| 480, one stream | 28.3 / 29.3 | 29.0 / 30.1 | 29.5 / 30.7 |
| 480, two bands | 28.1 / 29.2 | 28.8 / 30.0 | 29.3 / 30.5 |
| 400, scaled 1.2x | | | 29.6 / 30.3 |
| 320, 3/2 | | | 29.6 / 30.0 |
| 240, 2x | | | 29.0 / 29.0 |

At 600 kb/s 480 px matches 320-400 px on the crowd scene and beats them on
fast motion, and beats 240 px by 0.5-1.6 dB; at 750 kb/s it gains about
another 1 dB (crew 32.6 -> 33.6, soccer 33.0 -> 34.0). Bands cost 0.13-0.2
dB. Over Wi-Fi the S31 suggests 1000 kb/s at 480 px, a little over what it
decoded in time over BLE (750 kb/s in 24 ms); not yet measured over Wi-Fi.

**Decoder-friendly motion vectors.** Most of what's left is motion
compensation, and the positions with both components fractional cost the
most (6-tap filters both ways). Muse Gadgets Test's x264 can keep its motion
search off them (`mv-cheap=2`, added to x264 at build time by
`../android/musegadgetstest/jni/x264_mvcheap.py`; on by default past 240 px):
25% fewer decode instructions (10.3 -> 7.8 M at 480 px, 600 kb/s) for
0.18-0.23 dB.

**Motion compensation on the S31's SIMD** (`CONFIG_MUSE_VIDEO_SIMD_MC`, off
by default): correct (it passes its first-use check on the board) but
slower than the C there, 40 ms a 480 px frame in two bands against 28, so
experimental.

## Checking a change

- **Host tests:** `esp32/tests/test_muse_video.py` (the ring and the Wi-Fi
  messages, H.264 and VP8), `test_video_untrusted.py` (hostile sizes,
  the port's guards, and drawing: every piece written exactly at every
  band seam and scale), `test_lwip_tcp_options.py` (what a peer's TCP
  options can do to the stack under the port),
  `test_tinyh264_pie.py` (the S31 SIMD model),
  `test_libvpx_vp8.py` (the VP8 decoder against libvpx's output).
- **Live:** Muse Gadgets Test's screen and log (Android: `adb logcat -s
  MuseCam`; iPhone: Xcode's console, or `MuseCam:` lines in the device log) show
  each second the send rate, frames in flight and queued, camera-to-encoder
  time, the gate and stall time, the gadget's shown/dropped/decode from its
  buffer messages, and capture-to-shown latency. The gadget logs its side
  every 2 s on `muse_video` (decode time, received-to-shown, kb/s, shown,
  dropped, skipped, each core's load).
- **Repeatable input:** `../android/musegadgetstest/tools/livebench` plays a raw
  clip through the app's camera path and scores what the gadget shows.
- A change that helps the bits but costs the decoder shows up as decode
  time near the frame period and frames dropped.
