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

# xplat: the C every SDK shares

Code that builds the same on every board and on the host, kept in one copy.
The ESP32 and Zephyr SDKs build it from here; don't copy it into an SDK.

| Directory | What it is | Host tests |
|---|---|---|
| [`liblc3`](liblc3) | Google's LC3 codec | `tests/run_tests.py` |
| [`lc3fx`](lc3fx) | Fixed-point LC3 for MCUs without a fast FPU | `tests/run_tests.py` |
| [`libsbc`](libsbc) | Google's SBC codec | `tests/run_tests.py` |
| [`tinyh264`](tinyh264) | The Android Open Source Project's H.264 decoder | `esp32/tests/test_tinyh264_*.py` |
| [`libvpx_vp8`](libvpx_vp8) | libvpx's VP8 decoder, trimmed | `esp32/tests/test_libvpx_vp8.py` |
| [`mg_link_setup`](mg_link_setup) | Muse Link setup and the token proof, device side | `mg_link_setup/tests/run.sh` |
| [`mg_device_session`](mg_device_session) | Sealed device-session credentials | `mg_device_session/tests/run.sh` |
| [`mg_rng`](mg_rng) | A CSPRNG seeded from counted noise (experimental) | `mg_rng/tests/run.sh` |

`include/rv_xpulp.h` has the RISC-V Xpulp helpers and their plain-C twins.
`tests/` and `tools/` hold the codecs' tests and tools, and
[`PORTING-PERF.md`](PORTING-PERF.md) says how to port the codecs to a new MCU
for speed.

CI runs the codecs' tests, target builds and fuzzing in
`.github/workflows/xplat.yml`, and each library's `tests/run.sh` in
`.github/workflows/xplat-libraries.yml`.

Third-party code keeps its upstream license and header; the root
[`README.md`](../README.md) lists each one.
