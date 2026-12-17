# Pixel avatar asset contract (v1 and v2)

The renderer accepts data-only pixel avatar packs. It runs no avatar-specific code and infers no face rig.
Version 1 stores one indexed image. Version 2 stores bounded frame sequences for named actions.
Both versions use the existing owner and source binding, storage, and serial installation path.

## Shared limits and header

All integers and RGB565 palette entries use little-endian byte order.
CRC values use IEEE CRC32, as returned by Python `zlib.crc32`.
Each pack can use at most 65,536 bytes. Both versions use this 64-byte header:

| Offset | Field | Size | Rules |
| --- | --- | --- | --- |
| 0 | magic | 8 | `MSPIX01\0` or `MSPIX02\0` |
| 8 | total_size | u32 | Exact file size, with no trailing bytes |
| 12 | width | u16 | 16..128 pixels |
| 14 | height | u16 | 16..128 pixels |
| 16 | count | u16 | Palette entries in v1, action records in v2 |
| 18 | flags | u16 | 0. The parser rejects unknown flags. |
| 20 | capabilities | u32 | 15: generic breathing, bob, tap and state feedback. No face rig. |
| 24 | source_key | 32 bytes | Opaque SHA-256 asset-generation key |
| 56 | payload_crc | u32 | CRC32 of all bytes after offset 64 |
| 60 | header_crc | u32 | CRC32 of bytes 0..59 |

The source key follows the existing v1 rules.
With avatar sync, the key hashes the URL and strong ETag of the still copy that the device fetched.
The key does not use the identity revision, so a rename keeps the pack.
Without avatar sync, the key hashes `muse-pixel-face-v1`, its NUL terminator, and the stored JPEG bytes.
The SDK installer reads the current key from the paired gadget before compilation or installation.
It takes the key from `pixel.image`'s `source_key` or `pixel.assets` and never computes it.
The key is never a credential.

## Version 1 payload

The v1 payload stores `palette_count * 2` RGB565 bytes first.
It stores `width * height` palette indices next, followed by the same number of alpha bytes.
The palette count ranges from 1 to 64.
Every index must be less than the palette count, including transparent cells.
At least one alpha value must be nonzero. Black is an ordinary color.
The renderer composites alpha values from 0 to 255 onto the selected UI background.

Version 1 remains a single image with `MSPIX01\0` magic.
The v1 pack bytes remain unchanged. The device parses v1 packs as static images.

## Version 2 payload

The v2 payload contains 1 to 10 action records. Every pack must contain `idle`.
Each action ID must be unique. The converter writes records in ascending ID order.
The device accepts records in any order.

Each action record has this 8-byte layout, `struct.Struct("<HHHH")`:

| Field | Size | Rules |
| --- | --- | --- |
| action_id | u16 | One of the names in the action table below |
| flags | u16 | Bit 0 enables looping. The parser rejects all other bits. |
| frame_count | u16 | 1..30 |
| reserved | u16 | 0 |

Each frame has this 12-byte header, `struct.Struct("<HHII")`:

| Field | Size | Rules |
| --- | --- | --- |
| duration_ms | u16 | 20..5,000 ms |
| palette_count | u16 | 1..64 |
| payload_size | u32 | Exactly `2 * palette_count + 2 * width * height` |
| frame_crc | u32 | CRC32 of the frame payload |

Each frame uses the v1 palette, index, and alpha layout.
All frames use the header width and height.
An action can last at most 30,000 ms. Its duration equals the sum of its frame durations.
A pack can contain at most 120 frames. The `idle` action must loop.
A looping action returns to its first frame after its last frame.
A one-shot action holds its last frame until the selected action changes.

The device checks pack and frame lengths, action IDs, frame counts, durations, indices, alpha, and CRCs.
It checks every value before it publishes the pack.
The device does not decode GIF, APNG, WebP, or PNG animation data.

## Action names, selection and fallback

This table defines each action name and ID:

| ID | Name | Selected when |
| --- | --- | --- |
| 0 | `idle` | No higher-priority action applies |
| 1 | `listening` | Muse mode is listening |
| 2 | `thinking` | Muse mode is thinking and the pose is not working |
| 3 | `working` | Muse mode is thinking and the existing pose marks working |
| 4 | `speaking` | Muse mode is speaking |
| 5 | `happy` | Muse is idle and the existing happiness value is nonzero |
| 6 | `tap` | Muse is idle, happiness is active, and the existing happy-reaction age is under 850 ms |
| 7 | `boot` | Muse mode is boot |
| 8 | `error` | Muse mode is error |
| 9 | `off` | Muse mode is off |

Mode actions take priority over `tap` and `happy`.
The device selects `tap` before `happy` during the 850 ms reaction window.
The UI maps a pending reply to idle, then selects `tap`, `happy`, or `idle` by the same rules.

If `thinking` is missing, the device uses `working` when available.
If `working` is missing, it uses `thinking` when available.
If `tap` or `happy` is missing, it uses the other action when available.
Every other missing action uses `idle`.
The parser rejects packs without `idle`. A v1 pack stays static.
If the user has not installed or selected a matching pixel pack, the device uses the existing avatar path.

The frame clock uses the existing pose.
A mode action follows the time in that mode and resets when the mode changes.
A `happy` or `tap` action follows the reaction age and resets when a new reaction starts.
The UI redraws the canvas when an action or frame changes.
Each render strip uses the same pinned pack and pose for the full read.

## Device integration

Opt-in `CONFIG_MUSE_PIXEL_AVATAR` requires avatar sync or the avatar face (`CONFIG_MUSE_AVATAR_FACE`), LVGL UI and PSRAM; default is off. Without avatar sync, the avatar face's stored picture is the pack's source and the Watch face's Pixel choice shows the pack. A new installed data pack does not require firmware rebuilding once the renderer is installed. The existing original still and H.264 source remain independent fallbacks. A pixel-appearance selection chooses the installed pack; generic runtime transforms must not imply real audio for text-only replies. No individual anatomy is inferred.

USB maintenance commands are separate from the public API: expose only numeric diagnostics and opaque keys. Export the current canonical personal still with checksummed bounded RGB565 chunks, compile on the host, and install via a bounded serial begin/chunk/commit transaction. Validate exact generation/owner binding, CRCs and bounds before atomic publication; timeout/abort releases staging buffers. Pairing/VM changes make previous private data unavailable. Persist pack safely without formatting existing files data; preserve last valid data on interrupted updates. Cold boot must load a matching local pack independently of cloud connection, with bounded retries after temporary storage/allocation failures. HTTP 502 must not force the unrelated default character once a validated personal pixel pack is available.

## Host conversion and installation

The v1 image compiler accepts bounded static PNG, JPEG, and WebP inputs.
The v1 CLI accepts 64- and 96-pixel profiles.
Both compilers accept 2 to 64 colors and default to 24 colors.
The v2 action compiler accepts animated GIF, APNG, and WebP when Pillow has the decoder.
Repeat `--action NAME=PATH` to supply ordered single-frame inputs.
Each repeated input for one action must contain one frame.
Use one multi-frame input for an action.

Each input file can use at most 2 MiB. All action inputs together can use at most 8 MiB.
Each source image can have at most 2,048 pixels per edge and 4,194,304 pixels total.
The compiler accepts at most 30 frames per action and 120 frames per pack.
It limits animation frame durations to 20..5,000 ms.
It rejects actions over 30 seconds and packs over 65,536 bytes.
Ordered still images use a default duration of 100 ms.
Reject decompression bombs and arbitrary URL fetches.
Preserve identity and alpha; do not invent missing limbs or faces.

From the SDK root, compile a pack for the current paired device:

```sh
python -m avatar_pixel compile-actions --source-key HEX --output avatar.mspix \
  --action idle=idle.gif --action listening=listen-01.png \
  --action listening=listen-02.png --profile 48 --colors 24
```

Use the SDK helper from `esp32/` to read the device source key and install through the existing serial transaction:

```sh
python tools/muse/pixel_avatar.py compile-actions --port PORT \
  --output /private/avatar.mspix --action idle=idle.gif \
  --action speaking=speak.webp
python tools/muse/pixel_avatar.py install --port PORT /private/avatar.mspix
```

The installer accepts v1 and v2 packs.
It checks the paired owner and current source key.
Then it uses the existing `begin/chunk/commit` transaction.
It keeps the previous pack if validation or storage fails.
After firmware includes the v2 reader, the installer stores each new pack as data.
Users do not need a firmware rebuild for new packs.

When you omit `--source-key`, the root compiler creates a local content digest.
That digest is not the gadget's source key.
Use the SDK helper to create a source-bound pack.
