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
push-to-talk voice notes, an opt-in hands-free wake word ("Hey Muse"), and a
24-LED status ring. Hold the action button to record and release to
send, or turn on the wake word and just say "Hey Muse" and ask. Replies are text:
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
FutureProofHomes currently ships. The driver reads the version over the
XMOS's SPI device-control interface at boot, logs it, and warns if it is
not 1.1.0, but only refuses to start when the XMOS does not answer at all.
The driver only ever reads from the XMOS: it sends no write or firmware
update command, and it never touches SPI while the XMOS reset line is
high (that routes the SPI bus to the XMOS's boot flash). To update the XMOS
firmware, use FutureProofHomes' own tools.

The ESP32 is the I2S **slave** at 48 kHz: the XMOS supplies BCLK/WS.
Pins: I2S WS GPIO7, BCLK GPIO8, MCLK GPIO16, DOUT GPIO9, DIN GPIO15;
SPI (XMOS servicer) CS GPIO10, CLK GPIO12, MOSI GPIO11, MISO GPIO13,
8 MHz, MODE3; XMOS reset GPIO4 (active high); I2C SDA GPIO5, SCL GPIO6 (TAS2780 amp
at 0x3F); LED ring GPIO21 (24x WS2812, GRB, RMT); action button GPIO0;
FUSB302B USB-C PD IRQ GPIO1 (PD is not negotiated in v1 — see below).

References:
- [hardware schematics](https://github.com/FutureProofHomes/Satellite1-Hardware)
  (open hardware, CERN OHL), for the pins, buses and supply rails;
- the [XMOS firmware](https://github.com/FutureProofHomes/Satellite1-XMOS)
  (`docs/device-control-spi-protocol.md` and its control resources), as the
  definition of the SPI control interface and the I2S slot layout;
- TI's [TAS2780 datasheet](https://www.ti.com/lit/gpn/tas2780), for the amp
  bring-up.

The driver was written from these sources alone.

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
- Once you've turned it on (see Wake word below), say "Hey Muse" to start
  a turn hands-free. The button still works while listening. Muting stops
  wake-word listening until you unmute.
- The 24-LED ring shows the status colours (orange breathing while
  advertising, blue while pairing, green when connected, voice animations
  while recording). It is driven directly over RMT by the ESP32.
- Vol+ and Vol- (via the XMOS GPIO servicer) step the speaker volume by
  5 per press, and once more every half second while held; the volume is
  kept across restarts. Presses are debounced (a new press needs ~100 ms
  of release), since the tested unit's Vol+ chatters mid-press.
- The hardware mute button turns the microphones off. Vol+, Vol- and mute
  are read from the status frame the XMOS returns on every SPI transfer
  (byte 3: Vol+ bit 0 and Vol- bit 2, 0 = pressed; mute bit 3, 1 = muted).
  Muted or unreadable audio is
  dropped after every capture chunk as well as before a turn.
- While hardware mute is active, the action button keeps its setup role.
  A five-second hold forgets pairing and Wi-Fi.
- The TAS2780 amp is set up for a plain 5 V supply, following the
  datasheet: class-D from PVDD only, at the lowest amplifier level.
  USB-C PD negotiation is **not** ported in v1, so the speaker may be
  quieter than with a PD supply. If it is unusably quiet, PD jumps onto
  the critical path.
- The PCM5122 line-out DAC (I2C 0x4D) is left uninitialized in v1:
  speaker only, no jack switching.
- Calls remain half duplex: this profile does not claim a verified
  echo-cancelled mic path.

## Wake word (hands-free)

Say **"Hey Muse"** and then your question, with no button press. This
profile compiles in the SDK's wake word (`components/muse_wakeword`, the
same model and runner as the full UI), but listening is **off until you turn
it on over USB**: tick **Wake word** in the web flasher's **Device
settings**, or send `wake.on` on the serial console (`wake.off` turns it
off, `wake` reports it). It's the same saved setting as on the full UI,
kept across restarts. Muse can turn listening off (`wakeword.disable`) but
never on, and unpairing turns it off. The ring shows a change for a moment
(all blue for on, a single blue LED at the top for off), and stays a faint
blue while it listens.

While listening is on, the device listens only once it is paired and
unmuted, the same guard as the button. After "Hey Muse" it waits up to
2.5 s for you to start talking; if you don't, nothing is sent. Once you
talk, the note starts with up to 1 s of the audio before your speech and
ends about 0.7 s after you stop talking, or at the 15 s cap. The timings
are under Muse wake word in menuconfig. What counts as speech is a mic
level, `CONFIG_HOMEHUB_WAKE_SPEECH_RMS`, set to 64 for this board: its
processed channel measured speech at RMS 100-420 and a quiet room at
5-20. If wakes are ignored as "no speech followed", lower it. The button still works while
listening: hold it for a push-to-talk turn instead.

To test: flash, pair, turn the wake word on in Device settings (or
`wake.on`), and say "Hey Muse, what time is it?". The serial log shows
`link.wake_word: wake word heard` and then the usual
`link.voice: recorded ...` line, and the reply appears in the Muse app.
The boot log's `link.wake_word: wake word ready` line says whether
listening is on.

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

- Boot: `link.satellite1: Satellite1 XMOS firmware 1.1.0 (pre-release 2.2)`,
  with no expected-version warning, and `XMOS status byte 3 raw 0x07` (all
  released, unmuted).
- Pairing in the Muse app, and the LED ring's status colours.
- Push-to-talk: turns on the default (left) mic slot are transcribed and
  answered.
- Wake word: "Hey Muse" fires, the note ends on silence and is
  answered, and a wake with no speech after it sends nothing.
- Vol+ and Vol-: the volume steps and the ring shows it; holding repeats.
  The tested unit's Vol+ switch is unreliable (some presses register late
  or not at all; its contacts chatter where Vol-'s are clean), which looks
  like that unit's hardware.
- Mute button: muting stops the microphones and unmuting resumes them.
- Speaker: given reply audio (from a text-to-speech provider outside this
  SDK, through `muse_tts.h`), replies play clearly and in full on a plain
  5 V supply, and the TAS2780 latches no faults.

Not checked yet: echo while the speaker plays (so
`voice_board_echo_cancelled()` stays false), reply latency over long
sessions, the PCM5122 line out and USB-C PD.

The XMOS needs a GPIO chip select with a setup delay. With the SPI
driver's hardware chip select the first clock edge comes too soon after
CS falls, and the XMOS's software SPI slave drops the first byte of every
transfer in both directions: the version reads back as garbage, and the
buttons and mute never update. The driver drives GPIO10 itself, with
10 µs of setup and 2 µs of hold. If the XMOS stops
answering, check this before anything else.

Never send the XMOS firmware's GPIO servicer commands (resource 211:
READ_PORT, WRITE_PORT and the bit commands). In v1.1.0-beta.2 their handler
uses a driver pointer that is never set, and after one such command every
SPI transfer returns `07 00 ...` until the XMOS is reset
([FutureProofHomes/Satellite1-XMOS#149](https://github.com/FutureProofHomes/Satellite1-XMOS/issues/149)).
The driver reads the buttons from the status frame instead. If it ever
finds the XMOS stuck like this, it resets it (once at boot, and at most
once every 10 s after that).

Host tests cover the XMOS SPI framing and chip select, version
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
5. Wake word: turn it on (`wake.on` or Device settings); "Hey Muse, what
   time is it?" fires, no crash, turn ends on silence.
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

Open questions (do not guess at them): TAS2780 loudness without a PD
contract; the unit's PCB revision (core rev5.1 / hat rev6.1 assumed). The
XMOS repeats each 16 kHz sample three times on the 48 kHz bus, so the
driver's average of each group of three is exact when aligned and a mild
low-pass otherwise.
