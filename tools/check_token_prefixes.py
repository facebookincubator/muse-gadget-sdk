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
"""No code name starts with a credential's prefix.

    check_token_prefixes.py [REPO_ROOT]

Muse's credentials carry their kind in their first characters: `mga_` (a device's access token), `mgr_` (its refresh
token), `mgst_` (a Muse Gadgets SDK token). A scanner or a log scrubber that finds secrets by those prefixes must not
find code: so no identifier, macro, header guard, file or directory name in the repository starts with one, in either
case: C-family, Python, shell, CMake, JavaScript, Kconfig options, YAML keys (workflows), Gradle scripts, HTML pages'
scripts and devicetree sources and overlays alike. Token strings (inside quotes: test vectors, fixtures, examples) are what the prefixes are for, and Markdown and the
protocol's test vectors are prose and data: neither is checked. Nor is third-party code kept as its upstream wrote it
(VENDORED): its names aren't this repository's to choose. Exit 1 with each name and where, else 0.
"""
import os
import re
import subprocess
import sys

PREFIX = re.compile(r"\b(?:mga|mgr|mgst)_[A-Za-z0-9_]+", re.IGNORECASE)   # (the bare prefix is a token pattern)
C_LIKE = re.compile(r"\.(c|h|cc|cpp|hpp|inc|m|mm|java|kt|kts|gradle|swift|rs|go|ld|S|s|dts|dtsi|overlay)$")
CODE = re.compile(r"\.(c|h|cc|cpp|hpp|inc|py|sh|bash|cmake|java|kt|kts|gradle|js|mjs|ts|rs|go|swift|m|mm|ld|S|s|in|"
                  r"yml|yaml|html|dts|dtsi|overlay)$|(^|/)(CMakeLists\.txt|Kconfig[^/]*)$")
DATA = ("protocols/test-vectors/",)   # the protocol's vectors: tokens by design
# Third-party code kept as its upstream wrote it, one entry per vendored tree (or file), each with its source. Add a
# tree here only when it is someone else's code; first-party code, vendored from another Muse repository included,
# follows the rule (test_check_token_prefixes.py checks that every entry is tracked).
VENDORED = (
    "esp32/components/esp_lcd_gc9107/",   # Espressif's GC9107 LCD driver component
    "esp32/components/minimp3/",          # lieff/minimp3
    "esp32/tests/vectors/lvgl/",          # LVGL 9.6.0 sources the tests compare against
    "web-flasher/vendor/",                # esphome/esp-web-tools
    "xplat/liblc3/",                      # google/liblc3
    "xplat/libsbc/",                      # google/libsbc
    "xplat/libvpx_vp8/",                  # the WebM project's libvpx VP8 decoder
    "xplat/mg_link_setup/third_party/",   # kmackay/micro-ecc
    "xplat/tinyh264/",                    # the Android Open Source Project's H.264 decoder
    "zephyr/src/zephyr/smp.c",            # Zephyr's mcumgr SMP transport, with marked changes
)
# C-family string and char literals and comments, blanked before looking for names (a token in a string is data)
C_STRIP = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|/\*.*?\*/|//[^\n]*', re.DOTALL)
# elsewhere (shell, JavaScript, CMake) only what defines a name: an assignment, a function, a variable or option
DEFINES = re.compile(r"(?m)(?:^|[;\s(])(?:export\s+|local\s+|readonly\s+|function\s+|const\s+|let\s+|var\s+|class\s+)?"
                     r"((?:mga|mgr|mgst)_[A-Za-z0-9_]+)\s*(?:=(?!=)|\(\s*\)|\s*\{)|"
                     r"(?:set|option|function|macro)\s*\(\s*((?:mga|mgr|mgst)_[A-Za-z0-9_]+)", re.IGNORECASE)
# a Kconfig file names its options (and choices) where it defines them; prompts and help are prose
KCONFIG = re.compile(r"(?mi)^\s*(?:menuconfig|config|choice)\s+((?:mga|mgr|mgst)_[A-Za-z0-9_]+)\b")
# a YAML file (a workflow) names its keys: jobs, steps' ids, inputs, env; values are data
YAML_KEY = re.compile(r"(?mi)^\s*(?:-\s+)?[\"']?((?:mga|mgr|mgst)_[A-Za-z0-9_]+)[\"']?\s*:(?=\s|$)")


def names(path, text):
    """(line, name) for each code name in text with a credential's prefix."""
    if path.endswith(".py"):
        import io
        import tokenize
        try:
            for tok in tokenize.generate_tokens(io.StringIO(text).readline):
                if tok.type == tokenize.NAME and PREFIX.fullmatch(tok.string):
                    yield tok.start[0], tok.string
        except (tokenize.TokenError, IndentationError, SyntaxError):
            pass
        return
    if C_LIKE.search(path):
        code = C_STRIP.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)   # (keeps line numbers)
        for m in PREFIX.finditer(code):
            yield code.count("\n", 0, m.start()) + 1, m.group(0)
        return
    if os.path.basename(path).startswith("Kconfig"):
        for m in KCONFIG.finditer(text):
            yield text.count("\n", 0, m.start(1)) + 1, m.group(1)
        return
    seen = set()
    if path.endswith((".yml", ".yaml")):
        for m in YAML_KEY.finditer(text):
            hit = (text.count("\n", 0, m.start(1)) + 1, m.group(1))
            seen.add(hit)
            yield hit
    # (a workflow's run: scripts and an HTML page's scripts define names as shell and JavaScript do)
    for m in DEFINES.finditer(text):
        g = 1 if m.group(1) else 2
        hit = (text.count("\n", 0, m.start(g)) + 1, m.group(g))
        if hit not in seen:
            yield hit


def files(root):
    out = subprocess.run(["git", "-C", root, "ls-files", "-z"], capture_output=True, check=True).stdout
    return [f for f in out.decode().split("\0") if f]


def main():
    root = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else ".")
    bad = []
    for f in files(root):
        if f.startswith(DATA) or f.startswith(VENDORED):
            continue
        for comp in f.split("/"):
            if PREFIX.match(comp):
                bad.append((f, 0, comp))
                break
        if not CODE.search(f) or os.path.islink(os.path.join(root, f)):
            continue   # (a link's own name is checked above; what it points at may be no code of the tree's)
        try:
            text = open(os.path.join(root, f), encoding="utf-8", errors="replace").read()
        except (IsADirectoryError, FileNotFoundError):
            continue
        if not PREFIX.search(text):
            continue
        bad.extend((f, line, n) for line, n in names(f, text))
    for f, line, name in bad:
        print(f"{f}:{line}: {name}: a code name with a credential's prefix (mga_, mgr_, mgst_)" if line else
              f"{f}: {name}: a file name with a credential's prefix (mga_, mgr_, mgst_)")
    print(f"check_token_prefixes: {len(bad)} name(s) with a credential's prefix" if bad else
          "check_token_prefixes: no code or file name starts with mga_, mgr_ or mgst_")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
