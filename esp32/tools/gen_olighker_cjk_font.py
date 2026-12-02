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
"""Build the 16 px, one-bit Chinese font for the OLIGHKER 4.2-inch screen.

Pass the NotoSansSC[wght].ttf from https://github.com/google/fonts/tree/main/ofl/notosanssc
with SHA-256 a3041811a78c361b1de50f953c805e0244951c21c5bd412f7232ef0d899af0da.
Requires Pillow with FreeType variable font support.
"""

from hashlib import sha256
from pathlib import Path
import re
import sys

from PIL import Image, ImageDraw, ImageFont


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    font_path = Path(sys.argv[1])
    expected = "a3041811a78c361b1de50f953c805e0244951c21c5bd412f7232ef0d899af0da"
    if sha256(font_path.read_bytes()).hexdigest() != expected:
        raise SystemExit("Noto Sans SC source checksum mismatch")
    font = ImageFont.truetype(str(font_path), 16)
    font.set_variation_by_axes([300])

    # Keep the character coverage of the existing firmware font.
    original = root / "components/muse/fonts/muse_font_cjk_noto_16.c"
    codes = sorted({int(code, 16) for code in re.findall(
        r"/\* U\+([0-9A-F]+) ", original.read_text(encoding="utf-8"))})
    missing = bytes(font.getmask("\uffff"))
    records = bytearray()
    for code in codes:
        character = chr(code)
        if bytes(font.getmask(character)) == missing:
            raise ValueError(f"Missing glyph U+{code:04X}")
        cell = Image.new("L", (16, 20))
        ImageDraw.Draw(cell).text((0, 17), character, font=font, fill=255, anchor="ls")
        # Convert offline so rendering is one bit per pixel with no edge dithering.
        mono = cell.point(lambda coverage: 255 if coverage >= 100 else 0, mode="1")
        if cell.getbbox() and not mono.getbbox():
            raise ValueError(f"Blank glyph U+{code:04X}")
        records += code.to_bytes(2, "little")
        records.append(round(font.getlength(character)))
        records += mono.tobytes()

    out = root / "main/boards/olighker-esp32-aio-01-epd420-4c-muse/epd420_cjk.bin"
    out.write_bytes(records)
    print(f"{len(codes)} glyphs, {len(records)} bytes")


if __name__ == "__main__":
    main()
