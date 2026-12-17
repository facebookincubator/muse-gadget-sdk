<!-- Copyright (c) Meta Platforms, Inc. and affiliates. SPDX-License-Identifier: Apache-2.0 -->
# Reusable pixel-art avatars

The experimental `CONFIG_MUSE_PIXEL_AVATAR` path uses one shared local renderer for many avatar types. The converter in [`../../avatar_pixel/`](../../avatar_pixel/README.md) produces a version 1 indexed sprite or a version 2 action pack. Both formats contain palettes, indices and independent alpha masks. The output is data, not custom C, WASM or an inferred face rig. After firmware gains the version 2 reader, each new asset needs no firmware rebuild.

The default conversion is deterministic image processing: contain-fit framing, palette reduction, optional dithering, and nearest-neighbor enlargement. Source alpha and background are preserved unless `--remove-white-background` (or the library's `remove_white_background=True`) enables [conservative uniform-white matting](avatar-background.md). Generic whole-sprite breathing, bobbing, tap feedback and subtle state tint run on the ESP32. A plant, animal, robot or abstract logo can use the same runtime. Individual eye/mouth/limb rigging and full phone-character parity are not part of v1.

## Build

Use ESP-IDF v6.0.3 and your board's existing hardware/SDK-token setup. Enable these options in a local fragment outside version control:

```text
CONFIG_MUSE_AVATAR_SYNC=y
CONFIG_MUSE_PIXEL_AVATAR=y
```

For the Waveshare ESP32-P4 3.5, build in a separate directory using `sdkconfig.defaults`, `devices/sdkconfig.muse`, `devices/sdkconfig.muse-waveshare-p4-lcd35` and that fragment. Keep silicon-revision settings as described in [the P4 setup guide](../devices/waveshare-p4-lcd35.md). The new feature defaults off and works independently of `CONFIG_MUSE_AVATAR_ANIMATIONS`; original still images and H.264 clips remain separate fallback sources. Do not enable Apps, camera or live voice merely to use a pixel sprite.

The optional `devices/sdkconfig.muse-avatar-rendering` fragment enables avatar sync, pixel packs, white matting and software H.264 on a PSRAM-equipped S3/P4 UI board. CI builds that profile on the P4 3.5, S3 1.75C and S3 2.06, in addition to their normal profiles. It contains no token or personal asset and does not select pixel style. To use only pixels, keep the smaller two-option fragment above. The [S3 2.06 validation notes](avatar-validation-s3-206.md) explain its board-level PSRAM placement and bounded image-admission fixes.

The native renderer/parser is `components/muse/muse_pixel_art.c`; the owner-bound cache/USB installer is `main/pixel_avatar.c`. The UI pins a model and its pose per render strip, so a concurrent asset/source change cannot free its palette or mix transforms halfway through a strip.

## Compile the current personal avatar

Use Python with Pillow and pyserial, from `esp32/`:

```sh
python tools/muse/pixel_avatar.py compile-current --port PORT \
  --output /private/path/avatar.mspix --preview /private/path/avatar.png \
  --profile 64 --colors 24 --dither
python tools/muse/pixel_avatar.py install --port PORT /private/path/avatar.mspix
```

Output files are new-only private files. The helper exports the canonical personal still over the existing USB console, checks dimensions/CRC/generation, calls the `avatar_pixel.compile_image` library, then installs the validated data pack. No token, prompt, public image upload, avatar regeneration or firmware rebuild is needed. A source change during export/install rejects the candidate rather than mixing avatar generations.

For independent images, use the root CLI:

```sh
python -m avatar_pixel compile --input avatar.png --output avatar.mspix \
  --profile 96 --colors 24 --preview preview.png
```

See the [converter](../../avatar_pixel/README.md) and [format contract](../../protocols/PIXEL_AVATAR.md).

## Compile action clips

Version 2 accepts one animated GIF, APNG or WebP input per action. It also accepts ordered single-frame PNG, GIF or WebP inputs. Repeat `--action` for each ordered frame. Use the SDK helper from `esp32/` to read the current paired gadget's source key:

```sh
python tools/muse/pixel_avatar.py compile-actions --port PORT \
  --output /private/avatar.mspix --profile 48 --colors 24 \
  --action idle=idle.gif --action listening=listen-01.png \
  --action listening=listen-02.png --action thinking=thinking.webp \
  --action speaking=speaking.gif
python tools/muse/pixel_avatar.py install --port PORT /private/avatar.mspix
```

Supported action names are `idle`, `listening`, `thinking`, `working`, `speaking`, `happy`, `tap`, `boot`, `error` and `off`. The existing pose selects `working` while Muse is thinking and the pose marks working. Otherwise, thinking selects `thinking`. A tap reaction selects `tap` for up to 850 ms. After that, active happiness selects `happy`.

Modes take priority over reactions. Missing `thinking` or `working` actions use the other action when available. Missing `tap` or `happy` actions use the other action. Any other missing action uses `idle`. Every version 2 pack must include a looping `idle` action. The exact ID map, state priorities and fallback rules are in the [format contract](../../protocols/PIXEL_AVATAR.md).

The converter loops clips by default except `boot`, `happy` and `tap`.
Use `--once NAME` or `--loop NAME` to change a clip's loop flag.
A one-shot clip holds its last frame until the action changes.
The converter limits animation frame durations to 20..5,000 ms.
Ordered still frames use `--frame-ms` (default 100 ms).

Each input file is at most 2 MiB. All action inputs together are at most 8 MiB. An action can have at most 30 frames and 30 seconds of timing. A pack can have at most 120 frames and 65,536 bytes. The default animation profile is 48 pixels. Reduce the profile, color count or frame count if the pack exceeds the limit. The ESP32 reads only the bounded indexed frame data. It does not decode animation source files.

The existing `install` command validates and installs both pack versions. It requires the paired owner and current source key, then uses the existing serial transaction. The previous pack remains installed if validation or storage fails. Once firmware has the version 2 reader, each new pack installs as data and needs no rebuild.

## Device controls and diagnostics

These are serial maintenance commands, not unauthenticated network endpoints:

```text
>pixel
>pixel.on
>pixel.off
>pixel.assets
>pixel.image
>pixel.begin=SIZE,SOURCE_KEY
>pixel.chunk=OFFSET:BASE64
>pixel.commit
>pixel.abort
```

`pixel` reports numeric pack/cache/upload counters and matching state, never pairing credentials. `pixel.on/off` persists the local appearance selection with readback; normal rendering remains the default until explicitly enabled. Select My Muse as the avatar source for the pixel pack; Built-in still selects the existing local procedural character. Use `install --no-enable` to stage a pack without changing the current style. The helper preserves an exported A8 plane through compilation; `pixel.image_alpha` describes alpha availability and byte counts from the actual pinned image, while legacy `pixel.image` remains RGB-only. The speaker/mute button and existing captions, touch controls and volume gestures are unchanged.

The installer bounds the entire pack to 64 KiB and every chunk to 600 bytes. It validates the paired owner, the current still's content key, palette/indices/alpha, dimensions, capability mask and CRCs before atomic file replacement. Incomplete/invalid candidates leave the previous good pack intact. Staging expires after 30 seconds without progress and abort releases its memory.

## Offline restoration and boundaries

A saved model is read from the existing private avatar directory on the `files` LittleFS volume. It is bound to the stored pairing, the explicit endpoint/VM settings and the VM the gadget last connected to (saved for offline starts, as the still cache's binding is), not to transient connection success or a newly resolved VM bearer. On another VM of the same account the pack doesn't show; back on its own VM it does. A cloud HTTP 502 does not itself invalidate a matching pixel pack. Temporary storage/allocation failures are retried with bounded backoff instead of marking a failed load complete.

A pack is bound to the still it was made from: the URL of the copy the device fetches and that copy's strong ETag. A new picture hides it once its download ends, or fails after its first piece named the new ETag, and the current personal still shows until that picture is compiled; an identity edit that keeps the picture, such as a rename, keeps the pack. A still served without a strong ETag has no content key, so no pack shows or installs for it. Pairing changes, unpairing, and explicit endpoint/VM changes must not expose the old owner's assets. Credential rotation can change the stored owner fingerprint and requires revalidation/reinstallation; this release does not promise cache continuity across every credential rotation. The saved pack is private.

No failed mount formats existing files data. The `files` volume must already be usable for installation; otherwise report the storage failure and obtain explicit authorization before repairing or formatting it. Interrupted cache updates keep the prior valid file. A corrupted/mismatched pack is rejected, not run as code or trusted because of its hash.

## Validation

Run the converter tests from the SDK root and the native parser/backend tests from `esp32/`:

```sh
python -m unittest discover -s avatar_pixel/tests -p 'test_*.py'
python -m unittest discover -s tests -p test_pixel_art.py
python -m unittest discover -s tests -p test_pixel_backend.py
```

The C harnesses use ASan/UBSan and test hostile bounds, alpha/opaque black,
immutable strips, owner/generation changes, temporary mount/allocation retries,
interrupted candidates and pinned-model lifetime. The compiler-to-C integration
test feeds synthetic robot, animal, plant and logo packs at both supported
profiles into the production parser and renderer.

Snapshot validation builds additionally accept `pixel.test_wifi=0/1`. The
command persists a private test flag with readback and disables or restores the
existing Wi-Fi setting. During the isolated test, the flag suppresses Link's
initial boot scan/join/VM request as well as the keeper's autojoin; merely
disconnecting after startup is not adequate offline evidence. Restore the
original Wi-Fi-on setting and clear that flag in a `finally` block. Builds
without snapshots omit both the command and boot override.

Native P4/S3 builds and on-device cold boot, offline restore, rendering, state
transitions, settings preservation and memory measurements remain required for
a deployment. Generic visual feedback does not claim anatomical expressions,
audible TTS or precise speech lip-sync.
