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

"""Vendors ESP Web Tools' browser bundle (dist/web) from its npm package.

    python3 web-flasher/vendor/fetch_esp_web_tools.py 10.4.0          # vendor it
    python3 web-flasher/vendor/fetch_esp_web_tools.py 10.4.0 --check  # compare

Downloads the package tarball the npm registry lists for that version, checks
it against the registry's SHA-512 integrity, and writes its dist/web files
into esp-web-tools/ with SOURCE.json: the tarball's URL, integrity and
SHA-256, and every file's SHA-256. The web flasher tests check the files
against SOURCE.json. LICENSE and THIRD_PARTY_LICENSES.md are kept as they are:
update the bundled packages' versions there by hand (package-lock.json at the
release's tag lists them).
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import io
import json
import re
import sys
import tarfile
import urllib.request
from pathlib import Path

PACKAGE = "esp-web-tools"
OUT = Path(__file__).resolve().parent / PACKAGE
BUNDLE = "package/dist/web/"
ENTRY = "install-button.js"
# A bundle file's name: a plain .js file name, on every platform (no separators, no "..").
SAFE_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]*(?:\.[A-Za-z0-9_-]+)*\.js")


def fetch(url: str) -> bytes:
    with urllib.request.urlopen(url, timeout=60) as response:
        return response.read()


def bundle_files(tarball: bytes) -> dict[str, bytes]:
    """The tarball's dist/web files by name. Anything else there, a name that isn't a
    plain .js file name or a bundle without its entry point, stops it."""
    files = {}
    with tarfile.open(fileobj=io.BytesIO(tarball)) as tar:
        for member in tar.getmembers():
            if not member.name.startswith(BUNDLE):
                continue
            name = member.name[len(BUNDLE):]
            if not member.isfile() or not SAFE_NAME.fullmatch(name) or name in files:
                sys.exit(f"{member.name}: not a plain file of the bundle; nothing written")
            files[name] = tar.extractfile(member).read()
    if ENTRY not in files:
        sys.exit(f"no {BUNDLE}{ENTRY} in the tarball; nothing written")
    return files


def vendored() -> dict[str, bytes]:
    """The vendored bundle files by name."""
    return {p.name: p.read_bytes() for p in OUT.glob("*.js")}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("version")
    ap.add_argument("--check", action="store_true", help="compare with the vendored files; write nothing")
    args = ap.parse_args()

    dist = json.loads(fetch(f"https://registry.npmjs.org/{PACKAGE}/{args.version}"))["dist"]
    tarball = fetch(dist["tarball"])
    algorithm, digest = dist["integrity"].split("-", 1)
    if base64.b64encode(hashlib.new(algorithm, tarball).digest()).decode() != digest:
        sys.exit(f"{dist['tarball']}: does not match the registry's integrity {dist['integrity']}")
    files = bundle_files(tarball)
    source = {
        "package": PACKAGE,
        "version": args.version,
        "tarball": dist["tarball"],
        "integrity": dist["integrity"],
        "tarball_sha256": hashlib.sha256(tarball).hexdigest(),
        "path": BUNDLE.removeprefix("package/"),
        "files": {name: hashlib.sha256(data).hexdigest() for name, data in sorted(files.items())},
    }
    if args.check:
        same = json.loads((OUT / "SOURCE.json").read_text()) == source and vendored() == files
        print("matches" if same else "differs")
        return 0 if same else 1
    OUT.mkdir(exist_ok=True)
    for old in OUT.glob("*.js"):
        old.unlink()
    for name, data in files.items():
        (OUT / name).write_bytes(data)
    (OUT / "SOURCE.json").write_text(json.dumps(source, indent=2) + "\n")
    print(f"vendored {PACKAGE} {args.version}: {len(files)} files")
    return 0


if __name__ == "__main__":
    sys.exit(main())
