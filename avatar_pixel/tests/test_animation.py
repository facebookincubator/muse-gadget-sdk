# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0

import io
import random
import struct
import unittest
import zlib

from PIL import Image

from avatar_pixel import AvatarError, compile_actions, compile_image, validate_pack
from avatar_pixel.compiler import ACTION_HEADER, FRAME_HEADER, MAX_PACK_BYTES
from avatar_pixel.tests.fixtures import encode


def solid_png(color, size=(16, 12)):
    with Image.new("RGBA", size, color) as image:
        return encode(image)


def animated_image(fmt, colors, durations):
    images = [Image.new("RGBA", (16, 12), color) for color in colors]
    output = io.BytesIO()
    images[0].save(
        output,
        format=fmt,
        save_all=True,
        append_images=images[1:],
        duration=durations,
        loop=0,
        disposal=2,
    )
    for image in images:
        image.close()
    return output.getvalue()


def fix_pack_crcs(pack):
    result = bytearray(pack)
    offset = 64
    action_count = struct.unpack_from("<H", result, 16)[0]
    for _ in range(action_count):
        _action, _flags, frame_count, _reserved = ACTION_HEADER.unpack_from(
            result, offset
        )
        offset += ACTION_HEADER.size
        for _ in range(frame_count):
            _duration, _colors, frame_bytes, _crc = FRAME_HEADER.unpack_from(
                result, offset
            )
            struct.pack_into(
                "<I",
                result,
                offset + 8,
                zlib.crc32(result[offset + 12 : offset + 12 + frame_bytes]),
            )
            offset += FRAME_HEADER.size + frame_bytes
    struct.pack_into("<I", result, 56, zlib.crc32(result[64:]))
    struct.pack_into("<I", result, 60, zlib.crc32(result[:60]))
    return bytes(result)


class AnimationCompilerTests(unittest.TestCase):
    def test_v1_output_stays_single_frame_and_valid(self):
        encoded = solid_png((240, 16, 8, 255))
        result = compile_image(encoded)
        self.assertEqual(result.pack[:8], b"MSPIX01\0")
        self.assertEqual(validate_pack(result.pack)["format"], "MSPIX01")

    def test_gif_timing_and_ordered_png_frames(self):
        gif = animated_image("GIF", [(255, 0, 0, 255), (0, 0, 255, 255)], [40, 80])
        result = compile_actions(
            {
                "idle": [solid_png((0, 255, 0, 255)), solid_png((0, 0, 0, 255))],
                "listening": [gif],
            },
            source_key="12" * 32,
            profile=32,
        )
        manifest = validate_pack(result.pack)
        self.assertEqual(result.pack[:8], b"MSPIX02\0")
        self.assertEqual(manifest["source_key"], "12" * 32)
        actions = {item["name"]: item for item in manifest["actions"]}
        self.assertEqual(actions["idle"]["durations_ms"], [100, 100])
        self.assertEqual(actions["listening"]["durations_ms"], [40, 80])
        self.assertTrue(actions["idle"]["loop"])
        self.assertTrue(actions["listening"]["loop"])

    def test_apng_timing_and_one_shot_default(self):
        apng = animated_image("PNG", [(255, 0, 0, 255), (0, 0, 255, 255)], [55, 125])
        result = compile_actions(
            {"idle": [solid_png((0, 255, 0, 255))], "boot": [apng]},
            source_key="ab" * 32,
            profile=32,
        )
        actions = {item["name"]: item for item in validate_pack(result.pack)["actions"]}
        self.assertEqual(actions["boot"]["durations_ms"], [55, 125])
        self.assertFalse(actions["boot"]["loop"])

    def test_apng_default_image_is_not_a_frame(self):
        # A separate (here transparent) poster image is not an animation frame.
        frames = [
            Image.new("RGBA", (16, 12), (0, 0, 0, 0)),
            Image.new("RGBA", (16, 12), (255, 0, 0, 255)),
            Image.new("RGBA", (16, 12), (0, 0, 255, 255)),
        ]
        output = io.BytesIO()
        frames[0].save(
            output,
            format="PNG",
            save_all=True,
            append_images=frames[1:],
            default_image=True,
            duration=[100, 40, 80],
            loop=0,
        )
        for frame in frames:
            frame.close()
        expected = []
        with Image.open(io.BytesIO(output.getvalue())) as apng:
            self.assertTrue(apng.default_image)
            for index in (1, 2):
                apng.seek(index)
                expected.append(apng.info["duration"])
        result = compile_actions(
            {"idle": [output.getvalue()]}, source_key="34" * 32, profile=32
        )
        idle = validate_pack(result.pack)["actions"][0]
        self.assertEqual(idle["frame_count"], 2)
        self.assertEqual(idle["durations_ms"], expected)

    def test_compressed_source_within_limits_is_not_rechecked_as_png(self):
        # A textured lossy WebP under the 2 MiB source limit decodes to far more than
        # 2 MiB of RGBA: its frame is compiled from the decoded image, not re-encoded.
        noise = random.Random(0).randbytes(1024 * 1024 * 4)
        with Image.frombytes("RGBA", (1024, 1024), noise) as image:
            output = io.BytesIO()
            image.save(output, format="WEBP", quality=20)
        source = output.getvalue()
        self.assertLess(len(source), 2 * 1024 * 1024)
        result = compile_actions({"idle": [source]}, source_key="56" * 32, profile=32)
        self.assertEqual(validate_pack(result.pack)["actions"][0]["frame_count"], 1)

    def test_animation_timing_is_clamped_to_documented_bounds(self):
        gif = animated_image("GIF", [(255, 0, 0, 255), (0, 0, 255, 255)], [10, 6000])
        result = compile_actions({"idle": [gif]}, profile=32)
        self.assertEqual(
            validate_pack(result.pack)["actions"][0]["durations_ms"], [20, 5000]
        )

    def test_pack_validator_rejects_bad_index_duration_and_loop(self):
        base = compile_actions(
            {"idle": [solid_png((255, 0, 0, 255)), solid_png((0, 255, 0, 255))]},
            profile=32,
            colors=2,
        ).pack

        bad_index = bytearray(base)
        frame_at = 64 + ACTION_HEADER.size
        _duration, colors, frame_bytes, _crc = FRAME_HEADER.unpack_from(
            bad_index, frame_at
        )
        pixels_at = frame_at + FRAME_HEADER.size + 2 * colors
        bad_index[pixels_at] = colors
        self.assert_error("invalid_pack_index", fix_pack_crcs(bad_index))

        bad_duration = bytearray(base)
        struct.pack_into("<H", bad_duration, frame_at, 19)
        self.assert_error("invalid_pack_frame", fix_pack_crcs(bad_duration))

        bad_idle_loop = bytearray(base)
        struct.pack_into("<H", bad_idle_loop, 66, 0)
        self.assert_error("invalid_pack_action", fix_pack_crcs(bad_idle_loop))

        bad_crc = bytearray(base)
        bad_crc[-1] ^= 1
        self.assert_error("invalid_pack_crc", bytes(bad_crc))

    def test_animation_limits_and_fallback_prerequisite(self):
        with self.assertRaisesRegex(AvatarError, "idle_action_required"):
            compile_actions({"speaking": [solid_png((0, 0, 0, 255))]}, profile=32)
        with self.assertRaisesRegex(AvatarError, "invalid_frame_duration"):
            compile_actions(
                {"idle": [solid_png((0, 0, 0, 255))]}, profile=32, frame_ms=0
            )
        with self.assertRaisesRegex(AvatarError, "invalid_action_loop"):
            compile_actions(
                {"idle": [solid_png((0, 0, 0, 255))]},
                profile=32,
                once=("idle",),
            )
        too_many = [solid_png((i, 0, 0, 255)) for i in range(31)]
        with self.assertRaisesRegex(AvatarError, "animation_frame_count_exceeded"):
            compile_actions({"idle": too_many}, profile=32)

    def test_animation_pack_uses_existing_64_kib_limit(self):
        image = solid_png((200, 20, 10, 255), size=(32, 32))
        with self.assertRaisesRegex(AvatarError, "pack_bytes_exceeded"):
            compile_actions(
                {"idle": [image], "listening": [image], "thinking": [image]},
                profile=128,
                colors=64,
            )
        self.assertEqual(MAX_PACK_BYTES, 65536)

    def assert_error(self, code, pack):
        with self.assertRaises(AvatarError) as caught:
            validate_pack(pack)
        self.assertEqual(caught.exception.code, code)


if __name__ == "__main__":
    unittest.main()
