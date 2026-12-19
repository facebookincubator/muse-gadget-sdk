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

# minimp3

A small MP3 decoder by lieff, for playing replies through a TTS API of your own.

| Property | Details |
|---|---|
| Upstream | https://github.com/lieff/minimp3 |
| Version | commit `eeac2cfdd459f29581132419f870c55cb76c1ddc` (2026-12-14) |
| License | CC0-1.0, public domain. See [`LICENSE`](LICENSE). |

## What's upstream and what's ours

| File | From | License |
|---|---|---|
| `include/minimp3.h` | upstream, with the change below | CC0-1.0 |
| `LICENSE` | upstream, unmodified | CC0-1.0 |
| `src/minimp3.c` | Meta: builds the decoder once, MP3 only, no SIMD | Apache-2.0 |
| `CMakeLists.txt` | Meta | Apache-2.0 |
| `README.md` | Meta | Apache-2.0 |

Don't edit or restyle `include/minimp3.h` beyond the change below, and don't
add a Meta copyright header to it. Set build options in `src/minimp3.c`
instead.

## Our change to `minimp3.h`

One table row, in `L3_read_side_info()`: `g_scf_mixed[1]`, the scale-factor
bands of a mixed block at 8 kHz (MPEG-2.5). Upstream's row starts
`12,12,12,4,4,4,8,8,8`, so its long part ends at line 48, but `L3_decode()`
reorders the short part from line 72 (four subbands at 8 kHz), and the reorder
wrote lines 72 to 599 of a 576-line channel: 96 bytes past it, into the other
channel's lines or the scale factors after them. The row is now the standard's:
the six long bands of 12 lines (72), then the short bands from the fourth, as
`g_scf_short[1]` has them. Only 8 kHz mixed blocks decode differently.
`tests/test_minimp3.py` checks every mixed row against the decoder.

Upstream still has the old row (checked at `eeac2cfd`, 2026-12-14).

## Updating

1. Copy `minimp3.h` from the new upstream commit into `include/`, unchanged.
2. Make our change again, unless upstream has it (`tests/test_minimp3.py`
   fails until it's in).
3. Check upstream's `LICENSE` is still CC0 and copy it over too.
4. Update the commit and date above.
