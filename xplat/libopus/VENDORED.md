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

# libopus: vendored release

xiph.org's Opus codec (RFC 6716), the libopus 1.6.1 release as it ships. Every
file here but this note and `VENDORED.sha256` is upstream's, unchanged.

| | |
|---|---|
| Upstream | https://opus-codec.org, https://gitlab.xiph.org/xiph/opus |
| Release | `opus-1.6.1.tar.gz` from https://downloads.xiph.org/releases/opus/, SHA-256 `6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1` (as Xiph's `SHA256SUMS.txt` there lists it), extracted whole: 482 files |
| License | BSD-3-Clause, Copyright Xiph.Org, Skype Limited, Octasic, Jean-Marc Valin, Timothy B. Terriberry, CSIRO, Gregory Maxwell, Mark Borgerding, Erik de Castro Lopo, Mozilla, Amazon. See [`COPYING`](COPYING), which also names the royalty-free patent licenses Opus is subject to. |

`VENDORED.sha256` lists the SHA-256 of every file of the tarball, so
`shasum -a 256 -c VENDORED.sha256` run here checks the copy, and
`esp32/tests/test_mg_codecs.py` (`test_libopus_is_the_release`) fails on a file
added, removed or edited. Don't edit anything here: choose what the firmware
builds with compile-time options, as for the other codecs in `xplat/`.

## What the SDK builds

Only the CELT layer, in fixed point, for CELT-only Opus over musegadgets BLE
(`protocols/mgcommands.h`, audio_opus):

- `esp32/components/libopus` compiles `celt_sources.mk`'s `CELT_SOURCES` (the
  CELT encoder and decoder in generic C) with `OPUS_BUILD FIXED_POINT
  DISABLE_FLOAT_API VAR_ARRAYS HAVE_LRINT HAVE_LRINTF`
  (`opus_config.cmake`), and `silk/` for its headers only (`celt/vq.c`
  includes `SigProc_FIX.h`). No SILK, no Opus API or mode switching, no DNN
  features, and none of the x86, Arm or MIPS code.
- `esp32/components/muse_gadget_ble/mg_opus.c` drives that layer
  (`celt/celt.h`'s `celt_encoder_init`, `celt_encode_with_ec`,
  `celt_decode_with_ec`) as `opus_encode` and `opus_decode` drive it for a
  CELT-only stream, and writes and reads the TOC byte itself: 16 kHz mono,
  20 ms frames, 16 kb/s CBR at complexity 5, so every packet is 40 bytes with
  TOC `0xB8` (config 23: CELT-only, wideband, 20 ms). `celt.h` isn't part of
  libopus's public API, which is why the release is pinned.
- On the ESP32-S3 (`-O2`) that is about 82 KB of code and tables for the
  encoder and decoder together, against about 190 KB through the Opus API
  (SILK and the mode logic come with it). The states are about 5 KB
  (encoder) and 9.5 KB (decoder).

The host tests build the whole library too: stock `opus_decode` plays the
firmware's packets exactly as `mg_opus_decode` does, and `mg_opus_decode`
plays stock `opus_encode`'s for the same stream (`test_mg_codecs.py`,
`tests/mg_opus_interop.c`).

## Updating

1. Download the new release tarball and check it against Xiph's
   `SHA256SUMS.txt`.
2. Replace this directory with the tarball's contents (keep this note),
   then regenerate the list:

   ```sh
   cd xplat/libopus
   find . -type f ! -name VENDORED.md ! -name VENDORED.sha256 | sed 's|^\./||' | LC_ALL=C sort \
     | while read -r f; do shasum -a 256 "$f"; done > VENDORED.sha256
   ```

3. Update the release and its SHA-256 in this note and in
   `test_libopus_is_the_release`, compare `celt_sources.mk` with
   `MG_OPUS_CELT_SOURCES` in `esp32/components/libopus/opus_config.cmake`,
   and check that `celt.h` still declares what `mg_opus.c` calls.
4. Run `python3 -m unittest discover -s esp32/tests -p 'test_mg_*.py'` and
   build a board with `CONFIG_MUSE_GADGET_BLE_OPUS`; on the board,
   `>opus.bench` shows the timing and that it codes bit for bit as the host
   (`mg_opus_bench.h`).
