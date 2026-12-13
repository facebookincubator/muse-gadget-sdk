# Pixel avatar converter

This is a **converter library and CLI**. It implements the frozen
[`../protocols/PIXEL_AVATAR.md`](../protocols/PIXEL_AVATAR.md) v1 contract. No
network image fetching, generative model, training, anatomy inference, face rig,
**general background segmentation**, device connection, firmware build, or
public service is included. An explicitly opt-in conservative uniform-white
matte is described below; it does not change the frozen pack layout or default
output. All test art is synthetic robot, animal, plant, outlined-white and
geometric logo art created with Pillow; no default Meta character or private
avatar is included.

## Run locally

Python 3.10+ and Pillow are required (validated with Python 3.12 / Pillow 13).
From the SDK root, with a Python environment that already has Pillow:

```sh
python -m avatar_pixel compile --input local.png --output avatar.mspix \
  --profile 96 --colors 24 --preview preview.png --manifest manifest.json
```

`--profile` is 64 (default) or 96; `--colors` is an integer 2..64 (default 24).
`--dither` enables deterministic fixed-point Floyd-Steinberg palette dithering.
`--remove-white-background` explicitly enables the conservative white matte
(default **false**). Its library name is `remove_white_background`, a strict
boolean. Omission or explicit false gives the same pack, preview and manifest
bytes as without the option. Existing nonopaque alpha is never replaced by this option.
`--source-key` accepts exactly 64 hex characters. Without it, the generation
key is SHA-256 of the **original encoded input**, not resized pixels. The key is
opaque caller data, not a credential, path, ownership proof or trusted-source
bypass. A paired-device installer may supply its own generation digest, but
must perform its own pairing/generation validation outside this converter.

CLI input is a bounded regular local file. Output files are **new only** and
created with mode 0600; existing files/symlinks are never overwritten. Failed
multi-file writes roll back only files created by that invocation. Destination
directories must already exist. Optional PNG/JSON files are explicit, private
CLI exports. Mode 0600 is owner-only on Linux and macOS; on Windows, where the
folder's ACL decides who can read a new file, write into a private folder.

```python
from avatar_pixel import compile_image, validate_pack

# Caller is responsible for reading a private local input with a bounded read.
result = compile_image(image_bytes, profile=64, colors=24, dither=False)
metadata = validate_pack(result.pack)
# result.pack / result.preview_png / result.manifest stay in caller memory.
# Do not log them or treat source_key as a trusted identity assertion.
```

`AvatarError.code` is a fixed, input-free error code. `Compilation` hides private
bytes and its manifest from `repr`. The compiler performs no file/network I/O.
`validate_pack` checks byte boundaries, dimensions, flags/capabilities, both
CRCs, every palette index (even transparent cells), and nonempty A8 alpha.

## Image processing / generic runtime data

- Only static single-frame PNG, JPEG and WebP; at most 2 MiB encoded, 2048 per
  source edge and 4,194,304 source pixels. Animated/APNG/multipage images,
  malformed decodes, bombs and other decoders are rejected. EXIF orientation
  is respected; EXIF/ICC/text metadata is not copied into the PNG preview.
- Contain-fit into a centered 64x64 or 96x96 transparent canvas, **no crop**.
  Enlargement uses nearest-neighbor; reduction uses Pillow BOX resampling.
  Source backgrounds remain by default, with no inferred mask. Original A8
  transparency is resized, not thresholded; black is a normal color. Extra
  contain-fit
  padding is transparent. Fine detail may disappear during downsampling.
- Fully transparent RGB does not consume the visible palette budget. If all
  distinct visible RGB565 values fit, they are preserved exactly. Otherwise,
  Pillow median-cut selects bounded clusters; unique source RGB565
  representatives prevent palette collapse. Nearest-color mapping has exact
  RGB565 matches and stable ties. Optional dither leaves A8 independent and
  discards color error at fully transparent cells. Lossy quantization can merge
  some colors; distinctions below RGB565 precision cannot be preserved.
- The PNG preview is **the actual packed RGB565 + A8 sprite**, expanded 4x using
  nearest-neighbor (256x256 or 384x384), not a smoothed original approximation.
  Both pack and preview are bounded. No timestamps/random seeds/version fields
  are inserted. Same input/options and supported Pillow build produce identical
  bytes; pin the Pillow version/build for reproducibility across deployments.
- Packs contain generic immutable data only. Runtime breathing, bobbing, tap
  and state feedback are represented by capability mask 15, not executable
  code or per-avatar anatomy. Device rendering and binding are separate work.

## Optional conservative uniform-white matte (algorithm v1)

```python
result = compile_image(image_bytes, remove_white_background=True)
```

Or add `--remove-white-background` to the `compile` CLI. This is deterministic
border-connected uniform-white matting, **not general background segmentation**,
a learned model, a global white color key, or an anatomy/white-fur classifier.
No arbitrary thresholds, URLs or trusted-source overrides are accepted.

1. Only fully opaque RGBA inputs are eligible. Any nonopaque alpha makes the
   helper return an unchanged copy, including hidden RGB and all alpha values;
   no matte shrink is performed. Opaque mask work is bounded to longest edge
   **466**, using contain-fit BOX shrink before masking for larger input, never
   crop or enlargement. Normal encoded/decoded source bounds remain enforced.
2. Normalize RGB through RGB565 (5/6/5 bits and bit replication). A core-white
   pixel has minimum channel >=240 and maximum-minus-minimum <=16. Require all
   four corners core-white and >=98% of **unique** border pixels core-white.
   Otherwise skip. Seed every core-white border cell and 4-connected flood-fill
   core-white cells only. These cells get A8=0; all retained cells start at 255.
   If no foreground survives, skip instead of manufacturing empty alpha.
   Enclosed white highlights/foreground are deliberately retained. On any skip,
   the unchanged original copy is returned; an analysis downsample is discarded.
3. Using the original immutable normalized RGB/core mask, soften only retained
   pixels with minimum >=224, chroma <=32 and a 4-neighbor removed core-white
   cell. Among retained 4-neighbors with minimum <220, select the largest
   `dF = 255 - minimum`. With `dC = 255 - minimum(current)`, alpha is
   `clamp(round(dC * 255 / dF), 1, 255)`. No strong neighbor means no softening.
   Strong foreground cannot itself satisfy the soft criterion, so pass order
   cannot alter source colors or strength.
4. Compute **all** alpha first, then remove white contamination. For partial
   alpha `a`, each channel uses `q = max(0, c - (255 - a))`, then unpremultiplied
   `clamp(round(q * 255 / a), 0, 255)`. Alpha-zero RGB is black/zero; alpha-255
   RGB retains the normalized source. Both rounds are nonnegative nearest
   integer, **ties up**, implemented as `(n + floor(d/2)) // d`, matching C.

Only when the option is true, `metadata.white_background` reports `applied`,
`removed`, `softened`, `width` and `height`. Counts and dimensions describe the
bounded **matte-analysis grid**, not final profile cells. Skips report zero
removed/softened; existing-alpha skips have a zero-sized analysis grid. The
source dimensions and default source-key digest still refer to the original
input, and flags/capabilities/binary layout remain unchanged.

White foreground touching/merging into the white border may be lost; the
algorithm does not promise perfect segmentation. Fine outlines/details can be
lost during bounded shrink. Colored/nonuniform borders are conservatively
skipped. No device or phone UI is changed by this converter option.

## Binary layout

Header: `struct.Struct("<8sIHHHHI32sII")`, exactly 64 bytes. Magic
`MSPIX01\0`; exact total file size; width/height; palette count (actual 1..64,
which may be below requested 2..64 for a uniform source); flags 0; capabilities
15; 32-byte generation digest; IEEE payload CRC32; IEEE CRC32 of header bytes
0..59. Payload is **little-endian RGB565 palette**, then row-major one-byte
indices, then row-major A8 alpha. No trailing bytes. Every index is valid and
at least one alpha cell is nonzero. RGB565 is red bits 11..15, green 5..10,
blue 0..4; preview expands by bit replication.

## Tests / integration / extension points

From SDK root (no firmware/device/USB access, network downloads or new packages):

```sh
PYTHONDONTWRITEBYTECODE=1 python -B -m unittest discover \
  -s avatar_pixel/tests -p 'test_*.py' -v
python -m py_compile avatar_pixel/__init__.py avatar_pixel/compiler.py \
  avatar_pixel/matte.py avatar_pixel/__main__.py
```

Tests cover synthetic diverse shapes; PNG/JPEG/WebP; alpha/background and black;
RGB565 color distinction; deterministic packs/previews; both profiles/color
limits; malformed/bomb/animated inputs; exact header/CRCs and bad transparent
indices; URL refusal; conservative white-matte core/soft vectors, enclosed
white highlights, arbitrary-border/blank/alpha skips, 466px analysis bounds,
optional CLI behavior and unchanged default bytes; no private logs/files; and
private new-only CLI exports.
Test filesystem scratch is confined to new `.test-*` directories within this
package and removed at test completion.

The converter is independent of the ESP32 pack reader and installer
(`esp32/main/pixel_avatar.c`, `esp32/tools/muse/pixel_avatar.py`), which use it
through `compile_image`. Future style algorithms belong behind explicit versioned compiler options,
with security bounds/determinism tests retained. Any future generative model,
remote input, anatomy rig or background segmentation beyond the explicit
conservative-white option would need a separate reviewed contract, not a silent
change to the frozen binary v1.
