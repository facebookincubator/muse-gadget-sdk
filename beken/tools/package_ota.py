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

"""package_ota.py: turn an AIT1 build into the file the Muse apps and
mcumgr upload over Bluetooth (MCUmgr SMP), and check one.

    package_ota.py [--build-dir DIR] [--out FILE] [--key KEY]       package a build
    package_ota.py check FILE.smp.bin [--model AIT1] [--key KEY]     what the gadget checks
    package_ota.py key-header [--key KEY] [--dev-ok] OUT              the image's copy of the key

The payload is the build's own RBL package (app_pack.rbl: AES-256-CBC over
gzip of app_pack.bin, what Armino's bootloader installs from the ota
partition), checked against app_pack.bin byte for byte, with two header
fields re-labeled: sn = "MuseGadget-<model>" (the gadget refuses any other
package) and version = the image's version, then signed: a 72-byte block
after the package, "MGSIG256" and an ECDSA P-256 signature (r || s) over
SHA-256 of that magic and the package. KEY is an ECDSA P-256 private key in
PEM: $MG_SIGNING_KEY, else the committed development key
(dev_signing_key.pem, public: anyone can sign with it). The gadget takes
only files signed with the key its image was built with (tools/build.sh
writes its public half into the image: key-header, which refuses the
development key, by file or by public key, and a missing key unless
--dev-ok says the build is for development: CONFIG_MG_DEV_SIGNING_KEY).
The image's id
(version, build id, model: mg_bk_image_id in mg_bk_smp.c, found once in
app_pack.bin) goes into the MCUboot envelope (pack.py, hash-only), whose
version and build id the gadget compares with the image's own before it
commits. docs/ota.md.
"""
import argparse
import gzip
import hashlib
import importlib.util
import os
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PACK_PY = ROOT.parent / "esp32/components/muse_gadget_ble/smp/pack.py"

RBL_MAGIC = b"RBL\0"
RBL_ALGO = 0x0102                      # AES-256 (0x02) | gzip (0x01 << 8)
KEY = b"0123456789ABCDEF0123456789ABCDEF"
IV = b"0123456789ABCDEF"
GZIP_HEADER = bytes.fromhex("1f8b0800000000000400")   # the SDK's gzipHeader.bin
ID_MAGIC = b"MGIMGID1"
ID_SIZE = 40
MARK = "MuseGadget-"
SIG_MAGIC = b"MGSIG256"
SIG_SIZE = len(SIG_MAGIC) + 64
DEV_KEY = ROOT / "dev_signing_key.pem"
# The development key by its file and by its public key (DER SubjectPublicKeyInfo): a copy under another name or
# encoding is the development key too.
DEV_KEY_FILE_SHA256 = "bf794097dff7de985844f1f5c32bd52f4e5babc152ebf35a6af6d91d2425fb65"
DEV_KEY_PUB_SHA256 = "48270f0dfb017969b645357c29d89cbdd8593ae72a8df4b0d73384a10e71cf35"
# This board's flash layout (the solution's auto_partitions.csv): the ota partition holds the update's payload, and
# the bootloader writes the image into the app region [0x11000, 0x495000), 32 of every 34 bytes.
OTA_SIZE = 0x31F000
APP_CAPACITY = (0x495000 - 0x11000) // 34 * 32


def load_pack():
    spec = importlib.util.spec_from_file_location("mg_pack", PACK_PY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _aes(decrypt, data):
    try:
        from Crypto.Cipher import AES
    except ModuleNotFoundError:
        try:
            from Cryptodome.Cipher import AES
        except ModuleNotFoundError:
            raise SystemExit("needs pycryptodome (the SDK venv has it: $BEKEN_SDK_ROOT/venv/bin/python3)")
    c = AES.new(KEY, AES.MODE_CBC, IV)
    return c.decrypt(data) if decrypt else c.encrypt(data)


def _crypto():
    try:
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import ec, utils
    except ModuleNotFoundError:
        raise SystemExit("needs cryptography (the SDK venv has it: $BEKEN_SDK_ROOT/venv/bin/python3)")
    return hashes, serialization, ec, utils


def default_key():
    return Path(os.environ.get("MG_SIGNING_KEY") or DEV_KEY)


def load_key(path):
    """An ECDSA P-256 private key (PEM) to sign with."""
    _, serialization, ec, _ = _crypto()
    key = serialization.load_pem_private_key(Path(path).read_bytes(), password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        raise SystemExit(f"{path}: not an ECDSA P-256 private key")
    return key


def load_public(path):
    """The public key to check with: from a private key or a public key (PEM)."""
    _, serialization, ec, _ = _crypto()
    data = Path(path).read_bytes()
    if b"PUBLIC KEY" in data:
        pub = serialization.load_pem_public_key(data)
        if not isinstance(pub, ec.EllipticCurvePublicKey) or pub.curve.name != "secp256r1":
            raise SystemExit(f"{path}: not an ECDSA P-256 key")
        return pub
    return load_key(path).public_key()


def check_key(path, dev_ok):
    """A build that isn't for development (no dev_ok) never signs with the public development key, and none signs
    without a readable key."""
    p = Path(path)
    if not p.is_file():
        raise SystemExit(f"{path}: no signing key there: set MG_SIGNING_KEY to your own ECDSA P-256 key (PEM)")
    if dev_ok:
        return
    _, serialization, _, _ = _crypto()
    try:
        pub = load_public(p).public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
    except ValueError:
        raise SystemExit(f"{path}: not a key this build can read (an ECDSA P-256 key, PEM)")
    if (hashlib.sha256(p.read_bytes()).hexdigest() == DEV_KEY_FILE_SHA256
            or hashlib.sha256(pub).hexdigest() == DEV_KEY_PUB_SHA256):
        raise SystemExit(f"{path} is the repository's public development key, and CONFIG_MG_DEV_SIGNING_KEY is off: "
                         "set MG_SIGNING_KEY to your own key, or turn the option on for a bench or development build")


def public_point(pub):
    """65 bytes: the uncompressed point the gadget keeps."""
    _, serialization, _, _ = _crypto()
    return pub.public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)


def key_header(pub):
    """The header tools/build.sh writes for the image: the public half of the key its update files are signed with."""
    point = public_point(pub)
    return (f"/* The update signing key's public half (ECDSA P-256, uncompressed), SHA-256 "
            f"{hashlib.sha256(point).hexdigest()[:16]}: tools/package_ota.py key-header */\n"
            "#define MG_BK_OTA_PUBKEY {" + ", ".join(f"0x{b:02x}" for b in point) + "}\n")


def sign(package, key):
    """The signature block that follows the package: SIG_MAGIC, then r || s over SHA-256(SIG_MAGIC || package)."""
    hashes, _, ec, utils = _crypto()
    r, s = utils.decode_dss_signature(key.sign(SIG_MAGIC + package, ec.ECDSA(hashes.SHA256())))
    return SIG_MAGIC + r.to_bytes(32, "big") + s.to_bytes(32, "big")


def split_signed(payload, pub):
    """The package out of a signed payload, its signature checked with pub; ValueError when it isn't."""
    hashes, _, ec, utils = _crypto()
    from cryptography.exceptions import InvalidSignature
    f = parse_rbl(payload)
    end = 96 + f["size_pkg"]
    if len(payload) == end:
        raise ValueError("not signed (no signature block after the package)")
    if len(payload) != end + SIG_SIZE:
        raise ValueError(f"the package's size ({f['size_pkg']}) doesn't match the payload ({len(payload)})")
    package, block = payload[:end], payload[end:]
    if block[:len(SIG_MAGIC)] != SIG_MAGIC:
        raise ValueError("no signature block after the package")
    sig = utils.encode_dss_signature(int.from_bytes(block[8:40], "big"), int.from_bytes(block[40:72], "big"))
    try:
        pub.verify(sig, SIG_MAGIC + package, ec.ECDSA(hashes.SHA256()))
    except InvalidSignature:
        raise ValueError("the signature doesn't verify with this key") from None
    return package


def fnv1a(data):
    h = 0x811C9DC5
    for b in data:
        h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return h


def build_rbl(raw, name="app", version="2", sn=b"00010203040506070809", timestamp=0):
    """What the SDK packer (rtt_ota/ota-rbl/ota_packager_python.py) makes from app_pack.bin."""
    body = GZIP_HEADER + gzip.compress(raw, compresslevel=6)[10:]
    pad = 16 - len(body) % 16
    enc = _aes(False, body + bytes([pad]) * pad)
    return header(name, version, sn, zlib.crc32(enc), fnv1a(raw), len(raw), len(enc), timestamp) + enc


def header(name, version, sn, crc, hsh, size_raw, size_pkg, timestamp=0, algo=RBL_ALGO):
    sn = sn.encode() if isinstance(sn, str) else sn
    h = (RBL_MAGIC + struct.pack("<H", algo) + b"\0\0" + struct.pack("<I", timestamp) +
         struct.pack("16s", name.encode()) + struct.pack("24s", version.encode()) + struct.pack("24s", sn) +
         struct.pack("<IIII", crc, hsh, size_raw, size_pkg))
    return h + struct.pack("<I", zlib.crc32(h))


def parse_rbl(blob):
    if len(blob) < 96 or blob[:4] != RBL_MAGIC:
        raise ValueError("not an RBL package")
    h = blob[:96]
    f = {
        "algo": struct.unpack_from("<I", h, 4)[0],
        "timestamp": struct.unpack_from("<I", h, 8)[0],
        "name": h[12:28].rstrip(b"\0").decode(errors="replace"),
        "version": h[28:52].rstrip(b"\0").decode(errors="replace"),
        "sn": h[52:76],
        "crc": struct.unpack_from("<I", h, 76)[0],
        "hash": struct.unpack_from("<I", h, 80)[0],
        "size_raw": struct.unpack_from("<I", h, 84)[0],
        "size_pkg": struct.unpack_from("<I", h, 88)[0],
        "info_ok": struct.unpack_from("<I", h, 92)[0] == zlib.crc32(h[:92]),
    }
    return f


def open_rbl(blob):
    """Decrypt and inflate as the bootloader does, with the gadget's checks; returns the image."""
    f = parse_rbl(blob)
    body = blob[96:]
    if not f["info_ok"]:
        raise ValueError("header CRC mismatch")
    if f["algo"] != RBL_ALGO or f["name"] != "app" or len(body) != f["size_pkg"] or len(body) % 16 or len(body) < 32:
        raise ValueError(f"not an app package the bootloader installs: {f}")
    if not 0 < f["size_raw"] <= APP_CAPACITY:
        raise ValueError(f"an image of {f['size_raw']} bytes, the app region holds {APP_CAPACITY}")
    if zlib.crc32(body) != f["crc"]:
        raise ValueError("body CRC mismatch")
    dec = _aes(True, body)
    pad = dec[-1]
    if not 1 <= pad <= 16 or dec[-pad:] != bytes([pad]) * pad:
        raise ValueError("bad padding")
    d = zlib.decompressobj(16 + zlib.MAX_WBITS)
    raw = d.decompress(dec[:-pad], f["size_raw"] + 1)   # one byte over: an image longer than stated stops here
    if len(raw) > f["size_raw"]:
        raise ValueError("the image inflates past its stated size")
    if not d.eof or d.unused_data or d.unconsumed_tail:
        raise ValueError("the image stream doesn't end at the padding")
    if len(raw) != f["size_raw"] or fnv1a(raw) != f["hash"]:
        raise ValueError("the image isn't the one the header names")
    return raw


def relabel(blob, model, version):
    f = parse_rbl(blob)
    return header(f["name"], version, MARK + model, f["crc"], f["hash"], f["size_raw"], f["size_pkg"],
                  f["timestamp"], f["algo"]) + blob[96:]


def image_id(raw):
    at = raw.find(ID_MAGIC)
    if at < 0 or raw.find(ID_MAGIC, at + 1) >= 0:
        raise ValueError(f"want exactly one image id ({ID_MAGIC.decode()}) in the image, found "
                         f"{raw.count(ID_MAGIC)}")
    b = raw[at:at + ID_SIZE]
    model = b[8:16].rstrip(b"\0").decode()
    version = b[16:32].rstrip(b"\0").decode()
    build_id = struct.unpack_from("<I", b, 32)[0]
    return model, version, build_id


def image_id_bytes(model, version, build_id):
    return ID_MAGIC + struct.pack("8s16sII", model.encode(), version.encode(), build_id, 0)


def check(path, model="AIT1", key=None):
    """The checks the gadget makes, in its order, its signature with key's public half; returns a summary dict."""
    pk = load_pack()
    pub = load_public(key or default_key())
    if os.path.getsize(path) > OTA_SIZE + 4096:
        raise ValueError(f"{os.path.getsize(path)} bytes: more than the ota partition holds ({OTA_SIZE})")
    img = Path(path).read_bytes()
    info = pk.info(img)
    if not info.get("hash_ok"):
        raise ValueError("envelope SHA-256 mismatch")
    hsize = struct.unpack_from("<H", img, 8)[0]
    isize = struct.unpack_from("<I", img, 12)[0]
    payload = img[hsize:hsize + isize]
    if len(payload) > OTA_SIZE:
        raise ValueError(f"a payload of {len(payload)} bytes, the ota partition holds {OTA_SIZE}")
    f = parse_rbl(payload)
    if f["sn"] != (MARK + model).encode().ljust(24, b"\0"):
        raise ValueError(f"not a {model} package (sn {f['sn'].rstrip(bytes(1))!r})")
    raw = open_rbl(split_signed(payload, pub))
    m, v, bid = image_id(raw)
    if m != model:
        raise ValueError(f"image built for {m}")
    env_build = int(info["build_id"], 16) if "build_id" in info else 0
    if pk.parse_version(v) != pk.parse_version(info["version"]) or env_build != bid:
        raise ValueError(f"envelope {info['version']}/{env_build:08x} isn't the image's own {v}/{bid:08x}")
    return {"version": info["version"], "build_id": f"{bid:08x}", "hash": info["tlv_sha256"],
            "file_sha256": info["file_sha256"], "size": len(img), "image_size": len(raw),
            "key": hashlib.sha256(public_point(pub)).hexdigest()[:16]}


def package(build_dir, out=None, elf=None, key=None):
    build_dir = Path(build_dir)
    pkg = build_dir / "package"
    raw = (pkg / "tmp/app_pack.bin").read_bytes()
    rbl = (pkg / "app_pack.rbl").read_bytes()
    elf = Path(elf) if elf else build_dir / "bk7258_ap/app.elf"
    if open_rbl(rbl) != raw:
        raise SystemExit("app_pack.rbl doesn't hold app_pack.bin: a stale build?")
    model, version, build_id = image_id(raw)
    if not build_id:
        raise SystemExit("the image has no build id: build with tools/build.sh")
    pk = load_pack()
    ver = pk.parse_version(version)
    key = Path(key) if key else default_key()
    labeled = relabel(rbl, model, version)
    signed = labeled + sign(labeled, load_key(key))
    out = Path(out) if out else pkg / f"{build_dir.name}-{version}-{build_id:08x}.smp.bin"
    pk.smp_check(signed, str(elf), None)
    image = pk.pack(signed, ver, build_id)
    fd = os.open(out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "wb") as fh:
        os.fchmod(fh.fileno(), 0o600)
        fh.write(image)
    s = check(out, model, key)
    print(f"PACKAGE {out} {s['file_sha256']} {s['size']} version {s['version']} build_id {s['build_id']} "
          f"model {model} image_hash {s['hash']} key {s['key']}")
    return out


KEY_HELP = "ECDSA P-256 private key, PEM (default $MG_SIGNING_KEY, else dev_signing_key.pem)"


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ["key-header"]:
        ap = argparse.ArgumentParser(prog="package_ota.py key-header")
        ap.add_argument("--key", help=KEY_HELP)
        ap.add_argument("--dev-ok", action="store_true",
                        help="a development build: the public development key is allowed (CONFIG_MG_DEV_SIGNING_KEY)")
        ap.add_argument("out")
        a = ap.parse_args(argv[1:])
        key = a.key or default_key()
        check_key(key, a.dev_ok)
        text = key_header(load_public(key))
        out = Path(a.out)
        if not out.exists() or out.read_text() != text:   # unchanged: no rebuild
            out.write_text(text)
        return 0
    if argv[:1] == ["check"]:
        ap = argparse.ArgumentParser(prog="package_ota.py check")
        ap.add_argument("file")
        ap.add_argument("--model", default="AIT1")
        ap.add_argument("--key", help="the key it must be signed with, private or public, PEM (default as package)")
        a = ap.parse_args(argv[1:])
        try:
            s = check(a.file, a.model, a.key)
        except ValueError as e:
            print(f"REFUSED {a.file}: {e}")
            return 1
        print(f"OK {a.file} " + " ".join(f"{k} {v}" for k, v in s.items()))
        return 0
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build-dir", default=str(ROOT / "projects/aitoy/build/bk7258/aitoy_release"))
    ap.add_argument("--out")
    ap.add_argument("--elf", help="the AP ELF (default: <build-dir>/bk7258_ap/app.elf)")
    ap.add_argument("--key", help=KEY_HELP)
    a = ap.parse_args(argv)
    package(a.build_dir, a.out, a.elf, a.key)
    return 0


if __name__ == "__main__":
    sys.exit(main())
