<!-- Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. -->
# Muse Gadget SDK on STM32H747 / Arduino GIGA R1

## 1. Hardware

| Component | Specification | Port configuration |
|---|---|---|
| MCU | STM32H747XIH6: Cortex-M7 up to 480 MHz, Cortex-M4 up to 240 MHz; FPU/DSP; M7 16 KiB instruction and data caches | M7 application; M4 not used as an application worker |
| Internal memory | 2 MiB Flash; approximately 1 MiB distributed SRAM | Application in internal Flash; primary heap/static data in 512 KiB AXI SRAM |
| External memory | 8 MiB SDRAM; 16 MiB QSPI NOR | Display buffers and SDK arena; existing user partition for configuration |
| Radio | Murata 1DX/CYW4343W; 2.4 GHz 802.11b/g/n and Bluetooth/BLE; external U.FL antenna | Wi-Fi station; BLE setup and the musegadgets live-call link (no DLE, no 2M PHY: 27-byte LL packets) |
| GIGA R1 WiFi | ABX00063; 76 digital I/O, 13 PWM, two DAC outputs; UART/I2C/SPI/CAN; USB-C peripheral and USB-A host | USB-C programming/diagnostics; CAN requires an external transceiver |
| Display Shield | ASX00039; 3.97-inch 480 × 800 TFT, five-point capacitive touch, backlight | 800 × 480 landscape; RGB565; 480 × 480 avatar canvas; single-contact input |
| Shield peripherals | MP34DT06JTR PDM microphone, BMI270 IMU, RGB LED/driver | Microphone enabled; IMU/RGB features not integrated |
| Power/security | 3.3 V logic, board VIN 6–24 V; ATECC608A secure element | USB bench operation; no battery gauge; secure element unused |

The selected board target is
`arduino:mbed_giga:giga:target_core=cm7,split=100_0,security=none`.
This is a board-specific STM32H747 backend, not a generic STM32H7 build.

PDM uses PC1 data, PD3 clock, DFSDM1 channel/filter 0 and DMA1 stream 0.
GT911 coordinates map to landscape as `x = rawY`, `y = 479 − rawX`.
The BOOT0 button is readable as PC13/D100 but is reserved for recovery in this
port. RST restarts the application. PH3 is SDRAM chip-select and must not be
repurposed. The 3.5 mm jack exposes DAC0/DAC1/A7; optional A7 microphone input
requires an externally amplified, biased 0–3.3 V signal. A call's reply audio
plays on DAC0/DAC1 (the DAC1 peripheral in dual mode, DMA1 stream 4, TIM4 at
48 kHz). The jack has no amplifier, so the DAC output buffer stays off unless
`jack.line=1` selects line mode.

## 2. Platform, abstractions and dataflow

### Platform binding

The runtime uses Arduino/Mbed OS, not Zephyr. Platform-neutral clients implement
Link/WebSocket, account/credentials, avatar transfer, voice upload and response
projection. They use injected `Clock`, `CryptoBackend`, `ByteStream`,
`HttpJsonClient`, store and publisher interfaces. Concrete `Giga*` adapters bind
these interfaces to Mbed sockets/RTOS/storage, ArduinoBLE and STM32 peripherals.
Porting to another board or RTOS requires replacing those adapters.

Original SDK Noise primitives, selected avatar renderer/cache/WebP helpers and
portable setup/crypto/proof helpers are reused through source wrappers. The
validated A8/matte and cache/decoder helpers are pinned in `third_party/sdk_avatar/`
for compatibility with current `main`; no ESP32 helpers are restored in place.
ESP32-S3
uses ESP-IDF/FreeRTOS; the representative ESP32-P4/C6 configuration adds hosted
radio interfaces. The SDK's Zephyr target uses Zephyr Bluetooth/settings/PSA
bindings. Those platform/UI stacks are not dependencies of this GIGA target.

### Dependencies

| Area | Selected dependency |
|---|---|
| Build/platform | Arduino CLI 1.6.0; Arduino Mbed GIGA 4.6.0; Mbed OS 6.17.0/CMSIS-RTX; Arm GCC 7-2017q4; C++17 |
| Wi-Fi/TLS | Core WiFi/WHD, lwIP, direct Mbed `TLSSocket`; Mbed TLS 2.25.0 |
| BLE | ArduinoBLE 2.1.1; ATT/GATT/HCI APIs and Mbed/Cordio HCI transport |
| Graphics/touch | GIGA Display GFX 1.2.0, Display Touch 1.1.2, Adafruit GFX 2.0.0, BusIO 1.17.4; core H7 Video/Wire/SPI |
| Memory/storage | Portenta_SDRAM/ea_malloc; bounded SDK arena; Mbed block devices/LittleFS, FAT mount fallback |
| Audio | Isolated core PDM driver; optional AdvancedAnalog 1.5.0 jack build |
| Images/JSON | Scalar libwebp 1.6.0 decoder subset; cJSON 1.7.19; target-local Gadget identity parser |
| Protocol/crypto | SDK `noise_core`, portable setup helpers and micro-ecc; Mbed TLS with serialized hardware entropy |
| Host tests/tools | CMake/OpenSSL 3, native C/C++, Python/shell; optional macOS Swift BLE preflight |

Preparation scripts checksum-pin inputs and patch isolated copies: compact
framebuffer reservation, 8 KiB BLE RX ring, HCI diagnostics, PDM lifecycle/error
handling and retained startup diagnostics. Global installs are unchanged.
Python/Swift run on the host, not on the MCU. Third-party notices and provenance
remain with the source.

### Services and transport

| Service | Interface |
|---|---|
| Account HTTPS | `/device_token/mint`, `/device_token/refresh`, `/fetch_vms` |
| VM Link | Verified WebSocket `/v1/noise`; `Noise_XX_25519_AESGCM_SHA256`; acknowledged `link.register` |
| Gadget | `/api/gadget/control`, `/api/gadget/identity`, authenticated avatar files |
| Daemon | `/chat/stream`, `/chat/subscribe`; streaming voice notes and NDJSON responses |
| Clock bootstrap | RTC or bounded SNTP to public time servers |

```text
Muse app → BLE setup + physical confirmation → durable configuration
                                                   ↓
Wi-Fi → RTC/SNTP → account HTTPS → TLS/WebSocket/Noise → registration
                                                        ├→ Gadget avatar → display
Shield PDM → capture FIFO → PCM ring → Daemon voice note ─┴→ reply → captions

Muse app ⇄ BLE musegadgets (live call, LIVE_CALL.md)
   H.264 video → muse_vstream → decoder worker → display
   reply LC3 → mg_play → player → 16→48 kHz → DAC → jack
   Shield PDM → call PCM ring → LC3 → push-to-talk turn → phone
```

BLE carries setup and, in the default gadget profile, the Muse app's live call;
avatar sync and voice notes use Wi-Fi. [LIVE_CALL.md](LIVE_CALL.md) describes the
call's pipelines, threads, ArduinoBLE patches and limits.
Setup v5 uses P-256 ECDH, transcript binding, HKDF-SHA256 and AES-GCM, with a
fresh green-circle touch before encrypted provisioning. Optional Wi-Fi setup
commits pairing/settings after a successful join and before `auth_ok`; VM
registration follows. Token-only setup can retain saved Wi-Fi.

`GIGA_BLE_GADGET=1` (the default) makes the board a Bluetooth gadget too. Setup
declares `mgcommands`, the manufacturer flags keep the BLE-gadget bit, and MG
Control/Data, Battery and Nordic UART are served. Once set up, the board
advertises musegadgets (30 ms fast, then 417.5 ms) and keeps the phone's link.
With `GIGA_BLE_GADGET=0` (#568's profile), paired operation is BLE-silent.
Unpaired devices or explicit 60-second PAIR windows then advertise only Link
setup, with manufacturer flags 0x00/0x01 and no BLE-gadget bit, and the MG
services are absent.
Active sessions, confirmation and pending `auth_ok` block closure; quiescent
setup receives a 1.5-second delivery grace. Controller-derived node/device IDs
and pairing records remain stable across updates.

## 3. Source structure and implementation

All additions are confined to `arduino-giga/`; existing SDK and phone trees are
unchanged. Baseline: PR #539,
`ae7869d53db45a860c6761396badafea0423f388`. Live calls (0.6.0) build on PR #568
(`4523311`); see [LIVE_CALL.md](LIVE_CALL.md).

```text
examples/GigaMuse/                   boot/main-loop orchestration
src/GigaDisplay*, GigaInput*         renderer, touch and controls
src/GigaMemory*, GigaArena*          allocation/admission
src/GigaStorage*, GigaConfig*        protected layout, two-slot records
src/GigaPairing*, GigaBlePolicy*     BLE setup adapter/policy
src/GigaGadget*, GigaCallLogic.h     musegadgets protocol glue, call model
src/GigaVideo*, GigaJack*            call video decode, reply audio on the jack
src/GigaCrash*                       fatal-error record in backup SRAM
src/GigaTime*, GigaCrypto*           clock and crypto adapters
src/GigaNetwork*, GigaMbedIO*        network worker and verified I/O
src/GigaMuse*, core/, account/       portable runtime/Link/account clients
src/avatar/, audio/, voice/         image, capture, upload and reply logic
src/shared/, avatar/shared/         wrappers for reused SDK sources
third_party/, patches/              vendored inputs and isolated patches
tests/, tools/                      synthetic gates and preparation helpers
```

| Subsystem | Implementation contract |
|---|---|
| Scheduling | Main thread owns display/touch/BLE and the musegadgets protocol; one network worker owns TLS/Link; above-normal capture worker owns recording; above-normal reply player; normal-priority video decoder; separate non-blocking USB logger |
| BLE | Callbacks enqueue events instead of re-entering setup or the protocol; controller-derived MTU bounds and 16 KiB RX ring; notifications never wait for controller buffers; overflow closes explicitly |
| Call video | 128 KiB stream ring with a 4 KiB credit window; every frame decoded; the newest picture shown; a stalled decoder skips to a keyframe |
| Reply audio | 16 KiB playback ring; LC3/SBC decode; volume and peak limiter; 16 → 48 kHz FIR; 160 ms DMA ring, 40 ms ahead |
| Push-to-talk | A capture's sink is chosen at the press: in a call, a 4 s PCM ring, LC3-encoded on the main thread into numbered turns |
| Credentials | Two 3,344-byte slots; sequence/CRC, temporary write, fsync/readback/rename; generation and expected-token checks fence late operations |
| TLS/time | Chain/name verification and SNI; no redirects; missing valid time blocks account operations; SNTP is not authenticated time |
| Avatar | Allowed Gadget URLs, bounded ranges or once-only full GET after 416; exact length/RIFF validation; refcounted publication; failed replacement retains the prior image |
| Capture | Fresh 250 ms hold; settling/rate checks; 100 ms pre-roll; 512-frame PCM blocks into an eight-slot FIFO; no sampling while idle |
| Upload | Fixed 1 MiB ring for up to 20 seconds of mono PCM16/16 kHz; pending-write cursor retained under backpressure; EOF once; finite deadlines; real loss fails the turn |
| Replies | Allocation-free NDJSON projection; strict JSON/UTF-8; bounded staging; ACK/chat/parent and sequence checks prevent unrelated replies |
| Touch/captions | A contact retains its original action; uncertain GT911 reads cancel/consume rather than emulate release; scrolling preserves reading position during streaming |

The optional-Wi-Fi setup fork is target-local and supplied with `PORTABLE.diff`.
The vendored Gadget identity parser avoids the older Daemon identity contract
without requiring a wholesale newer-main merge. Incoming commands are
`device.health`, `device.guide`, `avatar.pose` and `avatar.refresh` when available;
voice uses outgoing Daemon requests. Health does not invent battery measurements.

## 4. Verified features

| Feature | Verification |
|---|---|
| Display/touch/Wi-Fi | Standalone bring-up, SDK golden rendering, physical display confirmation; association/DHCP/DNS/verified HTTPS/ICMP with antenna fitted |
| Pairing/device list | Real 0.4.6 secure handshake, fresh physical confirmation and provisioning; one community entry confirmed; BLE quiet afterward |
| Avatar/connectivity | Authenticated 466 × 466 WebP decode/display; verified TLS/Noise/registration; saved pairing, warm restart, refresh and reconnect |
| Voice | Three 0.4.7 captures submitted/completed, including microphone restart; zero discarded captures, voice failures or PCM loss |
| UI | Native scrolling/input tests, physical scroll interactions and connected PAIRED-state readback |
| Live call (0.6.0) | Owner's phone and board: Forget and fresh setup, then a call with live avatar video decoded on the board (12–13 pictures/s shown, none damaged), subtitles, reply audio on the jack and push-to-talk turns; see LIVE_CALL.md §4 |
| Software gates | Complete Linux ASan/UBSan/thread/required-32-bit gate; OpenSSL reference suites; Cortex-M7 build and package checks |

Reference suites passed 63 Link/core, 46 account, 31 avatar and five avatar
end-to-end cases. Separate 32-bit PDM driver tests, seven runner negative controls
and 13 package checks passed. Independent adapter/draw review supplemented the
in-tree tests; those out-of-tree harnesses are not included in the target.

Historical evidence is separate: the avatar-only build passed a 960.1-second
soak; a real 0.4.3 note exceeded the old ring capacity and completed without
loss. Neither is a new soak of the current source. Native HAL models do not
establish real controller timing. An intermittent `pdm_start_failed` was not
reproduced by the successful 0.4.7 restart test; its cause remains unproven.

## 5. Memory map

Measured image: firmware 0.4.7, commit
`f88b997d72e00fb3ded0c6579072803f70656782`, build `src-c81855f959a3`. The 0.6.0
call path adds, from the SDK SDRAM arena, a 32 KiB BLE record ring, a 128 KiB
video ring, a 125 KiB push-to-talk ring, a 16 KiB playback ring, the H.264
decoder's pictures (admitted against 665,856 bytes at 240 × 240) and an 8 KiB
player stack. DTCM holds the RGB565 picture (115,200 B), the decoder's hot
blocks (6,656 B) and its 8 KiB stack. Those additions are not in this
measurement.
Snapshot: `2026-12-01T05:58:19Z` (November 30, 9:58 PM Pacific), after voice use.
Application SHA-256:
`c10f332a6625c50aae91f84082bce225ba959e206e5bb68edd11382b1b88586c`.
Later source/documentation revisions are not represented by this measurement.

| Pool | Capacity/reservation | Use and headroom (bytes) |
|---|---:|---|
| Internal Flash | 2,097,152 | Bootloader 262,144; app 1,072,620; unoccupied app space 762,388 |
| AXI SRAM | 524,288 | Static/data 148,752; linker heap 374,512; requested heap 229,198; estimated free 116,288 |
| SDK SDRAM arena | 5,767,168 | Occupied 3,417,904; free 2,349,264; largest block 2,181,456; recorded peak 4,285,952 |
| Display buffers | 2,304,000 | Two DSI frames plus one GFX frame, 768,000 each |
| SDRAM outside buffers/arena | 317,440 nominal | Before allocator/alignment overhead; historical 262,144-byte allocation/free probe passed |
| QSPI configuration | 131,072 user partition | Two config slots plus filesystem overhead; free filesystem bytes not measured |

The 1 MiB avatar reserve is inside the arena, leaving 1,300,688 bytes above the
reserve in this snapshot. Replacement admission also checks fragmentation and
transient decoder demand. Peak arena use leaves 1,481,216 bytes of capacity.
Free memory in one bank is not automatically available to another allocator.

```text
Internal Flash
0x08000000–0x0803FFFF  preserved bootloader
0x08040000–0x08145DEB  measured application
0x08145DEC–0x081FFFFF  unoccupied application window

AXI SRAM
0x24000000–0x24001B2F  .data: 6,960 B
0x24001B30–0x24001B3F  .uninitialized: 16 B
0x24001B40–0x2402450F  .bss: 141,776 B
0x24024510–0x2407FBFF  heap region: 374,512 B
0x2407FC00–0x2407FFFF  top stack reservation: 1,024 B

SDRAM
0x60000000            DSI frame 0
0x600BB800            DSI frame 1
0x60177000            ea_malloc pool: GFX frame, SDK arena, remaining space
0x60800000            physical SDRAM end
```

GFX/arena pointers are dynamically allocated. The arena is eight-byte aligned
and has a 4 MiB fallback; this measurement uses 5.5 MiB. The physical application
window is `[0x08040000, 0x08200000)`, not Arduino's printed maximum-size metric.

ITCM 64 KiB, DTCM 128 KiB, D2 SRAM 288 KiB and D3 SRAM 64 KiB are separate banks.
DMA1/2 cannot use M7 TCM as ordinary sample memory. D2 `.lwip_sec` spans 294,547
bytes: 278,528 bytes of padding/reserved holes plus the 16,019-byte LwIP heap
at `0x30044000`. That span is not 294,547 bytes of live network objects.

Major arena consumers are 753,782 bytes of Link buffers, a 1,048,576-byte PCM
ring, queues/client scratch, certificate DER, image planes and a 15,360-byte
render strip. A matted 466 × 466 image retains 434,312 bytes each for source and
display RGB565 plus 217,156 bytes of A8 (1,085,780 total before overhead).
Encoded/decode/matte work is transient. Two raw RGB565 cache planes alone need
868,624 bytes, so avatars cannot persist in the 128 KiB user partition.

TLS roots consume 118,272 bytes of internal heap and 127,103 bytes of SDRAM DER;
117 roots parsed and one unsupported root counted. Requested heap peak was
233,211 bytes, with zero allocation failures. Heap free is an allocator estimate,
not a largest-contiguous-block measurement.

| Thread | Stack capacity | Measured peak |
|---|---:|---:|
| Network | 20,480 | 3,880 |
| PDM capture | 4,096 | 1,648 |
| USB logger | 2,048 | 288 |

Dynamic worker stacks are already included in heap usage. The 32 KiB main stack
is included in BSS. The snapshot measured 3.14 FPS and three discarded diagnostic
records with zero logger stalls; diagnostic drops are not dropped microphone PCM.

## 6. Build, operation and diagnostics

### Preparation and build

1. Use the pinned SDK baseline and the `arduino-giga/` overlay.
2. Prepare isolated dependencies with `setup_core.py`, `setup_ble.py` and
   `setup_pdm.py`; the PDM recipe applies lifecycle and startup-trace patches.
3. Provide a real SDK token and private settings through the documented bench
   path. Initialize a validated user filesystem only if needed, after backup.
4. Build a bench-disabled release, validate its vectors/size and flash only the
   application at `0x08040000`/DFU alt 0. Preserve bootloader and QSPI regions.
5. Pair through Muse with fresh physical confirmation; verify avatar, voice
   completion and a second microphone start.

```sh
GIGA_PDM_LIBRARY=/path/to/isolated-pdm/PDM \
GIGA_BLE_LIBRARY=/path/to/isolated-ble/ArduinoBLE \
ARDUINO_CLI=/path/to/arduino-cli \
GIGA_CLI_CONFIG=/path/to/isolated-core/arduino-cli.yaml \
GIGA_BUILD_ROOT=/path/to/output \
  bash arduino-giga/tools/build.sh GigaMuse
```

Build output includes a source manifest, build identity and release/bench
configuration. Preparation scripts must not overwrite global dependencies.
Credentials, private images, captured speech/text and partition backups do not
belong in source or packages.

### Controls and diagnostics

| Control/interface | Behavior |
|---|---|
| CALL / CALLING / HANG UP | Starts a live call (amber CALLING until the phone answers; a tap cancels); red HANG UP with a hang-up icon ends it; grey and inert until set up |
| HOLD TO TALK | Hold until prompted; release to send. In a call it talks into the call; otherwise it records a Wi-Fi voice note, and a fresh hold can cancel a busy one |
| Caption window | Swipe or drag scrollbar; scrolling does not start/cancel recording |
| PAIR / PAIRED | PAIR opens setup when offline; grey PAIRED is inert while pairing and registered Link are valid |
| Avatar tap | HAPPY bounce of the still image (outside a call) |
| `status` | Numeric connectivity, image, memory, capture and voice diagnostics |
| `clock.set` / `tls.trust` | Wired time seed / heap-gated trust parsing; no credential provisioning |
| `memory.spare` | Allocate/free 256 KiB outside the SDK arena |
| `avatar.refresh` / `link.reconnect` | Authenticated refresh / local reconnect without unpairing |
| `PDMSTART` | Retained begin/init/start stage and result; stage 14/result 0 means start accepted |
| `call` / `call=0` / `call?` | The CALL button's start / end, and the call's phase |
| `jack.tone` / `jack.line=1\|0` / `volume=N` | A 1.5 s test tone; line mode (RAM only); the reply level 0–100 (100 = +6 dB) |

Key safeguards include queued BLE callbacks, future-safe/latched deadlines,
commit-generation fencing, explicit chrono timed waits, bounded full-note
buffering, streaming reply projection and single-contact ownership. These
address burst loss, false stalls, stale commits, FIFO starvation, oversized
reply envelopes and false touch release without relaxing no-loss or ownership
checks.

## 7. Limitations

- No built-in speaker (a call's audio is the jack's line-level output),
  wakeword/AEC, camera, OTA/SMP, tunnel, WebAssembly apps or full LVGL Settings
  UI. Live-call limits are listed in LIVE_CALL.md §5.
- Personal avatars are still images with limited transforms. Captions are
  ASCII-normalized; visible replies are limited to 2,047 bytes. Scrolling cannot
  recover clipped text.
- Notes are limited to 20 seconds of mono PCM16/16 kHz. Actual capture/queue loss
  fails the turn. Full-note buffering reduces avatar-replacement headroom.
- Intermittent PDM startup and slow-upload causes remain unproven. Cold power,
  brownout, long radio soak, acoustic quality and exhaustive physical scroll
  coverage are not completed qualifications.
- Configuration is plaintext; CRC is not encryption. Secure boot/attestation and
  secure-element integration are not implemented. This is a development target.
- SNTP is unauthenticated and UDP/123 may be unavailable; valid time and TLS
  chain/name checks remain mandatory.
- BLE silence is not a measured power-off mode. Closure currently makes one
  disconnect request; controller-failure retry and phone-local record management
  are not implemented.

## Appendix A. Host verification and source size

The complete gate requires Linux/GNU-compatible linking and working 32-bit
runtimes. Missing required PDM/archive/ABI coverage fails rather than silently
skipping. OpenSSL reference tests are separate from the lightweight host backend
that uses stand-in X25519.

```sh
GIGA_CORE_DIR=/path/to/official-core-4.6.0 \
GIGA_PDM_LIBRARY=/path/to/isolated-pdm/PDM \
GIGA_BLE_LIBRARY=/path/to/isolated-ble/ArduinoBLE \
GIGA_BLE_ARCHIVE=/path/to/ArduinoBLE-2.1.1.zip \
CC32=gcc CXX32=g++ GIGA_TEST_OUT=/path/to/test-output \
  bash arduino-giga/tests/run_native.sh --sanitize

cmake -S arduino-giga/tests/core -B /path/to/core-build -DGIGA_SANITIZE=ON
cmake --build /path/to/core-build
ctest --test-dir /path/to/core-build --output-on-failure
# Repeat for tests/account and tests/avatar.
```

Core/avatar CMake suites accept `GIGA_CRYPTO_LIB`,
`GIGA_CRYPTO_INCLUDE_AFTER` and `GIGA_M32`; avatar also accepts `MUSE_SDK_ROOT`.
Tests use synthetic inputs and no server. Outputs remain outside source.

Physical line counts for the measured runtime source (`f88b997`), before later
source/documentation cleanup, include comments/blanks; each file is counted
once and external Arduino/Mbed libraries are excluded.

| Language/file type | Files | Lines |
|---|---:|---:|
| C | 79 | 20,409 |
| C++ / Arduino sketches | 78 | 23,155 |
| C/C++ headers | 93 | 14,322 |
| Python | 19 | 2,232 |
| Shell | 15 | 601 |
| Swift | 1 | 206 |
| CMake | 3 | 354 |
| Total | 288 | 61,279 |

Runtime/glue/examples account for 16,387 lines, tests/helpers 15,100 and host
tools 2,490. The setup fork (2,793), other vendored dependencies (21,983) and
CA header (2,526) are separate from authored port work. Another 7,057 lines of
SDK source are directly reused outside the overlay; transitive includes are not
expanded into the count.

## Appendix B. References

- [GIGA R1 documentation](https://docs.arduino.cc/hardware/giga-r1-wifi/)
- [ABX00063 manual](https://docs.arduino.cc/resources/datasheets/ABX00063-datasheet.pdf)
- [ASX00039 manual](https://docs.arduino.cc/resources/datasheets/ASX00039-datasheet.pdf?pdf=979238.2417592498)
- [STM32H747/757 family](https://www.st.com/en/microcontrollers-microprocessors/stm32h747-757.html?icmp=tt19900_gl_pron_feb2021)
- [SDK PR #539](https://github.com/facebookincubator/muse-gadget-sdk/pull/539)
- [SDK PR #568](https://github.com/facebookincubator/muse-gadget-sdk/pull/568)

Implementation references: `README.md`, `LIVE_CALL.md`, `CONNECTIVITY.md`,
`BLUETOOTH_PRESENTATION.md`, `CAPTION_SCROLL.md`, `PDM_START_DIAGNOSIS.md`, module
headers and dependency provenance. Memory values derive from the identified
ELF/linker map and timestamped numeric telemetry.
