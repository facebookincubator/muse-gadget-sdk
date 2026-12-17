# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Bounded pixel image processing and the MSPIX01/MSPIX02 binary contracts."""

from collections import Counter
from dataclasses import dataclass, field
import hashlib
import io
import math
import re
import struct
import warnings
import zlib

from PIL import Image, ImageOps, UnidentifiedImageError

from .matte import matte_uniform_white

MAX_IMAGE_BYTES = 2 * 1024 * 1024
MAX_ANIMATION_INPUT_BYTES = 8 * 1024 * 1024
MAX_EDGE = 2048
MAX_SOURCE_PIXELS = 4_194_304
MAX_PACK_BYTES = 65_536
MAX_PREVIEW_BYTES = 512 * 1024
PREVIEW_SCALE = 4
PROFILES = (64, 96)
MAGIC = b"MSPIX01\0"
ANIMATION_MAGIC = b"MSPIX02\0"
CAPABILITIES = 15
HEADER = struct.Struct("<8sIHHHHI32sII")
ACTION_HEADER = struct.Struct("<HHHH")
FRAME_HEADER = struct.Struct("<HHII")
ACTION_IDS = {
    "idle": 0,
    "listening": 1,
    "thinking": 2,
    "working": 3,
    "speaking": 4,
    "happy": 5,
    "tap": 6,
    "boot": 7,
    "error": 8,
    "off": 9,
}
ACTION_NAMES = {value: key for key, value in ACTION_IDS.items()}
MAX_ACTIONS = 10
MAX_ACTION_FRAMES = 30
MAX_TOTAL_FRAMES = 120
MIN_FRAME_MS = 20
MAX_FRAME_MS = 5000
MAX_ACTION_MS = 30000
ANIMATION_PROFILES = (32, 48, 64, 96, 128)
DEFAULT_ANIMATION_PROFILE = 48
DEFAULT_FRAME_MS = 100
assert HEADER.size == 64


class AvatarError(ValueError):
    """A public, fixed error code; never includes input data or decoder details."""

    def __init__(self, code: str):
        self.code = code
        super().__init__(code)


@dataclass(frozen=True)
class Compilation:
    # Avoid accidentally leaking private bytes through dataclass repr/logging.
    pack: bytes = field(repr=False)
    preview_png: bytes = field(repr=False)
    manifest: dict = field(repr=False)


def validate_options(
    profile=64,
    colors=24,
    dither=False,
    source_key=None,
    remove_white_background=False,
    profiles=PROFILES,
):
    if type(profile) is not int or profile not in profiles:
        raise AvatarError("invalid_profile")
    if type(colors) is not int or not 2 <= colors <= 64:
        raise AvatarError("invalid_colors")
    if type(dither) is not bool:
        raise AvatarError("invalid_dither")
    if type(remove_white_background) is not bool:
        raise AvatarError("invalid_remove_white_background")
    if source_key is not None and (
        type(source_key) is not str
        or re.fullmatch(r"[0-9a-fA-F]{64}", source_key) is None
    ):
        raise AvatarError("invalid_source_key")


def _check_source(image):
    width, height = image.size
    if (
        width < 1
        or height < 1
        or width > MAX_EDGE
        or height > MAX_EDGE
        or width * height > MAX_SOURCE_PIXELS
    ):
        raise AvatarError("image_dimensions_exceeded")
    if image.format not in ("PNG", "JPEG", "WEBP"):
        raise AvatarError("unsupported_image")
    if getattr(image, "n_frames", 1) != 1 or getattr(image, "is_animated", False):
        raise AvatarError("animated_image")


def _decode(encoded):
    if type(encoded) is not bytes or not encoded:
        raise AvatarError("invalid_image")
    if len(encoded) > MAX_IMAGE_BYTES:
        raise AvatarError("image_bytes_exceeded")
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", Image.DecompressionBombWarning)
            with Image.open(
                io.BytesIO(encoded), formats=["PNG", "JPEG", "WEBP"]
            ) as image:
                _check_source(image)
                image.verify()
            with Image.open(
                io.BytesIO(encoded), formats=["PNG", "JPEG", "WEBP"]
            ) as image:
                _check_source(image)
                image.load()
                oriented = ImageOps.exif_transpose(image)
                try:
                    return oriented.convert("RGBA")
                finally:
                    if oriented is not image:
                        oriented.close()
    except AvatarError:
        raise
    except (Image.DecompressionBombError, Image.DecompressionBombWarning):
        raise AvatarError("image_dimensions_exceeded") from None
    except (
        UnidentifiedImageError,
        OSError,
        ValueError,
        SyntaxError,
        EOFError,
        OverflowError,
    ):
        raise AvatarError("invalid_image") from None


def _rgb565(rgb):
    r, g, b = rgb[:3]
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def _rgb888(color):
    r, g, b = (color >> 11) & 31, (color >> 5) & 63, color & 31
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))


def _distance(a, b):
    return sum((a[i] - b[i]) ** 2 for i in range(3))


def _palette(pixels, colors):
    # Transparent RGB does not consume the budget or dilute visible distinctions.
    histogram = Counter(_rgb565(pixel) for pixel in pixels if pixel[3])
    if not histogram:
        raise AvatarError("empty_alpha")
    candidates = sorted(histogram)
    if len(candidates) <= colors:
        return candidates
    # Canonical ordering removes dependence on pixel traversal/tie ordering.
    sample = Image.new("RGB", (sum(histogram.values()), 1))
    quantized = None
    try:
        sample.putdata(
            [_rgb888(color) for color in candidates for _ in range(histogram[color])]
        )
        quantized = sample.quantize(colors=colors, method=Image.Quantize.MEDIANCUT)
        raw_palette = quantized.getpalette()
        selected = []
        candidate_rgb = {color: _rgb888(color) for color in candidates}
        for index in sorted(set(quantized.tobytes())):
            target = raw_palette[index * 3 : index * 3 + 3]
            # Representatives are DISTINCT source RGB565 values, not means that
            # might collapse to one RGB565 value and lose the visible palette.
            representative = min(
                (color for color in candidates if color not in selected),
                key=lambda color: (_distance(candidate_rgb[color], target), color),
            )
            selected.append(representative)
        return sorted(selected)
    finally:
        sample.close()
        if quantized is not None:
            quantized.close()


def _indices(pixels, palette, width, dither):
    rgbs = [_rgb888(color) for color in palette]
    exact = {color: i for i, color in enumerate(palette)}
    cache = {}
    indices = bytearray(len(pixels))
    # When every visible RGB565 value has its own entry there is nothing to dither:
    # map each exactly, so dithering never changes a color that fits.
    if dither and all(_rgb565(pixel) in exact for pixel in pixels if pixel[3]):
        dither = False
    if not dither:
        for offset, pixel in enumerate(pixels):
            if not pixel[3]:
                continue
            color = _rgb565(pixel)
            if color not in cache:
                cache[color] = exact.get(color)
                if cache[color] is None:
                    rgb = _rgb888(color)
                    cache[color] = min(
                        range(len(palette)), key=lambda i: (_distance(rgb, rgbs[i]), i)
                    )
            indices[offset] = cache[color]
        return bytes(indices)

    # Fixed-point Floyd-Steinberg, no floating point or hidden color diffusion.
    # Error is discarded at fully transparent cells. Alpha remains independent.
    row = [[0, 0, 0] for _ in range(width + 2)]
    for y in range(len(pixels) // width):
        next_row = [[0, 0, 0] for _ in range(width + 2)]
        for x in range(width):
            offset = y * width + x
            pixel = pixels[offset]
            if not pixel[3]:
                continue
            rgb = tuple(
                max(0, min(255, pixel[c] + row[x + 1][c] // 16)) for c in range(3)
            )
            index = min(range(len(palette)), key=lambda i: (_distance(rgb, rgbs[i]), i))
            indices[offset] = index
            for c in range(3):
                error = rgb[c] - rgbs[index][c]
                row[x + 2][c] += error * 7
                next_row[x][c] += error * 3
                next_row[x + 1][c] += error * 5
                next_row[x + 2][c] += error
        row = next_row
    return bytes(indices)


def validate_pack(pack: bytes) -> dict:
    """Validate an immutable pack before handing it to a generic installer.

    No ownership/trust assertion is made: source_key is opaque, caller-supplied
    generation data. Device binding is outside this converter's responsibility.
    """
    if type(pack) is not bytes or not 64 <= len(pack) <= MAX_PACK_BYTES:
        raise AvatarError("invalid_pack_size")
    magic, total, width, height, count, flags, caps, key, payload_crc, header_crc = (
        HEADER.unpack_from(pack)
    )
    if magic not in (MAGIC, ANIMATION_MAGIC) or total != len(pack):
        raise AvatarError("invalid_pack_header")
    max_count = 64 if magic == MAGIC else MAX_ACTIONS
    if not 16 <= width <= 128 or not 16 <= height <= 128 or not 1 <= count <= max_count:
        raise AvatarError("invalid_pack_dimensions")
    if flags != 0 or caps != CAPABILITIES:
        raise AvatarError("invalid_pack_capabilities")
    if zlib.crc32(pack[:60]) != header_crc or zlib.crc32(pack[64:]) != payload_crc:
        raise AvatarError("invalid_pack_crc")
    cells = width * height
    if magic == MAGIC:
        expected = 64 + 2 * count + 2 * cells
        if len(pack) != expected:
            raise AvatarError("invalid_pack_size")
        indices = pack[64 + 2 * count : 64 + 2 * count + cells]
        alpha = pack[64 + 2 * count + cells :]
        if max(indices) >= count:
            raise AvatarError("invalid_pack_index")
        if not any(alpha):
            raise AvatarError("empty_alpha")
        return {
            "format": "MSPIX01",
            "width": width,
            "height": height,
            "palette_count": count,
            "flags": flags,
            "capabilities": caps,
            "source_key": key.hex(),
            "total_size": total,
            "payload_crc32": payload_crc,
            "header_crc32": header_crc,
        }

    offset = 64
    coverage = set()
    actions = []
    total_frames = 0
    for _ in range(count):
        if len(pack) - offset < ACTION_HEADER.size:
            raise AvatarError("invalid_pack_size")
        action_id, action_flags, frame_count, reserved = ACTION_HEADER.unpack_from(
            pack, offset
        )
        offset += ACTION_HEADER.size
        if (
            action_id not in ACTION_NAMES
            or action_id in coverage
            or action_flags not in (0, 1)
            or not 1 <= frame_count <= MAX_ACTION_FRAMES
            or reserved != 0
            or total_frames + frame_count > MAX_TOTAL_FRAMES
            or (action_id == ACTION_IDS["idle"] and action_flags != 1)
        ):
            raise AvatarError("invalid_pack_action")
        duration_total = 0
        durations = []
        for _frame in range(frame_count):
            if len(pack) - offset < FRAME_HEADER.size:
                raise AvatarError("invalid_pack_size")
            duration, colors, frame_bytes, frame_crc = FRAME_HEADER.unpack_from(
                pack, offset
            )
            offset += FRAME_HEADER.size
            expected = 2 * colors + 2 * cells
            if (
                not MIN_FRAME_MS <= duration <= MAX_FRAME_MS
                or not 1 <= colors <= 64
                or frame_bytes != expected
                or frame_bytes > len(pack) - offset
                or duration_total + duration > MAX_ACTION_MS
            ):
                raise AvatarError("invalid_pack_frame")
            payload = pack[offset : offset + frame_bytes]
            if zlib.crc32(payload) != frame_crc:
                raise AvatarError("invalid_pack_crc")
            indices = payload[2 * colors : 2 * colors + cells]
            alpha = payload[2 * colors + cells :]
            if max(indices) >= colors:
                raise AvatarError("invalid_pack_index")
            if not any(alpha):
                raise AvatarError("empty_alpha")
            durations.append(duration)
            duration_total += duration
            total_frames += 1
            offset += frame_bytes
        coverage.add(action_id)
        actions.append(
            {
                "name": ACTION_NAMES[action_id],
                "loop": bool(action_flags),
                "frame_count": frame_count,
                "durations_ms": durations,
                "duration_ms": duration_total,
            }
        )
    if offset != len(pack) or ACTION_IDS["idle"] not in coverage:
        raise AvatarError("invalid_pack_size")
    return {
        "format": "MSPIX02",
        "width": width,
        "height": height,
        "action_count": count,
        "actions": actions,
        "total_frames": total_frames,
        "flags": flags,
        "capabilities": caps,
        "source_key": key.hex(),
        "total_size": total,
        "payload_crc32": payload_crc,
        "header_crc32": header_crc,
    }


def compile_image(
    encoded: bytes,
    *,
    profile=64,
    colors=24,
    dither=False,
    source_key=None,
    remove_white_background=False,
    _allow_extended_profile=False,
    _decoded=None,
) -> Compilation:
    """Compile bytes only. Contain-fit/no crop; source background and A8 kept.

    Callers can supply a 64-character opaque digest, never a credential or path.
    Same bytes/options + supported Pillow version yield the same pack/preview.
    No input/output is stored, logged, fetched, or used to infer anatomy.
    Optional remove_white_background enables only conservative uniform-white
    matting; false gives the same pack, preview and manifest bytes as without it.
    """
    validate_options(
        profile,
        colors,
        dither,
        source_key,
        remove_white_background,
        profiles=ANIMATION_PROFILES if _allow_extended_profile else PROFILES,
    )
    # An animation frame arrives decoded (its source's limits already checked) with
    # the pack's source key: it is never re-encoded and checked as a new file.
    if _decoded is not None and source_key is None:
        raise AvatarError("invalid_source_key")
    image = _decode(encoded) if _decoded is None else _decoded.convert("RGBA")
    fitted = None
    canvas = None
    preview = None
    try:
        source_width, source_height = image.size
        matte_stats = None
        if remove_white_background:
            matted, matte_stats = matte_uniform_white(image)
            image.close()
            image = matted
        longest = max(image.size)
        fit_width = max(1, (image.width * profile + longest // 2) // longest)
        fit_height = max(1, (image.height * profile + longest // 2) // longest)
        resample = (
            Image.Resampling.NEAREST if longest <= profile else Image.Resampling.BOX
        )
        fitted = image.resize((fit_width, fit_height), resample=resample)
        canvas = Image.new("RGBA", (profile, profile), (0, 0, 0, 0))
        left, top = (profile - fit_width) // 2, (profile - fit_height) // 2
        canvas.paste(fitted, (left, top))  # no alpha mask: do not square A8
        if hasattr(canvas, "get_flattened_data"):
            pixels = list(canvas.get_flattened_data())
        else:
            pixels = list(canvas.getdata())  # Pillow 10/11 compatibility
        palette = _palette(pixels, colors)
        indices = _indices(pixels, palette, profile, dither)
        alpha = bytes(pixel[3] for pixel in pixels)
        payload = struct.pack(f"<{len(palette)}H", *palette) + indices + alpha
        key = (
            bytes.fromhex(source_key)
            if source_key is not None
            else hashlib.sha256(encoded).digest()
        )
        total = 64 + len(payload)
        if total > MAX_PACK_BYTES:
            raise AvatarError("pack_bytes_exceeded")
        header = HEADER.pack(
            MAGIC,
            total,
            profile,
            profile,
            len(palette),
            0,
            CAPABILITIES,
            key,
            zlib.crc32(payload),
            0,
        )
        header = header[:60] + struct.pack("<I", zlib.crc32(header[:60]))
        pack = header + payload
        manifest = validate_pack(pack)

        # Preview is the actual RGB565/A8 sprite, not an unquantized approximation.
        canvas.putdata(
            [(*_rgb888(palette[index]), a) for index, a in zip(indices, alpha)]
        )
        preview = canvas.resize(
            (profile * PREVIEW_SCALE, profile * PREVIEW_SCALE), Image.Resampling.NEAREST
        )
        # New image has no EXIF, ICC, text chunks, filenames or timestamps.
        output = io.BytesIO()
        preview.save(output, format="PNG", compress_level=9, optimize=False)
        preview_png = output.getvalue()
        if len(preview_png) > MAX_PREVIEW_BYTES:
            raise AvatarError("preview_bytes_exceeded")
        manifest.update(
            {
                "source_width": source_width,
                "source_height": source_height,
                "content_box": [left, top, left + fit_width, top + fit_height],
                "requested_colors": colors,
                "dither": dither,
                "preview_width": preview.width,
                "preview_height": preview.height,
                "preview_size": len(preview_png),
            }
        )
        if remove_white_background:
            manifest["white_background"] = matte_stats
        return Compilation(pack, preview_png, manifest)
    finally:
        image.close()
        for temporary in (fitted, canvas, preview):
            if temporary is not None:
                temporary.close()


def _animation_frames(encoded: bytes, frame_ms: int, allow_animation: bool):
    if type(encoded) is not bytes or not encoded:
        raise AvatarError("invalid_image")
    if len(encoded) > MAX_IMAGE_BYTES:
        raise AvatarError("image_bytes_exceeded")
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", Image.DecompressionBombWarning)
            with Image.open(
                io.BytesIO(encoded), formats=["GIF", "PNG", "WEBP"]
            ) as image:
                if image.format not in ("GIF", "PNG", "WEBP"):
                    raise AvatarError("unsupported_image")
                width, height = image.size
                if (
                    width < 1
                    or height < 1
                    or width > MAX_EDGE
                    or height > MAX_EDGE
                    or width * height > MAX_SOURCE_PIXELS
                ):
                    raise AvatarError("image_dimensions_exceeded")
                frame_count = getattr(image, "n_frames", 1)
                if type(frame_count) is not int or frame_count < 1:
                    raise AvatarError("animation_frame_count_exceeded")
                # An APNG's separate default image is a still for viewers without
                # animation support, not one of its frames.
                first = (
                    1
                    if frame_count > 1 and getattr(image, "default_image", False)
                    else 0
                )
                animated = frame_count - first
                if not 1 <= animated <= MAX_ACTION_FRAMES:
                    raise AvatarError("animation_frame_count_exceeded")
                if animated > 1 and not allow_animation:
                    raise AvatarError("animated_input_with_ordered_frames")
                for index in range(first, frame_count):
                    image.seek(index)
                    frame = image.convert("RGBA")
                    try:
                        frame_width, frame_height = frame.size
                        if (
                            frame_width < 1
                            or frame_height < 1
                            or frame_width > MAX_EDGE
                            or frame_height > MAX_EDGE
                            or frame_width * frame_height > MAX_SOURCE_PIXELS
                        ):
                            raise AvatarError("image_dimensions_exceeded")
                        raw_duration = (
                            image.info.get("duration", frame_ms)
                            if animated > 1
                            else frame_ms
                        )
                        if (
                            isinstance(raw_duration, bool)
                            or not isinstance(raw_duration, (int, float))
                            or not math.isfinite(raw_duration)
                        ):
                            raise AvatarError("invalid_frame_duration")
                        duration = max(
                            MIN_FRAME_MS, min(MAX_FRAME_MS, int(round(raw_duration)))
                        )
                        yield frame, duration
                    finally:
                        frame.close()
    except AvatarError:
        raise
    except (Image.DecompressionBombError, Image.DecompressionBombWarning):
        raise AvatarError("image_dimensions_exceeded") from None
    except (
        UnidentifiedImageError,
        OSError,
        ValueError,
        SyntaxError,
        EOFError,
        OverflowError,
    ):
        raise AvatarError("invalid_image") from None


def compile_actions(
    action_inputs,
    *,
    profile=DEFAULT_ANIMATION_PROFILE,
    colors=24,
    dither=False,
    source_key=None,
    frame_ms=DEFAULT_FRAME_MS,
    once=(),
    loop=(),
    remove_white_background=False,
) -> Compilation:
    """Compile ordered still frames or bounded GIF/APNG/WebP clips to MSPIX02."""
    validate_options(
        profile,
        colors,
        dither,
        source_key,
        remove_white_background,
        profiles=ANIMATION_PROFILES,
    )
    if type(frame_ms) is not int or not MIN_FRAME_MS <= frame_ms <= MAX_FRAME_MS:
        raise AvatarError("invalid_frame_duration")
    if not isinstance(action_inputs, dict) or not action_inputs:
        raise AvatarError("invalid_actions")
    if any(type(name) is not str or name not in ACTION_IDS for name in action_inputs):
        raise AvatarError("invalid_action")
    if "idle" not in action_inputs:
        raise AvatarError("idle_action_required")
    if len(action_inputs) > MAX_ACTIONS:
        raise AvatarError("action_count_exceeded")
    once, loop = tuple(once), tuple(loop)
    if (
        any(type(name) is not str or name not in ACTION_IDS for name in once + loop)
        or len(set(once)) != len(once)
        or len(set(loop)) != len(loop)
        or set(once) & set(loop)
        or "idle" in once
    ):
        raise AvatarError("invalid_action_loop")
    total_source_bytes = 0
    normalized = {}
    for name, inputs in action_inputs.items():
        if isinstance(inputs, bytes):
            inputs = (inputs,)
        if not isinstance(inputs, (tuple, list)) or not inputs:
            raise AvatarError("invalid_action_inputs")
        normalized[name] = tuple(inputs)
        for encoded in inputs:
            if type(encoded) is not bytes or not encoded:
                raise AvatarError("invalid_image")
            if len(encoded) > MAX_IMAGE_BYTES:
                raise AvatarError("image_bytes_exceeded")
            total_source_bytes += len(encoded)
            if total_source_bytes > MAX_ANIMATION_INPUT_BYTES:
                raise AvatarError("animation_input_bytes_exceeded")

    if source_key is None:
        digest = hashlib.sha256(b"muse-pixel-actions-v2\0")
        for name in sorted(normalized, key=ACTION_IDS.__getitem__):
            digest.update(name.encode("ascii") + b"\0")
            for encoded in normalized[name]:
                digest.update(len(encoded).to_bytes(4, "little"))
                digest.update(encoded)
        key = digest.digest()
    else:
        key = bytes.fromhex(source_key)

    payload = bytearray()
    summaries = []
    total_frames = 0
    preview_png = None
    cells = profile * profile
    for name in sorted(normalized, key=ACTION_IDS.__getitem__):
        inputs = normalized[name]
        action_frames = []
        action_size = ACTION_HEADER.size
        duration_total = 0
        for encoded in inputs:
            # One animated file is one clip. Repeated still files are an ordered clip.
            for frame, duration in _animation_frames(
                encoded, frame_ms, allow_animation=len(inputs) == 1
            ):
                # The frame-count check runs before decode and before any pack output
                # is written.
                if (
                    len(action_frames) >= MAX_ACTION_FRAMES
                    or total_frames >= MAX_TOTAL_FRAMES
                ):
                    raise AvatarError("animation_frame_count_exceeded")
                compiled = compile_image(
                    None,
                    profile=profile,
                    colors=colors,
                    dither=dither,
                    source_key=key.hex(),
                    remove_white_background=remove_white_background,
                    _allow_extended_profile=True,
                    _decoded=frame,
                )
                frame_colors = HEADER.unpack_from(compiled.pack)[4]
                frame_payload = compiled.pack[64:]
                expected = 2 * frame_colors + 2 * cells
                if len(frame_payload) != expected:
                    raise AvatarError("invalid_frame_payload")
                if name == "idle" and not action_frames:
                    preview_png = compiled.preview_png
                if (
                    len(payload) + action_size + FRAME_HEADER.size + len(frame_payload)
                    > MAX_PACK_BYTES
                ):
                    raise AvatarError("pack_bytes_exceeded")
                action_frames.append((duration, frame_colors, frame_payload))
                action_size += FRAME_HEADER.size + len(frame_payload)
                duration_total += duration
                total_frames += 1
                if duration_total > MAX_ACTION_MS:
                    raise AvatarError("action_duration_exceeded")
        if not 1 <= len(action_frames) <= MAX_ACTION_FRAMES:
            raise AvatarError("animation_frame_count_exceeded")
        should_loop = name not in ("boot", "happy", "tap")
        if name in once:
            should_loop = False
        if name in loop:
            should_loop = True
        payload.extend(
            ACTION_HEADER.pack(
                ACTION_IDS[name], int(should_loop), len(action_frames), 0
            )
        )
        for duration, frame_colors, frame_payload in action_frames:
            payload.extend(
                FRAME_HEADER.pack(
                    duration,
                    frame_colors,
                    len(frame_payload),
                    zlib.crc32(frame_payload),
                )
            )
            payload.extend(frame_payload)
        summaries.append(
            {
                "name": name,
                "loop": should_loop,
                "frame_count": len(action_frames),
                "durations_ms": [frame[0] for frame in action_frames],
                "duration_ms": duration_total,
            }
        )

    if preview_png is None:
        raise AvatarError("idle_action_required")
    total = 64 + len(payload)
    if total > MAX_PACK_BYTES:
        raise AvatarError("pack_bytes_exceeded")
    header = HEADER.pack(
        ANIMATION_MAGIC,
        total,
        profile,
        profile,
        len(summaries),
        0,
        CAPABILITIES,
        key,
        zlib.crc32(payload),
        0,
    )
    header = header[:60] + struct.pack("<I", zlib.crc32(header[:60]))
    pack = header + payload
    manifest = validate_pack(pack)
    manifest.update(
        {"requested_colors": colors, "dither": dither, "actions": summaries}
    )
    return Compilation(pack, preview_png, manifest)
