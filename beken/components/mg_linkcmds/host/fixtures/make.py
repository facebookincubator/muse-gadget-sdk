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

"""Makes the Pillow fixtures for test_img.c (make.sh makes the ffmpeg ones): flat colors: the left half red, the right blue, a white square in the
middle; gray levels for the grayscale one). Needs Pillow; the fixtures are checked in, so the tests don't.

    python3 make.py
"""
from PIL import Image, ImageDraw


def halves(w, h, mode="RGB"):
    im = Image.new(mode, (w, h))
    d = ImageDraw.Draw(im)
    left, right, square = (60, 200, 255) if mode == "L" else ((220, 30, 30), (30, 30, 220), (255, 255, 255))
    d.rectangle([0, 0, w // 2 - 1, h - 1], fill=left)
    d.rectangle([w // 2, 0, w - 1, h - 1], fill=right)
    d.rectangle([w * 3 // 8, h * 3 // 8, w * 5 // 8, h * 5 // 8], fill=square)
    return im


halves(320, 160).save("prog_wide.jpg", quality=75, progressive=True, subsampling=2)
halves(1600, 800).save("prog_big.jpg", quality=75, progressive=True, subsampling=2)
halves(1280, 1280).save("prog_rst.jpg", quality=75, progressive=True, subsampling=0, restart_marker_rows=3)
halves(1024, 1024, "L").save("prog_gray.jpg", quality=75, progressive=True)
halves(1280, 640).save("base_rst.jpg", quality=75, progressive=False, subsampling=1, restart_marker_blocks=7)


def detail(w, h):
    """Gradients, rings and fine stripes: content the scaled decoder's frequencies show, for comparing it with a
    full decode."""
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (x * 255 // (w - 1), y * 255 // (h - 1), (x + y) * 255 // (w + h - 2))
    d = ImageDraw.Draw(im)
    for r in range(10, min(w, h) // 2, 24):
        d.ellipse([w // 2 - r, h // 2 - r, w // 2 + r, h // 2 + r], outline=(255, 255, 255), width=4)
    for x in range(0, w // 4, 6):
        d.line([x, 0, x, h // 4], fill=(0, 0, 0), width=2)
    d.rectangle([w * 3 // 4, h * 3 // 4, w - 1, h - 1], fill=(250, 200, 20))
    return im


detail(640, 480).save("prog_detail.jpg", quality=85, progressive=True, subsampling=2)
detail(480, 480).save("prog_detail444.jpg", quality=90, progressive=True, subsampling=0, restart_marker_rows=2)
