# GIGA validation evidence — current and historical

## 0.6.0: live calls (on top of PR #568)

**Hardware, December 1 2026: the owner's board and phone, 0.6.0.** Image: app
SHA-256 `4fec2faa79704bcbb2e36a1ca0fa216cf9c1d40b2b5fbe287970eaa862e1fb08`,
build `src-6571e876f65a`; a clean rebuild reproduces it byte for byte.

- The owner forgot the board in the Muse app; the board erased its pairing.
- Fresh setup with the green confirmation brought it back online, with its
  token proof matched.
- A 47.8 s call: 604 frames received and decoded, 575 shown (12.0/s), 0
  damaged, no backlog; reply audio on the jack with 0 bad frames and no
  clipping (8 brief underruns, concealed); two push-to-talk turns sent whole.
- The main loop's longest protocol gap was 70 ms, with 0 controller-buffer
  waits and no crash record.
- The owner reported that the call went perfectly.

The earlier 0.5.21 call (same pipeline) showed 425 of 442 frames shown and 0
underruns. Only the application region was flashed (`0x08040000`, read back
first).

**Host gates.** The complete Linux gate (`tests/run_native.sh --sanitize`,
ASan/UBSan, 32-bit and thread variants, now including `tests/live_call`) passed
all 38 sections. That includes:

- the PDM capture worker with the call sink;
- pairing with both Bluetooth profiles;
- the ArduinoBLE reproduction gate with the official archive;
- the split-unit check (74 translation units in `src/shared`).

The portable suites also pass on macOS with clang ASan/UBSan. There, the PDM
worker's 20 s wall-clock case times out on the loaded Mac. The Linux machine
lacked the system sanitizer runtimes; the gate used the distribution's own
matching libasan/libubsan/libtsan 11.5.0 extracted to a temporary directory.

Earlier sections describe the 0.4.7 evidence.

The bench-verified runtime is 0.4.7, commit
`f88b997d72e00fb3ded0c6579072803f70656782`, on PR #539
`ae7869d53db45a860c6761396badafea0423f388`. Its application SHA-256 is
`c10f332a6625c50aae91f84082bce225ba959e206e5bb68edd11382b1b88586c`.
Later PR-preparation edits are separately built/tested and are not silently
substituted for that measured image.

## Current hardware evidence

- Real 0.4.6 phone handshake, fresh green-circle confirmation and provisioning
  succeeded. The owner confirmed exactly one community-device entry. BLE
  gadget advertising/service is absent; paired operation is radio-quiet.
- 0.4.7 retained saved pairing, verified TLS/Noise registration and authenticated
  466 x 466 personal avatar after the app-only update.
- A real 0.4.7 retest completed two voice notes including microphone restart;
  fresh readback recorded three captures, three submitted/completed notes,
  zero discarded captures, zero failures and zero dropped PCM. No FIFO,
  driver or HAL loss was recorded. The owner confirmed it works.
- PDM startup reached stage 14/result 0 with 60 MHz input and 2 MHz microphone
  clock. A preceding intermittent `pdm_start_failed` was not reproduced;
  its root cause remains unproven and startup diagnostics are retained.
- Protected bootloader/Wi-Fi fingerprints stayed unchanged, and the Mac sandbox
  was restored after each approved raw-USB update. No personal content is in
  source or the sanitized evidence.

A post-voice snapshot on November 30 at 9:58 PM Pacific measured 116,288 bytes
estimated free internal heap, 2,349,264 bytes free SDK SDRAM, largest block
2,181,456 bytes, and zero heap-allocation failures. Network worker stack peak
was 3,880/20,480 bytes; microphone worker 1,648/4,096; console 288/2,048. The
bounded logger had three discarded diagnostic records and no transport stalls;
that is not dropped microphone PCM. Do not reuse avatar-only memory numbers
as current voice-enabled headroom.

## Earlier evidence retained with its scope

The initial avatar/connectivity build passed an external 256 KiB allocation/free
probe, release-command gating, identity-only refresh, local reconnect, warm
restart and a 960.1-second soak (894 samples/3,572 advancing frames). These are
historical validations, not a new 16-minute soak of the current revision.

A real 0.4.3 note peaked at 158,068 queued bytes, above the old 131,072-byte
ring, and completed without loss; caption gestures and position changes were
observed. Scrolling has native model/input and independent draw/input coverage.
Both physical directions/scrollbar feel and cold power cycling were not
separately recorded as exhaustive passes.

## Software gates

Synthetic host tests cover the Link core with real OpenSSL vectors, account and
credential lifecycle, authenticated avatar decode/transport, two-slot storage,
setup/confirmation/advertisement payload, capture lifecycle, NDJSON projection
and causal reply binding, full-note upload backpressure, touch ownership,
scrolling, heap gates, logging and package safety. ASan/UBSan, TSan and 32-bit
cases are separate gates; a skipped or unsupported variant is not a pass.

The actual-adapter advertisement regression reproduced four flag failures on
0.4.5 and passed all 18 cases/136 checks after correction. Policy tests passed
789 checks. Current PDM driver tests retain PCM/wipe/error guards and check
start-stage snapshots across cleanup. Native HAL stubs/models cannot prove
real controller timing or a hardware root cause.

## Boundaries

This is a verified development port, not production qualification. Long radio
soaks, cold power/brownout/battery tests, acoustic-quality measurements and
exhaustive hardware owner-change scenarios remain separate. A built-in speaker,
camera, wakeword, OTA and the full LVGL Settings UI are not implemented;
live-call limits are in LIVE_CALL.md §5.
The original desktop checkout and all other SDK targets are preserved. No
public push or PR submission has occurred; the owner reviews the engineering
Markdown before submission.
