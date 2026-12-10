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

# Seeed reSpeaker XVF3800 with XIAO ESP32-S3 (experimental)

This Link-only voice profile adds push-to-talk voice notes, and live voice
calls when built with them. Hold XIAO BOOT to record and release to send.
Replies appear as text in the Muse app. The XVF3800's 12-LED ring shows
the status colours, and the larger board's mute switch and amplifier stay
under the XVF3800's control.

## Hardware and XMOS firmware

Use only the reSpeaker XVF3800 SKU with a pre-soldered XIAO ESP32-S3, 8 MB
flash and 8 MB octal PSRAM. Versions without XIAO are not supported. Attach
the XIAO antenna and use 2.4 GHz Wi-Fi.

Install Seeed's `respeaker_xvf3800_i2s_slave_v1.0.9_16k.bin` baseline image,
or a documented compatible newer same-major 16 kHz I2S-slave image. USB-audio,
48 kHz and I2S-master images are out of scope. Keep the stock two-channel
output routing. The ESP32 accepts firmware with the same major version and a
minimum version of 1.0.9, but VERSION alone does not establish the interface,
channel routing or image family.

The ESP32 supplies the I2S clocks at 16 kHz with stereo 32-bit Philips slots.
Capture uses the left slot; firmware 1.0.7 and later carry ASR beam 0 on both.
The driver does not reset XMOS, rewrite output routes, save XMOS configuration
or claim verified echo cancellation. Flashing the XIAO does not update XMOS.

| Signal | XIAO GPIO |
|---|---|
| I2S BCLK | 8 |
| I2S WS / LRCLK | 7 |
| I2S data out (ESP32 to XVF3800) | 44 |
| I2S data in (XVF3800 to ESP32) | 43 |
| I2C SDA | 5 |
| I2C SCL | 6 |
| XMOS I2C address | `0x2C` |
| AIC3104 codec address | `0x18` |

The XIAO is the I2S master; the XVF3800 runs the 16 kHz I2S-slave firmware and
drives its own 12-LED ring and amplifier. USB goes to the small XIAO board
(`303a:1001`).

References: [vendor source and firmware](https://github.com/respeaker/reSpeaker_XVF3800_USB_4MIC_ARRAY),
[XIAO setup](https://wiki.seeedstudio.com/respeaker_xvf3800_xiao_getting_started/),
[I2S](https://wiki.seeedstudio.com/respeaker_xvf3800_xiao_i2s/) and
[I2C control](https://wiki.seeedstudio.com/respeaker_xvf_3800_i2c_list/).

## Build and flash

Use ESP-IDF v6.0.3. From `esp32/`:

```sh
tools/board.sh seeed-respeaker-xvf3800 build
```

Set your [SDK token](https://gadgets.muse.ai/settings/sdk-tokens) under ESP32
Device SDK, then rebuild and flash:

```sh
tools/board.sh seeed-respeaker-xvf3800 build
tools/board.sh seeed-respeaker-xvf3800 flash /dev/cu.usbmodemXXXX
```

Use the actual port. Linux normally exposes `/dev/ttyACM0` and Windows a
`COM` port; `tools/board.sh` is bash, so on Windows run it in Git Bash or call
`idf.py` with the same `-B build-seeed-respeaker-xvf3800`,
`-DIDF_TARGET=esp32s3` and
`-DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.seeed-respeaker-xvf3800"`
arguments. See the [flashing guide](../AGENTS.md#flash) before replacing
firmware.

## Pairing and controls

In Muse, turn on **Allow community devices** (Settings > Devices > Developer mode)
and add
`MuseGadget-xvf3800-XXXXXX`. Press XIAO BOOT when prompted and finish Wi-Fi
setup. With the XIAO silver label facing you and USB-C at the top, BOOT is the
small button marked **B** to the right of USB-C. **R** resets the ESP32.

- Hold XIAO BOOT to record and release to send a voice note.
- With live voice calls built in (`CONFIG_MUSE_REALTIME_VOICE`, off by
  default), tap it (release within 0.3 s) to start a call; tap again to hang
  up.
- The 12-LED ring shows the status: orange breathing while advertising, blue
  while Wi-Fi and the session come up, green for a few seconds when connected,
  then dark; yellow blinks when the link drops and red blinks on an error.
- The larger board's hardware mute is read through X0D30, the latched state
  the Mute button toggles. Muted or unreadable audio is dropped after every
  capture chunk as well as before a turn.
- While hardware mute is active, XIAO BOOT keeps its setup role. A five-second
  hold forgets pairing and Wi-Fi.
- X0D31 controls the amplifier, active low. Initialization turns it off.
- Volume spreads 1-100% evenly in dB from -36 dB (DAC attenuation) to +9 dB
  (the AIC3104 output stages' gain), the range of Seeed's
  [volume example](https://wiki.seeedstudio.com/respeaker_xvf3800_xiao_volume/);
  0% mutes the DAC. It does not rewrite output routes.
- Calls remain half duplex because this profile does not claim a verified AEC
  playback-reference route.

## Wake word (hands-free)

Say **"Hey Muse"** and then your question, with no button press. This
profile compiles in the SDK's wake word (`components/muse_wakeword`, the
same model and runner as the full UI), but listening is **off until you turn
it on at the device**: press the Mute button three times within 2 s. If
BOOT is reachable (no case), muting and then double-pressing BOOT does the
same. The ring shows the new state for a moment: all blue for on, a single
blue LED at the top for off. Do the same to turn it off again. Three
presses leave the mics muted if they started unmuted: press Mute once more
to use it. The choice is kept across restarts. Muse can turn
listening off (`wakeword.disable`) but never on, and unpairing turns it
off.

While listening is on, the device listens only once it is paired and
unmuted, the same guard as the button. After "Hey Muse" it waits up to
2.5 s for you to start talking; if you don't, nothing is sent. Once you
talk, the note starts with up to 1 s of the audio before your speech (so
it usually includes the wake word), and ends about 0.7 s after you stop
talking, or at the 15 s cap. The timings are under Muse wake word in
menuconfig (`CONFIG_MUSE_WAKEWORD_START_TIMEOUT_MS`,
`CONFIG_MUSE_WAKEWORD_END_SILENCE_MS`). The button still works while
listening.

To test: flash, pair, press Mute three times, unmute, and say "Hey Muse,
what time is it?". The serial log shows `link.wake_word: wake word heard`
and then the usual `link.voice: recorded ...` line, and the reply appears
in the Muse app. The boot log's `link.wake_word: wake word ready` line says
whether listening is on.

## Troubleshooting

| Symptom | Check |
|---|---|
| No serial port | A USB **data** cable; hold BOOT, tap RESET, release BOOT; drivers |
| No sound | JST speaker seated; amp X0D31 low; volume; log `XVF3800 firmware 1.0.9` |
| Ring stays dark | I2C wiring on GPIO5/6; log `LED status ready: XVF3800 12-LED ring` |
| No pairing | **Allow community devices** on in Muse; 2.4 GHz Wi-Fi; valid SDK token; press BOOT |
| Button not detected | The overlay uses XIAO BOOT on GPIO0, active low. For an active-high button module set `CONFIG_HOMEHUB_BUTTON_ACTIVE_HIGH`, and `CONFIG_HOMEHUB_BUTTON_POWER_GPIO` if a GPIO powers it |
| Mic silent | Try the other I2S slot (`s_raw[2 * i + 1]`) in `voice_board_xvf3800.c` |

Useful log lines:

```
link.xvf3800: XVF3800 firmware 1.0.9; 16 kHz I2S slave, ESP32 is master
link.led: LED status ready: XVF3800 12-LED ring (I2C 0x2c)
link.voice: ready
link.ble: advertising as MuseGadget-xvf3800-XXXXXX
```

## Validation limits

Host tests cover control framing, version policy, pin configuration, PCM
conversion, mute and amplifier policy, volume and failure behavior.

On one unit with the 1.0.9 I2S-slave image, pairing and Wi-Fi join, the ring's
status colours, hold-to-record with an audible reply on the JST speaker, and
tap-to-call with tap-to-hang-up were checked. Mute during capture, the volume
range and a long-idle reconnect were not re-checked for this change. Clean
builds do not establish audible channel content, timing or echo cancellation,
which remains unverified.

The "Hey Muse" wake word was checked on one unit in a case that leaves only
Mute reachable: pairing with the wake word compiled in, Mute pressed three
times turning listening on and off with the ring feedback, a "Hey Muse"
turn ending on silence and answered, and a wake with no speech after it
sending nothing. The SDK's speech level (`CONFIG_HOMEHUB_WAKE_SPEECH_RMS`,
512) worked here; the FutureProofHomes Satellite1's quieter processed mic
needed 64. If wakes are ignored with "wake ignored (no speech followed)" in
the log, lower it. The BOOT double-press opt-in was not tried on this board.
