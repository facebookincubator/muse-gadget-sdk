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

# AI Toy (AIT1) audio

Push-to-talk to Muse, the reply on the speaker, and the audio driver under
them, in `components/aitoy_audio`. The shared BLE core
(`esp32/components/muse_gadget_ble`: `mg_voice`, `mg_play`, `mg_codec`)
encodes the mic in the format the Muse app asks for (SBC or LC3) and decodes
the reply; this component feeds it the mic, plays what it decodes, and drives
the board's ADC, DAC and amp.

## Hardware

| | |
|---|---|
| Mic | the capsule on CN7, pseudo-differential into MIC1 (ADC left) |
| Echo reference | MIC2 (ADC right) hears the DAC's own output through a resistor divider; nothing else is wired to it |
| Speaker | DAC left, differential, into the HT6873 class-D amp |
| Amp enable | GPIO 50, high = on (`CONFIG_AE_PA_CNTRL_GPIO` when set) |
| Format | 16 kHz mono 16-bit, 10 ms frames; ADC and DAC on the same crystal clock |

## Push-to-talk

S2 (KEY2, P12) is the talk key.

- **Touch-down:** a reply that is playing pauses at once, the mic dot comes on
  (docs/ui.md), and the mic is kept from the touch-down on.
- **Tap** (lifted before 250 ms): nothing is sent; the reply picks up where it
  paused.
- **Hold 250 ms:** the turn opens once the key reports it still down at its
  250 ms mark (a tap whose release is reported after the 250 ms audio opens
  nothing): the key's `button_down`, the audio from the touch-down on, then
  live audio. Before anything leaves, the mic dot must be
  on a lit panel (600 ms at most); if it isn't, the turn ends and nothing is
  sent. The eyes listen and follow the mic level.
- **Release:** `button_up` at once, 200 ms more audio, then `stop_mic`. A turn
  held under 300 ms isn't kept.
- **Limits:** a turn ends by itself after 30 s over Bluetooth (the shared
  core's longest utterance), 20 s for a Wi-Fi voice note, or when the mic
  stops delivering frames for 300 ms; its release then sends nothing more.
  If the talk key's events back up past their 16-place queue (the voice task
  held up), the press they belong to is cancelled: a press not yet a turn
  sends nothing, a turn ends there. If the app switches push-to-talk off while
  a turn streams to it (`set_settings` `push_to_talk_enabled` 0, or a new
  token proof), the turn ends at once with nothing more of it: no frame goes
  after it, the pre-roll's included, and its end keeps nothing (the encoder's
  last partial frame is encoded and discarded, never sent), whichever way it
  ends (its release, a new press, the mic stalling, lost key events). The
  shared core tells the switch where it makes it (an off and an on in one
  write, or in one pump of queued commands, included), and the press's turn is
  cut there, whether it streams live or is still held for the app's token
  proof: what the core still holds of it (the held turn, audio waiting for the
  link) goes unsent, and a dropped held turn's release with it (its
  button_down was dropped too), and it stays cut if push-to-talk comes back
  on; each frame and the end check the cut in the protocol-lock hold that
  hands them over. Already off when the press reaches its 250 ms mark, nothing
  opens at all (no `button_down`, no capture, no buzz). The turn reports the
  end it had (not kept, once cut). A press is cut by any switch to off from
  the moment it begins, its route's own look at push-to-talk included, and by
  a new connection (the phone's link changing): it never claims the speaker,
  opens, sends or ends anything on a link it didn't begin on, and a press
  already cut claims nothing (the reply playing goes on); a claim a press took
  is always released with its turn, whatever the link is by then (the release
  sends nothing; replies play again). A held press's button_down and button_up
  go as a pair: when the held turn its button_down went into is dropped before
  it is released (the cut, a failed proof, an earlier capture's staleness
  bound coming due, even as the button_down is queued, the link), its release
  goes nowhere either (a button_down the core queued outside an expired turn
  went live, and its release goes), and a release goes only on the connection
  its button_down went on; and its end then leaves whatever earlier capture
  still waits in front of it alone.
- **A capture the app starts** (`start_mic`) runs until the app stops it, or
  30 s; the mic dot check applies to it too, and its audio starts once the dot
  is on the panel (nothing recorded before that is sent). A key press
  meanwhile is only a gesture. One the app starts while a press's turn is
  still held for its token proof is held inside that turn, and if push-to-talk
  goes off then, it goes unsent with the press.
- **A host's 1200-baud restart** (docs/storage.md) is refused while the mic
  is on; once one is decided, a press or a capture the app asks for doesn't
  start (nothing is sent) until the reset.

Where a turn goes is decided once, at the touch-down: to the Muse app over
Bluetooth when it takes push-to-talk; else, when the toy's own Wi-Fi session
to Muse is up, as a voice note over it (docs/wifi.md); else nowhere, and the
eyes say why ("Phone not connected", or "Phone has no internet" when the phone
reported no network). This board has no offline clip queue.

Mic audio goes only to a central that passed this connection's token proof
(the shared core holds it until then), as on the other gadgets. Bench builds
(`tools/build.sh --bench`) open it to any central.

## Reply playback

The reply stream from the app is decoded by the shared player, trimmed for
clock drift, concealed over gaps and written to the speaker in 10 ms pieces;
the speaker holds 30 ms or less after a write. A talk press silences the
speaker within a few milliseconds and keeps the unplayed samples, so a tap
resumes the reply without a gap.

## Speaker, amp and volume

The DAC runs whenever the audio path is up, muted and playing silence; the
amp is off until the first audible sample. The amp goes off again after
200 ms of silence, or 3 s while a capture or a reply stream is still open;
the DAC mutes before it and unmutes after.

Volume 0-100 maps onto the DAC's digital gain, 1 dB steps, 100 being Beken's
loudest setting for this amp; changes ramp 1 dB per 10 ms; 0 fades out and
turns the amp off.

| Volume | 1 | 25 | 50 | 60 | 75 | 100 | 0 |
|---|---|---|---|---|---|---|---|
| dB from 100 | -32 | -24 | -16 | -13 | -8 | 0 | off |

The app's mic gain (1-100) maps onto the ADC's digital gain: 1 is -12 dB, 50
is the board's tuned +3 dB, 100 is +15 dB.

## Echo cancellation

Beken's AEC (`aec_v3_algorithm`, with MIC2 as its reference) runs while a
reply stream is open or the toy's own sound plays, and for 500 ms after;
once on, it stays on to the end of a capture. An ordinary turn doesn't need
it: the press silences the reply first. The CPU runs at 480 MHz while it is
on. `aud aec on|off|auto` overrides it.

## Console words

On the UART shell (`aud <word>`, or `ap_cmd aud <word>` from the CP's) and the
Nordic UART line console. Settings made here are RAM only. In a release build
the Nordic UART takes them only from a central that passed this connection's
token proof: before it, it takes only `mg`, `ota?` and `wifi?` and answers
anything else `@? <word>: proof required`.

| Word | What | Builds |
|---|---|---|
| `aud`, `aud status` | volume, DAC gains, amp state, MIC1's settings, frame and underrun counts, AEC state and cost, push-to-talk counters | all |
| `aud vol N` | speaker volume 0-100 | all |
| `aud mic LEVEL` | the mic gain level (0: the board's own) | all |
| `aud aec on\|off\|auto` | the AEC's mode | all |
| `aud ana CODE`, `aud dig DB`, `aud mode diff\|se`, `aud dc on\|off` | MIC1's analog gain code, the ADC's digital gain, single-ended or differential MIC1, the DC blocker | bench |
| `aud tone [hz] [dbfs] [ms] [vol]` | a tone on the speaker (default 1000 Hz, -20 dBFS, 500 ms, volume 20), not while a reply plays | bench |
| `aud key down\|up`, `aud key tap [ms]` | presses the talk key | bench |
| `aud clip load\|d\|end\|arm N [hold]\|off\|clear\|?` | a stored clip (16 kHz mono, 0.5-5 s, sent as base64 lines with a CRC-32) that feeds the next N armed presses instead of the mic | bench |
| `aud selftest` | silent check: the amp held off while the DAC plays 1 kHz into MIC2; PASS when the tone is there at the right frequency; prints the loop latency; not while a reply plays | bench |

A release build answers the bench words `aud <word>: a bench build word`; the
stored clip's code is in bench builds only.

The stored clip: `aud clip load BYTES CRC32`, then `aud clip d OFFSET BASE64`
lines (each answered `@clip ok FILL`, or `@clip resend FILL` after a gap), then
`aud clip end` (`@clip stored ...` when the length and CRC match). `aud clip
arm 1` arms the next press; with `hold`, silence follows the clip until the
key's release, else the clip's end is the release. An armed press with no clip
stored is refused and sends nothing.

## Check it

- Host: `components/aitoy_audio/test/run_host.sh` (plain `cc`): the
  push-to-talk state machine as the release and the bench builds compile it,
  the stored clip (bench), the AEC's gate, the "can't reach Muse" rules and
  the turn's face timer (thinking or responding goes idle after 120 s without
  another assistant state), and the board's glue (`aitoy_mg.c`) against
  push-to-talk on stand-ins for the BLE core. On a release build an unproven
  central's `thinking` and `responding` move nothing (not the eyes, not the
  face timer, not Wi-Fi), and a proven one's `responding` counts as a turn
  streaming (Wi-Fi's background retries and node scans wait for it) only while
  its token proof stands: a new challenge or a failed re-proof ends the hold
  within a worker round (`components/muse_gadget/host/run.sh`'s BLE checks). A
  bench build trusts every central.
- Board (bench build): `aud selftest` prints PASS; `aud tone` is heard; hold S2
  and the mic dot shows, the eyes listen, the app shows the turn.
