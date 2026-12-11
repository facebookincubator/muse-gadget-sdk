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

# Muse Gadget SDK for Arduino GIGA R1 WiFi (`arduino-giga/`)

An Arduino library and example sketches that run the Muse Gadget SDK on an Arduino GIGA R1
WiFi with the GIGA Display Shield. [PORTING.md](PORTING.md) is the technical
reference for hardware, architecture/dataflow, source delta, measured memory and limits.

The implemented feature set includes:
- the SDK's own RGB565/A8 avatar renderer. The normal avatar is the default and pixel style is
  opt-in.
- BLE Link setup with on-screen physical confirmation.
- the Muse app's live avatar call over Bluetooth (CALL): the phone's avatar video
  decoded on the board, the call's subtitles, the reply audio on the 3.5 mm jack
  and push-to-talk into the call. See [LIVE_CALL.md](LIVE_CALL.md) for what this
  adds on top of PR #568 and how the data moves. `GIGA_BLE_GADGET=0` builds the
  earlier setup-only profile; see [BLUETOOTH_PRESENTATION.md](BLUETOOTH_PRESENTATION.md).
- Wi-Fi, the account API, verified TLS to `/v1/noise`, the Noise XX Link session, and
  `link.register` / heartbeat / invoke.
- avatar sync over the Gadget API, kept in RAM only.
- shield-microphone hold-to-talk voice notes, text replies and FPS. Start-stage
  diagnostics are documented in [PDM_START_DIAGNOSIS.md](PDM_START_DIAGNOSIS.md).
- bidirectional swiping and a draggable scrollbar for long reply captions;
  see [CAPTION_SCROLL.md](CAPTION_SCROLL.md).

The ESP32, portable and xplat trees and the phone app are not changed by this target.

## Source baseline

Development was validated on PR #539 commit
`ae7869d53db45a860c6761396badafea0423f388`; the target also builds against current
SDK `main`. Put `arduino-giga/` at the SDK repository root. Shared Noise, setup
and built-in-renderer wrappers use the existing `esp32/`, `portable/` and
`protocols/` directories.

`third_party/sdk_avatar/` pins the validated RGB565/A8, matte and cache/decoder
helpers that current `main` changed or removed. The target-local Gadget identity
parser is separate. This preserves GIGA behavior without restoring those helpers
to ESP32 or requiring PR #539 to merge; see the subset's `PROVENANCE.md`.

**Status.** This is a development port. Host tests and Cortex-M7 builds pass. Hardware
validation (pairing, sync and long-running behaviour) is tracked separately, so nothing here
claims production readiness.

**This directory holds source only.** It contains no credentials, Wi-Fi settings, SDK tokens,
device identities, personal avatar assets, NVS or flash backups. Keep it that way: local
agent/editor settings such as `.claude/` are excluded through `.gitignore` and must never be
packaged.

## Layout

| Path | What |
|---|---|
| `src/Giga*.{h,cpp}` | Platform adapters, including display, touch, storage, config, crypto, pairing, network runtime (`GigaNetwork`), Muse protocol logic (`GigaMuse`) and Mbed TLS/HTTP adapters (`GigaMbedIO`) |
| `src/core/` | Platform-neutral Link core (Noise session, WebSocket framing). See its README. |
| `src/account/` | Account API, device tokens, VM list and register JSON. See its README. |
| `src/avatar/` | Gadget API avatar client and the SDK WebP decoder wrappers. See its README. |
| `src/shared/` | One-line wrappers that compile shared SDK sources unmodified |
| `third_party/` | cJSON 1.7.19, the licensed libwebp 1.6.0 decoder subset, main's Gadget identity parser, and the public Mozilla CA bundle |
| `patches/` | Isolated framebuffer, ArduinoBLE, PDM lifecycle/start-diagnostic and optional AdvancedAnalog patches; global installs remain unchanged |
| `examples/` | `GigaMuse` (the runtime), plus bring-up/maintenance sketches (`RendererBringup`, `RuntimeBringup`, `CryptoValidation`, `StorageInitialize`). Read each sketch's header before flashing it. |
| `tools/` | Dependency preparation (`setup_core.py`, `setup_ble.py`, `setup_pdm.py`, optional `setup_adc.py`), `build.sh`, source hashing/packaging and bounded validation helpers |
| `tests/` | Native (host) tests |

## Reproducing the toolchain

Requirements: Arduino CLI 1.6.0, plus an existing Arduino data directory that has the
`arduino:mbed_giga@4.6.0` package index and the downloaded official core archive
(`ArduinoCore-mbed-giga-4.6.0.tar.bz2`) with its tools installed (GCC 7 2017q4 for Arm).

`tools/setup_core.py` builds a separate, patched core install and never modifies the source
install. It works in this order:
1. It checks the archive against the SHA-256 in the pinned package index.
2. It extracts the archive with a strict extractor:
   - single top directory;
   - no absolute or `..` paths;
   - no devices or FIFOs;
   - hardlinks and symlinks only when they resolve inside the core, with no cycles or escapes;
   - no entry below a link.
3. It applies `patches/mbed-giga-4.6.0-framebuffer-reserve.patch`. The patch only acts when
   the build defines `MG_GIGA_FIXED_480_800_FRAMEBUFFERS`.
4. It verifies that the source install is unchanged.

The destination must be a **new** directory.

```sh
python3 arduino-giga/tools/setup_core.py \
  --source-data   <arduino-data>        \
  --downloads     <arduino-downloads>   \
  --sketchbook    <sketchbook>          \
  --destination   <new-toolchain-dir>   \
  [--compare-core <an existing patched core to compare with>]
```

It prints a JSON report with these fields:
- archive SHA-256 and extracted entry counts;
- the patched core's tree fingerprint;
- `original_install_unchanged`;
- with `--compare-core`, whether the two cores are identical.

The official 4.6.0 archive (SHA-256 `5b6139e4…2b959`) has 3,646 files, 1,413 directories
below the top directory and one inner hardlink (`certificates.h`). The extractor accepts that
hardlink and writes it as a copy.

The sketch also needs these libraries in the sketchbook: Arduino_GigaDisplay_GFX 1.2.0,
Arduino_GigaDisplayTouch 1.1.2, Adafruit GFX 2.0.0 and Adafruit BusIO 1.17.4.

ArduinoBLE 2.1.1 is used from an isolated, patched copy that `tools/setup_ble.py` makes from the
pinned official archive (SHA-256 `069e2d42…19f026f23`), never from the sketchbook.
It applies four patches (LIVE_CALL.md §3):
- the RX-ring size becomes a build setting (`build.sh` passes 16384);
- numeric HCI disconnect diagnostics, plus re-entrant HCI dispatch and in-flight
  packet accounting;
- receive-drop counters;
- a central's writes are no longer notified back to it.

None of them changes the original installed library.

```sh
python3 arduino-giga/tools/setup_ble.py --archive <downloads>/libraries/ArduinoBLE-2.1.1.zip \
  --destination <new-ble-dir> [--original <sketchbook>/libraries/ArduinoBLE]
```

Prepare the isolated shield PDM driver as well:

```sh
python3 arduino-giga/tools/setup_pdm.py --core <official-core-4.6.0> --destination <new-pdm-dir>
```

## Building

```sh
# Release (default): the development bench console is not compiled in.
GIGA_PDM_LIBRARY=<new-pdm-dir>/PDM GIGA_BLE_LIBRARY=<new-ble-dir>/ArduinoBLE ARDUINO_CLI=<arduino-cli> GIGA_CLI_CONFIG=<new-toolchain-dir>/arduino-cli.yaml \
  bash arduino-giga/tools/build.sh GigaMuse
# -> ../build/GigaMuse/firmware/ (with build-configuration.txt: variant=release)

# Bench (explicit, development only): defines GIGA_ENABLE_BENCH_CONSOLE=1.
GIGA_BENCH_CONSOLE=1 GIGA_PDM_LIBRARY=<new-pdm-dir>/PDM GIGA_BLE_LIBRARY=<new-ble-dir>/ArduinoBLE ARDUINO_CLI=<arduino-cli> GIGA_CLI_CONFIG=<new-toolchain-dir>/arduino-cli.yaml \
  bash arduino-giga/tools/build.sh GigaMuse
# -> ../build/GigaMuse-bench/firmware/ (variant=bench)
```

- `GIGA_BENCH_CONSOLE` accepts only `0` (the default) or `1`. A bench build enables the
  development serial-console commands that the sources gate on `GIGA_ENABLE_BENCH_CONSOLE`,
  such as wired configuration and development asset side-loading.
- A bench image is for a person's own bench device. Never distribute it as a release. A
  development side-load is always labelled as such and never reported as an SDK sync.
- `GIGA_BLE_LIBRARY` is required; the build refuses an unpatched ArduinoBLE and fails if the
  compile used any other ArduinoBLE.
- `GIGA_BUILD_ROOT` moves the output root. The build passes C++17 (`-std=gnu++17`, with
  `src/GigaPrelude.h` force-included for GCC 7) and the compact-framebuffer flag on its own.
- Downloading Arduino packages, which this flow does not need once the archive is present,
  may need `ARDUINO_NETWORK_PROXY` in proxied environments.

## Device notes

See [UI_CONTROLS.md](UI_CONTROLS.md) for CALL / PAIR / HOLD TO TALK and the
disabled grey PAIRED indicator used while the saved pairing is connected to Muse.

- The network stays dormant until a real pairing is committed. Pairing needs a tap on the
  display to confirm.
- The third QSPI user partition is only 128 KiB. It holds the SDK config and cannot hold a raw
  avatar cache, so avatars are fetched again after a reset. Never format or reuse the Wi-Fi
  firmware, OTA or other partitions for this target.
- Flash application-only images to `0x08040000`. The bootloader is left unchanged.
- External SDRAM is 8 MiB. Two DSI framebuffers and the GFX drawing buffer occupy
  2,304,000 bytes; the SDK arena is 5.5 MiB. Nominal space outside that arena is
  317,440 bytes before allocator overhead. `memory.spare` verifies a 256 KiB
  external allocation and frees it immediately. This is separate from the
  avatar allocator's 1 MiB reserve **inside** the arena.
- Unsupported media features are not advertised as implemented. This target
  provides pairing, Link, health/guide commands, avatar poses/refresh,
  shield-microphone voice notes with text output, and live calls (video,
  subtitles, jack audio, push-to-talk). A built-in speaker, camera, wakeword and
  OTA remain out of scope.

## Release serial diagnostics

The release serial console exposes diagnostics:
- `status` prints link, avatar, heap, root-certificate, TLS and stack counters (never
  credentials or the SSID);
- `tls.trust` has the network worker parse the public root bundle in RAM, under the heap
  budget gate, and prints the root count and memory. It makes no connection;
- `memory.spare` allocates and immediately frees a 256 KiB block outside the SDK arena;
- `avatar.refresh` requests a normal authenticated sync. An unchanged identity does not
  re-download or republish the avatar;
- `link.reconnect` closes only the local Link transport and reconnects with the saved
  pairing. It does not unpair, provision, or rewrite credentials;
- `call` / `call=0` press CALL to start / end a call, and `call?` prints its phase;
- `jack.tone` plays a 1.5 s test tone on the jack, `jack.line=1` / `jack.line=0` turn
  line mode (the DAC output buffer) on or off until the next boot, and `volume=N`
  sets the reply level (0–100, as the phone's speaker volume).

Diagnostic output is queued as bounded complete lines and sent through the public USB
non-blocking API. A host that stops reading cannot block the display loop. Queue drops,
stalls and the 2 KiB transmit-thread stack high-water mark appear in `status`.

The configuration and asset commands answer `bench_only` unless the build is a bench build.
Storage initialization is a separate, explicit maintenance sketch (`examples/StorageInitialize`);
the runtime only mounts the existing user filesystem and never formats it.

## Host tests

The complete gate requires Linux, a GNU-compatible linker for `--wrap`, and
working 32-bit C/C++ runtimes. Dependencies are explicit; missing PDM/archive or
required 32-bit coverage fails rather than reporting a full pass.

```sh
GIGA_CORE_DIR=<official-core-4.6.0> \
GIGA_BLE_LIBRARY=<new-ble-dir>/ArduinoBLE \
GIGA_PDM_LIBRARY=<new-pdm-dir>/PDM \
GIGA_BLE_ARCHIVE=<downloads>/ArduinoBLE-2.1.1.zip \
CC32=gcc CXX32=g++ GIGA_TEST_OUT=<outside-source-test-dir> \
  bash arduino-giga/tests/run_native.sh --sanitize

cmake -S arduino-giga/tests/core -B <core-build> -DGIGA_SANITIZE=ON
cmake --build <core-build> && ctest --test-dir <core-build> --output-on-failure
cmake -S arduino-giga/tests/account -B <account-build> -DGIGA_SANITIZE=ON
cmake --build <account-build> && ctest --test-dir <account-build> --output-on-failure
cmake -S arduino-giga/tests/avatar -B <avatar-build> -DMUSE_SDK_ROOT=$PWD -DGIGA_SANITIZE=ON
cmake --build <avatar-build> && ctest --test-dir <avatar-build> --output-on-failure
```

Core/avatar reference suites require OpenSSL 3. If automatic discovery does not
find the intended host library, pass `-DGIGA_CRYPTO_LIB=<libcrypto>` and
`-DGIGA_CRYPTO_INCLUDE_AFTER=<openssl-include-root>` to their CMake configuration.
Use `-DGIGA_M32=ON` with matching 32-bit dependencies for the CMake ABI gate.

Portable component suites can also run on macOS/Clang, for example
`tests/runtime/run_tests.sh --sanitize`, caption/voice tests and direct PDM driver
tests with `GIGA_PDM_LIBRARY` set. The lightweight host Link backend has real
AES-GCM/HKDF but a stand-in X25519; it is not a replacement for the OpenSSL Noise
known-answer vectors. An explicitly skipped optional variant is a partial run,
not evidence that the complete Linux gate passed.

These tests use synthetic inputs and contact no server. Output/build directories
must stay outside source. `tools/package_source.py` enumerates target files
through Git and rejects private/editor/build entries and changed synthetic assets.

## Hardware validation

Capture a verified baseline with `tools/listen_pairing.py`, then run:

```sh
python3 arduino-giga/tools/validate_final.py --mode checks \
  --baseline baseline.json --report hardware-checks.json
python3 arduino-giga/tools/validate_final.py --mode soak --seconds 960 --periodic-refresh \
  --baseline baseline.json --report soak.json
```

These tests use pushed firmware telemetry. They never submit credentials, side-load an
image, simulate confirmation, or unpair. They verify headroom, release command gating,
render modes, identity-only refresh, a local Link reconnect, USB close/reopen, sustained
frame progress and automatic identity revalidation. Application heartbeats follow the SDK:
once after registration, then daily; WebSocket keepalives are separate. The live soak allows
at most two server control-stream resets, each recovered within 60 seconds while the same
avatar remains on screen. Memory/frame failures, lost avatars, UI resets, prolonged outages
and reconnect storms still fail. An earlier re-registration-triggered identity check is
accepted instead of a redundant timer refresh; the exact 15-minute timer is covered by the
native tests. Restart persistence is verified by restarting the same application image and
observing a fresh authenticated avatar download from the stored pairing.
