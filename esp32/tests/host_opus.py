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

"""libopus's source for a host build: the release the firmware builds, which
components/libopus/opus_config.cmake pins (its URLs and SHA-256), fetched once
and checked the same way.

The tests find it by themselves: MUSE_OPUS_TARBALL if set (a local copy of the
release archive), else build-host-opus/ (where an earlier run left it), else
they download it there. The archive's SHA-256 is checked every time, before
anything in it is used. Without one, a test that needs it fails, saying how to
get it: never a skip."""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import tarfile
import tempfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CONFIG = ROOT / 'components/libopus/opus_config.cmake'
CACHE = ROOT / 'build-host-opus'


def pin() -> tuple[str, list[str], str]:
    """The release opus_config.cmake pins: its version, its URLs and its SHA-256."""
    cfg = CONFIG.read_text()
    version = re.search(r'set\(MG_OPUS_VERSION\s+(\S+)\)', cfg).group(1)
    urls = re.findall(r'"(https://[^"]+)"', re.search(r'set\(MG_OPUS_URLS\s+([^)]*)\)', cfg).group(1))
    sha = re.search(r'set\(MG_OPUS_SHA256\s+([0-9a-f]{64})\)', cfg).group(1)
    return version, urls, sha


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def tarball() -> Path:
    """The release archive, checked against the pinned SHA-256 (downloaded into CACHE if needed)."""
    version, urls, want = pin()
    local = os.environ.get('MUSE_OPUS_TARBALL')
    path = Path(local) if local else CACHE / f'opus-{version}.tar.gz'
    if not path.is_file():
        if local:
            raise AssertionError(f'MUSE_OPUS_TARBALL={local} is not a file')
        CACHE.mkdir(parents=True, exist_ok=True)
        errors = []
        for url in urls:
            fd, tmp = tempfile.mkstemp(dir=CACHE, suffix='.part')
            try:
                with os.fdopen(fd, 'wb') as out, urllib.request.urlopen(url, timeout=60) as r:
                    shutil.copyfileobj(r, out)
                if sha256(Path(tmp)) == want:
                    os.replace(tmp, path)
                    break
                errors.append(f'{url}: SHA-256 mismatch')
            except OSError as e:
                errors.append(f'{url}: {e}')
            if os.path.exists(tmp):
                os.unlink(tmp)
        else:
            raise AssertionError(
                f"libopus {version} couldn't be fetched ({'; '.join(errors)}): download opus-{version}.tar.gz "
                f'from {urls[0]} and set MUSE_OPUS_TARBALL to it')
    got = sha256(path)
    if got != want:
        raise AssertionError(f'{path} is not the pinned libopus {version} release: SHA-256 {got}, want {want}')
    return path


def opus_dir() -> Path:
    """The release's source tree, extracted from the checked archive (once per archive)."""
    version, _, want = pin()
    archive = tarball()
    dest = CACHE / f'opus-{version}'
    stamp = dest / '.sha256'
    if stamp.is_file() and stamp.read_text().strip() == want:
        return dest
    CACHE.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(dir=CACHE, prefix='extract-'))
    try:
        with tarfile.open(archive) as t:
            top = f'opus-{version}/'
            for m in t.getmembers():
                if not (m.name == top[:-1] or m.name.startswith(top)) or not (m.isfile() or m.isdir()):
                    raise AssertionError(f'unexpected entry in {archive.name}: {m.name}')
            if hasattr(tarfile, 'data_filter'):
                t.extractall(tmp, filter='data')
            else:
                t.extractall(tmp)
        (tmp / top / '.sha256').write_text(want + '\n')
        if dest.exists():
            shutil.rmtree(dest)
        os.replace(tmp / top, dest)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return dest
