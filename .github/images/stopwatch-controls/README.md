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

# StopWatch control validation

Device framebuffer captures for the icon-only StopWatch controls, with USB at the bottom:

- Top-right blue key: microphone / PTT and pairing confirmation.
- Top-left yellow key: speaker toggle, with sound-wave and muted icons.
- Bottom-left red key: power / screen sleep-wake and hold-to-shutdown.

That is the Wi-Fi build. With live calls and on the Muse Gadgets BLE builds the yellow key talks and the blue key is the speaker, and the mic and speaker icons swap sides and colors with them.

The icons remain beside the physical keys on the face and reply layouts. Settings hides them so they do not cover controls. Status/name text is inside the round display's safe chord.

![StopWatch icon states](states.png)

These are **real framebuffer snapshots from the attached board**, captured with ESP-IDF 6.0.1 bench firmware. The 3x serial snapshots were reduced to the original 466x466 resolution with nearest-neighbor resampling. The sheet only adds headings around the unchanged framebuffers.

Boot, listening, thinking, reply-layout, error, and goodbye modes were selected with `>face=`. They demonstrate rendering, **not a real conversation, microphone capture, pairing, or confirmed PMIC shutdown**. `>ui=settings` selects the real settings tile; `>speaker=0/1` selects the stored speaker setting. A bench-only `>ui.demo=1` replaces the displayed gadget name with `MuseGadget-DEMO` without changing BLE identity or provisioning. No owner photo, hardware identifiers, credentials, or firmware binaries are included.

Reproduce with `MUSE_BENCH=1 tools/muse/board.sh build stopwatch` and the serial hooks described in `esp32/devices/README.md`; use `tools/muse/snap.py` sequentially with one serial consumer.

## Automated checks

- Full host suite: 218 tests passed, zero skips; includes 20 compiled production-code StopWatch control/input/UI/settings/power regressions, covering LED power-source transitions, failed reads/writes, and charge/rail preservation.
- ESP-IDF 6.0.1 bench and non-bench StopWatch builds: app fits the 4 MiB slot with 48% free; bootloader 66% free.
- Attached-board boot reaches `muse: ready` with 8 MiB PSRAM and the 466x466 UI.

## Hardware validation

The owner completed manual testing and reported that the controls worked well.
Isolated serial MP3 playback checks passed 4/4 (including speaker toggles),
and serial sleep/wake passed 3/3. The captures above remain rendering examples,
not recordings of that manual testing.

One earlier MP3 bench attempt produced a panic reboot and lost its backtrace
when native USB disconnected. Subsequent isolated repeats and the owner's
manual testing passed; this change does not claim to establish or fix the
cause of that earlier observation.
