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

"""Put your avatar on your board: ask Muse for it, build it and flash it.

    python3 tools/muse/avatar.py                        the whole thing
    python3 tools/muse/avatar.py --edit "bigger ears"   change the avatar you have
    python3 tools/muse/avatar.py --no-flash             stop after the build
    python3 tools/muse/avatar.py --reply FILE           use a reply you got from Muse yourself

1. Finds the board on USB and checks it's connected to your Muse.
2. Sends Muse the prompt (tools/muse/avatar_prompt.md) and the current renderer
   through the board (tools/muse/chat.py), so this machine needs no token.
3. Checks the C file Muse sends back before it touches the avatar you have: it
   builds and runs it here and renders one GIF per animation, then builds the
   firmware for the board from a copy of this tree (and the SDK directories
   beside it that the build reads). Errors go back to Muse to
   fix, twice at most. A reply cut off on the way is never used.
4. Only once it all passes, saves it as components/muse/avatar/muse_pixel.c (the
   one it replaces becomes muse_pixel.c.prev), with its GIFs in
   components/muse/avatar/gifs/. That directory is gitignored; the build uses the
   file in place of the default avatar.
5. Flashes the firmware it built and checked. With --no-flash, that build stays
   in ~/.cache/muse-gadgets/builds/<checkout>-<cksum>/avatar/firmware-BOARD/,
   beside your own builds and outside the tree, since it holds your SDK token
   (build_root()), with the hashes of its avatar and app image in VERIFIED
   there, and it says how to flash it.

--status says which avatar the next build uses and what this tool last flashed;
--restore previous|default goes back, through the same checks.

Exit status: 0 done, 1 failed, 2 no usable board, 3 the board isn't set up.
"""
import argparse
import collections
import contextlib
import fcntl
import fnmatch
import functools
import glob
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import chat  # noqa: E402
import make_gifs  # noqa: E402

ROOT = make_gifs.ROOT
AVATAR_DIR = os.path.join(ROOT, "components", "muse", "avatar")
AVATAR_SRC = make_gifs.CUSTOM_SRC
DEFAULT_SRC = make_gifs.DEFAULT_SRC
LAST_REPLY = os.path.join(AVATAR_DIR, "last_reply.md")
AVATAR_NAME = os.path.join("components", "muse", "avatar", "muse_pixel.c")   # as Muse and you see it
FLASHED = "flashed"   # in AVATAR_DIR: what this tool has flashed, one line each
BUILD_LOG = "muse_build.log"   # board.sh's build log, in the board's build directory
TOKEN_REFUSED = "so it isn't used"   # in board.sh's refusals of an image for its SDK token (tools/sdk_token.sh)
LAST_BUILD_LOG = os.path.join(AVATAR_DIR, "last_build.log")   # a failed candidate build's, kept after its copy goes
LOCK = ".lock"
TMP_SUFFIX = ".tmp"
# What a copy of the tree for a firmware build leaves out: builds, downloads, and
# your avatar (the candidate goes there instead).
COPY_IGNORE = ("build", "build-*", "managed_components", "dependencies.lock", "sdkconfig", "sdkconfig.old",
               "__pycache__", ".git", "tmp", ".cache")
# The directories beside esp32/ that its firmware build reads (mgcommands.h, the shared session and
# setup code, the codecs and the video decoders), copied beside the copy. tests/test_avatar_install.py
# checks that every path outside esp32/ the build files name is in one of them.
SDK_DIRS = ("protocols", "xplat")
PROMPT = os.path.join(HERE, "avatar_prompt.md")


API = ("muse_pixel_accent", "muse_pixel_render", "muse_pixel_set_size", "muse_pixel_scale")
FIX_ROUNDS = 2
ERROR_LINES = 60

# muse_board->name, as "@status" reports it -> tools/muse/board.sh's name
BOARDS = {
    "DFRobot UNIHIKER K10": "k10",
    "Espressif ESP32-S3-BOX-3": "box3",
    "Waveshare ESP32-S3-Touch-AMOLED-1.75C": "s3",
    "Waveshare ESP32-S3-Touch-AMOLED-1.75": "s3n",
    "Waveshare ESP32-S3-Touch-LCD-1.85B": "185b",
    "Waveshare ESP32-S3-Touch-LCD-1.85C": "185c",
    "Waveshare ESP32-S3-Touch-AMOLED-1.43C": "143c",
    "Waveshare ESP32-S3-Touch-LCD-1.46": "146",
    "Waveshare ESP32-S3-Touch-AMOLED-2.16": "s3-216",
    "Waveshare ESP32-S3-Touch-AMOLED-2.06": "s3-206",
    "Waveshare ESP32-S3-RLCD-4.2": "rlcd42",
    "Waveshare ESP32-S3-Touch-AMOLED-1.43": "143",
    "LilyGO T-Display-S3 AMOLED 1.75": "lilygo175",
    "LilyGO T-Embed CC1101": "tembed-cc1101",
    "AIPI Lite": "aipi",
    "ALIENTEK ATK-DNESP32S3-BOX": "atk-box",
    "ALIENTEK ATK-DNESP32S3-BOX2": "atk-box2",
    "OSTB EchoEar-2ST": "echoear",
    "Espressif ESP-VoCat v1.2": "esp-vocat-1.2",
    "Waveshare ESP32-C6-Touch-AMOLED-1.8": "c6",
    "Waveshare ESP32-S3-Touch-AMOLED-1.8": "s3-18",
    "Waveshare ESP32-C6-Touch-AMOLED-2.06": "c6-206",
    "Seeed Wio Tracker L2": "l2",
    "Seeed SenseCAP Watcher": "watcher",
    "M5Stack StickS3": "sticks3",
    "Elecrow CrowPanel Advance 4.3 V1.3": "crowpanel-43",
    "M5Stack Cardputer ADV": "cardputer-adv",
    "M5Stack AtomS3 + Atomic Voice Base": "atoms3",
    "M5Stack StickC Plus2": "plus2",
    "M5Stack StopWatch": "stopwatch",
    "M5Stack TriviaPOD": "triviapod",
    "Seeed XIAO ESP32-S3 1.47 Touch Display": "xiao147",
    "Seeed XIAO AMOLED 2.05": "xiao-amoled-205",
    "Seeed XIAO AMOLED 1.75": "xiao-amoled-175",
    "Seeed XIAO AMOLED 2.16": "xiao-amoled-216",
    "M5Stack CoreS3": "cores3",
    "M5Stack CoreS3 Lite": "cores3lite",
    "M5Stack Stack-Chan": "stackchan",
    "M5Stack Core2": "core2",
    "Freenove FNK0104B": "fnk0104b",
    "Guition JC3248W535": "jc3248w535",
    "Waveshare ESP32-S3-Touch-LCD-7": "lcd7",
    "Waveshare ESP32-S3-Touch-LCD-1.28": "lcd128",
    "Waveshare ESP32-S3-Touch-LCD-3.49": "lcd349",
    "SpotPear ESP32-AI-1.28 v1.0": "spotpear",
    "VN ESP32-S3 1.83-inch NV3023": "vn183",
    "FoloToy AI Passport": "ai-passport",
    "Waveshare ESP32-P4 3.5": "p4lcd35",
    "Deotaland RoRoLee": "rorolee",
    "Waveshare ESP32-S3-Touch-LCD-1.9": "lcd19",
    "VIEWE SmartRing-Plus": "smartring-plus",
    "Waveshare ESP32-S3-Touch-LCD-3.5": "s3lcd35",
    "WeatherXM WG1200": "wg1200",
    "OpenGND S1": "opengnd-sku01",
}
# Keep the existing keys for saved avatar builds and flash history.
BOARD_ALIASES = {"ostb-echoear-2st": "echoear"}
CHAT_BOARDS = ("k10", "s3", "s3n", "s3-18", "s3-216", "s3-206", "rlcd42", "185b", "185c", "143c", "143", "146", "lilygo175", "tembed-cc1101", "aipi", "atk-box", "atk-box2", "box3", "sticks3", "watcher", "stopwatch", "triviapod", "l2", "xiao147", "xiao-amoled-205", "xiao-amoled-175", "xiao-amoled-216", "cores3", "cores3lite", "stackchan", "crowpanel-43", "core2", "fnk0104b", "jc3248w535", "lcd7", "lcd128", "lcd349", "spotpear", "vn183", "echoear", "esp-vocat-1.2", "p4lcd35", "rorolee", "lcd19", "smartring-plus", "s3lcd35", "wg1200", "opengnd-sku01")
# A board.sh case line: alias) profile=...; ...;;
BOARD_LINE = re.compile(r"^\s*([\w.-]+)\)\s+profile=([\w.-]+);([^\n]*?);;", re.M)


def board_profiles(root=None):
    """board.sh's boards: alias -> (profile, build directory, overlays), as board.sh names them: the build
    directory before the build options (build-muse-PROFILE, -gadget with gadget=1, -ble with extra=...) and
    the sdkconfig files it loads, in order."""
    path = os.path.join(root or ROOT, "tools", "muse", "board.sh")
    return read_board_sh(path, os.stat(path).st_mtime_ns)


@functools.lru_cache(maxsize=None)
def read_board_sh(path, mtime_ns):
    with open(path, encoding="utf-8") as f:
        text = f.read()
    out = {}
    for alias, profile, rest in BOARD_LINE.findall(text):
        extra = re.search(r"\bextra=([\w.-]+)", rest)
        gadget = re.search(r"\bgadget=1\b", rest)
        overlays = ["sdkconfig.defaults", "devices/sdkconfig.muse", f"devices/sdkconfig.muse-{profile}"]
        overlays += [f"devices/sdkconfig.muse-{profile}-gadget"] if gadget else []
        if extra:
            overlays += [f"devices/sdkconfig.muse-{extra.group(1)}",
                         f"devices/sdkconfig.muse-{profile}-{extra.group(1)}"]
        out[alias] = (profile, f"build-muse-{profile}{'-ble' if extra else '-gadget' if gadget else ''}", overlays)
    return out


def sdkconfig_text(path):
    """The sdkconfig (or overlay) at `path`, or "" if there's none: board.sh skips an optional one."""
    try:
        with open(path, encoding="utf-8") as f:
            return f.read()
    except OSError:
        return ""


def sdkconfig_value(path, name, value=None):
    """The Kconfig option `name` as the sdkconfig (or overlay) at `path` sets it, else `value`."""
    for m in re.finditer(rf"^{name}=(\S*)|^# {name} is not set", sdkconfig_text(path), re.M):
        value = m.group(1) or "n"
    return value


def config(key, name):
    """The value board.sh's overlays for `key` give the Kconfig option `name`, as the last one that sets it."""
    value = None
    for overlay in board_profiles()[key][2]:
        value = sdkconfig_value(os.path.join(ROOT, overlay), name, value)
    return value


def profile_fits(st, ble_audio, standalone):
    """Whether a firmware with these BLE options ("y" or not) is one the board's "@status" could come from: BLE
    gadget code reports "replies" and whether it's BLE-only ("ble_only"); older firmware doesn't say, but a
    BLE-only build's Wi-Fi is always off."""
    if (ble_audio == "y") != ("replies" in st):
        return False
    if "ble_only" in st:
        return (standalone == "y") == st["ble_only"]
    return standalone != "y" or st.get("device", {}).get("wifi", {}).get("state") in (None, "off")


def family(key):
    """The board.sh aliases with key's profile (the same hardware): s3, s3-gadget and s3-video."""
    profiles = board_profiles()
    return sorted({BOARD_ALIASES.get(a, a) for a, p in profiles.items() if p[0] == profiles[key][0]}) if key in profiles else []


def builds_here(key):
    """Your builds of board.sh's key here: build_dir's name for it under any build options, with an sdkconfig."""
    base = board_profiles()[key][1]
    name = re.compile(re.escape(base) + "".join(f"(?:{re.escape(s)})?" for v, s in PROFILE_ENV
                                                if v != "MUSE_POWER_TEST") + "$")   # never shows the avatar
    builds = build_root()
    if not os.path.isdir(builds):
        return []
    return sorted(d for d in os.listdir(builds) if name.match(d) and os.path.isfile(os.path.join(builds, d, "sdkconfig")))


def running_board(st, asked=None):
    """board.sh's alias for the firmware the board runs, from its "@status": its hardware (BOARDS), whether
    it's a BLE gadget profile ("replies", CONFIG_MUSE_GADGET_BLE_AUDIO) and whether that's BLE-only
    (CONFIG_MUSE_GADGET_BLE_STANDALONE, profile_fits). Stops rather than switch profiles, and asks for
    --board where more than one fits."""
    name = st.get("board")
    if name not in BOARDS:
        if asked:
            raise Stop(f"The board says it's a {name}, which this tool doesn't build for, so {asked}'s firmware "
                       "isn't flashed onto it. To only build that firmware, use --reply or --restore with "
                       "--no-flash.", 2)
        return None
    ble = "replies" in st
    fits = [a for a in family(BOARDS[name]) if profile_fits(st, config(a, "CONFIG_MUSE_GADGET_BLE_AUDIO"),
                                                            config(a, "CONFIG_MUSE_GADGET_BLE_STANDALONE"))]
    what = f"your {name}'s {'BLE gadget' if ble else 'Wi-Fi'} firmware"
    if asked in fits or (not asked and len(fits) == 1):
        return asked or fits[0]
    if asked or not fits:
        raise Stop(f"tools/muse/board.sh builds {what} as {' or '.join(fits) or 'none of its boards'}"
                   + (f"; --board {asked} would replace it with other firmware" if asked else "")
                   + ". This doesn't change a board's firmware profile: flash that with tools/muse/board.sh.", 2)
    raise Stop(f"tools/muse/board.sh builds {what} as {' or '.join(fits)}, and this can't tell which it runs. "
               "Run this again with --board and the one it runs.", 2)


class Stop(Exception):
    def __init__(self, msg, code=1):
        super().__init__(msg)
        self.code = code


def say(msg):
    print(msg, file=sys.stderr, flush=True)


def rel(path):
    """`path` from here, or in full if it isn't under here (a build outside the tree)."""
    r = os.path.relpath(path, os.getcwd())
    return os.path.abspath(path) if r == os.pardir or r.startswith(os.pardir + os.sep) else r


# ---- The board ----

def open_board(port):
    """The open board and its "@status", or Stop if it doesn't answer the console."""
    board = chat.Board(port)
    st = board.status()
    if st is None:
        board.close()
        raise Stop(f"The board on {port} doesn't answer. Its firmware is probably older than serial chat: "
                   "run this again with --board s3, s3-18, aipi, sticks3, stopwatch, cores3, core2, rorolee or watcher to flash it first.", 2)
    return board, st


def check_board(st):
    """Stops unless the board can chat with your Muse."""
    name = st.get("board", "?")
    dev = st.get("device", {})
    hatch, wifi = dev.get("hatch", {}), dev.get("wifi", {})
    if not st.get("chat"):
        raise Stop(f"The {name} can't chat over USB: it has no PSRAM, so it talks to Muse through Home "
                   "Link, and only in short replies. Ask Muse for the file yourself "
                   "(tools/muse/AVATAR_RECIPE.md), then run this with --reply FILE.", 2)
    # Either reaches the Muse's VM, as muse_hatch_configured() says.
    if not hatch.get("token") and not dev.get("link", {}).get("paired"):
        raise Stop(f"Your {name} isn't connected to your Muse: it isn't paired in the Muse app and has "
                   "no device token. Pair it in the Muse app (or set a device token with the setup page on test "
                   "builds), then run this again.", 3)
    if wifi.get("state") != "connected":
        raise Stop(f"Your {name} isn't on Wi-Fi ({wifi.get('state', 'unknown')}). Set it up in the Muse app "
                   "(or the setup page on test builds) or over USB with '>wifi.ssid=NAME', '>wifi.pass=PASSWORD' "
                   "and '>wifi.connect', then run this again.", 3)


def summary(st):
    dev = st.get("device", {})
    return (f"{st.get('board')}: Wi-Fi {dev.get('wifi', {}).get('state')}, "
            f"Muse {dev.get('hatch', {}).get('state')}")


# ---- Muse ----

def request(edit):
    """The message for Muse: the prompt, then the renderer to start from."""
    with open(PROMPT, encoding="utf-8") as f:
        prompt = f.read().strip()
    if edit:
        with open(AVATAR_SRC, encoding="utf-8") as f:
            current = f.read()
        return (f"{prompt}\n\nYou already drew yourself: that's the muse_pixel.c below. Change only this, "
                f"keep everything else as it is, and send the whole file back:\n{edit}\n\n```c\n{current}```\n")
    with open(make_gifs.DEFAULT_SRC, encoding="utf-8") as f:
        default = f.read()
    return f"{prompt}\n\nThe current muse_pixel.c (the default avatar):\n\n```c\n{default}```\n"


def ask(board, text, what):
    """Sends `text` through the board and returns Muse's reply, showing progress."""
    got = [0]
    start = time.monotonic()

    def progress(f):
        t = f.get("type")
        if t in ("text", "final"):
            got[0] += len(f.get("text", ""))
            sys.stderr.write(f"\r  {what}: {got[0]} characters, {time.monotonic() - start:.0f} s ")
            sys.stderr.flush()
        elif t == "sent":
            say(f"  sent {f.get('bytes')} bytes; waiting for Muse")
        elif t == "busy" and f.get("on"):
            say("  Muse is working on it")

    try:
        reply = board.chat(text, progress)
    except KeyboardInterrupt:
        board.cancel()
        raise
    except chat.BoardError as e:
        if "NOT SET UP" in str(e) or "CAN'T REACH" in str(e):   # older firmware too
            raise Stop(f"{e}. The board can't reach your Muse: check it's paired in the Muse app, or check "
                       "its device token (and VM, if set) over USB (or the setup page on test builds), then "
                       "run this again.", 3)
        raise
    finally:
        if got[0]:
            sys.stderr.write("\n")
    if not reply.intact() or not reply.complete:
        save_reply(reply.text)
        why = (f"{reply.lost} console line(s) went missing on the way" if reply.lost
               else "its messages don't add up to what the board received" if not reply.intact()
               else "it was cut off before Muse finished")
        raise Stop(f"Muse's reply didn't arrive whole ({why}), so it isn't used and your avatar is as it was. "
                   f"It's saved in {rel(LAST_REPLY)}. Run this again; if you're sure the file in it is "
                   "complete, pass it with --reply.")
    return reply.text


def extract_c(reply):
    """The C file in a reply: the largest fenced block with the whole API, or the reply itself."""
    blocks = re.findall(r"^```[ \t]*[\w+]*[ \t]*\n(.*?)^```", reply, re.S | re.M)
    if reply.count("```") % 2:
        last = reply.rfind("```")
        blocks.append(reply[reply.find("\n", last) + 1:] if "\n" in reply[last:] else "")   # never closed
    if "```" not in reply:
        blocks.append(reply)
    files = [b.strip() + "\n" for b in blocks if all(f in b for f in API) and "muse_pixel.h" in b]
    return max(files, key=len) if files else None


def description(code):
    """The comment the prompt asks for, describing the avatar, right below the copyright header."""
    m = re.match(r"\s*(?:/\*.*?(?:Copyright|License).*?\*/|//[^\n]*Copyright[^\n]*\n)"
                 r"\s*(/\*.*?\*/|(?://[^\n]*\n\s*)+)", code, re.S)
    if not m:
        return None
    lines = (re.sub(r"^\s*(/\*+|\*+/|\*|//)|\*+/\s*$", "", l) for l in m.group(1).splitlines())
    return " ".join(" ".join(lines).split()) or None


# ---- Build ----

def clip(out, n=ERROR_LINES, candidate=None):
    """The first `n` lines of compiler output, with paths relative to esp32/ (they go to Muse).
    `candidate`, the scratch copy of Muse's file that was checked, is named as the avatar's own."""
    for path in sorted({candidate, os.path.realpath(candidate)}, key=len, reverse=True) if candidate else ():
        out = out.replace(path, AVATAR_NAME)
    return "\n".join([l for l in out.replace(ROOT + os.sep, "").splitlines() if l.strip()][:n])


# Out-of-bounds writes corrupt memory on the board rather than crash, so host_check runs the renderer under these.
SANITIZE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]


@functools.lru_cache(maxsize=None)
def sanitizers_missing():
    """None if this computer builds and runs C under AddressSanitizer and UBSan, else why not, naming the
    missing runtime where the compiler does. Checked once."""
    with tempfile.TemporaryDirectory() as tmp:
        src, exe = os.path.join(tmp, "probe.c"), os.path.join(tmp, "probe")
        with open(src, "w", encoding="utf-8") as f:
            f.write("int main(void) { volatile char b[4] = {0}; return b[1]; }\n")
        p = subprocess.run(["cc", *SANITIZE, src, "-o", exe], capture_output=True, text=True)
        if p.returncode == 0:
            p = subprocess.run([exe], capture_output=True, text=True)
    if p.returncode == 0:
        return None
    out = p.stdout + p.stderr
    lib = re.search(r"lib\w*(?:asan|ubsan)[\w.]*|clang_rt\.\w*(?:asan|ubsan)\w*", out)
    return (f"{lib.group(0) if lib else 'the AddressSanitizer or UBSan runtime'} is missing or doesn't run here "
            f"({'; '.join(clip(out, 3).splitlines()) or f'status {p.returncode}'})")


def need_sanitizers():
    """Stops unless host_check can run renderers under the sanitizers here."""
    missing = sanitizers_missing()
    if missing:
        raise Stop(f"Avatars are checked for out-of-bounds writes under AddressSanitizer and UBSan, which can't run "
                   f"here: {missing}. Install the sanitizer runtimes (libasan and libubsan for GCC, compiler-rt for "
                   "Clang), or run this on a computer that has them. Your avatar is as it was.")


def host_check(src, gifs_dir=None):
    """Builds `src` against tools/muse/anim.c and runs it through every animation under AddressSanitizer
    and UBSan. Stops if this computer can't (sanitizers_missing).

    Returns (errors, gifs): the compiler's or sanitizer's complaints (None if it's
    fine) and the GIF previews made from it, in `gifs_dir` (components/muse/avatar/gifs/
    if not given).
    """
    cc = ["cc", "-O1", "-g", "-Wall", "-Werror", "-I", "components/muse", "tools/muse/anim.c", src, "-lm"]
    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, "anim")
        for flags in ([], SANITIZE):
            if flags:
                need_sanitizers()
            p = subprocess.run(cc + flags + ["-o", exe], cwd=ROOT, capture_output=True, text=True)
            if p.returncode:
                return (clip(p.stdout + p.stderr, candidate=src)
                        or f"It doesn't build: the compiler exited with status {p.returncode}."), None
        os.makedirs(os.path.join(tmp, "frames"))
        p = subprocess.run([exe, os.path.join(tmp, "frames")], capture_output=True, text=True)
        if p.returncode:
            return "It crashed while drawing the animations:\n" + clip(p.stderr, 30, src), None
    try:
        return None, make_gifs.render(src, gifs_dir or os.path.join(AVATAR_DIR, "gifs"))
    except ImportError:
        say("  (no GIF previews without Pillow: python3 -m pip install pillow)")
    except subprocess.CalledProcessError as e:
        return (clip((e.stdout or "") + (e.stderr or ""), candidate=src)
                or f"It exits with status {e.returncode}."), None
    return None, []


def build_log(key, root=ROOT):
    """board.sh's build log for `key` in the tree at `root`: in its build directory (builds_of)."""
    return os.path.join(builds_of(root), build_dir(key, root), BUILD_LOG)


def keep_build_log(key, root):
    """Keeps the build log of the tree at `root`, which goes, as LAST_BUILD_LOG (yours alone, as
    board.sh's is). Returns its path, or None without one."""
    try:
        with open(build_log(key, root), encoding="utf-8", errors="replace") as f:
            write_atomic(LAST_BUILD_LOG, f.read())
    except OSError:
        return None
    return LAST_BUILD_LOG


def build_errors(key, root=ROOT):
    """What in the firmware build log of the tree at `root` is about the avatar, or None if the
    failure is elsewhere."""
    try:
        with open(build_log(key, root), encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    except OSError:
        return None
    keep = []
    for i, l in enumerate(lines):
        if "avatar/muse_pixel.c:" in l and re.search(r"(error|warning):", l):
            keep += lines[i:i + 4]   # the message, then the source line and the caret
    return clip("\n".join(keep), candidate=os.path.join(root, AVATAR_NAME)) or None


def cksum(data):
    """POSIX cksum(1) of `data`, as board.sh takes it of its tree's path."""
    crc = 0
    for byte in data + len(data).to_bytes((len(data).bit_length() + 7) // 8, "little"):
        crc ^= byte << 24
        for _ in range(8):
            crc = (crc << 1) ^ 0x04C11DB7 if crc & 0x80000000 else crc << 1
        crc &= 0xFFFFFFFF
    return crc ^ 0xFFFFFFFF


def build_root(root=None):
    """Where tools/muse/board.sh builds the tree at `root` (this one by default; muse_build_root in
    tools/sdk_token.sh): MUSE_BUILD_ROOT, or ~/.cache/muse-gadgets/builds/<checkout>-<cksum of its real
    path>/, outside the tree and private (0700): a build's configuration and images hold your SDK token."""
    root = os.path.realpath(root or ROOT)
    if os.environ.get("MUSE_BUILD_ROOT"):   # a relative one from here, as board.sh takes it
        return os.path.abspath(os.environ["MUSE_BUILD_ROOT"])
    return os.path.join(os.path.expanduser("~"), ".cache", "muse-gadgets", "builds",
                        f"{os.path.basename(os.path.dirname(root))}-{cksum(os.fsencode(root))}")


def inside(path, top):
    """Whether `path` (there yet or not) is inside the directory `top`: the same place by the file
    system's word, not by name, so a link, a case variant or a macOS firmlink to it counts (as in
    muse_outside_checkout, tools/sdk_token.sh)."""
    p = os.path.realpath(path)
    while True:
        with contextlib.suppress(OSError):
            if os.path.samefile(p, top):
                return True
        if os.path.dirname(p) == p:
            return False
        p = os.path.dirname(p)


def avatar_builds():
    """Where this tool builds candidates and keeps checked builds: beside your own builds, never in
    the checkout, for the same reason. A MUSE_BUILD_ROOT may serve other checkouts: each gets its own."""
    builds, checkout = build_root(), os.path.dirname(os.path.realpath(ROOT))
    if not os.environ.get("MUSE_BUILD_ROOT"):
        mine = os.path.join(builds, "avatar")   # the default root is this checkout's alone
    else:
        mine = os.path.join(builds, f"avatar-{os.path.basename(checkout)}-{cksum(os.fsencode(os.path.realpath(ROOT)))}")
    if inside(builds, checkout) or inside(mine, checkout):   # the second: a link in the build root
        raise Stop(f"The build root {builds}, or {mine} in it, is inside this checkout, but builds hold your SDK "
                   "token: set MUSE_BUILD_ROOT to a private directory outside it.", 2)
    return mine


def is_copy(root):
    """Whether `root` is a copy of this tree in avatar_builds() (a candidate's, or a kept build)."""
    return os.path.commonpath([avatar_builds(), os.path.abspath(root)]) == avatar_builds()


def copy_root(base):
    """The esp32 tree of the copy in `base`: base/tree/esp32 (copy_tree), with its build root beside
    that checkout, copy_builds(base), since board.sh builds nowhere in a checkout."""
    return os.path.join(base, "tree", "esp32")


def copy_base(root):
    """The `base` whose copy_root() is `root`."""
    return os.path.dirname(os.path.dirname(os.path.abspath(root)))


def copy_builds(base):
    """The build root of the copy in `base`: base/builds."""
    return os.path.join(base, "builds")


def builds_of(root):
    """Where board.sh builds the tree at `root`: the build root of a copy (copy_root), else build_root()."""
    return copy_builds(copy_base(root)) if is_copy(root) else build_root(root)


def board_sh(*args, root=ROOT):
    """Runs tools/muse/board.sh of the tree at `root`; returns (ok, output)."""
    env = dict(os.environ)
    if is_copy(root):
        env["MUSE_BUILD_ROOT"] = builds_of(root)   # a copy's build stays with it (build_dir, image_path)
    elif env.get("MUSE_BUILD_ROOT"):
        env["MUSE_BUILD_ROOT"] = build_root()   # board.sh runs in the tree: relative paths are from here
    if env.get("MUSE_SDK_TOKEN_FRAGMENT"):
        env["MUSE_SDK_TOKEN_FRAGMENT"] = os.path.abspath(env["MUSE_SDK_TOKEN_FRAGMENT"])
    p = subprocess.run([os.path.join(root, "tools", "muse", "board.sh"), *args], cwd=root, capture_output=True,
                       text=True, env=env)
    return p.returncode == 0, (p.stdout + p.stderr).strip()


def token_line(out):
    """board.sh's "SDK token: ..." line in `out`: what the image it built or flashed holds. The last one:
    a build prints its own after anything the compiler said."""
    return next((line.strip() for line in reversed(out.splitlines()) if line.startswith("SDK token:")), None)


def build(key, root=ROOT):
    # A candidate's tree goes after the build: a failed one's log is kept as LAST_BUILD_LOG.
    where = f"; log in {rel(build_log(key, root))}" if root == ROOT else ""
    say(f"Building the {key} firmware (a few minutes{where})")
    return board_sh("build", key, root=root)


def copy_tree(dest):
    """This tree, without builds or your avatar, at `dest`/esp32, with the SDK_DIRS beside it at
    `dest`/<dir>, as in the SDK: a candidate builds there, leaving yours alone. Returns the esp32 copy."""
    sdk = os.path.dirname(ROOT)
    missing = [d for d in SDK_DIRS if not os.path.isdir(os.path.join(sdk, d))]
    if missing:
        raise Stop(f"The firmware build needs {', '.join(d + '/' for d in missing)} beside esp32/ "
                   f"(in {sdk}), as in the SDK checkout.", 2)

    def ignore(d, names):
        return [n for n in names if any(fnmatch.fnmatch(n, pat) for pat in COPY_IGNORE)
                or os.path.join(d, n) in (AVATAR_DIR, os.path.join(ROOT, "components", "muse", "avatar"),
                                          os.path.join(ROOT, "gifs"))]
    root = os.path.join(dest, "esp32")
    shutil.copytree(ROOT, root, symlinks=True, ignore=ignore)
    for d in SDK_DIRS:
        shutil.copytree(os.path.join(sdk, d), os.path.join(dest, d), symlinks=True, ignore=ignore)
    return root


# board.sh's build options, in the order it adds their build directory suffixes. Keep it in step with
# board.sh: test_profile_env_follows_board_sh runs board.sh's own code to check it.
PROFILE_ENV = (("MUSE_VIDEO", "-video"), ("MUSE_CAMERA", "-camera"), ("MUSE_WAKEWORD", "-wakeword"),
               ("MUSE_HID", "-hid"), ("MUSE_APPS", "-apps"), ("MUSE_CJK", "-cjk"), ("MUSE_MIRROR", "-mirror"),
               ("MUSE_BENCH", "-bench"), ("MUSE_POWER_TEST", "-power-test"))


def profile_on(var):
    """Whether board.sh takes the build option `var`: MUSE_BENCH only at 1, the others when set and not empty."""
    value = os.environ.get(var)
    return value == "1" if var == "MUSE_BENCH" else bool(value)


def build_dir(key, root=ROOT):
    """board.sh's build directory for `key`: its profile's (board_profiles), then the suffix of
    each enabled build option in PROFILE_ENV, in that order."""
    profiles = board_profiles(root)
    if key not in profiles:
        raise Stop(f"tools/muse/board.sh has no board {key}.", 2)
    return profiles[key][1] + "".join(s for var, s in PROFILE_ENV if profile_on(var))


def check_config(key, root=None):
    """Stops if your build of key here (or the candidate's copy of it in root), whose configuration the
    candidate takes, has been configured into another firmware than key's profile (its board, its BLE
    gadget options): running_board matched that profile, not your configuration, to the board."""
    path = os.path.join(builds_of(root) if root else build_root(), build_dir(key), "sdkconfig")
    if not os.path.exists(path):
        return
    # What the profiles differ in, and the power diagnostic, which never starts the avatar: off in every
    # profile (MUSE_POWER_TEST is refused).
    options = {"CONFIG_MUSE_GADGET_BLE_AUDIO", "CONFIG_MUSE_GADGET_BLE_STANDALONE", "CONFIG_MUSE_GADGET_BLE_VIDEO",
               "CONFIG_MUSE_POWER_TEST"}
    for overlay in board_profiles()[key][2]:   # and the board's own: CONFIG_MUSE_BOARD_...=y
        options |= set(re.findall(r"^(CONFIG_MUSE_BOARD_\w+)=y", sdkconfig_text(os.path.join(ROOT, overlay)), re.M))
    if {o: sdkconfig_value(path, o) == "y" for o in options} != {o: config(key, o) == "y" for o in options}:
        raise Stop(f"Your {build_dir(key)} build's configuration isn't {key}'s firmware (its board, BLE gadget, "
                   "BLE video or power diagnostic options differ), so it isn't built or flashed. Build and flash that board with "
                   "tools/muse/board.sh first.", 2)


def check_options(key):
    """Stops if this would build key from the defaults while your builds of it here have other build
    options: the board may run one of those."""
    others = builds_here(key)
    if others and build_dir(key) not in others:
        def options(d):
            rest, on = d[len(board_profiles()[key][1]):], []
            for var, suffix in PROFILE_ENV:
                if rest.startswith(suffix):
                    rest, on = rest[len(suffix):], on + [f"{var}=1"]
            return " ".join(on) or "no build options"
        raise Stop(f"There's no {build_dir(key)} build here, but there is "
                   + ", ".join(f"{d} ({options(d)})" for d in others)
                   + ": the board may run that. Run this again with the build options you built it with.", 2)


def build_candidate(src, key, work):
    """Builds the firmware for `key` with `src` as the avatar (the default one if None), in a copy
    of this tree under `work`.

    It reuses the configuration of your own build for that board (build-muse-*/sdkconfig in
    build_root(): your Wi-Fi and options; board.sh sets the SDK token from its fragment); without
    one, it's configured from the defaults, as a first build of yours would be.
    Returns (ok, output, root): root is the copy (copy_root(work)), whose build is the one to flash.
    """
    root = copy_tree(os.path.join(work, "tree"))   # copy_root(work)
    b = build_dir(key)
    mine = os.path.join(build_root(), b, "sdkconfig")
    if os.path.exists(mine):
        os.makedirs(os.path.join(copy_builds(work), b), mode=0o700)
        shutil.copy2(mine, os.path.join(copy_builds(work), b, "sdkconfig"))   # never printed: it can hold your token
        check_config(key, root)   # the copy this image is built from, checked again
        say(f"  with the configuration of your {b} build")
    else:
        say(f"  no {b} build here yet: configured from the defaults")
    if src:
        os.makedirs(os.path.join(root, "components", "muse", "avatar"))
        shutil.copyfile(src, os.path.join(root, "components", "muse", "avatar", "muse_pixel.c"))
    ok, out = build(key, root)
    if ok and token_line(out):
        say("  " + token_line(out))
    return ok, out, root


def flash_command(key, port, root=ROOT):
    env = "".join(f"{var}={shlex.quote(os.environ[var])} " for var, _ in PROFILE_ENV if os.environ.get(var))
    if "MUSE_SDK_TOKEN_FRAGMENT" in os.environ:   # its path, or empty for none: flash checks the image against it
        fragment = os.environ["MUSE_SDK_TOKEN_FRAGMENT"]
        env += f"MUSE_SDK_TOKEN_FRAGMENT={shlex.quote(fragment and os.path.abspath(fragment))} "
    if is_copy(root):
        env += f"MUSE_BUILD_ROOT={shlex.quote(builds_of(root))} "   # where its build is
    return f"{env}{shlex.quote(rel(os.path.join(root, 'tools', 'muse', 'board.sh')))} flash {key} {port or 'PORT'}"


def flash(key, port, root=ROOT):
    say(f"Flashing {port}")
    ok, out = board_sh("flash", key, port, root=root)
    if ok and token_line(out):
        say("  " + token_line(out))
    if not ok and TOKEN_REFUSED in out:
        raise Stop(out + f"\n\nNot flashed. Run this again with --board {key} to build with the SDK token fragment "
                   "you have now.")
    if not ok:
        raise Stop(out + "\n\nFlashing failed. Close anything else using the port, or hold BOOT, tap RESET, "
                   f"release BOOT, and run: {flash_command(key, port, root)}")


# ---- Your avatar's files ----
#
# A file changes by writing a new one beside it and renaming it into place, so a
# crash leaves the old file or the new one, never part of either. The rename gives
# it a fresh time, so a build never mistakes it for the one it replaced.

def sync_dir(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def write_atomic(path, text):
    d = os.path.dirname(path)
    os.makedirs(d, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=d, prefix="." + os.path.basename(path) + ".", suffix=TMP_SUFFIX)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        with contextlib.suppress(OSError):
            os.unlink(tmp)
        raise
    sync_dir(d)


def recover_previous():
    """Finishes a committed slot swap, or drops its staging file if the avatar never changed.

    The outgoing avatar stays in .prev.next until the new current file is durable;
    .prev is untouched until then, since it may be the file being restored.
    """
    pending = AVATAR_SRC + ".prev.next"
    default = AVATAR_SRC + ".prev-default"
    pending_default = default + ".next"
    if os.path.exists(pending):
        if os.path.exists(AVATAR_SRC) and sha256(AVATAR_SRC) == sha256(pending):
            os.remove(pending)  # the outgoing file is still current: no swap committed
        else:
            if os.path.exists(default):
                os.remove(default)
                sync_dir(AVATAR_DIR)
            os.replace(pending, AVATAR_SRC + ".prev")
        sync_dir(AVATAR_DIR)
    if os.path.exists(pending_default):
        if os.path.exists(AVATAR_SRC):
            # A new custom avatar replaced the default. An older .prev isn't
            # the previous selection; the durable marker takes its place.
            if os.path.exists(AVATAR_SRC + ".prev"):
                os.remove(AVATAR_SRC + ".prev")
                sync_dir(AVATAR_DIR)
            os.replace(pending_default, default)
        else:
            os.remove(pending_default)  # still the default: no swap committed
        sync_dir(AVATAR_DIR)


def recover():
    """Clears what an interrupted run left half written. Your avatar files are whole either way."""
    work = avatar_builds()
    for name in os.listdir(work) if os.path.isdir(work) else ():
        if name.startswith(".work-") and name.endswith(TMP_SUFFIX):
            shutil.rmtree(os.path.join(work, name), ignore_errors=True)   # a run's candidate trees
    if not os.path.isdir(AVATAR_DIR):
        return
    for d in sorted(glob.glob(os.path.join(AVATAR_DIR, "firmware-*"))):   # this tool kept builds here before
        if (kept_record(d) or {}).get("board") != os.path.basename(d)[len("firmware-"):]:
            continue   # not one of its kept builds: leave it
        shutil.rmtree(d, ignore_errors=True)
        if not os.path.exists(d):
            say(f"  removed {rel(d)}: a build kept in the tree holds your SDK token")
    recover_previous()
    for name in os.listdir(AVATAR_DIR):
        if name.startswith(".") and name.endswith(TMP_SUFFIX):
            path = os.path.join(AVATAR_DIR, name)
            if os.path.isdir(path):
                shutil.rmtree(path, ignore_errors=True)   # a candidate's GIFs
            else:
                os.unlink(path)


@contextlib.contextmanager
def lock(read_only=False):
    """One avatar.py at a time works on components/muse/avatar/ (a lock the system drops if it dies),
    clearing what a run before it left half done. read_only (--status) waits for no run beside it
    either, but shares the lock with other readers and changes nothing: no recovery, no lock file."""
    path, fd = os.path.join(AVATAR_DIR, LOCK), None
    if read_only:
        with contextlib.suppress(FileNotFoundError):   # none: no run was ever here
            fd = os.open(path, os.O_RDONLY)
    else:
        os.makedirs(AVATAR_DIR, exist_ok=True)
        fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o644)
    try:
        if fd is not None:
            try:
                fcntl.flock(fd, (fcntl.LOCK_SH if read_only else fcntl.LOCK_EX) | fcntl.LOCK_NB)
            except BlockingIOError:
                raise Stop(f"Another avatar.py is working on {rel(AVATAR_DIR)}. Let it finish, then run this "
                           "again.", 2) from None
        if not read_only:
            recover()
        yield
    finally:
        if fd is not None:
            os.close(fd)


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def image_path(key, root):
    """The app image board.sh flashes from the build of `key` in the tree at `root`, if built."""
    b = os.path.join(builds_of(root), build_dir(key, root))
    try:
        with open(os.path.join(b, "project_description.json"), encoding="utf-8") as f:
            path = os.path.join(b, json.load(f)["app_bin"])
    except (OSError, ValueError, KeyError):
        return None
    return path if os.path.isfile(path) else None


def renderer(custom, default):
    """Which avatar a build with yours at `custom` and the default at `default` draws, and its sha256:
    {"renderer": "custom" or "default", "renderer_sha256": ...}."""
    if os.path.exists(custom):
        return {"renderer": "custom", "renderer_sha256": sha256(custom)}
    return {"renderer": "default", "renderer_sha256": sha256(default) if os.path.exists(default) else None}


def current():
    """The avatar the next build here draws."""
    return renderer(AVATAR_SRC, DEFAULT_SRC)


def built_with(root):
    """The avatar the tree at `root` builds."""
    return renderer(os.path.join(root, "components", "muse", "avatar", "muse_pixel.c"),
                    os.path.join(root, "avatar", "muse_pixel.c"))


def kept_dir(key):
    """Where the firmware checked with your avatar stays until it's flashed: a copy (copy_root) and
    its build, with VERIFIED."""
    return os.path.join(avatar_builds(), f"firmware-{key}")


def checked_build(root, key, meant):
    """The hashes of the avatar `meant` ({"renderer", "renderer_sha256"}, as checked) and of the app
    image built with it in `root`, or None if that build has another avatar or made no image."""
    built = built_with(root)
    image = image_path(key, root)
    if image is None or built != meant:
        return None
    return {"board": key, **built, "image_sha256": sha256(image)}


def kept_record(dest):
    try:
        with open(os.path.join(dest, "VERIFIED"), encoding="utf-8") as f:
            return dict(line.split(" ", 1) for line in f.read().splitlines() if " " in line)
    except OSError:
        return None


def drop_kept():
    """Removes kept builds of an avatar other than the one you have now (they'd flash that one), and
    ones kept as their copy alone, which board.sh no longer builds in."""
    now = current()
    for d in sorted(glob.glob(os.path.join(avatar_builds(), "firmware-*"))):
        rec = kept_record(d) or {}
        if {k: rec.get(k) for k in now} != now:
            shutil.rmtree(d, ignore_errors=True)
            say(f"  removed {rel(d)}: it was built with the avatar before")
        elif not os.path.isdir(copy_root(d)):
            shutil.rmtree(d, ignore_errors=True)
            say(f"  removed {rel(d)}: it was kept the old way, which isn't flashed")


def keep_build(root, record):
    """Keeps the checked build of your avatar, now promoted (the copy `root` and its build), as
    kept_dir(board), with its hashes in VERIFIED there, in place of an older one. Other boards'
    builds of an older avatar go."""
    dest = kept_dir(record["board"])
    shutil.rmtree(dest, ignore_errors=True)
    drop_kept()
    os.replace(copy_base(root), dest)   # same filesystem: the work was in avatar_builds() too
    write_atomic(os.path.join(dest, "VERIFIED"), "".join(f"{k} {v}\n" for k, v in record.items()))
    return dest


def verify_kept(key):
    """Checks, just before flashing, that the kept build of `key` is still the one checked with
    the avatar you have: same renderer, same app image. Returns its directory."""
    dest = kept_dir(key)
    record = kept_record(dest)
    if record is None:
        raise Stop(f"There's no checked build in {rel(dest)}. Run this again with --board {key}.")
    if not os.path.isdir(copy_root(dest)):
        raise Stop(f"The build in {rel(dest)} was kept the old way, which isn't flashed. Run this again with "
                   f"--board {key}.")
    image = image_path(key, copy_root(dest))
    now = {"board": key, **current(), "image_sha256": sha256(image) if image else None}
    if record != now or {**built_with(copy_root(dest)), "board": key, "image_sha256": now["image_sha256"]} != now:
        raise Stop(f"The build in {rel(dest)} isn't the one checked with your avatar any more, so it "
                   f"isn't flashed. Run this again with --board {key}.")
    return dest


def new_work():
    """A scratch directory in avatar_builds() (private), cleared by recover() if a run dies."""
    work = avatar_builds()   # refuses one in the checkout before making anything
    os.makedirs(build_root(), mode=0o700, exist_ok=True)
    os.chmod(build_root(), 0o700)   # as board.sh does
    os.makedirs(work, mode=0o700, exist_ok=True)
    return tempfile.mkdtemp(dir=work, prefix=".work-", suffix=TMP_SUFFIX)


def save_reply(reply):
    write_atomic(LAST_REPLY, reply)


def lf(text):
    """`text` with the line endings reading it as text gives."""
    return text.replace("\r\n", "\n").replace("\r", "\n")


def promote(code, gifs_dir):
    """Makes the checked `code` your avatar (None: the default one), keeping the one it replaces
    as muse_pixel.c.prev."""
    if os.path.exists(AVATAR_SRC):
        with open(AVATAR_SRC, encoding="utf-8", newline="") as f:
            old = f.read()   # as it is on disk: recover_previous() compares the staged copy's bytes with it
        if code is None or lf(old) != lf(code):  # replacing a file with itself keeps the previous selection
            write_atomic(AVATAR_SRC + ".prev.next", old)
    elif code is not None:
        write_atomic(AVATAR_SRC + ".prev-default.next", "")
    if code is None:
        if os.path.exists(AVATAR_SRC):
            os.remove(AVATAR_SRC)
            sync_dir(AVATAR_DIR)
    else:
        write_atomic(AVATAR_SRC, code)
    recover_previous()
    if gifs_dir and os.path.isdir(gifs_dir):
        gifs = os.path.join(AVATAR_DIR, "gifs")
        shutil.rmtree(gifs, ignore_errors=True)
        os.replace(gifs_dir, gifs)


Made = collections.namedtuple("Made", "gifs root")   # root: the kept build (kept_dir) with it, or None


def install(code, key, work):
    """Checks `code` (None: the default avatar) here, and with `key` builds the firmware with it in a
    copy of this tree under `work`; only if it all passes does it become your avatar.
    Returns (Made, None), or (None, the errors in the avatar). A failure elsewhere stops."""
    round_dir = tempfile.mkdtemp(prefix="round-", dir=work)
    src = None
    if code is not None:
        src = os.path.join(round_dir, "muse_pixel.c")
        with open(src, "w", encoding="utf-8") as f:
            f.write(code)
        meant = {"renderer": "custom", "renderer_sha256": sha256(src)}   # a copy only this run writes
    else:
        # The default is a file in the tree anyone can edit, and this doesn't lock it: what's checked is
        # its hash now, which the build and the switch to it must still have (else it stops).
        meant = {"renderer": "default", "renderer_sha256": sha256(DEFAULT_SRC)}
    gifs_dir = os.path.join(AVATAR_DIR, f".gifs-{os.path.basename(round_dir)}{TMP_SUFFIX}")
    try:
        errors, gifs = host_check(src or DEFAULT_SRC, gifs_dir)
        root = record = None
        if not errors and key:
            ok, out, root = build_candidate(src, key, round_dir)
            if not ok:
                log = keep_build_log(key, root)
                errors = build_errors(key, root) if src else None
                if not errors:
                    raise Stop(out + "\n\nThe firmware build failed, but not in the avatar."
                               + (f" See {rel(log)}." if log else "") + " Your avatar is as it was.")
            else:
                record = checked_build(root, key, meant)
                if record is None:
                    raise Stop("The firmware built, but there's no app image of it with this avatar "
                               "to flash, so it isn't used. Your avatar is as it was.")
        if errors:
            shutil.rmtree(gifs_dir, ignore_errors=True)
            shutil.rmtree(round_dir, ignore_errors=True)
            return None, errors
        if code is None and sha256(DEFAULT_SRC) != meant["renderer_sha256"]:
            shutil.rmtree(gifs_dir, ignore_errors=True)
            raise Stop(f"{rel(DEFAULT_SRC)} changed while it was being checked, so your avatar is as it was. "
                       "Run this again.")
        had = os.path.exists(AVATAR_SRC)
        older = code is not None and not had and os.path.exists(AVATAR_SRC + ".prev")
        promote(code, gifs_dir)
        if code is None and not had:
            say("You have no avatar of your own: builds use the default one.")
        elif code is None:
            say(f"Removed {rel(AVATAR_SRC)}: builds use the default avatar (yours is "
                f"{rel(AVATAR_SRC + '.prev')})")
        elif older:
            # One previous slot: it now holds the default, so the older avatar of yours goes.
            say(f"Saved {rel(AVATAR_SRC)} (the one before is the default avatar; your older avatar, "
                f"{rel(AVATAR_SRC + '.prev')}, was removed)")
        else:
            say(f"Saved {rel(AVATAR_SRC)}" + (f" (the one before is {rel(AVATAR_SRC + '.prev')})"
                                              if os.path.exists(AVATAR_SRC + ".prev") else ""))
        gifs = [(os.path.join(AVATAR_DIR, "gifs", os.path.basename(p)), n) for p, n in gifs or []]
        if record is None:
            drop_kept()
            return Made(gifs, None), None
        return Made(gifs, keep_build(root, record)), None
    finally:
        shutil.rmtree(gifs_dir, ignore_errors=True)


def make_avatar(board, key, reply, work=None):
    """Checks the avatar in `reply` (and builds the firmware for `key`'s board with it, in a copy
    of this tree under `work`, if given), sending errors back to Muse through `board`, if any.
    Only once it passes does it become your avatar. Returns Made(GIF previews, built tree)."""
    own = work is None
    work = work or new_work()
    try:
        for attempt in range(FIX_ROUNDS + 1):
            save_reply(reply)
            if reply.strip().startswith("NO AVATAR"):
                raise Stop("Muse couldn't find your avatar: " + reply.strip()[len("NO AVATAR"):].lstrip(": ") +
                           "\nSet one in Muse, then run this again.")
            code = extract_c(reply)
            if code is None:
                raise Stop(f"Muse's reply has no muse_pixel.c in it. It's saved in {rel(LAST_REPLY)}.")
            say(f"Checking the muse_pixel.c Muse sent ({len(code.encode())} bytes)")
            if attempt == 0 and description(code):
                say(f"  Muse drew: {description(code)[:300]}")
            made, errors = install(code, key, work)
            if made:
                return made
            if board is None or attempt == FIX_ROUNDS:
                raise Stop(errors + "\n\nThe muse_pixel.c Muse sent doesn't build or run, so your avatar is as it "
                           f"was. Muse's reply is in {rel(LAST_REPLY)}.")
            say("It doesn't work yet; sending the errors back to Muse")
            reply = ask(board, "That muse_pixel.c doesn't work:\n\n```\n" + errors + "\n```\n\nFix it and send "
                        "the whole file again, the same way: one ```c block and nothing after it.", "fix")
    finally:
        if own:
            shutil.rmtree(work, ignore_errors=True)


def restore(which, key, work):
    """Goes back to your previous avatar (muse_pixel.c.prev, checked like a new one; the one you
    have becomes the previous) or to the default one. Returns Made."""
    if which == "previous" and os.path.exists(AVATAR_SRC + ".prev-default"):
        code = None
        say("Going back to your previous avatar, the default one")
    elif which == "previous":
        if not os.path.exists(AVATAR_SRC + ".prev"):
            raise Stop(f"There's no previous avatar ({rel(AVATAR_SRC + '.prev')}) to go back to.")
        with open(AVATAR_SRC + ".prev", encoding="utf-8") as f:
            code = f.read()
        say(f"Checking your previous avatar ({len(code.encode())} bytes)")
    else:
        code = None
        say("Going back to the default avatar")
    made, errors = install(code, key, work)
    if errors:
        raise Stop(errors + f"\n\nThe {which} avatar doesn't build or run here, so your avatar is as it was.")
    return made


def record_flash(key, port, record):
    """Adds what was just flashed to FLASHED: a record of what this tool wrote, not of the board."""
    path, old = os.path.join(AVATAR_DIR, FLASHED), ""
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            old = f.read()
    when = time.strftime("%Y-%m-%dT%H:%M:%S%z")
    write_atomic(path, old + f"{when} board={key} port={port} renderer={record['renderer']} "
                               f"renderer_sha256={record['renderer_sha256']} "
                               f"image_sha256={record['image_sha256']}\n")


def last_flashes():
    """The last FLASHED record of each board, as dicts."""
    last = {}
    try:
        with open(os.path.join(AVATAR_DIR, FLASHED), encoding="utf-8") as f:
            for line in f:
                when, *fields = line.split()
                rec = dict(x.split("=", 1) for x in fields if "=" in x)
                rec["when"] = when
                last[rec.get("board")] = rec
    except OSError:
        pass
    return last


def short(sha):
    return (sha or "?")[:12]


def described(rec):
    return f"{'your avatar' if rec.get('renderer') == 'custom' else 'the default avatar'} " \
           f"(sha256 {short(rec.get('renderer_sha256'))})"


def status():
    """Says, from this computer alone, which avatar the next build uses, and what this tool flashed.
    It only reads: a swap a run left half done, and builds kept the old way, it names."""
    now = current()
    say("On this computer (what the next firmware build uses):")
    src = AVATAR_SRC if now["renderer"] == "custom" else DEFAULT_SRC
    with open(src, encoding="utf-8") as f:
        what = description(f.read())
    say(f"  {described(now)}, {rel(src)}" + (f": {what[:120]}" if what else ""))
    prev = AVATAR_SRC + ".prev"
    say("  previous: the default avatar" if os.path.exists(AVATAR_SRC + ".prev-default") else
        f"  previous: {rel(prev)} (sha256 {short(sha256(prev))})" if os.path.exists(prev) else "  no previous avatar")
    if any(os.path.exists(AVATAR_SRC + p) for p in (".prev.next", ".prev-default.next")):
        say("  a run that stopped left the switch to the previous avatar unfinished: the next run finishes it, "
            "and the previous avatar may then be another")
    for d in sorted(glob.glob(os.path.join(avatar_builds(), "firmware-*"))):
        key = os.path.basename(d)[len("firmware-"):]
        if not os.path.isdir(copy_root(d)):
            say(f"  build for {key} in {rel(d)} was kept the old way; it won't be flashed (keeping a new build "
                "removes it)")
            continue
        try:
            verify_kept(key)
            say(f"  retained checked build for {key}: {rel(d)} (has the avatar here)")
        except Stop:
            say(f"  build for {key} in {rel(d)} doesn't match the avatar here any more; it won't be flashed")
    for d in sorted(glob.glob(os.path.join(AVATAR_DIR, "firmware-*"))):
        if (kept_record(d) or {}).get("board") == os.path.basename(d)[len("firmware-"):]:
            say(f"  {rel(d)}: a build this tool kept in the tree before, which holds your SDK token; "
                "its next run (without --status) removes it")
    last = last_flashes()
    say("Last flashed by this tool (what it wrote, not what the board runs now):")
    if not last:
        say("  nothing yet")
    for key, rec in sorted(last.items(), key=lambda kv: str(kv[0])):
        same = {k: rec.get(k) for k in now} == now
        say(f"  {key} on {rec.get('port')} at {rec['when']}: {described(rec)}, image {short(rec.get('image_sha256'))}"
            + (" (the avatar here now)" if same else " (not the avatar here now)"))
    say("The board doesn't report which image it runs, so this can't tell what the board plugged in shows: "
        "it may have been flashed since, by another tool or computer.")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", help="the board's serial port (found by itself when there's one board)")
    ap.add_argument("--board", choices=sorted({a for b in BOARDS.values() for a in family(b)} | BOARD_ALIASES.keys()),
                    help="the board, if it doesn't answer yet: flashes s3, s3-18, aipi, box3, sticks3, stopwatch, cores3, core2, rorolee or watcher firmware with serial "
                         "chat first, or with --reply or --restore, the firmware to build; for a board that "
                         "answers, which of its firmware profiles it runs (s3-gadget or s3-video), when that "
                         "can't be told")
    ap.add_argument("--edit", metavar="CHANGE", help="ask Muse to change the avatar you have, not redraw it")
    ap.add_argument("--reply", metavar="FILE", help="use this reply from Muse instead of asking through the board")
    ap.add_argument("--no-flash", action="store_true", help="stop after building the firmware, and keep the build to flash")
    ap.add_argument("--status", action="store_true",
                    help="say which avatar the next build uses and what this tool last flashed (needs no board)")
    ap.add_argument("--restore", choices=("previous", "default"),
                    help="go back to your previous avatar or to the default one, checked, built and flashed like a new one")
    args = ap.parse_args()
    args.board = BOARD_ALIASES.get(args.board, args.board)
    if sum(map(bool, (args.status, args.restore, args.reply, args.edit))) > 1:
        raise Stop("Use one of --status, --restore, --reply and --edit at a time.", 2)
    with lock(read_only=args.status):   # status reads, and --edit checks, what a run beside it could be changing
        if args.status:
            status()
            return
        if args.edit and not os.path.exists(AVATAR_SRC):
            raise Stop(f"You have no avatar to change yet ({rel(AVATAR_SRC)}). Run this without --edit first.", 2)
        run(args)


def run(args):
    if profile_on("MUSE_POWER_TEST"):
        raise Stop("MUSE_POWER_TEST builds the power diagnostic, which never starts the avatar. "
                   "Unset it and run this again.", 2)
    need_sanitizers()   # before asking Muse: no avatar passes here without them
    board, key, port, st = None, args.board, args.port, None
    work = new_work()
    try:
        local = args.reply or args.restore   # the avatar comes from this computer, not from Muse
        if not (local and args.no_flash):
            port = port or chat.pick_port()
            say(f"Board on {port}")
            try:
                board, st = open_board(port)
            except Stop:
                if local and args.board:
                    st = None   # it gets flashed anyway; it needn't answer
                elif args.board in CHAT_BOARDS and not args.no_flash:   # its Wi-Fi profile, which chats
                    check_options(args.board)
                    check_config(args.board)
                    ok, out = build(args.board)
                    if not ok:
                        raise Stop(out + "\n\nThe firmware doesn't build.")
                    flash(args.board, port)
                    time.sleep(6)
                    board, st = open_board(port)
                else:
                    raise
            if st:
                say("  " + summary(st))
                key = running_board(st, args.board)
                if not local:
                    check_board(st)
        if key:
            check_options(key)
            check_config(key)

        if args.restore:
            made = restore(args.restore, key, work)
        elif args.reply:
            with open(args.reply, encoding="utf-8") as f:
                made = make_avatar(None, key, f.read(), work)
        else:
            say("Asking your Muse for your avatar (this takes a few minutes)")
            made = make_avatar(board, key, ask(board, request(args.edit), "reply"), work)
        for path, n in made.gifs:
            say(f"  preview: {rel(path)} ({n} frames)")
        if not key:
            say("Built and checked here. Pass --board to build the firmware too.")
            return
        if args.no_flash:
            say(f"Firmware built and checked, kept in {rel(made.root)}. Flash it with: "
                f"{flash_command(key, port, copy_root(made.root))}\n(Running this again replaces it; "
                f"rm -r {shlex.quote(rel(made.root))} removes it.)")
            return
        if board:
            board.close()
            board = None
        kept = verify_kept(key)
        record = kept_record(kept)
        flash(key, port, copy_root(kept))   # a failure keeps it, and says how to flash it
        record_flash(key, port, record)
        shutil.rmtree(kept, ignore_errors=True)
        say(f"Flashed {port} with the build checked with your avatar (image sha256 "
            f"{short(record['image_sha256'])}).")
        time.sleep(6)
        try:
            with chat.Board(port) as b:
                st = b.status(timeout=5)
        except chat.BoardError:
            st = None
        # Its answer says it booted, not which image it runs: look at the screen for the avatar.
        say(f"The board answered after booting ({summary(st)})." if st else
            "The board hasn't answered since; it may still be booting.")
    finally:
        if board:
            board.close()
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    try:
        main()
    except chat.BoardError as e:
        say(str(e))
        sys.exit(2)
    except Stop as e:
        say(str(e))
        sys.exit(e.code)
    except KeyboardInterrupt:
        sys.exit(130)
