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

"""gen_ait_glyphs.py: writes the eyes' glyph and icon masks,
components/aitoy_ui/ait_font.c and ait_cam_icon.c, byte for byte from the
input files INPUTS names (each with its upstream URL and SHA-256).

    tools/gen_ait_glyphs.py --inputs DIR           write both files
    tools/gen_ait_glyphs.py --inputs DIR --check   exit 1 if they differ

DIR holds the inputs under INPUTS' names; a missing one is listed with the
command that fetches it. Needs fontTools (pip install fonttools), which only
reads the fonts' outlines; the rest is the standard library.

A glyph is the font's outline at its size, unhinted, with its pen on a whole
pixel, as exact area coverage (nonzero winding) stored in 4 bits
(round(coverage * 15)) and cropped to its ink; its advance is the font's,
rounded. The bullet (U+25CF, not in Montserrat) is a disc 0.75 capitals
across, centered on half the capital height in an advance of 0.9 x the size.
An icon is its Material Icons path scaled so its ink is N px tall, centered
in its box.
"""
import argparse
import hashlib
import math
import re
import sys
import textwrap
import xml.etree.ElementTree as ET
from pathlib import Path

UI = Path(__file__).resolve().parent.parent / "components/aitoy_ui"
MONTSERRAT = "https://raw.githubusercontent.com/JulietaUla/Montserrat/v6.002/fonts/ttf/"
MATERIAL_COMMIT = "10ecc14790612ca8fd164e3f4ffe9c16fc50d5b7"
MATERIAL = "https://raw.githubusercontent.com/google/material-design-icons/%s/src/" % MATERIAL_COMMIT
INPUTS = {
    "Montserrat-Medium.ttf": (MONTSERRAT + "Montserrat-Medium.ttf",
                              "ba31f40dabe8727f28ed4c96ce5d368fa5fe6ed4eee560844f49476fd8b1eb6a"),
    "Montserrat-SemiBold.ttf": (MONTSERRAT + "Montserrat-SemiBold.ttf",
                                "6f2ccb442374ea25b02290a668e0f247d1343063d2d5aa1243fc8372c3d85b2b"),
    "bluetooth.svg": (MATERIAL + "device/bluetooth/materialicons/24px.svg",
                      "eebb4d73c5433705523c53c0c4c4353c1afe0f21b5d8d38cee9ef532d01db3be"),
    "volume_off.svg": (MATERIAL + "av/volume_off/materialicons/24px.svg",
                       "6a4654c0b1dc391fae376a996f760d58297ecd38ffc46e80e0dbfaf239adf9d1"),
    "bolt.svg": (MATERIAL + "content/bolt/materialicons/24px.svg",
                 "78d7db575331d90149621aa54bda0deff2900d00bcfab8dfe630ec1933cedcca"),
    "link.svg": (MATERIAL + "content/link/materialicons/24px.svg",
                 "1182c09f6e05c64ac491bdcc575cff537bc1157dbb79fdc34d67a15b0c7a8a47"),
    "check.svg": (MATERIAL + "navigation/check/materialicons/24px.svg",
                  "3f622661988927d85b134f07b0aa7842aeb404c71735d3c32f31de6c695b8d31"),
    "power_settings_new.svg": (MATERIAL + "action/power_settings_new/materialicons/24px.svg",
                               "45f719962b6d93657f0a6529f2bb5d182bc6cd2f4283c6d23b47ac24693a29fc"),
    "photo_camera.svg": (MATERIAL + "image/photo_camera/materialicons/24px.svg",
                         "6864753de46f4539c0ba7de6cb9c8a25ea7af4d488fd1d36837071ee207d6a1e"),
}

# Printable ASCII, the degree sign, the en dash, the ellipsis, the single angle quotes and the bullet.
CODEPOINTS = list(range(0x20, 0x7F)) + [0xB0, 0x2013, 0x2026, 0x2039, 0x203A, 0x25CF]
BULLET = 0x25CF
# name, weight, size (px per em), capital height (px)
FONTS = [
    ("m10", "Medium", 13.5, 10),
    ("m11", "Medium", 15, 11),
    ("m12", "Medium", 16.5, 12),
    ("m14", "Medium", 19.5, 14),
    ("m16", "Medium", 22, 16),
    ("s11", "SemiBold", 15, 11),
    ("s12", "SemiBold", 16.5, 12),
]
# name, input, what it is, box width and height, ink height (px)
ICONS = [
    ("bt10", "bluetooth.svg", "Bluetooth", 8, 12, 10),
    ("mute10", "volume_off.svg", "the muted speaker (volume_off)", 12, 12, 11),
    ("charging12", "bolt.svg", "the charging bolt (bolt)", 12, 12, 10),
    ("link30", "link.svg", "link", 60, 31, 30),
    ("check30", "check.svg", "check", 40, 31, 30),
    ("power16", "power_settings_new.svg", "power (power_settings_new)", 16, 16, 14),
]
CAMERA = ("camera24", "photo_camera.svg", "photo_camera", 24, 24, 20)
STEPS = 16   # line segments per curve

LICENSE = """/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
"""


# ---- outlines: closed polygons, y down ----
def quad(p0, p1, p2):
    return [((1 - t) ** 2 * p0[0] + 2 * (1 - t) * t * p1[0] + t * t * p2[0],
             (1 - t) ** 2 * p0[1] + 2 * (1 - t) * t * p1[1] + t * t * p2[1])
            for t in (i / STEPS for i in range(1, STEPS + 1))]


def cubic(p0, p1, p2, p3):
    return [((1 - t) ** 3 * p0[0] + 3 * (1 - t) ** 2 * t * p1[0] + 3 * (1 - t) * t * t * p2[0] + t ** 3 * p3[0],
             (1 - t) ** 3 * p0[1] + 3 * (1 - t) ** 2 * t * p1[1] + 3 * (1 - t) * t * t * p2[1] + t ** 3 * p3[1])
            for t in (i / STEPS for i in range(1, STEPS + 1))]


def glyph_contours(font, glyph_name):
    """The glyph's contours in font units, y flipped to point down."""
    from fontTools.pens.basePen import BasePen

    class Pen(BasePen):
        def __init__(self, glyph_set):
            super().__init__(glyph_set)
            self.contours = []

        def _moveTo(self, p):
            self.contours.append([(p[0], -p[1])])

        def _lineTo(self, p):
            self.contours[-1].append((p[0], -p[1]))

        def _qCurveToOne(self, p1, p2):
            c = self.contours[-1]
            c += quad(c[-1], (p1[0], -p1[1]), (p2[0], -p2[1]))

        def _curveToOne(self, p1, p2, p3):
            c = self.contours[-1]
            c += cubic(c[-1], (p1[0], -p1[1]), (p2[0], -p2[1]), (p3[0], -p3[1]))

    glyph_set = font.getGlyphSet()
    pen = Pen(glyph_set)
    glyph_set[glyph_name].draw(pen)
    return [c for c in pen.contours if len(c) > 2]


def circle(cx, cy, r):
    k = 0.5522847498307936 * r
    p = [(cx + r, cy)]
    for (a, b, c) in (((cx + r, cy + k), (cx + k, cy + r), (cx, cy + r)),
                      ((cx - k, cy + r), (cx - r, cy + k), (cx - r, cy)),
                      ((cx - r, cy - k), (cx - k, cy - r), (cx, cy - r)),
                      ((cx + k, cy - r), (cx + r, cy - k), (cx + r, cy))):
        p += cubic(p[-1], a, b, c)
    return p


def svg_contours(text):
    """An SVG icon's filled paths and circles as contours (M L H V C S Q T Z, absolute and relative)."""
    out = []
    for el in ET.fromstring(text).iter():
        tag = el.tag.rsplit("}", 1)[-1]
        if el.get("fill") == "none":
            continue
        if tag == "circle":
            out.append(circle(float(el.get("cx")), float(el.get("cy")), float(el.get("r"))))
        elif tag == "path":
            out += path_contours(el.get("d"))
    return out


def path_contours(d):
    toks = re.findall(r"[MmLlHhVvCcSsQqTtZzAa]|[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?", d)
    contours, cur, start, ctrl, cmd, i = [], (0.0, 0.0), (0.0, 0.0), None, None, 0

    def num():
        nonlocal i
        i += 1
        return float(toks[i - 1])

    while i < len(toks):
        if toks[i].isalpha():
            cmd = toks[i]
            i += 1
            if cmd in "Zz":
                cur, ctrl = start, None
                continue
        rel = cmd.islower()
        c = cmd.upper()
        if c == "A":
            raise SystemExit("an SVG arc: not handled")
        ox, oy = cur if rel else (0.0, 0.0)
        if c == "M":
            cur = start = (ox + num(), oy + num())
            contours.append([cur])
            cmd = "l" if rel else "L"   # pairs after the first are lines
            ctrl = None
        elif c == "L":
            cur = (ox + num(), oy + num())
            contours[-1].append(cur)
            ctrl = None
        elif c == "H":
            cur = ((cur[0] if rel else 0.0) + num(), cur[1])
            contours[-1].append(cur)
            ctrl = None
        elif c == "V":
            cur = (cur[0], (cur[1] if rel else 0.0) + num())
            contours[-1].append(cur)
            ctrl = None
        elif c in "CS":
            p1 = (2 * cur[0] - ctrl[0], 2 * cur[1] - ctrl[1]) if c == "S" and ctrl else cur
            if c == "C":
                p1 = (ox + num(), oy + num())
            p2 = (ox + num(), oy + num())
            p3 = (ox + num(), oy + num())
            contours[-1] += cubic(cur, p1, p2, p3)
            cur, ctrl = p3, p2
        elif c in "QT":
            p1 = (2 * cur[0] - ctrl[0], 2 * cur[1] - ctrl[1]) if c == "T" and ctrl else cur
            if c == "Q":
                p1 = (ox + num(), oy + num())
            p2 = (ox + num(), oy + num())
            contours[-1] += quad(cur, p1, p2)
            cur, ctrl = p2, p1
    return [c for c in contours if len(c) > 2]


# ---- coverage ----
def coverage(contours, w, h):
    """Exact area coverage of the closed polygons (pixel units, inside [1, w - 1) x [1, h - 1)) on a w x h grid:
    each edge adds its signed area to the cells it crosses, and a running sum along each row gives the winding
    coverage, clamped to 1."""
    acc = [0.0] * (w * h + 1)
    for c in contours:
        for (x0, y0), (x1, y1) in zip(c, c[1:] + c[:1]):
            if y0 == y1:
                continue
            d = 1.0
            if y0 > y1:
                d, x0, y0, x1, y1 = -1.0, x1, y1, x0, y0
            dxdy = (x1 - x0) / (y1 - y0)
            x = x0
            for row in range(int(math.floor(y0)), int(math.ceil(y1))):
                top, bot = max(row, y0), min(row + 1, y1)
                dy = bot - top
                xn = x + dxdy * dy
                lo, hi = min(x, xn), max(x, xn)
                base = row * w
                cl = int(math.floor(lo))
                if hi <= cl + 1:   # within one column: its area left of the edge goes to the next
                    xm = 0.5 * (x + xn) - cl
                    acc[base + cl] += d * dy * (1 - xm)
                    acc[base + cl + 1] += d * dy * xm
                else:              # across columns: the trapezoid's share of each
                    s = 1.0 / (hi - lo)
                    ch = int(math.ceil(hi))
                    f0 = lo - cl
                    a0 = 0.5 * s * (1 - f0) ** 2
                    f1 = hi - ch + 1
                    am = 0.5 * s * f1 * f1
                    acc[base + cl] += d * dy * a0
                    if ch == cl + 2:
                        acc[base + cl + 1] += d * dy * (1 - a0 - am)
                    else:
                        a1 = s * (1.5 - f0)
                        acc[base + cl + 1] += d * dy * (a1 - a0)
                        for col in range(cl + 2, ch - 1):
                            acc[base + col] += d * dy * s
                        a2 = a1 + (ch - cl - 3) * s
                        acc[base + ch - 1] += d * dy * (1 - a2 - am)
                    acc[base + ch] += d * dy * am
                x = xn
    out, run = [], 0.0
    for v in acc[:w * h]:
        run += v
        out.append(min(1.0, abs(run)))
    return out


def raster(contours, s, ox, oy):
    """The contours scaled by s and moved by (ox, oy) as 4-bit coverage on a canvas: (x0, y0, w, h, nibbles), the
    canvas' top left (x0, y0) in the same pixel coordinates."""
    pts = [[(x * s + ox, y * s + oy) for x, y in c] for c in contours]
    xs = [p[0] for c in pts for p in c]
    ys = [p[1] for c in pts for p in c]
    x0, y0 = int(math.floor(min(xs))) - 1, int(math.floor(min(ys))) - 1
    w, h = int(math.ceil(max(xs))) - x0 + 2, int(math.ceil(max(ys))) - y0 + 2
    cov = coverage([[(x - x0, y - y0) for x, y in c] for c in pts], w, h)
    return x0, y0, w, h, [int(v * 15 + 0.5) for v in cov]


def crop(x0, y0, w, h, px):
    """The canvas cut to its ink: (x, y, w, h, nibbles); (0, 0, 0, 0, []) for none."""
    rows = [r for r in range(h) if any(px[r * w:(r + 1) * w])]
    cols = [c for c in range(w) if any(px[r * w + c] for r in range(h))]
    if not rows:
        return 0, 0, 0, 0, []
    r0, r1, c0, c1 = rows[0], rows[-1], cols[0], cols[-1]
    return (x0 + c0, y0 + r0, c1 - c0 + 1, r1 - r0 + 1,
            [px[r * w + c] for r in range(r0, r1 + 1) for c in range(c0, c1 + 1)])


def window(x0, y0, w, h, px, bw, bh):
    """The canvas' pixels in the box [0, bw) x [0, bh)."""
    return [px[(r - y0) * w + (c - x0)] if 0 <= r - y0 < h and 0 <= c - x0 < w else 0
            for r in range(bh) for c in range(bw)]


def pack(nibbles):
    nibbles = nibbles + [0] * (len(nibbles) % 2)
    return bytes(nibbles[i] << 4 | nibbles[i + 1] for i in range(0, len(nibbles), 2))


def c_array(name, data):
    lines = ["static const uint8_t %s[] = {" % name]
    for i in range(0, len(data), 16):
        lines.append("\t" + ", ".join("0x%02x" % b for b in data[i:i + 16]) + ",")
    return lines + ["};"]


# ---- the files ----
def font_lines(font, name, weight, size, caps):
    upem = font["head"].unitsPerEm
    s = size / upem
    cmap, hmtx = font.getBestCmap(), font["hmtx"].metrics
    bits, table = b"", []
    for cp in CODEPOINTS:
        if cp == BULLET:
            adv = round(0.9 * size)
            r = round(0.75 * caps) / 2
            box = crop(*raster([circle(adv / 2, -caps / 2, r)], 1.0, 0.0, 0.0))
        else:
            gname = cmap[cp]
            adv = round(hmtx[gname][0] * s)
            contours = glyph_contours(font, gname)
            box = crop(*raster(contours, s, 0.0, 0.0)) if contours else (0, 0, 0, 0, [])
        x, y, w, h, px = box
        table.append("\t{0x%04x, %d, %d, %d, %d, %d, %d}," % (cp, len(bits), w, h, x, y, adv))
        bits += pack(px)
    ascent = round(font["hhea"].ascent * s)
    descent = round(-font["hhea"].descent * s)
    size_txt = ("%g" % size)
    return (["/* Montserrat %s, %s px (capitals %d px) */" % (weight, size_txt, caps)]
            + c_array("%s_bits" % name, bits)
            + ["static const ait_glyph %s_glyphs[] = {" % name] + table + ["};"]
            + ["const ait_font ait_font_%s = {%s_glyphs, %d, %s_bits, %d, %d, %d};"
               % (name, name, len(CODEPOINTS), name, caps, ascent, descent), ""])


def icon_lines(inputs, name, svg, bw, bh, ink_h):
    contours = svg_contours((inputs / svg).read_text())
    xs = [p[0] for c in contours for p in c]
    ys = [p[1] for c in contours for p in c]
    s = ink_h / (max(ys) - min(ys))
    ox = (bw - (max(xs) - min(xs)) * s) / 2 - min(xs) * s
    oy = (bh - ink_h) / 2 - min(ys) * s
    px = window(*raster(contours, s, ox, oy), bw, bh)
    return c_array("icon_%s_bits" % name, pack(px)) + [
        "const ait_icon ait_icon_%s = {%d, %d, icon_%s_bits};" % (name, bw, bh, name), ""]


def comment(*paras):
    """Paragraphs as the lines of a C comment's body, wrapped at 80 columns ("  " starts an indented one)."""
    out = []
    for para in paras:
        if not para:
            out.append(" *")
            continue
        indent = " *   " if para.startswith("  ") else " * "
        out += [indent + line for line in textwrap.wrap(para.strip(), 80 - len(indent), break_on_hyphens=False)]
    return "\n".join(out) + "\n"


def font_file(inputs):
    from fontTools.ttLib import TTFont
    sizes = {w: [("%g" % f[2]) for f in FONTS if f[1] == w] for w in ("Medium", "SemiBold")}
    def px(v):
        return (", ".join(v[:-1]) + " and " + v[-1]) if len(v) > 1 else v[0]
    head = LICENSE + "\n/*\n" + comment(
        "Glyph and icon masks for the eyes UI, 4-bit coverage, row-major, two pixels a byte (high nibble first). "
        "Generated by tools/gen_ait_glyphs.py from the inputs it names: do not edit.",
        "",
        "Fonts: Montserrat 6.002 (https://github.com/JulietaUla/Montserrat, tag v6.002, fonts/ttf/), Medium at %s px "
        "(Montserrat-Medium.ttf, SHA-256 %s) and SemiBold at %s px (Montserrat-SemiBold.ttf, SHA-256 %s): printable "
        "ASCII plus the degree sign, the en dash, the ellipsis and the single angle quotes; the bullet is a drawn disc."
        % (px(sizes["Medium"]), INPUTS["Montserrat-Medium.ttf"][1], px(sizes["SemiBold"]),
           INPUTS["Montserrat-SemiBold.ttf"][1]),
        "  Copyright (c) 2011-2016 The Montserrat Project Authors (julieta.ulanovsky@gmail.com)",
        "  Licensed under the SIL Open Font License, Version 1.1 (https://openfontlicense.org; the license text is in "
        "esp32/licenses/montserrat-ofl.txt in this repository).",
        "",
        "Icons: Google's Material Icons (https://github.com/google/material-design-icons, commit %s, "
        "src/<category>/<name>/materialicons/24px.svg, filled): %s. Licensed under the Apache License, Version 2.0."
        % (MATERIAL_COMMIT, ", ".join(i[2] for i in ICONS))) + " */\n#include \"ait_gfx.h\"\n"
    lines = []
    fonts = {w: TTFont(inputs / ("Montserrat-%s.ttf" % w)) for w in ("Medium", "SemiBold")}
    for name, weight, size, caps in FONTS:
        lines.append("")
        lines += font_lines(fonts[weight], name, weight, size, caps)[:-1]
    for name, svg, what, bw, bh, ink_h in ICONS:
        lines.append("")
        lines += icon_lines(inputs, name, svg, bw, bh, ink_h)[:-1]
    return head + "\n".join(lines) + "\n"


def camera_file(inputs):
    name, svg, what, bw, bh, ink_h = CAMERA
    head = LICENSE + "\n/*\n" + comment(
        "The camera indicator's glyph: Google's Material Icons \"photo_camera\" (filled, "
        "https://github.com/google/material-design-icons, commit %s, src/image/photo_camera/materialicons/24px.svg), "
        "its ink %d px tall in a %d px box, as 4-bit coverage (ait_icon). Generated by tools/gen_ait_glyphs.py: do not "
        "edit." % (MATERIAL_COMMIT, ink_h, bw),
        "  Licensed under the Apache License, Version 2.0.") + " */\n#include \"ait_gfx.h\"\n\n"
    return head + "\n".join(icon_lines(inputs, name, svg, bw, bh, ink_h)[:-1]) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--inputs", required=True, help="the directory holding INPUTS' files")
    ap.add_argument("--check", action="store_true", help="compare with the committed files; write nothing")
    a = ap.parse_args(argv)
    inputs = Path(a.inputs)
    missing = [n for n in INPUTS if not (inputs / n).is_file()]
    if missing:
        print("missing inputs; fetch them with:", file=sys.stderr)
        for n in missing:
            print("  curl -fsSL -o %s/%s %s" % (inputs, n, INPUTS[n][0]), file=sys.stderr)
        return 2
    for n, (url, sha) in INPUTS.items():
        got = hashlib.sha256((inputs / n).read_bytes()).hexdigest()
        if got != sha:
            print("%s: SHA-256 %s, not %s (%s)" % (n, got, sha, url), file=sys.stderr)
            return 2
    files = {UI / "ait_font.c": font_file(inputs), UI / "ait_cam_icon.c": camera_file(inputs)}
    stale = [p for p, text in files.items() if not p.exists() or p.read_text() != text]
    if a.check:
        for p in stale:
            print("%s differs from what the inputs give" % p, file=sys.stderr)
        return 1 if stale else 0
    for p in stale:
        p.write_text(files[p])
        print("wrote %s" % p)
    return 0


if __name__ == "__main__":
    sys.exit(main())
