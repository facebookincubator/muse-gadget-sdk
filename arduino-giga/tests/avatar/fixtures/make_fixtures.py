#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Synthetic WebP fixtures for the GIGA avatar tests (no real person, no
real avatar). Lossless, so the tests can check decoded pixels exactly against
the same formulas. Regenerate with Pillow built against libwebp:
    python3 make_fixtures.py
"""
from PIL import Image


def noise_rgb(x, y):
    # Must match NoiseRgb() in tests/avatar/test_avatar.cpp.
    h = ((x * 73856093) ^ (y * 19349663)) & 0xFFFFFFFF
    h = (h * 2654435761) & 0xFFFFFFFF
    return (h >> 24) & 0xFF, (h >> 16) & 0xFF, (h >> 8) & 0xFF


def main():
    noise = Image.new("RGB", (120, 80))
    noise.putdata([noise_rgb(x, y) for y in range(80) for x in range(120)])
    noise.save("noise_120x80.webp", lossless=True, quality=100, method=6, exact=True)

    # A dark figure on a uniform white background: the matte's candidate.
    white = Image.new("RGB", (96, 96), (255, 255, 255))
    for y in range(96):
        for x in range(96):
            if (x - 48) ** 2 + (y - 48) ** 2 <= 30 ** 2:
                white.putpixel((x, y), (32, 64, 160))
    white.save("white_bg_96.webp", lossless=True, quality=100, method=6, exact=True)


if __name__ == "__main__":
    main()
