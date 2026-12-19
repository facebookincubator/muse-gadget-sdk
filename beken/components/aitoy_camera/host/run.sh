#!/bin/bash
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

# Host checks for the camera's portable pieces (core/cam_core.c): base64 and the camera.capture payload against
# Python's, the upload's path and multipart body, and the mean luma against ffmpeg's decode (skipped without
# ffmpeg). Plain cc and python3, no SDK.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
${CC:-cc} -std=gnu99 -O1 -Wall -Wextra -I"$here/../core" "$here/test_cam.c" "$here/../core/cam_core.c" -o "$out/t"
python3 - "$out/t" <<'PY'
import base64, json, random, subprocess, sys
t = sys.argv[1]
bad = 0
def check(ok, what):
    global bad
    bad += not ok
    print("%-64s %s" % (what, "ok" if ok else "FAILED"))

# a fake baseline JPEG: SOI, SOF0 640x480, filler, EOI; and odd lengths for the base64 tails
def jpeg(n, w=640, h=480):
    sof = bytes([0xFF, 0xC0, 0, 17, 8, h >> 8, h & 255, w >> 8, w & 255, 3]) + bytes(9)
    body = bytes(random.Random(n).randrange(256) for _ in range(n))
    return b"\xff\xd8" + sof + body + b"\xff\xd9"

for n in (0, 1, 2, 3, 95, 96, 97, 40000):
    data = jpeg(n, 800, 480)
    lines = subprocess.run([t], input=data, capture_output=True, check=True).stdout.decode().splitlines()
    p = json.loads(lines[0])
    ok = (p["format"] == "jpeg-base64" and p["width"] == 800 and p["height"] == 480 and p["bytes"] == len(data)
          and base64.b64decode(p["data_base64"], validate=True) == data and p["data_base64"] == base64.b64encode(data).decode())
    check(ok, "payload for %d bytes: the Watcher's shape, base64 as Python's" % len(data))
# the upload: the path, POST /fs/upload's multipart body as the VM's parser reads it, the path payload
import email.parser, email.policy
data = jpeg(30000)
o = subprocess.run([t, "upload"], input=data, capture_output=True, check=True).stdout.decode().split("\n")
check(o[0] == "workspace/devices/camera/AIT1-123456-20231114-221320Z.jpg", "upload path from the clock (UTC): " + o[0])
check(o[1] == "workspace/devices/camera/AIT-1-x-boot4242.jpg", "upload path with no clock, a name made safe: " + o[1])
body = bytes.fromhex(o[3]) if o[3] != "-" else b""
msg = email.parser.BytesParser(policy=email.policy.HTTP).parsebytes(b"Content-Type: " + o[2].encode() + b"\r\n\r\n" + body)
parts = {p.get_param("name", header="content-disposition"): p for p in msg.iter_parts()} if msg.is_multipart() else {}
order = [p.get_param("name", header="content-disposition") for p in msg.iter_parts()] if msg.is_multipart() else []
f = parts.get("file")
check(order == ["path", "overwrite", "file"] and parts["path"].get_content().strip() == o[0] and
      parts["overwrite"].get_content().strip() == "true" and f.get_content_type() == "image/jpeg" and
      f.get_filename() == o[0].rsplit("/", 1)[1] and f.get_payload(decode=True) == data,
      "multipart body: path, overwrite, then the JPEG whole (the VM wants path first)")
pj = json.loads(o[4])
check(pj == {"format": "jpeg", "path": o[0], "width": 640, "height": 480, "bytes": len(data), "luma": 23},
      "the path payload, with the mean luma")
try:
    pj = json.loads(o[5])
except ValueError:
    pj = None
check(pj == {"format": "jpeg", "path": 'dir/"a\\b"\n\r\t\x01\x1f.jpg', "width": 640, "height": 480, "bytes": len(data)},
      "the path payload: the VM's path with control characters, escaped")
# the mean luma from the DC coefficients, against ffmpeg's decoded Y plane
import os, shutil, tempfile
ff = shutil.which("ffmpeg")
if not ff:
    print("%-64s %s" % ("luma against ffmpeg", "skipped (no ffmpeg)"))
else:
    tmp = tempfile.mkdtemp(dir=os.environ.get("TMPDIR"))
    cases = [("testsrc2=s=640x480", "yuvj422p", 5, ""), ("testsrc2=s=640x480", "yuvj422p", 25, "eq=brightness=-0.45"),
             ("testsrc2=s=640x480", "yuvj420p", 3, "eq=brightness=0.3"), ("color=c=0x0a0a0a:s=640x480", "yuvj422p", 10, ""),
             ("color=c=white:s=480x320", "yuvj422p", 10, ""), ("testsrc2=s=1600x1200", "yuvj422p", 8, ""),
             ("testsrc2=s=480x320", "gray", 6, ""), ("mandelbrot=s=864x480", "yuvj444p", 4, "")]
    for k, (src, pf, q, vf) in enumerate(cases):
        jp, raw = os.path.join(tmp, "%d.jpg" % k), os.path.join(tmp, "%d.yuv" % k)
        filt = (vf + "," if vf else "") + "format=" + pf
        subprocess.run([ff, "-v", "error", "-y", "-f", "lavfi", "-i", src, "-frames:v", "1", "-vf", filt, "-q:v", str(q),
                        jp], check=True)
        subprocess.run([ff, "-v", "error", "-y", "-i", jp, "-f", "rawvideo", "-pix_fmt", pf, raw], check=True)
        w, h = map(int, src.split("s=")[1].split("x"))
        y = open(raw, "rb").read()[: w * h]
        ref = sum(y) / len(y)
        got = int(subprocess.run([t, "luma"], input=open(jp, "rb").read(), capture_output=True, check=True).stdout)
        check(abs(got - ref) <= 2, "luma %s %s q%d %s: %d, ffmpeg %.1f" % (src.split("=")[0], pf, q, vf or "-", got, ref))
    cut = open(os.path.join(tmp, "0.jpg"), "rb").read()
    got = int(subprocess.run([t, "luma"], input=cut[: len(cut) // 2], capture_output=True, check=True).stdout)
    check(got == -1, "luma of a cut JPEG: -1")
    shutil.rmtree(tmp)
print("PASS camera core" if not bad else "FAIL %d" % bad)
sys.exit(1 if bad else 0)
PY
