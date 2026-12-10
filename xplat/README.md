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

# xplat: C shared across the SDKs

Code that builds the same on every board and on the host, kept in one copy.
An SDK that uses a directory here builds it from here; don't copy it into an
SDK.

| Directory | What it is | Built by | Host tests |
|---|---|---|---|
| [`liblc3`](liblc3) | Google's LC3 codec | ESP32, Zephyr | `tests/run_tests.py` |
| [`lc3fx`](lc3fx) | Fixed-point LC3 for MCUs without a fast FPU | ESP32: the default on chips without an FPU; a board's overlay can select it elsewhere (ESP-Mosaico) | `tests/run_tests.py` |
| [`libsbc`](libsbc) | Google's SBC codec | ESP32, Zephyr | `tests/run_tests.py` |
| [`tinyh264`](tinyh264) | The Android Open Source Project's H.264 decoder | ESP32 | `esp32/tests/test_tinyh264_*.py` |
| [`libvpx_vp8`](libvpx_vp8) | libvpx's VP8 decoder, trimmed | ESP32 | `esp32/tests/test_libvpx_vp8.py` |
| [`mg_link_setup`](mg_link_setup) | Muse Link setup and the token proof, device side, for gadget SDKs without their own | No SDK here: ESP32 and Zephyr have their own Link setup and token proof, and take only its `include/mgls_crypto.h` for the seal | `mg_link_setup/tests/run.sh` |
| [`mg_device_session`](mg_device_session) | Sealed device-session credentials | ESP32 (layers 1 and 2), Zephyr (layer 1, the seal) | `mg_device_session/tests/run.sh` |
| [`mg_rng`](mg_rng) | A CSPRNG seeded from counted noise (experimental) | None: no board here uses it | `mg_rng/tests/run.sh` |
| [`mg_ble_core`](mg_ble_core) | The musegadgets BLE protocol with no Bluetooth stack in it, and its port | ESP32 (the NimBLE glue is `esp32/components/muse_gadget_ble`) | `mg_ble_core/tests/run.sh`, the `esp32/tests` modules its README lists |
| [`muse_vstream`](muse_vstream) | The video receive ring every transport fills | ESP32 | `esp32/tests/test_mg_ble.py`, `test_muse_video.py`, `test_video_*.py` |

`include/rv_xpulp.h` has the RISC-V Xpulp helpers and their plain-C twins.
`tests/` and `tools/` hold the codecs' tests and tools, and
[`PORTING-PERF.md`](PORTING-PERF.md) says how to port the codecs to a new MCU
for speed.

CI runs `tests/run_tests.py` (liblc3, lc3fx, libsbc and `include/rv_xpulp.h`),
the codecs' target builds and the decoder fuzzing in
`.github/workflows/xplat.yml`. The tinyh264 and libvpx_vp8 host tests run with
the ESP32 host tests (`.github/workflows/esp32.yml`), as do mg_ble_core's
and muse_vstream's behavior tests, and each library's `tests/run.sh` runs in
`.github/workflows/xplat-libraries.yml`.

Third-party code keeps its upstream license and header; the root
[`README.md`](../README.md) lists each one.
