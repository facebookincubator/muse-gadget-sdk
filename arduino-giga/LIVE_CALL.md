<!-- Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. -->
# Live avatar calls on the GIGA R1 (0.6.0)

This change builds on PR #568 (firmware 0.4.7, commit `4523311`). It makes the
GIGA R1 + Display Shield a Muse Gadget for the Muse app's **live call** over
Bluetooth LE:

- The right-hand column becomes **CALL**, **PAIR** and **HOLD TO TALK**.
- CALL starts a call from the board. The call view shows the phone's live
  avatar video, decoded on the Cortex-M7 in software (H.264, tinyh264), with
  the call's subtitles.
- Muse's spoken reply plays on the 3.5 mm jack.
- Once the call is connected, the CALL button turns red and shows a hang-up icon.
- HOLD TO TALK during a call sends your voice into the call over Bluetooth
  (LC3).
- Outside a call everything works as in #568: Wi-Fi voice notes, avatar sync
  and the Link session.

All changes stay in `arduino-giga/`. The SDK's own sources (`mg_proto`,
`mg_play`, `mg_codec`, `muse_vstream`, `muse_vdec`, tinyh264, lc3fx, libsbc,
`muse_subs_core`) compile **unchanged** through one-line wrappers in
`src/shared/`. Two wrappers adjust their unit only:

- `sdk_mg_proto.c` reports the video credit from the GIGA's window.
- `sdk_mg_play.c` allocates its ring from the SDRAM arena.

`GIGA_BLE_GADGET=0` builds #568's profile: Bluetooth for setup only, silent once
paired, no calls.

## 1. What changed on top of PR #568

| Area | #568 (0.4.7) | This change (0.6.0) | Files |
|---|---|---|---|
| Bluetooth profile | Link setup only. Silent once paired. No MG service; the gadget flag is cleared. | Also a Muse Gadget. Setup declares `mgcommands`; the board serves musegadgets Control/Data, Battery and Nordic UART. Once set up it advertises musegadgets and keeps the phone's link. A Pair window alternates Link setup and musegadgets advertising every 1.5 s. | `GigaBlePolicy.h`, `GigaPairing.cpp`, `GigaGadget.cpp` |
| Protocol | none | SDK `mg_proto` with the GIGA's platform operations: notify, video, reply audio, live call, subtitles, token proof, link modes | `GigaGadget.cpp`, `src/shared/sdk_mg_*.c`, `src/ble/include/mg_token_proof.h` |
| Call control | none | Call model: idle → asked → connecting → live → ended, with end/problem banners. Limits: 30 s for an answer, 60 s connecting, 5 s without a picture. | `GigaCallLogic.h` |
| Video | none | 128 KB `muse_vstream` ring. A decoder worker decodes every frame (tinyh264 via `muse_vdec`). The newest picture becomes RGB565 in DTCM, is scaled 2x into the 480 × 480 canvas and presented by DMA2D. | `GigaVideo.*`, `GigaVideoBlit.h`, `GigaDisplay.cpp`, `src/shared/video/` |
| Reply audio | none ("no speaker") | 16 KB `mg_play` ring. A player thread decodes LC3/SBC, applies volume and a peak limiter, upsamples 16 → 48 kHz and writes to a DMA ring that drives the DAC on the jack. | `GigaJack*`, `GigaGadget.cpp` (`playerRun`), `src/shared/codec/` |
| Microphone | Wi-Fi voice notes only | A per-capture sink: a Wi-Fi note, or, while a call is connecting or live, the call's push-to-talk | `GigaCapture.h`, `GigaCaptureSink.cpp`, `GigaCapturePdm.cpp`, `GigaCapture.cpp` |
| Screen | IDLE / THINK / HAPPY demo buttons, PAIR and the grey circle | CALL (handset icon; amber CALLING; red HANG UP with a hang-up icon), PAIR / PAIRED, HOLD TO TALK. The call view has a calling screen, live video, subtitles, a local-avatar fallback and a call status panel. | `GigaDisplay.cpp`, `GigaUiLogic.h`, `GigaInput.cpp`, `GigaAudioUiLogic.h` |
| ArduinoBLE | RX-ring and disconnect-diagnostics patches | The diagnostics patch gains the HCI dispatch fixes. Two new patches: no-write-echo and rx-drop-count. The RX ring grows to 16 KB. (§3) | `patches/`, `tools/setup_ble.py`, `tools/build.sh` |
| Fatal errors | Mbed's default: red LED, board halts | `mbed_die()` stores a record in backup SRAM. The next boot prints `MG_GIGA LASTCRASH`. After 30 s of uptime the board resets itself instead of halting. | `GigaCrash.*` |
| Console | status, maintenance | Adds `call`, `call=0`, `call?`, `jack.tone`, `jack.line=1/0` and `volume=N`. Adds the `MG_GIGA GADGET`, `LINK`, `AUDIO` and `LASTCRASH` status lines. | `GigaConsole.cpp`, `GigaGadget.cpp` |
| Tests | #568's gate | `tests/live_call` (call logic, jack ring, upsampler/limiter, H.264 vectors) joins `run_native.sh`. Reproduction tests cover the new ArduinoBLE patches; UI tests cover the new column. | `tests/`, `tools/tests/` |

## 2. Data pipelines

### Phone → GIGA: commands, video and reply audio

```text
Muse app (phone)
  │  ATT writes: Control (commands), Data (bytes typed by change_data_type)
  ▼
Murata 1DX / CYW4343W ─HCI─► Cordio transport RX ring, 16 KB          ArduinoBLE (patched)
  ▼  BLE.poll(): main loop, and between drawing steps (at most every 2 ms)
ATT → BLEWritten handlers: copy into a 32 KB record ring; no protocol work in handlers
  ▼  drain(): main thread, under protoGuard
mg_proto_write()                                                       SDK, unchanged
  ├─ Control: live_call, stream_video, stream_audio, subtitles, token proof, ...
  ├─ Data, H.264 ─► muse_vstream ring, 128 KB SDRAM (credit: 4 KB in flight)
  │                  ▼ decoder worker (Normal): every frame; > 12 KB waiting → skip to a keyframe
  │                  ▼ newest picture → RGB565 in DTCM (one slot, replaced if not yet taken)
  │                  ▼ main thread: 2x blit + subtitle band → DMA2D present
  └─ Data, LC3/SBC ─► mg_play ring, 16 KB SDRAM
                     ▼ player thread (AboveNormal): 10 ms of frames → decode
                     ▼ volume (100 = +6 dB) → peak limiter → 16 → 48 kHz FIR (x3)
                     ▼ 160 ms DMA ring, 40 ms ahead → DAC1 dual mode, TIM4 → 3.5 mm jack
```

### GIGA → phone: push-to-talk, credit and acknowledgements

```text
HOLD TO TALK ─► PDM capture worker (AboveNormal): settling, signal checks, 100 ms pre-roll
  ▼ capture sink, chosen at the press:
  │   call connecting or live ─► call PCM ring, 4 s (64,000 samples)
  │   otherwise ───────────────► Wi-Fi voice note, as in #568
  ▼ main thread pttPump(): LC3 encode (SDK mg_codec), at most 200 ms of audio a pass
  ▼ mg_proto live turn: button_down, audio on Data, then button_up and stop_mic once the ring drains
  ▼ opNotify(): never waits for a controller buffer (refuses with ≤ 2 free; mg_proto retries)
  ▼ ArduinoBLE notification → controller → phone
Also sent: video/audio buffer_updates (credit), request_keyframe, the shown-frame
echo, and connection parameters (15 ms during a call, 30–45 ms after).
```

Talk turns are numbered. A release or cancel ends only its own turn. A press
and its release that arrive between two passes still end the turn. If the ring
fills (the link fell 4 s behind), the turn ends once the queued audio has gone
instead of staying open.

### Threads

| Thread | Priority | Owns |
|---|---|---|
| Main loop | Normal | Display, touch, HCI polling/ATT, `mg_proto`, push-to-talk encoding |
| Video decoder | Normal | H.264 decode and RGB565 convert; never waits for the display |
| Reply player | AboveNormal | Ring pops (under the lock), decode, gain/limiter, jack writes |
| PDM capture | AboveNormal | Microphone, as in #568 |
| Network worker | as #568 | Wi-Fi, TLS, Link, avatar, voice notes |
| USB logger | as #568 | Non-blocking diagnostic lines |

`protoGuard` (an RTOS mutex) serializes the protocol between the main thread and
the player. The player never notifies: a played-out stream goes back to the main
thread, which sends `stop_streaming`.

## 3. ArduinoBLE: four isolated patches

`tools/setup_ble.py` applies them to the official 2.1.1 archive and checks each
patched file's pinned SHA-256. Global installs are never touched.

1. **rx-ring** (from #568): the HCI receive ring's size becomes a build
   setting. `build.sh` now passes 16384 instead of 8192.
2. **disconnect-diagnostics** (extended):
   - Packets still in flight are cleared at Disconnection Complete. Stock
     ArduinoBLE leaked them, and `sendAclPkt()` eventually waited forever.
   - Dispatch is re-entrant. Packets are dispatched from a copy, a complete
     L2CAP PDU leaves the reassembly buffer before dispatch, and fragments are
     bounded.
   - A poll nested inside a dispatch queues ACL data in an 8 KB ring instead of
     dispatching it.
   - Buffer waits use `poll(1)` and are timed.
   - A Command Complete's return parameters are kept in the class.
   - Connection parameters are recorded.
3. **rx-drop-count** (new): counts the receive chunks the ring had no room for
   (`hci_rx_drops`).
4. **no-write-echo** (new): stock 2.1.1 stores a central's write with the public
   `writeValue()`, which also **notifies the value back** to the subscribed
   phone. Every Control and Data write the phone made came straight back:
   - Muse's reply audio returned as if it were the device's microphone, so the
     answer was heard as a new question.
   - Link traffic doubled.
   - The main loop stalled on controller buffers for up to 1.6 s.

   The patch stores the value and fires `BLEWritten` without notifying.

### What this controller allows

The GIGA's controller answers LE Set Data Length and LE Set PHY with 0x01
(unknown command): no 251-byte packets and no 2M PHY. Every 182-byte write
crosses the air as seven 27-byte packets. The measured throughput is about
6.7 KB/s at a 15 ms interval. The SDK's ESP32 boards reach about 870 kb/s with
2M PHY and longer packets, and run video at 30 fps.

So the GIGA caps the video credit at 4 KB in flight. It suggests 240 × 240 at
24 fps / 400 kb/s, and the phone's encoder adapts down to what the link carries.

## 4. Measured (0.6.0, the owner's board and phone, Dec 1 2026)

The owner forgot the board in the Muse app, set it up again, then made a call.
Image: app SHA-256 `4fec2faa79704bcbb2e36a1ca0fa216cf9c1d40b2b5fbe287970eaa862e1fb08`,
build `src-6571e876f65a`. A clean rebuild reproduces it byte for byte.

| | |
|---|---|
| Forget, re-pair | The phone's Forget erased the pairing. Setup and the green confirmation brought the board back online, with its token proof matched, about a minute after the Forget. |
| Call | 47.8 s, ended by the phone; two push-to-talk turns, both sent whole (0 dropped, 0 discarded captures) |
| Video | 604 frames received, 604 decoded, 575 shown (12.0/s); 28 replaced by a newer picture before display; 0 damaged; no backlog at the end |
| Per frame | Decode 9.5 ms typical (60 ms max); convert 4.6 ms; 2x blit 7.3 ms; present 10.0 ms |
| Link | Phone requested 240 × 240 @ 24 fps / 300 kb/s and delivered 12.6 fps; 15 ms interval during the call |
| Main loop | Longest protocol gap during the call 70 ms; 0 controller-buffer waits; 9 deferred packets; 0 receive drops |
| Reply audio | 1,576 frames, 0 bad frames, no clipping (peak 14,539); 8 brief underruns, concealed |
| Health | No crash record; 2.58 MB SDK arena free afterwards (largest block 2.33 MB) |

The 0.5.21 build had the same data pipeline. Its call showed 442 of 442 frames
decoded, 425 shown (13.3/s) and 0 underruns.

Before the stage 1 and stage 2 fixes, the 0.5.19 build showed:

- about 4.4 frames per second decoded of the 9.4 the phone sent, with about
  22 s of video queued behind the audio;
- 213 controller-buffer waits;
- main-loop gaps up to 826 ms.

Until 0.5.20, the write echo (§3) also made Muse's answer come back as the next
question.

## 5. Known limitations and follow-ups

- **Link throughput** (~60 kb/s total) bounds the video at about 14 fps, and
  lower while Muse speaks (its voice takes 32 kb/s).
- **Side panels** repaint once a second (up to 123 ms measured, `sides_us_max`),
  and up to 10 times a second while HOLD TO TALK is held, which causes a visible
  hitch.
  The next step is to redraw only what changed.
- **Talk-over:** the SDK's barge-in echo rule (`mg_proto_barge_pause` at
  touch-down) is not called. This matters with speakers in line mode, not with
  headphones.
- **Turn edges:**
  - `button_up` goes when the turn's audio has drained, not at release.
  - About 400 ms at the start of a hold (arming and microphone settling) is not
    sent.
- **First keyframe:** one over 8 KB would be cut by the first credit. Observed
  frames stay under 3.5 KB.
- **Flushes:** a flush (barge-in) has no fade, so a click is possible.
- **HCI edge cases:**
  - A disconnect during a controller-buffer wait, or a lost Number Of Completed
    Packets event, can leave packets counted.
  - Nested HCI commands can misreport the outer one.
  - Neither was seen in testing.
- **Jack output:** the jack is the bare DAC, with no amplifier and no
  DC-blocking capacitor. The output buffer is off by default (headphone-safe,
  quiet). `jack.line=1` (RAM only) is for line inputs and amplified speakers.
- **Re-pairing:** a board set up under 0.4.x must be forgotten on the phone and
  set up again to become a Bluetooth gadget.
- **Diagnostics:** printing them holds the protocol lock, which matters only
  while the console is polled.

## 6. Cleanup before this PR

- Removed the request_streaming retries. They were added while the echo bug
  confused the phone, and the phone streams on its own in a call.
- Removed the DLE/PHY requests and their event recording.
- Removed per-write framing traces and debug-only counters.
- Made the credit window a constant (4 KB).
- Bug fixes:
  - A connect record carries its own handle, so a fast reconnect never loses it.
  - Notifications never poll HCI from inside a protocol call, and a value the
    MTU would cut is refused whole.
  - A played-out reply is finished once (it used to reopen every 4 ms and could
    end the next reply early).
  - A flush's buffer_update is sent even with no stream open.
  - The owner's Forget runs after the protocol call that asked for it.
  - A decoder that cannot get memory ends the stream from the device side.
  - The crash handler uses static storage and a non-wrapping uptime.
  - Blit timing no longer includes a protocol pass.

## 7. Validation

- **Host, macOS (clang, ASan/UBSan):** UI controls, live call, caption
  scrolling, audio capture logic and network policy pass. The PDM worker's 20 s
  wall-clock case times out on the loaded Mac; the Linux gate covers it.
- **Host, Linux (`tests/run_native.sh --sanitize`):** see `VALIDATION.md`.
- **ArduinoBLE reproduction:** `tools/tests/test_setup_ble.py` passes with the
  official archive. Patched files match their pins byte for byte.
- **Hardware:** calls on the owner's board and phone (§4). Only the application
  region is flashed (`0x08040000`); the bootloader, Wi-Fi firmware and user
  partition are untouched.
