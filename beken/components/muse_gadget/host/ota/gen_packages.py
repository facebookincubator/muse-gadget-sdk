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

"""gen_packages.py OUT_DIR: the host tests' images and packages (fake AIT1
images with an image id, made into RBL packages and signed the way the SDK
packer and tools/package_ota.py make them), plus one bad package per gadget
check, and mg_bk_sign_key.h: the signing key's public half for the engine's
host build (package_ota.py's default key, as tools/build.sh uses it)."""
import os
import random
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ROOT / "tools"))
import package_ota as P  # noqa: E402
from cryptography.hazmat.primitives.asymmetric import ec  # noqa: E402

CAP = P.APP_CAPACITY
KEY = P.load_key(P.default_key())


def fake_image(version, build_id, size, model="AIT1", seed=1, ids=1):
    rnd = random.Random(seed)
    b = bytearray()
    while len(b) < size:   # half noise, half runs: compresses about 2:1 like firmware
        b += rnd.randbytes(64) + bytes([rnd.getrandbits(8)]) * 64
    b = b[:size]
    for k in range(ids):
        at = size * (3 + k) // 5 & ~3
        b[at:at + 40] = P.image_id_bytes(model, version, build_id)
    return bytes(b)


def signed(pkg, key=KEY):
    return pkg + P.sign(pkg, key)


def rbl(raw, model="AIT1", version="0.0.0", **kw):
    return signed(P.relabel(P.build_rbl(raw, **kw), model, version))


def with_body(raw, body, hdr_from=None, size_raw=None):
    """A signed package around an arbitrary encrypted body, header consistent with it."""
    f = hdr_from or {}
    return signed(P.header("app", f.get("version", "0.1.1"), P.MARK + "AIT1", zlib.crc32(body), P.fnv1a(raw),
                           size_raw if size_raw is not None else len(raw), len(body)) + body)


def encrypt(plain, key=P.KEY):
    from Crypto.Cipher import AES
    pad = 16 - len(plain) % 16
    return AES.new(key, AES.MODE_CBC, P.IV).encrypt(plain + bytes([pad]) * pad)


def gz(raw):
    import gzip
    return P.GZIP_HEADER + gzip.compress(raw, compresslevel=6)[10:]


def main():
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)

    def w(name, data):
        (out / name).write_bytes(data)

    (out / "mg_bk_sign_key.h").write_text(P.key_header(KEY.public_key()))

    factory = fake_image("0.1.0", 0x11111111, 48 * 1024, seed=1)
    new = fake_image("0.1.1", 0x22222222, 40 * 1024 + 123, seed=2)
    w("factory.bin", factory)
    w("new.bin", new)
    w("new.rbl", rbl(new, version="0.1.1"))
    tiny = fake_image("0.1.2", 0x33333333, 900, seed=3)          # a package under one sector
    w("tiny.bin", tiny)
    w("tiny.rbl", rbl(tiny, version="0.1.2"))
    # a package that ends exactly on a sector boundary: its signature block alone in the last one
    for n in range(4000, 300000, 13):
        img = fake_image("0.1.3", 0x44444444, 8192 + n, seed=4)
        p = P.relabel(P.build_rbl(img), "AIT1", "0.1.3")
        if len(p) % 4096 == 0:
            w("aligned.bin", img)
            w("aligned.rbl", signed(p))
            break
    big = fake_image("0.2.0", 0x55555555, 160 * 1024, seed=5)     # for the app flows
    w("big.bin", big)
    w("big.rbl", rbl(big, version="0.2.0"))
    large = fake_image("0.2.1", 0x12121212, 420 * 1024, seed=12)   # about 215 KB of package
    w("large.bin", large)
    w("large.rbl", rbl(large, version="0.2.1"))

    # one bad package per check, each signed (a key holder's mistake): the check itself refuses it
    w("bad_plain.rbl", signed(P.build_rbl(new)))                  # straight from the SDK: sn 0001..
    w("bad_marker.rbl", rbl(new, model="XYZ9", version="0.1.1"))  # another board's marker
    w("bad_name.rbl", signed(P.relabel(P.build_rbl(new, name="bootloader"), "AIT1", "0.1.1")))
    w("bad_name_app1.rbl", signed(P.relabel(P.build_rbl(new, name="app1"), "AIT1", "0.1.1")))
    plain = P.relabel(P.build_rbl(new), "AIT1", "0.1.1")
    good = signed(plain)
    f = P.parse_rbl(good)
    w("bad_algo.rbl", signed(P.header("app", "0.1.1", P.MARK + "AIT1", f["crc"], f["hash"], f["size_raw"],
                                      f["size_pkg"], algo=0x0002) + plain[96:]))
    hc = bytearray(plain)
    hc[40] ^= 1                                                   # header CRC no longer matches
    w("bad_hdrcrc.rbl", signed(bytes(hc)))
    bc = bytearray(plain)
    bc[96 + len(bc[96:]) // 2] ^= 0x40                            # body byte: CRC mismatch
    w("bad_bodycrc.rbl", signed(bytes(bc)))
    w("bad_size.rbl", good + bytes(16))                           # upload longer than the header says
    # the signature: none, another key's, one bit of it flipped
    w("bad_unsigned.rbl", plain)
    w("bad_otherkey.rbl", signed(plain, ec.generate_private_key(ec.SECP256R1())))
    sf = bytearray(good)
    sf[-40] ^= 0x01                                               # a byte of r
    w("bad_sigflip.rbl", bytes(sf))
    huge = fake_image("0.1.1", 0x22222222, CAP + 4096, seed=7)
    w("bad_toobig.rbl", rbl(huge, version="0.1.1"))               # more than the app region
    w("bad_key.rbl", with_body(new, encrypt(gz(new), key=b"Z" * 32)))
    w("bad_model.rbl", rbl(fake_image("0.1.1", 0x22222222, 30000, model="XYZ9", seed=8), version="0.1.1"))
    w("bad_noid.rbl", rbl(random.Random(9).randbytes(30000), version="0.1.1"))
    w("bad_twoid.rbl", rbl(fake_image("0.1.1", 0x22222222, 30000, seed=10, ids=2), version="0.1.1"))
    w("bad_trailing.rbl", with_body(new, encrypt(gz(new) + b"junk-after-the-stream")))
    w("bad_overrun.rbl", with_body(new, encrypt(gz(new + bytes(5000))), size_raw=len(new)))
    w("bad_lie.rbl", with_body(new, encrypt(gz(new)), size_raw=len(new) - 1))
    print(f"packages in {out}")


if __name__ == "__main__":
    main()
