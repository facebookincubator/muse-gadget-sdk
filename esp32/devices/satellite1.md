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

# FutureProofHomes Satellite1 (experimental)

This Link-only profile turns a Satellite1 into a Muse voice gadget:
push-to-talk voice notes, a hands-free wake word ("Jarvis"), and a
24-LED status ring. Hold the action button to record and release to
send, or just say "Jarvis" and ask — no button needed. Replies are text:
the SDK asks Muse for text-only replies, so this screenless board does
not speak them. The speaker path (TAS2780 amp, MP3 decode, playback) is
in place and plays replies that carry audio. The mic is the XMOS
XU316's processed channel, decimated from 48 kHz stereo to 16 kHz mono.

Flashing this firmware **replaces ESPHome** on the ESP32-S3: the device
stops being a Home Assistant voice satellite (no Assist pipeline, no
Music Assistant / Snapcast, no sensors) until ESPHome is flashed back.
Save a known-good ESPHome binary for the unit first (see Rollback
below). The XMOS firmware is never touched by this port.

## Hardware and XMOS firmware

Use a FutureProofHomes Satellite1 (ESP32-S3, 16 MB flash, 8 MB octal
PSRAM). Pin numbers below assume **core rev5.1 / hat rev6.1**
schematics, the latest in the hardware repo. **Confirm the unit's PCB
revision from the silkscreen first** — if it is an older rev, re-check
the pins against that rev's schematic before trusting this page.

Requires Satellite1 XMOS firmware **v1.1.0-beta.2**, the version
FutureProofHomes' ESPHome configuration currently installs
(`xmos_fw_version` in its `config/satellite1.base.yaml`). The driver
reads the version over the SPI servicer at boot (control protocol 0x11),
logs it, and warns if it is not 1.1.0, but only refuses to start when
the XMOS does not answer at all.
Do not reflash the XMOS from this firmware: the ESPHome
`memory_flasher` component (MD5-validated, auto-flash on version
mismatch) is the recovery path, and it runs under ESPHome, not here.

The ESP32 is the I2S **slave** at 48 kHz: the XMOS supplies BCLK/WS.
Pins: I2S WS GPIO7, BCLK GPIO8, MCLK GPIO16, DOUT GPIO9, DIN GPIO15;
SPI (XMOS servicer) CS GPIO10, CLK GPIO12, MOSI GPIO11, MISO GPIO13,
8 MHz, MODE3; XMOS reset GPIO4; I2C SDA GPIO5, SCL GPIO6 (TAS2780 amp
at 0x3F); LED ring GPIO21 (24x WS2812, GRB, RMT); action button GPIO0;
FUSB302B USB-C PD IRQ GPIO1 (PD is not negotiated in v1 — see below).

References: [ESPHome firmware](https://github.com/flashingcursor/Satellite1-ESPHome)
(`config/common/core_board.yaml` for the pins and buses,
`config/satellite1.base.yaml` for the SPI link and XMOS firmware version,
`esphome/components/satellite1/satellite1.cpp` for the SPI servicer
protocol, `esphome/components/satellite1/microphone/sat1_microphone.cpp`
for the 48 kHz to 16 kHz decimation, `esphome/components/tas2780/tas2780.cpp`
for the amp register sequence) and
[hardware schematics](https://github.com/FutureProofHomes/Satellite1-Hardware)
(open hardware, CERN OHL).

## Build and flash

Use ESP-IDF v6.0.3. Connect USB-C to the Satellite1; it exposes the
ESP32-S3 USB Serial/JTAG console (`303a:1001`). From `esp32/`:

```sh
tools/board.sh satellite1 build
idf.py -B build-satellite1 menuconfig
```

Set your [SDK token](https://gadgets.muse.ai/settings/sdk-tokens) under ESP32
Device SDK, then rebuild and flash:

```sh
tools/board.sh satellite1 build
tools/board.sh satellite1 flash /dev/cu.usbmodemXXXX
```

Use the actual port. Linux normally exposes `/dev/ttyACM0`. See the
[flashing guide](../AGENTS.md#flash) before replacing firmware. Flashing
writes the app slots (and the `model` partition on a full flash); NVS is
left alone, so pairing survives a Muse reflash — but not an ESPHome
round-trip (different partition use): expect to re-pair after going back
and forth.

## Pairing and controls

In Muse, enable Settings > Devices > Developer mode and add
`MuseGadget-satellite1-XXXXXX`. Press the action button when prompted
and finish Wi-Fi setup.

- Hold the action button to record and release to send.
- Say "Jarvis" to start a turn hands-free (see Wake word below). The
  button still works while listening. Muting stops wake-word listening
  until you unmute.
- The 24-LED ring shows the status colours (orange breathing while
  advertising, blue while pairing, green when connected, voice animations
  while recording). It is driven directly over RMT by the ESP32.
- Vol+ and Vol- (via the XMOS GPIO servicer) step the speaker volume by
  5 per press, and once more every half second while held; the volume is
  kept across restarts. Presses are debounced (a new press needs ~100 ms
  of release), since the tested unit's Vol+ chatters mid-press.
- The hardware mute button turns the microphones off (read through the
  XMOS GPIO servicer, INPUT_A pin 3). Muted or unreadable audio is
  dropped after every capture chunk as well as before a turn.
- While hardware mute is active, the action button keeps its setup role.
  A five-second hold forgets pairing and Wi-Fi.
- The TAS2780 amp runs in fixed power mode 0 (ESPHome's fallback when
  no >= 9 V PD contract is present). USB-C PD negotiation is **not**
  ported in v1: on a plain 5 V supply the speaker may be quieter than
  under ESPHome. If mode 0 is unusably quiet, PD jumps onto the
  critical path.
- The PCM5122 line-out DAC (I2C 0x4D) is left uninitialized in v1:
  speaker only, no jack switching.
- Calls remain half duplex: this profile does not claim a verified
  echo-cancelled mic path.

## Wake word (hands-free)

Say **"Jarvis"** and then ask your question — no button press. The wake
word is on by default for this board (`CONFIG_HOMEHUB_WAKE_WORD`, under
ESP32 Device SDK in menuconfig; turn it off for push-to-talk only). It
uses ESP-SR WakeNet with the prebuilt `wn9_jarvis_tts` model
(`espressif/esp-sr` 2.6.1): no training, runs on-chip, about 291 KB.
No ESP-SR AFE is used — the XMOS already does AEC, noise suppression,
beamforming and AGC, so WakeNet listens directly on the 16 kHz mic
stream.

The model is not in the app binary: it is packed into `srmodels.bin` and
flashed to a 1 MB `model` partition (`partitions.csv`). A full flash
(`tools/board.sh satellite1 flash ...`) writes it; flashing only the app
(`idf.py app-flash`) does not, and the device then falls back to
push-to-talk only with a log line saying the model partition is missing.

Behaviour: the device listens only once it is paired and unmuted (the
same guard as the button). While listening the ring stays green
("connected"); on "Jarvis" it switches to the voice-listening animation
exactly as for a button press. The turn ends about 2 s after you stop
talking, or at the 15 s cap in a noisy room. The wake word itself is not
sent — the turn starts after it, so say "Jarvis" and then your question
without a long pause. The button still works while listening: hold it
for a push-to-talk turn instead. Muting stops listening; unmuting
resumes it.

To test: flash the full image, pair, and say "Jarvis, what time is
it?" (or any question). The serial log should show
`link.wake_word: wake word detected: "wn9_jarvis_tts"` and then the
usual `link.voice: recorded ...` line, and the turn should be answered
in the Muse app. If it does not trigger, check the boot log for
`link.wake_word: wake word ready: "wn9_jarvis_tts"` — if that line is
missing, the model partition did not flash (re-flash the full image).

Never call `clean()` after `detect()` in the wake-word feed: it crashed
the first XVF3800 wake-word build (a `LoadProhibited` panic in
`model_clean` on first detection). ESP-SR's documented detect loop
never calls it.

## Rollback to ESPHome

Before flashing, save a known-good ESPHome binary for this exact unit:
build it from
[flashingcursor/Satellite1-ESPHome](https://github.com/flashingcursor/Satellite1-ESPHome)
at the pinned version, or read back the running firmware with
`esptool.py read_flash`. Note the XMOS firmware version too (both
ESPHome's and this firmware's boot logs print it); the Muse firmware does
not touch the XMOS, so the DSP survives a round-trip. Flashing ESPHome
back restores the Home Assistant voice satellite; expect to re-pair the
Muse gadget afterwards if you return to this firmware.

## Validation limits

Checked on one unit (PCB revision unconfirmed) running XMOS firmware
v1.1.0-beta.2:

- Boot: `link.satellite1: Satellite1 XMOS firmware 1.1.0`, with no
  expected-version warning.
- Pairing in the Muse app, and the LED ring's status colours.
- Push-to-talk: turns on the default (left) mic slot are transcribed and
  answered.
- Wake word: "Jarvis" fires and the turn ends on silence.
- Vol+ and Vol-: the volume steps and the ring shows it; holding repeats.
  The tested unit's Vol+ switch is unreliable (some presses register late
  or not at all; its contacts chatter where Vol-'s are clean), which looks
  like that unit's hardware.
- Mute button: muting stops the microphones and unmuting resumes them.
- Speaker: given reply audio (from a text-to-speech client outside this
  SDK), replies play audibly on a plain 5 V supply in power mode 0, and
  the amp reports no faults.

Not checked yet: echo while the speaker plays (so
`voice_board_echo_cancelled()` stays false), reply latency over long
sessions, the PCM5122 line out and USB-C PD.

The XMOS needs a GPIO chip select with a setup delay. With the SPI
driver's hardware chip select the first clock edge comes too soon after
CS falls, and the XMOS's software SPI slave drops the first byte of every
transfer in both directions: the version reads back as garbage, and the
buttons and mute never update. The driver drives GPIO10 itself, with
10 µs of setup and 2 µs of hold, as ESPHome does. If the XMOS stops
answering, check this before anything else.

Host tests cover the SPI servicer framing and chip select, version
policy, mic decimation and slot selection, speaker write-through,
TAS2780 init/volume/mute, mute, volume-button debounce and hold-repeat, and failure
behaviour. To bring up a new unit, work in this order, because each step
de-risks the next:

1. Flash + boot log: `link.satellite1: Satellite1 XMOS firmware 1.1.0`
   and `Satellite1 audio ready`, no panic or reboot loop. If the XMOS
   does not answer, check the SPI wiring (CS GPIO10, 8 MHz, MODE3) with
   a logic analyzer before anything else.
2. Pair in the Muse app (`MuseGadget-satellite1-XXXXXX`).
3. LED ring: orange breathing while advertising, green when connected.
4. Push-to-talk: hold the action button, speak, release. The turn must
   be intelligible. If it is not, flip the mic slot
   (`CONFIG_SATELLITE1_MIC_SLOT_RIGHT` in menuconfig, rebuild, reflash)
   and try again — left is the default, right is the one-flip fallback.
   Record which slot works.
5. Wake word: "Jarvis, what time is it?" fires, no crash, turn ends on
   silence.
6. Speaker: replies are text-only in this SDK, so this step needs
   reply audio from elsewhere. Note the volume: mode 0 without PD may be
   quiet.
7. Mute button: mics stop (no turns start, wake word stops listening);
   unmute resumes.
8. Vol+ / Vol-: volume steps by 5 per press and repeats while held, shown
   on the ring.
9. Echo: play audio while capturing — does the mic stay clean while the
   speaker plays? This decides `voice_board_echo_cancelled()`.
10. Reply latency: the XVF3800 hit a ~60 s device-side reply timeout on
    its second turn; watch whether Satellite1 turns time out the same way.

Open questions carried from the port (do not guess at them): 48 kHz to 16 kHz decimation quality (plain 3:1 decimation, no
anti-alias filter — a proper FIR/CIC decimator is the follow-up if
intelligibility suffers); TAS2780 loudness without a PD contract; the unit's PCB revision (core rev5.1 / hat rev6.1 assumed).
