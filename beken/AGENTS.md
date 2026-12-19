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

# AGENTS.md

How to build, test and flash the Beken firmware for the BK7258 AI Toy dev
board (model `AIT1`). See [`README.md`](README.md) for the human overview.

## What this is

A Muse Gadget on Beken's Armino SMP SDK. It speaks the musegadgets protocol
(`../protocols/mgcommands.h`: include it, never copy its constants) through
the BLE protocol core the ESP32 SDK builds, used in place, and is set up over
Muse Link setup. On Wi-Fi it holds its own Noise session to its Muse VM, as
the ESP32 Home Link does.

The BK7258 has two images: the **CP** (CPU0) runs Beken's Wi-Fi and
Bluetooth controllers, its lwIP and the UART0 shell; the **AP** (CPU1 and
CPU2, SMP) runs everything here. All logs of both go out UART0 at 115200.

Shared code comes from this repository, never a copy (`cmake/mg_paths.cmake`
names every path):

| Path | What the firmware takes from it |
|---|---|
| `../esp32/components/muse_gadget_ble` | the BLE protocol core (mg_proto, mg_session, mg_play, mg_voice, the link policy, haptics), its SMP core (`smp/`) |
| `../esp32/components/noise_core` | the Noise client for the Wi-Fi session |
| `../esp32/components/muse_vstream` | the video ring the core's headers name |
| `../xplat/mg_link_setup` | Muse Link setup, its crypto and its flash store |
| `../xplat/mg_device_session` | the sealed device session |
| `../xplat/libsbc`, `../xplat/lc3fx` | the codecs |
| `../xplat/ble_commands` | Muse's `ble.*` commands, shared with the ESP32 Home Link |
| `../esp32/main/net_discovery.c` | `device.discover`, built where it lives over `compat/` and the AP's lwIP |
| `../protocols` | mgcommands.h and the test vectors the host tests check against |

| Path | Role |
|---|---|
| `projects/aitoy` | the AIT1 project: `ap/ap_main.c` and `cp/cp_main.c`, the `defconfig` files (only what differs from the SoC defaults), `overlay-bench.config`, `ap/Kconfig.projbuild` |
| `components/muse_gadget` | the BK7258 glue: `mg_bk_ble.c` (GATT table, advertising, the worker, the Nordic UART), `mg_bk_setup.c` (Link setup), `mg_bk_store.c` (flash records), `mg_bk_console.c`, `mg_bk_smp.c` + `mg_bk_ota.c` (updates), `mg_bk_board.c` (keys and eyes wiring), `mg_app.c` (start, boot guard, watchdog); `compat/` maps the ESP-IDF names the core and `net_discovery.c` use (`esp_netif` included) onto Armino |
| `components/mg_cmd` | Muse commands over the device session or the Wi-Fi session (link.register, link.invoke) and `mg_bk_cmd_register()` |
| `components/mg_setup`, `components/mg_codecs` | the shared Link setup and codecs as Armino components |
| `components/mg_wifi`, `mg_ota_wifi`, `mg_chat`, `mg_linkcmds` | Wi-Fi, the Muse session over it, the bench build's update by URL (`ota.url`), chat, the Home Link commands ([`docs/wifi.md`](docs/wifi.md), [`docs/linkcmds.md`](docs/linkcmds.md)) |
| `components/aitoy_ui`, `aitoy_audio`, `aitoy_camera`, `aitoy_motion`, `aitoy_storage` | the eyes and keys, audio and push-to-talk, camera, motion, storage (`docs/`) |
| `tools/` | `fetch_sdk.sh` + `sdk_pins.sh` (the SDK) + `sdk_usb_ep0.patch`, `sdk_camera_close.patch`, `sdk_wifi_sae_only.patch` and `sdk_lwip_icmp_quote.patch` (its four fixes), `build.sh`, `package_ota.py` (the update file), `bkflash.py` (UART reads and backups) |
| `tests/host/run.py` | every component's host tests |

Threads: protocol state lives on the mg worker (`mg_bk_ble.c`) under
`mg_lock()`; Bluetooth callbacks only copy what they get onto its queue.

## Toolchain

Linux x86_64 only. `tools/fetch_sdk.sh [DIR]` (default `$BEKEN_SDK_ROOT`,
else `~/beken-sdk`) fetches, at the revisions `tools/sdk_pins.sh` names:
`bk_avdk_smp` (Armino SDK) and `bk_solution_ai` (Beken's AI solution
components) from Beken's GitHub at tag `release/v3.1.1.11`, xPack's
arm-none-eabi-gcc 10.3.1-2.3 (its build of Arm's 10.3-2021.10, the release
Beken's SDK names; SHA-256 checked), and a venv with the build scripts'
packages (`tools/requirements.txt`, hash-pinned with what they pull in,
installed with `--require-hashes`; `package_ota.py` signs update files with
its `cryptography`). Five patches change the SDK: `fetch_sdk.sh` applies
`tools/sdk_usb_ep0.patch` (the USB device port's control endpoint copied a
request's data past its buffer, non-EP0 zero-length writes omitted the TX
interrupt enable, and a refused control request's status stage was
acknowledged over its stall; the patch fixes all three),
`tools/sdk_camera_close.patch` (the camera driver's work thread wrote into
its handle after waking the close that frees it),
`tools/sdk_bt_host_read_multiple.patch` (the prebuilt Bluetooth host archive
overran its ATT Read Multiple handle table before checking its size; the
patch makes it refuse the opcode, which the protocol never uses, widens
its authorization walk's counter, answers a request shorter than its
opcode's fixed header Invalid PDU before reading any of it, and drops an
Error Response, and refuses an Exchange MTU Response, shorter than its
parameters, unread) and
`tools/sdk_wifi_sae_only.patch` (the CP's station holds a config of
`WIFI_SECURITY_WPA3_SAE` to SAE alone with protected management frames
required, and a WPA2 or WPA2/WPA3 one to WPA2-Personal or better, never open)
and `tools/sdk_lwip_icmp_quote.patch` (lwIP's ICMP errors, in the AP's and
the CP's lwIP, quoted 28 bytes of the packet they answer whatever its length),
and `build.sh` refuses a checkout with any other change to its
tracked files, which `fetch_sdk.sh` checks out again. The board's GPIO tables and flash layout come from the solution's
`beken_genie` project at build time (`tools/build.sh`). To move to a new SDK
tag, change `sdk_pins.sh` and run the host tests and both builds.

## Muse Gadgets SDK token (secret)

Pairing with the Muse app needs the owner's SDK token (`mgst_...`). The
firmware never compiles it in: it is written on the device with the console
word `sdktoken <token>` and kept in its flash records (usr_config).

- If no token was given to you, ask the person for it. Never invent one or
  reuse one from another project.
- Keep it only in protected local storage outside the repository (the owner
  keeps it in `~/.config/muse-gadgets/`, 0700/0600). Never put it in a
  tracked file, a commit, a log, a CI artifact or a world-readable path.
- Never print it, not even a prefix: its length and a SHA-256 prefix
  (`sdktoken?`) tell tokens apart.
- A flash dump of a unit holds its token and device tokens: keep dumps
  private and out of the repository.
- If a token is ever exposed, tell the owner at once so it can be revoked.

## Build

```sh
export BEKEN_SDK_ROOT=~/beken-sdk
tools/build.sh            # release: build/bk7258/aitoy_release
tools/build.sh --bench    # bench:   build/bk7258/aitoy_bench
```

`BUILD_JOBS=N` limits the cores (on a shared machine, also `nice -n 19`).
The build prints `IMAGE <all-app.bin> <sha256> <size>` (the whole flash
image) and `SMP <file> <sha256> <size>` (the update file, `docs/ota.md`).
One tree builds the same `all-app.bin`, byte for byte, in any checkout:
`build.sh` dates the image by its commit (`SOURCE_DATE_EPOCH`, unless you set
one), so compare images by SHA-256. The update file differs every build (its
ECDSA signature is randomized, and the SDK's packer stamps the time it
packed): compare update files by build id and size.
Armino reads one full config per core and writes it back as it fills in
defaults, so `build.sh` generates `release.config` / `bench.config` from
the tracked `defconfig` files (the bench one with `overlay-bench.config`
after it); edit the `defconfig`, never the generated files. `ninja -k 0` in
`projects/aitoy/build/bk7258/aitoy_release/bk7258_ap` lists every compile
error at once after a first configure.

**Update signing.** Every update file is signed (ECDSA P-256), and a gadget
installs only files signed with the key its image was built with
(`docs/ota.md`, Signing). The default is the committed
`dev_signing_key.pem`: intentional and public, a community key, so anyone
can sign an update a dev-key unit takes, as with the ESP32 SDK's
`dev_signing_key.pem`. For a product, build with your own key, kept out of
the repository: `MG_SIGNING_KEY=<key.pem> tools/build.sh`, with
`CONFIG_MG_DEV_SIGNING_KEY` (on in the AI Toy's defconfig) off, and the
build stops if the key is missing or is the dev key. Release and bench
builds sign and check alike. Never commit another private key.

**Release and bench.** A release build (the default) keeps every check on;
a bench build (`CONFIG_MG_AUTOMATION`, from `overlay-bench.config` only) is
for bench units and test rigs. In `#if` use `MG_BK_RELEASE` (`mg_bk.h`).
What changes:

| | Release | Bench |
|---|---|---|
| Microphone and camera output | only to a central that passed this connection's token proof (`output_proof`); the app's `start_mic` also needs a press of the gadget's own key within 5 s (`press_gate`); haptics wait for the proof (`proof_inputs`) | the output bench switch on at boot: open to any central |
| Link setup | only a key press confirms | also `pair.confirm` (`MGLS_ENABLE_SIMULATED_PRESS`) |
| Firmware update over Bluetooth | a central that passed the token proof | any central |
| Nordic UART console | a central that hasn't passed this connection's token proof, the gadget set up or not, gets `mg`, `ota?` and `wifi?` (the state only); `sdktoken <token>` only on the wired console; the log mirror waits for the proof on a gadget that is set up or saves a Wi-Fi network | everything but `sdktoken <token>` |
| Console words that act for a person, and the tuning words | absent or answered "a bench build word" | `aud key`, `aud clip`, `aud selftest`, `aud tone`/`ana`/`dig`/`mode`/`dc`, `ui ...` setters (`ui warn` included), `key ...` (a key press over the cable), `led ...`, `power.off <secs>`, `ble pause`, `wifi join`, `vm.req`, `vm.open`, `vm.close`, `vm.ping`, `ota.url` |

A unit someone uses runs a release build; bench builds go on bench units
only. Every image's build id (`mg_bk_build_id.h`, generated) hashes the
sources and the variant, so a release and a bench image never share one.

## Flash and recovery

- **The way back:** the BK7258's mask ROM answers Beken's UART download
  protocol at every reset, whatever the flash holds. Back up a board before
  its first write (`tools/bkflash.py --port <port> dump stock.bin`, press
  RST; it reads the flash twice, compares, and writes the dump 0600). Keep
  the dump private. The dump covers the 8 MB flash only, not the 128 MB SD
  NAND — and the first normal boot formats a card with no recorded owner —
  so copy the card's files too (the USB disk, `README.md`, Storage) before
  the first flash of a board whose card holds anything.
- **Restore** a backup with BKFIL: the dump at 0, whole. It writes back the
  board's own `sys_rf` and `sys_net` as they were read, so never restore
  another board's dump.
- **Never write** easyflash (0x7fa000), `sys_rf` (0x7fe000, RF calibration)
  or `sys_net` (0x7ff000, MAC address). `all-app.bin` ends far below them.
- **Write** `all-app.bin` at 0 with Beken's BKFIL (local tool or web flasher)
  on the `USB TO UART` port; press RST when it waits. The stock firmware's
  layout differs from this SDK's, so the first image goes on whole,
  bootloader included.
- **Updates** after that go over Bluetooth, and on bench builds also by URL
  over Wi-Fi (`docs/ota.md`).
- Every image keeps its escape hatches: the progress watchdog (the mg
  worker must come round every 15 s), SAFE mode (hold S3 while powering on or
  resetting for about 2 s, or automatically after three failed boots in a row:
  Bluetooth and the console only), the console words, and the CP's reboot into
  the download window on Beken's reboot frame.

The board's flash layout (`partitions/bk7258/auto_partitions.csv` from the
solution): bootloader, CP app, AP app, `ota` (the update package), then
`usr_config` (60 KB): sectors 0-1 the Link setup set, 2-3 settings (an owner
change puts the owner's back to their defaults: the protocol settings, the
speaker level, the clock offset, the vibration switch), 4 the SDK
token, 5 the boot count, 6 the update record, 7-8 Wi-Fi networks and
endpoints, 9-10 the device session's refreshed tokens, 11-13 a Link setup
commit's journal, 14 the card's owner record: whose set the card's files
belong to (the settings record carries its own owner).

## Console

UART0 (the `USB TO UART` port, 115200 8N1) is the CP's shell; the AP's words
go through it as `ap_cmd <word>`, and their replies come back as log lines
starting `@`. The Nordic UART takes the same words without `ap_cmd`, a line
of up to 159 characters (a longer one is refused, never shortened).

| Word | What |
|---|---|
| `mg` | BLE state: name, address, set up, connected, MTU, interval, advertising |
| `sdktoken <token>` / `sdktoken?` | store the SDK token (the wired console only) / its length and SHA-256 prefix |
| `mg.clear` | forget the Link setup set, every saved network and the owner's files on the card |
| `vol [0-100]` | the speaker level |
| `ota?` | the running image and any update |
| `wifi?`, `wifi known`, `wifi forget [ssid]`, `wifi scan` | Wi-Fi (`docs/wifi.md`) |
| `mg.reboot` | restart |
| `pair.confirm` | bench builds: confirm a waiting pairing prompt (no key press) |
| `key <s1\|s2\|s3> [ms\|down\|up]` | bench builds, wired consoles: press a key, through the keys' own debouncer ([`docs/ui.md`](docs/ui.md), Keys) |
| `ble pause [secs\|0]` | bench builds: drop the phone for a while so a bench tool can connect |

Each component adds its own (`aud`, `cam`, `ui`, `led`, `motion?`, `vib`,
`sd`, `nfc`, `usb`, `cmd`, `vm?`): see its doc.

## Tests

```sh
python3 tests/host/run.py            # every suite
python3 tests/host/run.py ota        # the suites whose names contain "ota"
python3 tests/host/run.py --strict   # a skipped check fails its suite
```

Host C tests per component (`components/*/host/run.sh`,
`components/aitoy_audio/test/run_host.sh`), with the host compiler and no
board, on Linux (and `tests/host/build_time.sh`: the build time `build.sh`
gives the SDK). They need zlib and Beken's SDK fetched (`BEKEN_SDK_ROOT`: its
cJSON, its Mbed TLS 3.5.2 for the Wi-Fi session and the update engine's
signature check, built once into `~/.cache`, unless pkg-config has an
`mbedcrypto` 3.5 or later, and its venv's pycryptodome and `cryptography`,
which signs the update tests' packages). Checks that need more are skipped
(`run.py` lists each skip a suite reports, with its reason): ASan/UBSan where
the compiler can't build or run them, the update tests' own-package flow and
flash layout without a release build of the tree (`tools/build.sh` first), the
camera's and pictures' comparisons without ffmpeg, the decoder's ARM frames
without the SDK's `arm-none-eabi-gcc` on PATH. CI
(`.github/workflows/beken.yml`) fetches the SDK, builds the release image,
runs the host tests with all of that and `--strict`, and builds the bench
image.

## Say Muse, never Hatch

Anything a person reads says Muse. `hatch` stays only in the identifiers the
server needs, as [`../esp32/AGENTS.md`](../esp32/AGENTS.md) lists them (the
VM host `hatch.metaaivm.com`, the `hatch-web` app id, `hatch_refresh:`,
`hatch-link:` device ids). Don't copy the name into new code.

## Before you hand back work

1. `python3 tests/host/run.py` passes.
2. `tools/build.sh` and `tools/build.sh --bench` both build.
3. If a board ran it: the boot log reaches `Muse Gadget AIT1 ... starting`
   and `MuseGadget-AIT1-XXXXXX up`, with no fault or reboot loop.
4. No SDK token, flash dump, network password or log with a device's keys
   in what you commit.
