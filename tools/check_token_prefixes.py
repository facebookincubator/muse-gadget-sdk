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
case. Token strings (inside quotes: test vectors, fixtures, examples) are what the prefixes are for, and Markdown and the
protocol's test vectors are prose and data: neither is checked. Exit 1 with each name and where, else 0.
"""
import os
import re
import subprocess
import sys

PREFIX = re.compile(r"\b(?:mga|mgr|mgst)_[A-Za-z0-9_]+", re.IGNORECASE)   # (the bare prefix is a token pattern)
C_LIKE = re.compile(r"\.(c|h|cc|cpp|hpp|inc|m|mm|java|kt|swift|rs|go|ld|S|s)$")
CODE = re.compile(r"\.(c|h|cc|cpp|hpp|inc|py|sh|bash|cmake|java|kt|js|mjs|ts|rs|go|swift|m|mm|ld|S|s|in)$|(^|/)CMakeLists\.txt$")
DATA = ("protocols/test-vectors/",)   # the protocol's vectors: tokens by design
# C-family string and char literals and comments, blanked before looking for names (a token in a string is data)
C_STRIP = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|/\*.*?\*/|//[^\n]*', re.DOTALL)
# elsewhere (shell, JavaScript, CMake) only what defines a name: an assignment, a function, a variable or option
DEFINES = re.compile(r"(?m)(?:^|[;\s(])(?:export\s+|local\s+|readonly\s+|function\s+|const\s+|let\s+|var\s+|class\s+)?"
                     r"((?:mga|mgr|mgst)_[A-Za-z0-9_]+)\s*(?:=(?!=)|\(\s*\)|\s*\{)|"
                     r"(?:set|option|function|macro)\s*\(\s*((?:mga|mgr|mgst)_[A-Za-z0-9_]+)", re.IGNORECASE)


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
    for m in DEFINES.finditer(text):
        g = 1 if m.group(1) else 2
        yield text.count("\n", 0, m.start(g)) + 1, m.group(g)


def files(root):
    out = subprocess.run(["git", "-C", root, "ls-files", "-z"], capture_output=True, check=True).stdout
    return [f for f in out.decode().split("\0") if f]


def main():
    root = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else ".")
    bad = []
    for f in files(root):
        if f.startswith(DATA):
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
