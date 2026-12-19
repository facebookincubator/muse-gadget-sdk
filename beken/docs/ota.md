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

# Firmware updates (MCUmgr SMP over Bluetooth)

The AI Toy takes firmware updates over Bluetooth through the Muse Gadgets
MCUmgr SMP service, as the ESP32 and Zephyr gadgets do: the Muse apps' update,
`esp32/tools/mg_ble_client.py dfu` and other MCUmgr clients. No Muse
command installs firmware, and Link setup's `ota_url` never reaches the
board. A bench build can also fetch the same file over its own Wi-Fi with the
console word `ota.url` ([wifi.md](wifi.md)).

    tools/build.sh  ->  IMAGE .../all-app.bin          the whole flash image (UART download)
                        SMP   .../aitoy_release-<version>-<build id>.smp.bin <sha256> <size>   the update file

    upload (SMP)  ->  ota partition  ->  reset  ->  Beken's bootloader installs it  ->  the new image

The SMP core is the one the ESP32 SDK builds
(`esp32/components/muse_gadget_ble/smp/`); `components/muse_gadget/mg_bk_ota.c`
is the BK7258 update engine under it, `mg_bk_smp.c` its platform (GATT send,
memory, reset, media stop, the flash port, who may update, the image's id),
and `mg_bk_ble.c` holds the characteristic (service
`8D53DC1D-1DB7-4CD3-868B-8A527460AA84`, characteristic
`DA2E7828-FBCE-4E01-AE9E-261174997C48`: write without response, write,
notify).

## Who may update

- **Release builds:** a central that passed this connection's token proof
  (the Muse app), in SAFE too. The board has no confirm-press prompt for
  updates, so any other client is refused with rc 11 (`EACCESSDENIED`);
  update a release unit from a computer over the UART download (the board's
  README). Reads (image state, `mcumgr_params`, echo) stay open.
- **Bench builds** (`tools/build.sh --bench`): any client.
- **Over Wi-Fi:** bench builds only, the console word `ota.url <url>
  [force]`; a release build answers it as a bench build word and has no
  download.
- **An owner change** (a re-setup, Forget, unpair or a revoked refresh
  token) ends the update the former owner started, over Bluetooth or Wi-Fi:
  an upload not yet committed is aborted, nothing more of it is stored or
  marked (each erase and program, the mark last of them, is checked against
  the owner in one step with the change), and the core forgets that the
  connection was allowed, so its chunks, test mark and reset need the new
  owner's proof. The BLE link stays. A package marked before the change
  still installs at the next restart: the change doesn't unmark it.

## How Beken's bootloader installs an update

The project uses Armino's "download partition" scheme: one running image (the
CP's `app` at 0x11000 and the AP's `app1`, both stored with a CRC-16 after
every 32 bytes) and a separate `ota` partition that only holds a package.
At every boot the prebuilt bootloader looks at the ota partition: nothing
there (or a bad header CRC) boots the app; a package with a good header and
body CRC-32 is installed: it erases the app partitions, decrypts (AES-256-CBC
with Beken's fixed key), inflates (zlib) and writes the image, checks the
FNV-1a hash, erases the package's first sector and reboots. It copies and
never swaps: there is no second image and no trial boot. A power cut during
the install leaves the package in place and the next boot installs again.

## The update file

`tools/build.sh` ends with `tools/package_ota.py`, which:

1. checks that the build's `app_pack.rbl` (the SDK's package) decrypts and
   inflates to `app_pack.bin` byte for byte;
2. reads the image's id from it: `mg_bk_image_id` (`mg_bk_smp.c`, 40 bytes:
   `MGIMGID1`, the model `AIT1`, the version, the build id), which must occur
   exactly once;
3. marks the package for this board (its `sn` field `MuseGadget-AIT1`, its
   version the image's) and recomputes the header CRC;
4. signs it: a 72-byte block after the package, `MGSIG256` and an ECDSA
   P-256 signature (r, s: 32 bytes each, big-endian) over SHA-256 of that
   magic and the package (Signing, below);
5. wraps package and signature in the MCUmgr envelope (`smp/pack.py`,
   hash-only, imgtool compatible) with the image's version and build id;
6. checks the result the way the gadget does (`package_ota.py check FILE
   [--key KEY]`).

The build id is a hash of the sources, the variant and the signing key
(`tools/build.sh`), so two different trees, a tree's release and bench
builds, or one tree built with two keys never share one. Two builds of one
tree still make two different update files (the signature is randomized
ECDSA, and the SDK's packer stamps the package header with the time it
packed), so compare update files by build id and size; the flash image,
`all-app.bin`, dated by its commit, is the same byte for byte, so compare it
by SHA-256.

## Signing

Every update file is signed, and the gadget installs only files signed with
the key its image was built with: `tools/build.sh` writes that key's public
half into the image (`mg_bk_sign_key.h`, generated like the build id), and
`package_ota.py` signs with the same key. Release and bench builds sign and
check alike.

The default key is the committed `dev_signing_key.pem` (ECDSA P-256). It is
public on purpose, a community key: anyone can sign an update that a unit
built with it accepts, the way the ESP32 SDK's `dev_signing_key.pem` works.
For a product, make your own key, keep it out of the repository, and build
with it:

    openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out product_key.pem
    MG_SIGNING_KEY=$PWD/product_key.pem tools/build.sh

A build signs with the dev key only when it says it's for development:
`CONFIG_MG_DEV_SIGNING_KEY`, which the AI Toy's defconfig turns on. A
product turns it off in its defconfig; `tools/build.sh` then stops before
building when the key is missing or is the dev key, matched by its file and
by its public key (a copy under another name or encoding too), as the ESP32
and Zephyr SDKs' product builds do.

A unit takes updates signed with the key of the image it runs. To move a
dev-key unit to a product key, give it one update signed with the dev key
whose image was built with the product key (or write that image over the
UART download).

## What the gadget checks (mg_bk_ota.c)

- **First chunk:** the package fits the ota partition; the installed
  bootloader's own partition table puts its download partition at this
  image's ota partition and `app` at 0x11000 (else updates answer
  `ENOTSUP`). The ota partition's first sector is erased: from here to the
  commit the bootloader sees no package.
- **At byte 96:** the header (magic, CRC, the `MuseGadget-AIT1` mark, name
  `app`, algorithm, sizes within the app region, a signature block after
  the package); anything else is refused (rc 3, rc 2 for too big, rc 9 and
  `ota: update refused: the package isn't signed` for no signature block)
  before a byte reaches flash. The rest streams into the ota partition,
  each sector checked erased, programmed and read back (a mismatch gets one
  more erase and program), then a 2 ms pause; the first sector stays in RAM.
  The pause is for the CP: every flash read and program goes to its flash
  server as 512-byte requests over the IPC channel Beken's AP-to-CP
  heartbeat shares, and the CP asserts (`IPC[1]heartbeat timeout`, then
  `Assert at: mb_ipc_task`) after 6 s without one, so the writer never runs
  two sectors' requests back to back (about 1 s over a 2 MB package).
- **Test or confirm write:** the engine runs the bootloader's install in RAM:
  decrypt and inflate (never past the stated size), then the signature with
  this image's key (`ota: update refused: the signature doesn't verify with
  this image's key`), then the end of the stream and its padding, the body
  CRC, the size and hash, exactly one image id with model `AIT1` and the
  envelope's version and build id. Any failure is rc 9 (corrupt or
  not signed with this key) or rc 3, and nothing is marked: a package the
  bootloader would erase the app for and then fail on, or one this image's
  key didn't sign, never gets that far.
- **Commit:** the core's record first (usr_config sector 6), then the first
  sector, its magic last. Only now does the bootloader see a package. Every
  update is permanent: image state shows the new image `pending` and
  `permanent` until the reset, a confirm is answered 0.
- **Reset:** the gadget disconnects and restarts as a planned restart (the
  boot guard doesn't count it); the bootloader installs; the new image
  reports the envelope's hash for itself.

Every erase and program is limited to the ota partition and the record
sector, by the engine and again by `mg_bk_flash_ota` (`mg_bk_store.c`); the
bootloader and app partitions are write-protected in the partition table.
easyflash, `sys_rf` (RF calibration) and `sys_net` (MAC address) are never
written.

**Media and memory.** The first chunk stops reply playback, the client's
capture and the audio path; an update that ends without a commit starts the
audio path again. The core's state comes from the heap at the first SMP
write; the engine holds about 8 KB of internal RAM from the first chunk to
the commit, plus PSRAM for the check and mbedTLS's heap for the signature.

**Speed.** While an image uploads the gadget asks for a 7.5-15 ms connection
interval (Android grants it), then 15 ms as min = max (what iOS and macOS
accept), and gives the link's own interval back 5 seconds after the update.
About 17-22 KB/s at 15 ms with two or three requests in flight; every 4 KiB
erase stalls the radio, since the CP runs both. The UART log shows each
step (`update: 7.5-15 ms: asked ...`, `connection parameters updated: ...`).

**On the eyes.** "Updating N%" while the file comes in, "Installing, don't
remove" through the check, "Restarting" from the reset, "Update stopped" when
it ends without an install. "Installing, don't remove" and "Restarting" own
the screen (docs/ui.md): a pairing prompt waits under them, not armed, and a
key hold whose ring they cover does nothing until the keys are let go.

**Console:** `ota?` (UART or Nordic UART): the running image, the progress
and whether the bootloader's table matches.

## Over Wi-Fi: ota.url (bench builds)

A bench build's console word `ota.url <url> [force]` fetches the same
`.smp.bin` from an `https://` or `http://` URL over the gadget's own Wi-Fi
(`components/mg_ota_wifi`, [wifi.md](wifi.md)). The file goes through the
same engine with the same checks, the signature included; only the front end
differs. One update runs at a time: SMP and `ota.url` refuse each other while
one holds the engine, and only the holder touches it (`ota.url` runs the
install check on its own task). While either holds it, a USB host's
1200-baud restart is refused ([storage.md](storage.md)), and once such a
restart is decided neither starts. On the wired console the AP's shell ends
an unquoted word at a comma, so a URL with a comma goes in double quotes
(`ota.url "https://.../a,b.smp.bin"`); the console puts the line back
together for the word, a quoted word with spaces quoted again (a network
name for `wifi join "my net"`).

## Host tests

`components/muse_gadget/host/run.sh` (also `tests/host/run.py`): a C
compiler, zlib, Mbed TLS (`tools/host_deps.sh`) and a Python with
pycryptodome and cryptography (the SDK's venv has them). The test packages
are signed with the same key as a build (`MG_SIGNING_KEY`, else the dev
key), and the engine is built with its public half.

- `test_engine`: the engine on an 8 MiB NOR model with the bootloader modeled
  step by step: good updates of every shape; every refusal, an unsigned
  file, another key's and a flipped signature byte included; a memory
  failure at each allocation; power cuts at every erase and program of an
  update and of the record, torn the worst way, from clean and dirty flash:
  the bootloader never installs anything partial, the old image runs, the
  record is the old one, the new one or absent, never torn, and the next
  update installs; flash that reports success and isn't (erases that do
  nothing, dropped programs); the writer's pacing: each sector one burst of
  flash requests (counted as the board's flash client sends them) ending in
  one pause, into a blank partition and a dirty one.
- `test_ota.py`: the SMP core over the engine and the bootloader model,
  driven by the conformance client (`smp/conformance/smplink.py`) through the
  Muse apps' Android and iOS update flows: MTU 23 and 517, resume after a
  link drop, refusals (the signature's too), the release gate (only a
  proven connection changes the image; a link drop ends the proof, and an
  owner change on the same connection ends the transfer, even while its
  test mark's check runs: nothing is marked), image
  state through test, reset and confirm, power cuts mid-upload and at the
  commit, the signing key a build may use (the dev key only in a development
  build), and, with a build of this tree (`AIT1_BUILD_DIR`), an update with
  the build's own package.
- `test_link`: the connection-interval decisions for a central that never
  answers and for out-of-range parameters, and Apple's rules on every
  give-back.

## Limits

- No revert and no trial boot: the bootloader keeps no second image. The way
  back from a bad image is SAFE (BLE and the console, the SMP service
  included): hold S3 while powering on or resetting for about 2 s, or it starts
  in SAFE on its own after three failed boots; below that is the chip's ROM
  UART download.
- Beken's bootloader checks no signature (its package key is Beken's fixed
  default): the engine checks it before it marks a package, so over the air
  only signed files reach the bootloader, while the UART download writes
  whatever it is given. Who may update is decided by the gate above.
- The SDK's own HTTP update words (`http_ota`, `http_new_ota`), which install
  unsigned packages, are off in both cores' images (`CONFIG_OTA_HTTP`). The
  wired consoles (UART0 and the USB console) still reach the SDK's other
  shell words; like the UART download, they need a cable.
