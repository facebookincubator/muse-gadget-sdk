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

"""How tools/muse/avatar.py installs a renderer Muse sends: a candidate that
doesn't build or run, or a reply cut off on the way, must leave the avatar you
have (and the one before it) as they were. Runs the real host checks on small
test renderers (flat squares, not anyone's avatar), with a fake board."""

import argparse
import fnmatch
import hashlib
import itertools
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools" / "muse"))

import avatar  # noqa: E402
import chat  # noqa: E402


class CheckedOnce:
    """avatar's subprocess module in these tests, except that a renderer's host check isn't repeated: its two builds
    (plain and under the sanitizers) and its run through every animation, about 2,100 frames, which takes seconds
    under ASan. The tests check a handful of renderers over and over, and the same code gives the same answer, so
    each distinct renderer is built and run once, for real; a later check of it gets those results, with their
    messages naming that check's files.

    What a key assumes: a build's result depends only on its command (less the source and output names), its
    working directory, the bytes of its .c sources and its other arguments to run, so a header a check changes
    without changing a .c file isn't seen (avatar.host_check builds in esp32/ against the tree's own headers, which
    no test changes); a run's result depends only on the build it runs and its arguments. A test that needs a
    fresh build or run must use another renderer, or bypass the cache (avatar.subprocess = subprocess)."""

    def __init__(self):
        self.seen = {}   # key -> (the result, the files it named)
        self.exes = {}   # a build's output -> (its key, its sources)

    def __getattr__(self, name):
        return getattr(subprocess, name)

    def run(self, cmd, *args, **kwargs):
        if "-o" in cmd:   # a build of a renderer
            cwd = Path(kwargs.get("cwd") or ".")
            exe = cmd[cmd.index("-o") + 1]
            srcs = [c for c in cmd if c.endswith(".c")]
            digest = hashlib.sha256(b"".join((cwd / c).read_bytes() + b"\0" for c in srcs)).hexdigest()
            how = tuple(sorted((k, repr(v)) for k, v in kwargs.items() if k != "cwd"))
            key = ("build", str(cwd.resolve()), tuple(c for c in cmd if c not in srcs and c != exe), digest, how)
            self.exes[exe] = (key, srcs)
            names = srcs + [exe]
        else:             # a build's run through the animations
            built = self.exes.get(cmd[0]) if cmd else None
            if built is None:
                return subprocess.run(cmd, *args, **kwargs)
            how = tuple(sorted((k, repr(v)) for k, v in kwargs.items()))
            key, srcs = ("run",) + built[0][1:] + (how,), built[1]
            names = srcs + [cmd[0]]
        if key not in self.seen:
            self.seen[key] = (subprocess.run(cmd, *args, **kwargs), names)
        p, was = self.seen[key]
        out, err = p.stdout, p.stderr
        for old, new in zip(was, names):   # its messages name this check's files
            for a, b in {(old, new), (os.path.realpath(old), os.path.realpath(new))}:
                out = out.replace(a, b) if isinstance(out, str) else out
                err = err.replace(a, b) if isinstance(err, str) else err
        return subprocess.CompletedProcess(cmd, p.returncode, out, err)


REAL_RENDER = avatar.make_gifs.render
PREVIEWS = {}   # renderer -> its previews: (name, bytes, frames)


def render_once(src, out):
    """make_gifs.render, made once per renderer (with Pillow it builds and runs the animations again)."""
    key = Path(src).read_bytes()
    if key not in PREVIEWS:
        with tempfile.TemporaryDirectory() as d:
            PREVIEWS[key] = [(os.path.basename(p), Path(p).read_bytes(), n) for p, n in REAL_RENDER(src, d)]
    os.makedirs(out, exist_ok=True)
    made = []
    for name, data, n in PREVIEWS[key]:
        Path(out, name).write_bytes(data)
        made.append((os.path.join(out, name), n))
    return made


SANITIZERS_CHECK, NEED_SANITIZERS = avatar.sanitizers_missing, avatar.need_sanitizers
SANITIZERS_MISSING = SANITIZERS_CHECK()   # this computer's answer, before the tests patch anything


def skip_without_sanitizers():
    """avatar.py checks no renderer where AddressSanitizer and UBSan can't run (WithoutSanitizers tests that
    everywhere): there, a test that gets as far as a renderer's check skips."""
    raise unittest.SkipTest("no AddressSanitizer and UBSan here, so avatar.py checks no renderer: "
                            + SANITIZERS_MISSING)


def setUpModule():
    builds = tempfile.mkdtemp(prefix="avatar-builds-")   # avatar.build_root(): never your own builds
    unittest.addModuleCleanup(shutil.rmtree, builds, ignore_errors=True)
    root = mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": builds})
    root.start()
    unittest.addModuleCleanup(root.stop)
    if SANITIZERS_MISSING:
        patcher = mock.patch.object(avatar, "need_sanitizers", skip_without_sanitizers)
        patcher.start()
        unittest.addModuleCleanup(patcher.stop)
    for target, name, value in ((avatar, "subprocess", CheckedOnce()), (avatar.make_gifs, "render", render_once)):
        patcher = mock.patch.object(target, name, value)
        patcher.start()
        unittest.addModuleCleanup(patcher.stop)
    env = mock.patch.dict(os.environ)   # a build option left set in your shell doesn't reach the tests
    env.start()
    unittest.addModuleCleanup(env.stop)
    for var, _ in avatar.PROFILE_ENV:
        os.environ.pop(var, None)


def renderer(colour, body=""):
    """A complete renderer drawing a flat square in `colour`; `body` goes into render()."""
    return f"""// Copyright (c) Meta Platforms, Inc. and affiliates.
/* Test renderer: a flat square, colour {colour:06x}. */
#include <stdint.h>
#include <string.h>
#include "muse_pixel.h"

static uint8_t s_px[MUSE_PX_H][MUSE_PX_W];
static int s_size = MUSE_PX_W;

uint32_t muse_pixel_accent(muse_mode_t mode)
{{
    (void)mode;
    return 0x{colour:06x};
}}

void muse_pixel_set_size(int px)
{{
    s_size = px > 0 ? px : MUSE_PX_W;
}}

void muse_pixel_render(const muse_pose_t *pose)
{{
    int r = 8 + (int)pose->mode * 2;
    memset(s_px, 0, sizeof(s_px));
    for (int y = 32 - r; y < 32 + r; y++) {{
        for (int x = 32 - r; x < 32 + r; x++) {{
            s_px[y][x] = 1;
        }}
    }}
{body}}}

void muse_pixel_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1)
{{
    uint16_t c = (uint16_t)(((0x{colour:06x} >> 19) & 31) << 11 | ((0x{colour:06x} >> 10) & 63) << 5 | ((0x{colour:06x} >> 3) & 31));
    for (int y = y0; y <= y1; y++, dst += stride_px) {{
        for (int x = x0; x <= x1; x++) {{
            dst[x - x0] = s_px[y * MUSE_PX_H / s_size][x * MUSE_PX_W / s_size] ? c : 0;
        }}
    }}
}}
"""


GOOD_A = renderer(0x3366CC)
GOOD_B = renderer(0xCC6633)
GOOD_PREV = renderer(0x66CC33)
NO_BUILD = renderer(0x11AA11).replace("memset(s_px, 0, sizeof(s_px));", "memset(s_px, 0, sizeof(s_px))")
OUT_OF_BOUNDS = renderer(0xAA1111, "    s_px[MUSE_PX_H][MUSE_PX_W + 100] = 2;\n")


def fenced(code):
    return f"Here I am:\n\n```c\n{code}```\n"


def chat_reply(text, complete=True, lost=0):
    r = chat.Reply()
    r.feed({"type": "text", "msg": 0, "text": text})
    r.feed({"type": "message_done", "msg": 0, "bytes": len(text.encode("utf-8"))})
    r.complete = complete
    r.lost = lost
    return r


class FakeBoard:
    """Answers each typed turn with the next scripted Reply."""

    def __init__(self, *replies):
        self.replies = list(replies)
        self.sent = []

    def chat(self, text, progress=None):
        self.sent.append(text)
        return self.replies.pop(0)

    def cancel(self):
        pass


class Installing(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.dir = os.path.join(self.tmp, "avatar")
        os.makedirs(self.dir)
        self.active = os.path.join(self.dir, "muse_pixel.c")
        for name, value in (("AVATAR_DIR", self.dir), ("AVATAR_SRC", self.active),
                            ("LAST_REPLY", os.path.join(self.dir, "last_reply.md")),
                            ("LAST_BUILD_LOG", os.path.join(self.dir, "last_build.log")),
                            ("DEFAULT_SRC", os.path.join(self.tmp, "default_muse_pixel.c"))):
            patcher = mock.patch.object(avatar, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        quiet = mock.patch.object(avatar, "say", lambda msg: None)
        quiet.start()
        self.addCleanup(quiet.stop)
        builds = mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": os.path.join(self.tmp, "builds")})
        builds.start()   # this test's candidates and kept builds (avatar.avatar_builds())
        self.addCleanup(builds.stop)
        Path(self.active).write_text(GOOD_A)
        Path(self.active + ".prev").write_text(GOOD_PREV)
        shutil.copyfile(ROOT / "avatar" / "muse_pixel.c", avatar.DEFAULT_SRC)   # a copy builds with it

    def active_text(self):
        return Path(self.active).read_text() if os.path.exists(self.active) else None

    def assertUntouched(self):
        """Your avatar and the one before it are as they were."""
        self.assertEqual(self.active_text(), GOOD_A)
        self.assertEqual(Path(self.active + ".prev").read_text(), GOOD_PREV)

    def recoverable(self, code):
        """`code` is still on disk in the avatar directory, under any name."""
        for root, _, files in os.walk(self.dir):
            for name in files:
                if Path(root, name).read_text(errors="replace").strip() == code.strip():
                    return True
        return False

    def test_a_good_candidate_replaces_the_avatar_and_keeps_the_last(self):
        avatar.make_avatar(None, None, fenced(GOOD_B))
        self.assertEqual(self.active_text().strip(), GOOD_B.strip())
        self.assertTrue(self.recoverable(GOOD_A))

    def test_a_candidate_that_does_not_build_leaves_the_avatar(self):
        with self.assertRaises(avatar.Stop):
            avatar.make_avatar(None, None, fenced(NO_BUILD))
        self.assertUntouched()

    def test_a_candidate_that_crashes_leaves_the_avatar(self):
        with self.assertRaises(avatar.Stop):
            avatar.make_avatar(None, None, fenced(OUT_OF_BOUNDS))
        self.assertUntouched()

    def test_failed_repair_rounds_keep_the_original(self):
        board = FakeBoard(chat_reply(fenced(NO_BUILD)), chat_reply(fenced(OUT_OF_BOUNDS)))
        with self.assertRaises(avatar.Stop):
            avatar.make_avatar(board, None, fenced(NO_BUILD))
        self.assertEqual(len(board.sent), 2)                 # both repair rounds were asked for
        self.assertUntouched()

    def test_a_cut_off_reply_is_not_installed(self):
        board = FakeBoard(chat_reply(fenced(GOOD_B), complete=False))
        with self.assertRaises(avatar.Stop):
            avatar.make_avatar(board, None, avatar.ask(board, "draw yourself", "reply"))
        self.assertUntouched()

    def test_a_reply_with_lost_lines_is_not_installed(self):
        board = FakeBoard(chat_reply(fenced(GOOD_B), lost=2))
        with self.assertRaises(avatar.Stop):
            avatar.make_avatar(board, None, avatar.ask(board, "draw yourself", "reply"))
        self.assertUntouched()

    def test_errors_name_your_avatar_not_the_scratch_copy(self):
        board = FakeBoard(chat_reply(fenced(NO_BUILD)), chat_reply(fenced(NO_BUILD)))
        with self.assertRaises(avatar.Stop) as stop:
            avatar.make_avatar(board, None, fenced(NO_BUILD))
        for told in board.sent + [str(stop.exception)]:
            self.assertIn("components/muse/avatar/muse_pixel.c:", told)
            self.assertNotIn(".work-", told)

    def test_a_reply_that_does_not_add_up_is_not_installed(self):
        r = chat_reply(fenced(GOOD_B))
        r.sizes[0] += 1   # the board counted a byte more than arrived, with no line missing
        with self.assertRaises(avatar.Stop) as stop:
            avatar.ask(FakeBoard(r), "draw yourself", "reply")
        self.assertIn("don't add up", str(stop.exception))
        self.assertNotIn("0 console line", str(stop.exception))
        self.assertUntouched()

    def test_the_same_avatar_again_keeps_the_one_before(self):
        avatar.make_avatar(None, None, fenced(GOOD_B))
        avatar.make_avatar(None, None, fenced(GOOD_B))
        self.assertEqual(self.active_text().strip(), GOOD_B.strip())
        self.assertEqual(Path(self.active + ".prev").read_text(), GOOD_A)

    def test_a_cut_off_reply_is_kept_for_you_to_look_at(self):
        board = FakeBoard(chat_reply(fenced(GOOD_B), complete=False))
        with self.assertRaises(avatar.Stop):
            avatar.ask(board, "draw yourself", "reply")
        self.assertIn("colour cc6633", Path(self.dir, "last_reply.md").read_text())

    def test_the_new_avatar_is_a_new_file(self):
        old = time.time() - 3600
        os.utime(self.active, (old, old))
        avatar.make_avatar(None, None, fenced(GOOD_B))
        self.assertGreater(os.stat(self.active).st_mtime, old + 60)   # a build can't take it for the old one

    def test_nothing_half_written_is_left(self):
        avatar.make_avatar(None, None, fenced(GOOD_B))
        with self.assertRaises(avatar.Stop):
            avatar.make_avatar(None, None, fenced(NO_BUILD))
        self.assertEqual([n for n in os.listdir(self.dir) if n.endswith(avatar.TMP_SUFFIX)], [])


class WithoutSanitizers(unittest.TestCase):
    """Where AddressSanitizer and UBSan can't run, out-of-bounds writes can't be looked for: no renderer is taken,
    nothing goes to Muse to fix, and the tool says which runtime is missing."""

    MISSING = "libasan_preinit.o is missing or doesn't run here (/usr/bin/ld: cannot find libasan_preinit.o)"

    def setUp(self):
        Installing.setUp(self)
        for name, value in (("sanitizers_missing", lambda: self.MISSING), ("need_sanitizers", NEED_SANITIZERS)):
            patcher = mock.patch.object(avatar, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    assertUntouched = Installing.assertUntouched
    active_text = Installing.active_text

    def test_a_good_renderer_is_not_taken(self):
        board = FakeBoard()
        with self.assertRaises(avatar.Stop) as stop:
            avatar.make_avatar(board, None, fenced(GOOD_B))
        self.assertIn("libasan_preinit.o", str(stop.exception))
        self.assertEqual(board.sent, [])   # not Muse's to fix
        self.assertUntouched()

    def test_it_stops_before_asking_muse(self):
        opened = mock.patch.object(avatar.chat, "pick_port", side_effect=AssertionError("asked the board"))
        with opened, self.assertRaises(avatar.Stop) as stop:
            avatar.run(argparse.Namespace(port=None, board=None, edit=None, reply=None, restore=None, no_flash=False))
        self.assertIn("libasan_preinit.o", str(stop.exception))

    def test_a_silent_compiler_failure_is_an_error(self):
        def run(cmd, *args, **kwargs):
            return subprocess.CompletedProcess(cmd, 1, "", "")
        with mock.patch.object(avatar, "subprocess", mock.Mock(run=run)):
            errors, _ = avatar.host_check(avatar.DEFAULT_SRC)
        self.assertIn("status 1", errors)

    def test_the_check_names_the_missing_runtime(self):
        def run(cmd, *args, **kwargs):   # a linker without the runtime, as GCC's without libasan says it
            return subprocess.CompletedProcess(cmd, 1, "", "/usr/bin/ld: cannot find libasan_preinit.o: No such "
                                                           "file or directory\ncollect2: error: ld returned 1\n")
        with mock.patch.object(avatar, "subprocess", mock.Mock(run=run)):
            missing = SANITIZERS_CHECK.__wrapped__()   # not this computer's answer, kept from the first call
        self.assertIn("libasan_preinit.o", missing)


class FirmwareBuild(unittest.TestCase):
    """With a board, the candidate's firmware builds in a copy of the tree, never in yours."""

    def setUp(self):
        Installing.setUp(self)
        self.calls = []
        self.result = (True, "built")
        self.log = ""
        fake = mock.patch.object(avatar, "board_sh", self.board_sh)
        fake.start()
        self.addCleanup(fake.stop)

    def board_sh(self, *args, root=avatar.ROOT):
        avatar_c = os.path.join(root, "components", "muse", "avatar", "muse_pixel.c")
        built = Path(avatar_c).read_text() if os.path.exists(avatar_c) else None
        self.calls.append((args, root, built))
        if args[0] == "build":
            log = Path(avatar.build_log(args[1], root))   # in the copy's build directory, as board.sh writes it
            log.parent.mkdir(parents=True, exist_ok=True)
            log.write_text(self.log)
            if self.result[0] and self.image:
                b = os.path.join(avatar.builds_of(root), avatar.build_dir(args[1], root))   # beside the copy's checkout
                os.makedirs(b, exist_ok=True)
                Path(b, "project_description.json").write_text(json.dumps({"app_bin": "muse.bin"}))
                Path(b, "muse.bin").write_text("image with " + (built or ""))
            return self.result
        return self.flash_result

    image = True
    flash_result = (True, "flashed")
    active_text = Installing.active_text
    assertUntouched = Installing.assertUntouched

    def test_it_builds_the_candidate_in_a_copy_and_keeps_that(self):
        made = avatar.make_avatar(None, "s3", fenced(GOOD_B))
        (args, root, built), = self.calls
        self.assertEqual(args, ("build", "s3"))
        self.assertNotEqual(root, avatar.ROOT)
        self.assertEqual(made.root, avatar.kept_dir("s3"))
        for tree in (root, made.root):   # they hold your SDK token: never in the tree
            self.assertTrue(avatar.is_copy(tree))
            self.assertNotEqual(os.path.commonpath([avatar.ROOT, tree]), avatar.ROOT)
            self.assertNotEqual(os.path.commonpath([avatar.AVATAR_DIR, tree]), avatar.AVATAR_DIR)
        self.assertEqual(built.strip(), GOOD_B.strip())
        self.assertEqual(self.active_text().strip(), GOOD_B.strip())

    def test_a_firmware_build_error_in_the_avatar_leaves_yours(self):
        self.result = (False, "failed")
        self.log = "components/muse/avatar/muse_pixel.c:12:5: error: oops\n  x\n  ^\n"
        with self.assertRaises(avatar.Stop):
            avatar.make_avatar(None, "s3", fenced(GOOD_B))
        self.assertUntouched()
        self.assertEqual(Path(avatar.LAST_BUILD_LOG).read_text(), self.log)   # the whole log outlives the copy

    def test_a_failed_rounds_tree_goes_at_once(self):
        self.result = (False, "failed")
        self.log = "components/muse/avatar/muse_pixel.c:12:5: error: oops\n  x\n  ^\n"
        board = FakeBoard(chat_reply(fenced(GOOD_B)))
        roots = []
        real = avatar.ask

        def ask(*a):
            roots.append(self.calls[-1][1])   # the first round's tree, built and failed
            self.assertFalse(os.path.exists(roots[-1]))
            self.result = (True, "built")
            return real(*a)
        with mock.patch.object(avatar, "ask", ask):
            avatar.make_avatar(board, "s3", fenced(GOOD_B))
        self.assertEqual(len(roots), 1)

    def test_firmware_build_errors_name_your_avatar_not_the_copy(self):
        root = os.path.join(self.tmp, "work", "esp32")
        os.makedirs(os.path.join(root, "tools", "muse"))
        shutil.copyfile(ROOT / "tools" / "muse" / "board.sh", os.path.join(root, "tools", "muse", "board.sh"))
        log = Path(avatar.build_log("s3", root))
        log.parent.mkdir(parents=True)
        log.write_text(f"{root}/components/muse/avatar/muse_pixel.c:12:5: error: oops\n  x\n  ^\n")
        self.assertEqual(avatar.build_errors("s3", root).splitlines()[0],
                         "components/muse/avatar/muse_pixel.c:12:5: error: oops")

    def test_errors_under_a_linked_path_name_your_avatar(self):
        base = os.path.realpath(self.tmp)
        real = os.path.join(base, "real") + os.path.join(base, "x")   # the plain path is part of the real one
        os.makedirs(real)
        os.symlink(real, os.path.join(base, "x"))
        plain = os.path.join(base, "x", "muse_pixel.c")
        Path(plain).write_text(GOOD_B)
        self.assertEqual(avatar.clip(f"{os.path.realpath(plain)}:1:2: error: e\n{plain}:3:4: note: n", candidate=plain),
                         "components/muse/avatar/muse_pixel.c:1:2: error: e\n"
                         "components/muse/avatar/muse_pixel.c:3:4: note: n")

    def test_a_refused_build_leaves_no_staged_previews(self):
        def render(src, out):   # previews without needing Pillow here
            os.makedirs(out, exist_ok=True)
            Path(out, "idle.gif").write_bytes(b"GIF89a")
            return [(os.path.join(out, "idle.gif"), 1)]
        self.image = False
        with mock.patch.object(avatar.make_gifs, "render", render), self.assertRaises(avatar.Stop):
            avatar.make_avatar(None, "s3", fenced(GOOD_B))
        self.assertEqual([n for n in os.listdir(self.dir) if n.startswith(".gifs-")], [])
        self.assertUntouched()

    def test_a_firmware_build_error_elsewhere_leaves_yours(self):
        self.result = (False, "failed")
        self.log = "main/app.c:1:1: error: unrelated\n"
        with self.assertRaises(avatar.Stop) as stop:
            avatar.make_avatar(None, "s3", fenced(GOOD_B))
        self.assertUntouched()
        # The copy that built is gone; its log stays, yours alone, and the message names it.
        self.assertIn(f"See {avatar.rel(avatar.LAST_BUILD_LOG)}.", str(stop.exception))
        self.assertEqual(Path(avatar.LAST_BUILD_LOG).read_text(), self.log)
        self.assertEqual(os.stat(avatar.LAST_BUILD_LOG).st_mode & 0o777, 0o600)


class SameConfiguration(unittest.TestCase):
    """The candidate's firmware is configured as your build for that board was, or, with no
    build of yours yet, from the defaults as a first build would be."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.root = Path(self.tmp, "esp32")
        (self.root / "tools/muse").mkdir(parents=True)
        shutil.copyfile(ROOT / "tools/muse/board.sh", self.root / "tools/muse/board.sh")
        shutil.copyfile(ROOT / "tools/idf_env.sh", self.root / "tools/idf_env.sh")
        (self.root / "components/muse").mkdir(parents=True)
        for d in avatar.SDK_DIRS:
            Path(self.tmp, d).mkdir()
        self.src = Path(self.tmp, "muse_pixel.c")
        self.src.write_text(GOOD_B)
        self.seen = {}
        for name, value in (("ROOT", str(self.root)), ("AVATAR_DIR", str(self.root / "components/muse/avatar")),
                            ("say", lambda msg: None), ("board_sh", self.board_sh)):
            patcher = mock.patch.object(avatar, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.builds = Path(tempfile.mkdtemp())   # board.sh builds outside the checkout (avatar.build_root)
        self.addCleanup(shutil.rmtree, self.builds)
        env = mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": str(self.builds)})
        env.start()
        self.addCleanup(env.stop)

    def board_sh(self, *args, root=None):
        cfg = Path(avatar.copy_builds(avatar.copy_base(root)), self.expect_dir, "sdkconfig")   # the copy's build root
        self.seen["sdkconfig"] = cfg.read_bytes() if cfg.exists() else None
        return True, "built"

    def mine(self, build_dir, where=None):
        cfg = (where or self.builds) / build_dir / "sdkconfig"
        cfg.parent.mkdir(parents=True)
        cfg.write_bytes(b'CONFIG_GADGET_SDK_TOKEN="test-token-not-real"\nCONFIG_SOME_OPTION=y\n')
        return cfg.read_bytes()

    def test_it_builds_with_your_configuration(self):
        self.expect_dir = "build-muse-waveshare-s3-175c"
        yours = self.mine(self.expect_dir)
        avatar.build_candidate(str(self.src), "s3", os.path.join(self.tmp, "work"))
        self.assertEqual(self.seen["sdkconfig"], yours)   # byte for byte

    def test_your_configuration_is_where_board_sh_builds_not_in_the_tree(self):
        self.expect_dir = "build-muse-waveshare-s3-175c"
        self.mine(self.expect_dir, where=self.root)   # an old in-tree build: not one board.sh uses now
        avatar.build_candidate(str(self.src), "s3", os.path.join(self.tmp, "work"))
        self.assertIsNone(self.seen["sdkconfig"])
        yours = self.mine(self.expect_dir)
        avatar.build_candidate(str(self.src), "s3", os.path.join(self.tmp, "work2"))
        self.assertEqual(self.seen["sdkconfig"], yours)

    def test_the_bench_build_has_its_own(self):
        self.expect_dir = "build-muse-waveshare-c6-18-bench"
        self.mine("build-muse-waveshare-c6-18")         # not this one
        yours = self.mine(self.expect_dir)
        with mock.patch.dict(os.environ, {"MUSE_BENCH": "1"}):
            avatar.build_candidate(str(self.src), "c6", os.path.join(self.tmp, "work"))
        self.assertEqual(self.seen["sdkconfig"], yours)

    def test_the_video_build_has_its_own(self):
        self.expect_dir = "build-muse-waveshare-s3-175c-video"
        self.mine("build-muse-waveshare-s3-175c")       # not this one
        yours = self.mine(self.expect_dir)
        with mock.patch.dict(os.environ, {"MUSE_VIDEO": "1"}):
            avatar.build_candidate(str(self.src), "s3", os.path.join(self.tmp, "work"))
        self.assertEqual(self.seen["sdkconfig"], yours)

    def test_echoear_compatibility_aliases_resolve_one_running_profile(self):
        for name, key in (("Espressif ESP-VoCat v1.2", "esp-vocat-1.2"), ("OSTB EchoEar-2ST", "echoear")):
            self.assertEqual(avatar.running_board({"board": name}), key)

    def test_profile_env_follows_board_sh(self):
        # board.sh's own build directory code, run in bash with every combination of the options it or avatar.py
        # reads (and each one alone at 0 and empty), names the directory build_dir does whenever board.sh builds it.
        # A new or dropped option, or a change in a suffix, its order or what turns it on, fails here.
        board = (ROOT / "tools" / "muse" / "board.sh").read_text()
        start = board.index('defaults="sdkconfig.defaults;')
        code = board[start:re.compile(r"^log=", re.M).search(board, start).start()]
        names = sorted(set(re.findall(r"\$\{(MUSE_\w+)", code)) | {var for var, _ in avatar.PROFILE_ENV})
        (self.root / "devices").mkdir()
        for overlay in set(re.findall(r"sdkconfig\.muse-\$(?:power_)?profile-([\w-]+)", code)):
            (self.root / "devices" / f"sdkconfig.muse-x-{overlay}").touch()   # board x has every overlay
        cases = [{n: "1" for n, on in zip(names, bits) if on} for bits in itertools.product((0, 1), repeat=len(names))]
        cases += [{n: v} for n in names for v in ("0", "")]
        script = ("set -u\nb() {\nB=build-muse-x; profile=x; board=x\n" + code + 'echo "$B"\n}\n'
                  f"while read -r line; do (unset {' '.join(names)}; for a in $line; do export \"$a\"; done; b) "
                  "2>/dev/null || echo -; done\n")
        lines = "".join(" ".join(f"{k}={v}" for k, v in env.items()) + "\n" for env in cases)
        out = subprocess.run(["bash", "-c", script], input=lines, cwd=self.root, env={"PATH": os.environ["PATH"]},
                             capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(len(out), len(cases))
        for env, b in zip(cases, out):
            with self.subTest(env=env), mock.patch.dict(os.environ, env):
                if b == "-":   # board.sh refuses it (power-test with video, say): there's no build to find
                    self.assertGreater(len(env), 1, "board.sh refuses an option on its own")
                    continue
                self.assertEqual(avatar.build_dir("s3"), "build-muse-waveshare-s3-175c" + b[len("build-muse-x"):])

    def test_only_muse_bench_1_is_the_bench_build(self):
        # board.sh itself: MUSE_BENCH=0 (or empty) adds no bench overlay or -bench directory; 1 does. Its bench block
        # and the power-test check, run in bash.
        board = (ROOT / "tools" / "muse" / "board.sh").read_text()
        block = re.search(r"^if [^\n]*MUSE_BENCH[^\n]*then[^\n]*\n[^\n]*-bench[^\n]*\nfi\n", board, re.M).group(0)
        power = next(line for line in board.splitlines() if "power-test cannot be combined" in line)
        script = 'B=build-muse-x; defaults=base\n' + block + 'echo "$B;$defaults"\n' + \
                 '( ' + power.strip().replace("exit 2", "exit 7") + ' ) >/dev/null 2>&1; echo "power $?"\n'
        for value, bench in ((None, False), ("", False), ("0", False), ("1", True)):
            env = {k: v for k, v in os.environ.items() if k not in ("MUSE_BENCH", "MUSE_VIDEO")}
            if value is not None:
                env["MUSE_BENCH"] = value
            with self.subTest(MUSE_BENCH=value):
                out = subprocess.run(["bash", "-c", script], env=env, capture_output=True, text=True, check=True)
                lines = out.stdout.splitlines()
                self.assertEqual(lines[0], "build-muse-x-bench;base;devices/sdkconfig.muse-bench" if bench
                                 else "build-muse-x;base")
                self.assertEqual(lines[1], "power 7" if bench else "power 0")

    def test_the_mirror_build_has_its_own(self):
        self.expect_dir = "build-muse-waveshare-s3-175c-mirror"
        self.mine("build-muse-waveshare-s3-175c")
        yours = self.mine(self.expect_dir)
        with mock.patch.dict(os.environ, {"MUSE_MIRROR": "1"}):
            avatar.build_candidate(str(self.src), "s3", os.path.join(self.tmp, "work"))
        self.assertEqual(self.seen["sdkconfig"], yours)

    def test_every_board_has_a_build_dir(self):
        for key in sorted(set(avatar.BOARDS.values()) | {a for b in avatar.BOARDS.values() for a in avatar.family(b)}):
            with self.subTest(board=key):
                self.assertTrue(avatar.build_dir(key).startswith("build-muse-"))

    def test_every_profiles_build_dir_follows_board_sh(self):
        # board.sh's own case lines and base directory code, run in bash for each of its boards: build_dir names
        # the directory board.sh builds in, its BLE gadget profiles' (-gadget, -ble) too, and misses none of them.
        board = (ROOT / "tools" / "muse" / "board.sh").read_text()
        start = board.index("case $board in")
        cases = board[start:board.index("\nesac\n", start) + 6]
        base = re.search(r'^if \[ -n "\$\{extra:-\}" \]; then\n.*?^fi\n', board, re.M | re.S).group(0)
        usage = re.search(r"board=\$\{2:\?([^}]*)\}", board).group(1).split("|")
        self.assertEqual(sorted(avatar.board_profiles()), sorted(usage))
        lines = board.splitlines()   # and the overlays it loads, which config() reads
        overlays = "\n".join(l for l in lines if l.startswith('defaults="sdkconfig.defaults;')
                             or l.startswith('[ -n "${extra:-}" ] && [ -f "devices/sdkconfig.muse-$profile-$extra" ]'))
        self.assertEqual(overlays.count("\n"), 1)
        script = ("set -u\nbuild_root=BUILD_ROOT\nwhile read -r board; do (gadget=; extra=\n" + cases + base + overlays
                  + '\necho "$B $defaults"); done\n')
        out = subprocess.run(["bash", "-c", script], input="\n".join(usage) + "\n", capture_output=True, text=True,
                             cwd=ROOT, env={"PATH": os.environ["PATH"]}, check=True).stdout.splitlines()
        self.assertEqual([line.split()[0] for line in out], ["BUILD_ROOT/" + avatar.build_dir(b) for b in usage])
        def here(files):   # board.sh loads an optional overlay only if it's there
            return [f for f in files if (ROOT / f).exists()]
        self.assertEqual([here(line.split()[1].split(";")) for line in out],
                         [here(avatar.board_profiles()[b][2]) for b in usage])
        self.assertIn("build-muse-waveshare-s3-175c-gadget", out[usage.index("s3-gadget")])
        self.assertIn("devices/sdkconfig.muse-video-ble", out[usage.index("s3-video")])

    def copy_overlays(self):
        """The profiles' sdkconfig overlays, which say what each one builds, into this tree."""
        (self.root / "devices").mkdir()
        for f in [*ROOT.glob("sdkconfig.defaults*"), *(ROOT / "devices").glob("sdkconfig.*")]:
            shutil.copyfile(f, self.root / f.relative_to(ROOT))

    @staticmethod
    def status(name, ble, wifi="connected", ble_only=None):
        """The board's "@status": a BLE gadget profile's has the reply queue's counts, and with current firmware
        whether it's BLE-only; a BLE-only one's Wi-Fi is off."""
        return {"board": name, "chat": True, "device": {"wifi": {"state": wifi}},
                **({"replies": {"queued": 0}} if ble else {}),
                **({"ble_only": ble_only} if ble_only is not None else {})}

    def test_the_running_profile_is_kept(self):
        self.copy_overlays()
        s3 = "Waveshare ESP32-S3-Touch-AMOLED-1.75C"
        self.assertEqual(avatar.running_board(self.status(s3, False)), "s3")
        self.assertEqual(avatar.running_board(self.status("Seeed SenseCAP Watcher", False, "off")), "watcher")
        self.assertEqual(avatar.running_board(self.status("M5Stack StopWatch", True, "off")), "stopwatch-video")
        self.mine("build-muse-waveshare-s3-175c-ble")   # a build of the other BLE profile here doesn't decide it
        self.assertEqual(avatar.running_board(self.status(s3, True)), "s3-gadget")   # on Wi-Fi: not BLE-only
        with self.assertRaises(avatar.Stop) as stop:   # Wi-Fi off: either BLE profile, so it asks
            avatar.running_board(self.status(s3, True, "off"))
        self.assertIn("s3-gadget or s3-video", str(stop.exception))
        self.assertEqual(avatar.running_board(self.status(s3, True, "off"), "s3-video"), "s3-video")
        for st, asked in ((self.status(s3, True), "s3"), (self.status(s3, True), "aipi"),
                          (self.status(s3, True), "s3-video"), (self.status(s3, False), "s3-gadget")):
            with self.subTest(asked=asked), self.assertRaises(avatar.Stop):   # never another profile, even asked
                avatar.running_board(st, asked)
        # Firmware that says whether it's BLE-only tells them apart with Wi-Fi off too.
        self.assertEqual(avatar.running_board(self.status(s3, True, "off", ble_only=False)), "s3-gadget")
        self.assertEqual(avatar.running_board(self.status(s3, True, "off", ble_only=True)), "s3-video")
        with self.assertRaises(avatar.Stop):   # a StopWatch BLE build with Wi-Fi switched off: none board.sh makes
            avatar.running_board(self.status("M5Stack StopWatch", True, "off", ble_only=False))

    def test_the_status_says_what_the_profiles_differ_in(self):
        # The profiles' overlays set the options running_board compares.
        with mock.patch.object(avatar, "ROOT", str(ROOT)):
            self.assertEqual([(a, avatar.config(a, "CONFIG_MUSE_GADGET_BLE_AUDIO"),
                               avatar.config(a, "CONFIG_MUSE_GADGET_BLE_STANDALONE")) for a in avatar.family("s3")],
                             [("s3", None, None), ("s3-gadget", "y", None), ("s3-video", "y", "y")])

    def test_a_board_this_tool_does_not_know_gets_nothing_flashed(self):
        st = self.status("Seeed reTerminal Sticky", False)
        self.assertIsNone(avatar.running_board(st))   # checked here only
        with self.assertRaises(avatar.Stop):
            avatar.running_board(st, "s3")

    def test_your_build_configured_into_another_firmware_is_not_used(self):
        self.copy_overlays()
        cfg = self.builds / "build-muse-waveshare-s3-175c-gadget" / "sdkconfig"
        cfg.parent.mkdir()
        board = "CONFIG_MUSE_BOARD_WAVESHARE_S3_175C=y\n"
        for text in (board + "# CONFIG_MUSE_GADGET_BLE_AUDIO is not set\n",             # BLE gadget code off
                     board + "CONFIG_MUSE_GADGET_BLE_AUDIO=y\nCONFIG_MUSE_GADGET_BLE_STANDALONE=y\n",   # BLE-only
                     "CONFIG_MUSE_BOARD_SENSECAP_WATCHER=y\nCONFIG_MUSE_GADGET_BLE_AUDIO=y\n",   # another board's
                     board + "CONFIG_MUSE_GADGET_BLE_AUDIO=y\nCONFIG_MUSE_POWER_TEST=y\n"):   # the power diagnostic
            cfg.write_text(text)
            with self.subTest(text=text), self.assertRaises(avatar.Stop):
                avatar.check_config("s3-gadget")
        cfg.write_text(board + "CONFIG_MUSE_GADGET_BLE_AUDIO=y\n")
        avatar.check_config("s3-gadget")
        video = self.builds / "build-muse-waveshare-s3-175c-ble" / "sdkconfig"   # s3-video's, video off
        video.parent.mkdir()
        video.write_text(board + "CONFIG_MUSE_GADGET_BLE_AUDIO=y\nCONFIG_MUSE_GADGET_BLE_STANDALONE=y\n")
        with self.assertRaises(avatar.Stop):
            avatar.check_config("s3-video")
        video.write_text(board + "CONFIG_MUSE_GADGET_BLE_AUDIO=y\nCONFIG_MUSE_GADGET_BLE_STANDALONE=y\n"
                         "CONFIG_MUSE_GADGET_BLE_VIDEO=y\n")
        avatar.check_config("s3-video")

    def test_the_configuration_the_image_is_built_from_is_checked(self):
        # Your build's configuration can change while Muse draws: the candidate checks the copy it builds from.
        self.copy_overlays()
        cfg = self.builds / "build-muse-waveshare-s3-175c-gadget" / "sdkconfig"
        cfg.parent.mkdir()
        cfg.write_text("CONFIG_MUSE_BOARD_SENSECAP_WATCHER=y\nCONFIG_MUSE_GADGET_BLE_AUDIO=y\n")
        copy = Path(tempfile.mkdtemp(dir=self.root))
        built = []
        with mock.patch.object(avatar, "copy_tree", lambda work: str(copy)), \
                mock.patch.object(avatar, "build", lambda key, root=None: built.append(key) or (True, "")):
            with self.assertRaises(avatar.Stop):
                avatar.build_candidate(None, "s3-gadget", str(self.root))
        self.assertEqual(built, [])

    def test_a_board_that_does_not_answer_gets_nothing_from_a_wrong_build(self):
        # Flashing firmware that chats onto a board that doesn't answer checks your build first.
        self.copy_overlays()
        cfg = self.builds / "build-muse-waveshare-s3-175c" / "sdkconfig"
        cfg.parent.mkdir()
        cfg.write_text("CONFIG_MUSE_BOARD_WAVESHARE_S3_175C=y\nCONFIG_MUSE_GADGET_BLE_AUDIO=y\n")   # s3-gadget's
        calls = []
        for target, name, value in ((avatar, "need_sanitizers", lambda: None),
                                    (avatar, "open_board", KeptBuild.no_answer),
                                    (avatar, "board_sh", lambda *a, root=None: calls.append(a) or (True, "")),
                                    (avatar.chat, "pick_port", lambda: "PORT0"),
                                    (avatar.time, "sleep", lambda secs: None)):
            patcher = mock.patch.object(target, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        with self.assertRaises(avatar.Stop):
            avatar.run(argparse.Namespace(port=None, board="s3", edit=None, reply=None, restore=None, no_flash=False))
        self.assertEqual(calls, [])

    def test_a_build_with_other_options_is_not_dropped(self):
        self.mine("build-muse-waveshare-s3-175c-apps")
        with self.assertRaises(avatar.Stop) as stop:   # only your apps build here: the board may run apps
            avatar.check_options("s3")
        self.assertIn("MUSE_APPS=1", str(stop.exception))
        with mock.patch.dict(os.environ, {"MUSE_APPS": "1"}):
            avatar.check_options("s3")
        self.mine("build-muse-waveshare-s3-175c")
        avatar.check_options("s3")
        avatar.check_options("s3-gadget")   # no build of it here: from the defaults, as a first build
        self.mine("build-muse-waveshare-s3-175c-gadget-power-test")   # the diagnostic never shows an avatar
        avatar.check_options("s3-gadget")

    def test_the_flash_command_names_the_build_options(self):
        with mock.patch.dict(os.environ, {"MUSE_VIDEO": "1", "MUSE_MIRROR": "1", "MUSE_BENCH": "1"}):
            self.assertTrue(avatar.flash_command("s3", "PORT0").startswith("MUSE_VIDEO=1 MUSE_MIRROR=1 MUSE_BENCH=1 "))
        with mock.patch.dict(os.environ, {"MUSE_WAKEWORD": "1"}):
            self.assertTrue(avatar.flash_command("s3", "PORT0").startswith("MUSE_WAKEWORD=1 "))
        self.assertNotIn("MUSE_", avatar.flash_command("s3", "PORT0"))

    def test_without_a_build_of_yours_it_starts_from_the_defaults(self):
        self.expect_dir = "build-muse-waveshare-s3-175c"
        avatar.build_candidate(str(self.src), "s3", os.path.join(self.tmp, "work"))
        self.assertIsNone(self.seen["sdkconfig"])

    def test_an_unknown_board_stops(self):
        with self.assertRaises(avatar.Stop):
            avatar.build_dir("not-a-board")


CMAKE_TOKEN = re.compile(r'"(?:[^"\\]|\\.)*"|#[^\n]*|[^\s()"#]+')   # a string, a comment or a bare word
INCLUDE = re.compile(r'^\s*#\s*include\s*"(\.\./[^"]+)"', re.M)
MANIFEST_PATH = re.compile(r'^\s*(?:override_)?path:\s*["\']?(\.\./[^"\'\s]*)', re.M)
KCONFIG_SOURCE = re.compile(r'^\s*o?r?source\s+"(\.\./[^"]+)"', re.M)


def outside_references(root):
    """(file, path) for every path outside `root` (esp32/) that its build files name, resolved as CMake,
    the component manager, Kconfig and the compiler resolve them: CMake files, idf_component.yml paths,
    Kconfig sources and C/C++ includes that climb with ../. Only the parts of the tree a copy keeps are
    read. A CMake ${VAR} set in the same file is followed; a path through any other variable (a foreach loop's,
    say) is left out, though the directory it is built on is checked."""
    root = Path(root)

    def outside(d, rel):
        path = Path(os.path.normpath(os.path.join(d, rel)))
        return [] if path == root or root in path.parents else [path]

    for d, dirs, files in os.walk(root):
        dirs[:] = [n for n in dirs if not any(fnmatch.fnmatch(n, p) for p in avatar.COPY_IGNORE)
                   and Path(d, n) not in (root / "components" / "muse" / "avatar", root / "gifs")]
        for name in files:
            path = Path(d, name)
            if name == "CMakeLists.txt" or name.endswith(".cmake"):
                here = {v: d for v in ("CMAKE_CURRENT_LIST_DIR", "CMAKE_CURRENT_SOURCE_DIR", "COMPONENT_DIR")}
                words = [t[1:-1] if t.startswith('"') else t for t in CMAKE_TOKEN.findall(path.read_text())
                         if not t.startswith("#")]
                for i, raw in enumerate(words):
                    word = re.sub(r"\$\{(\w+)\}", lambda m: here.get(m.group(1), m.group(0)), raw)
                    if i >= 2 and words[i - 2] in ("set", "get_filename_component") and "$" not in word:
                        here[words[i - 1]] = word
                    if (raw.startswith("../") or raw.startswith("${")) and "$" not in word \
                            and (word.startswith("../") or os.path.isabs(word)):
                        yield from ((path, p) for p in outside(d, word))
                continue
            pattern = (MANIFEST_PATH if name == "idf_component.yml" else KCONFIG_SOURCE if name.startswith("Kconfig")
                       else INCLUDE if path.suffix in (".c", ".h", ".cc", ".cpp", ".hpp", ".S", ".inc") else None)
            for m in pattern.finditer(path.read_text(errors="replace")) if pattern else ():
                yield from ((path, p) for p in outside(d, m.group(1)))


class TreeCopy(unittest.TestCase):
    def test_the_copy_leaves_out_builds_downloads_and_your_avatar(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp, "sdk", "esp32")
            for rel in ("main/app.c", "components/muse/muse_ui.c", "build-muse-x/app.bin", "managed_components/c/x",
                        "dependencies.lock", "components/muse/avatar/muse_pixel.c",
                        "components/muse/avatar/muse_pixel.c.prev", "tmp/x", ".cache/clangd/x", "gifs/idle.gif",
                        "../protocols/mgcommands.h", "../xplat/mg_rng/src/s.c", "../xplat/tinyh264/src/h.c",
                        "../xplat/tests/build/h.o", "../protocols/__pycache__/x.pyc", "../linux/src/x.py"):
                Path(src, rel).parent.mkdir(parents=True, exist_ok=True)
                Path(src, rel).write_text(rel)
            with mock.patch.object(avatar, "ROOT", str(src)), \
                    mock.patch.object(avatar, "AVATAR_DIR", os.path.join(tmp, "elsewhere")):
                dest = avatar.copy_tree(os.path.join(tmp, "copy"))
            out = Path(tmp, "copy")
            self.assertEqual(dest, str(out / "esp32"))
            got = sorted(p.relative_to(out).as_posix() for p in out.rglob("*") if p.is_file())
            self.assertEqual(got, ["esp32/components/muse/muse_ui.c", "esp32/main/app.c", "protocols/mgcommands.h",
                                   "xplat/mg_rng/src/s.c", "xplat/tinyh264/src/h.c"])

    def test_a_tree_without_the_sdk_beside_it_stops_before_copying(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp, "esp32")
            Path(src, "main").mkdir(parents=True)
            Path(tmp, "protocols").mkdir()
            with mock.patch.object(avatar, "ROOT", str(src)), self.assertRaises(avatar.Stop) as stop:
                avatar.copy_tree(os.path.join(tmp, "copy"))
            self.assertEqual(stop.exception.code, 2)
            self.assertIn("xplat/", str(stop.exception))
            self.assertFalse(Path(tmp, "copy").exists())

    def test_the_copy_has_every_path_outside_esp32_the_build_names(self):
        # The firmware's build files, read as the build reads them: each path they name outside esp32/ is in a
        # copy at the same place, and each directory the copy brings is one the build names.
        refs = list(outside_references(ROOT))
        sdk = ROOT.parent

        def files(top, rel):   # every file a GLOB or GLOB_RECURSE of rel can match under top, at any depth
            return sorted(p.relative_to(top) for p in (top / rel.parent).rglob(rel.name))

        with tempfile.TemporaryDirectory() as tmp:
            copy = Path(avatar.copy_tree(tmp)).parent
            for f, path in refs:
                with self.subTest(file=str(f.relative_to(ROOT)), path=str(path)):
                    rel = path.relative_to(sdk)   # inside the SDK checkout
                    if "*" in rel.name:
                        self.assertTrue(files(sdk, rel))
                        self.assertEqual(files(copy, rel), files(sdk, rel))
                    else:
                        self.assertTrue((copy / rel).exists())
        self.assertEqual({p.relative_to(sdk).parts[0] for _, p in refs}, set(avatar.SDK_DIRS))

    @unittest.skipUnless(os.environ.get("IDF_PATH") and shutil.which("idf.py"),
                         "configuring a copy needs ESP-IDF (IDF_PATH, idf.py)")
    def test_a_copy_configures(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = avatar.copy_tree(tmp)
            r = subprocess.run(["idf.py", "-B", "build", "-DSDKCONFIG=build/sdkconfig", "reconfigure"], cwd=root,
                               capture_output=True, text=True, timeout=840)   # inside CI's 900 s cap
            self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])


DRIVER = textwrap.dedent("""
    import os, sys
    sys.path.insert(0, sys.argv[1]); sys.path.insert(0, sys.argv[2])
    import avatar, test_avatar_install as t
    from unittest import mock
    d = sys.argv[3]
    crash_at, kind = int(sys.argv[4]), sys.argv[5]
    calls = [0]
    real = {"replace": os.replace, "fsync": os.fsync, "remove": os.remove}[kind]
    def hit(*a, **k):
        calls[0] += 1
        if calls[0] == crash_at:
            os._exit(70)          # the process dies here: no cleanup runs
        return real(*a, **k)
    with mock.patch.object(avatar, "AVATAR_DIR", d), \\
            mock.patch.object(avatar, "AVATAR_SRC", os.path.join(d, "muse_pixel.c")), \\
            mock.patch.object(avatar, "LAST_REPLY", os.path.join(d, "last_reply.md")), \\
            mock.patch.object(avatar, "say", lambda m: None), mock.patch.object(os, kind, hit):
        if sys.argv[6] == "recover":
            avatar.recover()
        elif sys.argv[6] in ("previous", "default"):
            # The host renderer/build checks have their own tests. Isolate the
            # real file transaction here, so every write can be killed cheaply.
            with mock.patch.object(avatar, "host_check", lambda *a: (None, [])):
                avatar.restore(sys.argv[6], None, avatar.new_work())
        else:
            with mock.patch.object(avatar, "host_check", lambda *a: (None, [])):
                avatar.make_avatar(None, None, t.fenced(t.GOOD_B))
""")


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


class KeptBuild(unittest.TestCase):
    """The firmware checked with your new avatar stays until it's flashed, and only it is flashed."""

    def setUp(self):
        Installing.setUp(self)
        self.calls, self.result, self.log = [], (True, "built"), ""
        self.out = []
        say = mock.patch.object(avatar, "say", self.out.append)
        say.start()
        self.addCleanup(say.stop)
        for name, value in (("pick_port", lambda: "PORT0"), ("Board", self.no_status)):
            p = mock.patch.object(avatar.chat, name, value)
            p.start()
            self.addCleanup(p.stop)
        for name, value in (("open_board", self.no_answer), ("board_sh", self.board_sh),
                            ("builds_here", lambda key: []), ("check_config", lambda key, root=None: None)):
            # (not your own builds in this tree)
            p = mock.patch.object(avatar, name, value)
            p.start()
            self.addCleanup(p.stop)
        nap = mock.patch.object(avatar.time, "sleep")   # waits for a board to boot
        nap.start()
        self.addCleanup(nap.stop)
        self.reply = os.path.join(self.tmp, "reply.md")
        Path(self.reply).write_text(fenced(GOOD_B))

    board_sh = FirmwareBuild.board_sh
    image = True
    flash_result = (True, "flashed")
    active_text = Installing.active_text

    @staticmethod
    def no_answer(port):
        raise avatar.Stop("no answer")

    @staticmethod
    def no_status(port):
        raise avatar.chat.BoardError("no answer")

    def run_tool(self, *argv):
        ap = argparse.Namespace(port=None, board="s3", edit=None, reply=self.reply, restore=None, no_flash=False)
        for a in argv:
            setattr(ap, a, True)
        avatar.run(ap)

    def test_the_power_diagnostic_is_refused(self):
        # Its firmware never starts the avatar: nothing is built or flashed, and your avatar stays.
        with mock.patch.dict(os.environ, {"MUSE_POWER_TEST": "1"}), self.assertRaises(avatar.Stop) as stop:
            self.run_tool()
        self.assertEqual(stop.exception.code, 2)
        self.assertIn("MUSE_POWER_TEST", str(stop.exception))
        self.assertEqual(self.calls, [])
        self.assertEqual(self.active_text(), GOOD_A)
        self.assertFalse(os.path.exists(avatar.kept_dir("s3")))

    def test_no_flash_keeps_the_checked_build_and_says_how_to_flash_it(self):
        self.run_tool("no_flash")
        kept = avatar.kept_dir("s3")
        self.assertTrue(os.path.isdir(kept))
        said = "\n".join(self.out)
        self.assertIn(avatar.flash_command("s3", None, avatar.copy_root(kept)), said)
        self.assertIn(os.path.join(avatar.rel(avatar.copy_root(kept)), "tools", "muse", "board.sh") + " flash s3", said)
        self.assertIn("MUSE_BUILD_ROOT=" + os.path.join(kept, "builds"), said)
        self.assertIn("rm -r " + avatar.rel(kept), said)

    def test_the_kept_build_has_your_avatar_and_its_image(self):
        self.run_tool("no_flash")
        kept = avatar.kept_dir("s3")
        record = dict(l.split(" ", 1) for l in Path(kept, "VERIFIED").read_text().splitlines())
        self.assertEqual(record["renderer_sha256"], sha(self.active))
        self.assertEqual(record["renderer_sha256"], sha(os.path.join(avatar.copy_root(kept), "components", "muse",
                                                                      "avatar", "muse_pixel.c")))
        self.assertEqual(record["image_sha256"], sha(avatar.image_path("s3", avatar.copy_root(kept))))
        self.assertEqual(avatar.verify_kept("s3"), kept)

    def test_a_build_without_an_image_is_not_called_checked(self):
        self.image = False
        with self.assertRaises(avatar.Stop):
            self.run_tool("no_flash")
        self.assertEqual(self.active_text(), GOOD_A)
        self.assertFalse(os.path.exists(avatar.kept_dir("s3")))

    def test_a_later_failing_candidate_leaves_the_kept_build(self):
        self.run_tool("no_flash")
        kept = avatar.kept_dir("s3")
        before = Path(kept, "VERIFIED").read_text()
        Path(self.reply).write_text(fenced(NO_BUILD))
        with self.assertRaises(avatar.Stop):
            self.run_tool("no_flash")
        self.result = (False, "failed")
        self.log = "main/app.c:1:1: error: unrelated\n"
        Path(self.reply).write_text(fenced(GOOD_A))
        with self.assertRaises(avatar.Stop):
            self.run_tool("no_flash")
        self.assertEqual(Path(kept, "VERIFIED").read_text(), before)
        self.assertEqual(avatar.verify_kept("s3"), kept)

    def test_a_new_avatar_without_a_build_drops_the_old_build(self):
        self.run_tool("no_flash")
        Path(self.reply).write_text(fenced(GOOD_A))
        avatar.run(argparse.Namespace(port=None, board=None, edit=None, reply=self.reply, restore=None, no_flash=True))
        self.assertFalse(os.path.exists(avatar.kept_dir("s3")))

    def test_another_boards_build_of_the_same_avatar_stays(self):
        self.run_tool("no_flash")
        avatar.run(argparse.Namespace(port=None, board="c6", edit=None, reply=self.reply, restore=None, no_flash=True))
        self.assertEqual(avatar.verify_kept("s3"), avatar.kept_dir("s3"))
        self.assertEqual(avatar.verify_kept("c6"), avatar.kept_dir("c6"))

    def test_a_changed_image_is_not_flashed(self):
        self.run_tool("no_flash")
        with open(avatar.image_path("s3", avatar.copy_root(avatar.kept_dir("s3"))), "a") as f:
            f.write("x")
        with self.assertRaises(avatar.Stop):
            avatar.verify_kept("s3")

    def test_a_changed_avatar_is_not_flashed(self):
        self.run_tool("no_flash")
        Path(self.active).write_text(GOOD_A)
        with self.assertRaises(avatar.Stop):
            avatar.verify_kept("s3")

    def test_it_flashes_the_kept_build_and_then_removes_it(self):
        self.run_tool()
        kept = avatar.kept_dir("s3")
        flashes = [(args, root) for args, root, _ in self.calls if args[0] == "flash"]
        self.assertEqual(flashes, [(("flash", "s3", "PORT0"), avatar.copy_root(kept))])
        self.assertFalse(os.path.exists(kept))

    def test_the_flash_command_names_the_fragment_you_built_with(self):
        # Its path, never the token: the flash checks the image against that fragment.
        with mock.patch.dict(os.environ, {"MUSE_SDK_TOKEN_FRAGMENT": "my/fragment"}):
            self.run_tool("no_flash")
        said = "\n".join(self.out)
        self.assertIn("MUSE_SDK_TOKEN_FRAGMENT=" + os.path.abspath("my/fragment") + " ", said)

    def test_the_flash_command_keeps_an_empty_fragment(self):
        # Set but empty means no token: the printed flash checks the image against none, not your default fragment.
        with mock.patch.dict(os.environ, {"MUSE_SDK_TOKEN_FRAGMENT": ""}):
            self.run_tool("no_flash")
        self.assertIn("MUSE_SDK_TOKEN_FRAGMENT='' ", "\n".join(self.out))

    def test_a_build_kept_the_old_way_is_dropped_not_flashed(self):
        # Before builds moved beside their copies, a kept build was the copy itself, with its build inside.
        old = Path(avatar.kept_dir("c6"))
        old.mkdir(parents=True)
        Path(old, "VERIFIED").write_text("".join(f"{k} {v}\n" for k, v in
                                                 {"board": "c6", **avatar.current(), "image_sha256": "x"}.items()))
        with self.assertRaises(avatar.Stop):
            avatar.verify_kept("c6")
        self.run_tool("no_flash")   # keeping a new build clears it out
        self.assertFalse(old.exists())
        self.assertTrue(os.path.isdir(avatar.kept_dir("s3")))

    def test_a_flash_refused_for_its_token_says_to_build_again(self):
        self.flash_result = (False, f"error: x/muse-gadget.bin holds an SDK token that f doesn't give (...), "
                                    f"{avatar.TOKEN_REFUSED}: build it again")
        with self.assertRaises(avatar.Stop) as stop:
            self.run_tool()
        self.assertIn("Run this again with --board s3", str(stop.exception))
        self.assertNotIn("Close anything else using the port", str(stop.exception))

    def test_a_ble_gadget_gets_its_own_profile_back(self):
        st = SameConfiguration.status("M5Stack StopWatch", True, "off")
        with mock.patch.object(avatar, "open_board", lambda port: (mock.Mock(), st)):
            avatar.run(argparse.Namespace(port=None, board=None, edit=None, reply=self.reply, restore=None,
                                          no_flash=False))
        self.assertEqual([args for args, _, _ in self.calls], [("build", "stopwatch-video"),
                                                                ("flash", "stopwatch-video", "PORT0")])

    def test_no_flash_never_flashes_a_board_that_does_not_answer(self):
        with self.assertRaises(avatar.Stop):
            avatar.run(argparse.Namespace(port=None, board="s3", edit=None, reply=None, restore=None, no_flash=True))
        self.assertEqual(self.calls, [])

    def test_a_failed_flash_keeps_the_build_and_points_at_it(self):
        self.flash_result = (False, "port busy")
        with self.assertRaises(avatar.Stop) as stop:
            self.run_tool()
        kept = avatar.kept_dir("s3")
        self.assertTrue(os.path.isdir(kept))
        self.assertIn(avatar.flash_command("s3", "PORT0", avatar.copy_root(kept)), str(stop.exception))
        self.assertNotIn("run: tools/muse/board.sh", str(stop.exception))


class Restore(unittest.TestCase):
    """--restore goes back through the same checks, and --status tells host state from the board's."""

    setUp = KeptBuild.setUp
    board_sh = FirmwareBuild.board_sh
    image = True
    flash_result = (True, "flashed")
    active_text = Installing.active_text
    no_answer = KeptBuild.__dict__["no_answer"]
    no_status = KeptBuild.__dict__["no_status"]

    def restore(self, which, board="s3", no_flash=True):
        avatar.run(argparse.Namespace(port=None, board=board, edit=None, reply=None, restore=which,
                                      no_flash=no_flash))

    def run_tool(self, *argv):
        ap = argparse.Namespace(port=None, board="s3", edit=None, reply=self.reply, restore=None, no_flash=False)
        for a in argv:
            setattr(ap, a, True)
        avatar.run(ap)

    def status(self):
        del self.out[:]
        avatar.status()
        return "\n".join(self.out)

    def test_previous_comes_back_checked_and_built(self):
        self.run_tool("no_flash")                       # GOOD_A -> GOOD_B
        self.calls.clear()
        self.restore("previous")
        self.assertEqual(self.active_text(), GOOD_A)
        self.assertEqual(Path(self.active + ".prev").read_text().strip(), GOOD_B.strip())   # one more goes back
        (args, root, built), = self.calls
        self.assertEqual((args, built), (("build", "s3"), GOOD_A))
        self.assertEqual(avatar.verify_kept("s3"), avatar.kept_dir("s3"))

    def test_a_previous_that_no_longer_builds_is_not_restored(self):
        Path(self.active + ".prev").write_text(NO_BUILD)
        with self.assertRaises(avatar.Stop):
            self.restore("previous")
        self.assertEqual(self.active_text(), GOOD_A)

    def test_without_a_previous_it_stops(self):
        os.unlink(self.active + ".prev")
        with self.assertRaises(avatar.Stop):
            self.restore("previous")
        self.assertEqual(self.active_text(), GOOD_A)

    def test_default_keeps_yours_as_the_previous(self):
        self.restore("default")
        self.assertFalse(os.path.exists(self.active))
        self.assertEqual(Path(self.active + ".prev").read_text(), GOOD_A)
        (args, root, built), = self.calls
        self.assertEqual((args, built), (("build", "s3"), None))      # built without an avatar of yours
        self.assertEqual(avatar.verify_kept("s3"), avatar.kept_dir("s3"))

    def test_after_the_default_a_new_avatar_has_the_default_as_previous(self):
        self.restore("default")                        # A -> default
        self.run_tool("no_flash")                      # default -> B
        self.restore("previous")                       # back to what you had: the default, not A
        self.assertFalse(os.path.exists(self.active))
        self.assertEqual(Path(self.active + ".prev").read_text().strip(), GOOD_B.strip())

    def test_a_new_avatar_after_the_default_says_the_older_one_went(self):
        self.restore("default")                        # A -> default, A kept as .prev
        del self.out[:]
        self.run_tool("no_flash")                      # default -> B: A goes
        self.assertFalse(os.path.exists(self.active + ".prev"))
        self.assertIn("your older avatar", "\n".join(self.out))

    def test_previous_after_the_default_keeps_the_default_as_previous(self):
        self.restore("default")                        # A -> default
        self.restore("previous")                       # default -> A
        self.assertEqual(self.active_text(), GOOD_A)
        self.assertFalse(os.path.exists(self.active + ".prev"))
        self.assertIn("previous: the default avatar", self.status())

    def test_default_whose_build_fails_leaves_yours(self):
        self.result = (False, "failed")
        with self.assertRaises(avatar.Stop):
            self.restore("default")
        self.assertEqual(self.active_text(), GOOD_A)

    def test_default_drops_builds_of_yours(self):
        self.run_tool("no_flash")
        self.restore("default", board=None)
        self.assertFalse(os.path.exists(avatar.kept_dir("s3")))

    def test_a_flash_is_recorded_and_reported_without_claiming_the_screen(self):
        self.run_tool()
        said = "\n".join(self.out)
        self.assertNotIn("your avatar is on the board", said)
        self.assertIn("Flashed PORT0", said)
        self.assertIn("hasn't answered", said)
        rec = avatar.last_flashes()["s3"]
        self.assertEqual((rec["renderer"], rec["renderer_sha256"]), ("custom", sha(self.active)))
        self.assertEqual(rec["port"], "PORT0")

    def test_an_answer_after_booting_is_not_taken_for_the_screen(self):
        answering = mock.MagicMock()
        answering.return_value.__enter__.return_value.status.return_value = {"board": "s3", "device": {}}
        with mock.patch.object(avatar.chat, "Board", answering):
            self.run_tool()
        said = "\n".join(self.out)
        self.assertIn("answered after booting", said)
        self.assertNotIn("your avatar is on the board", said)

    def test_a_failed_flash_is_not_recorded(self):
        self.flash_result = (False, "port busy")
        with self.assertRaises(avatar.Stop):
            self.run_tool()
        self.assertEqual(avatar.last_flashes(), {})

    def test_status_keeps_this_computer_and_the_board_apart(self):
        self.run_tool()                                  # flashed GOOD_B
        self.restore("previous", board=None)             # GOOD_A here, not flashed
        said = self.status()
        here, flashed = said.split("Last flashed by this tool")
        self.assertIn(avatar.short(sha(self.active)), here)
        self.assertIn("not the avatar here now", flashed)
        self.assertIn("can't tell what the board plugged in shows", flashed)

    def test_status_says_when_a_kept_build_is_stale(self):
        self.run_tool("no_flash")
        Path(self.active).write_text(GOOD_A)
        self.assertIn("doesn't match the avatar here any more", self.status())

    def test_a_default_that_does_not_build_keeps_yours_and_the_previous(self):
        Path(self.active + ".prev").write_text(GOOD_B)
        Path(avatar.DEFAULT_SRC).write_text(NO_BUILD)
        with self.assertRaises(avatar.Stop):
            self.restore("default", board=None)
        self.assertEqual(self.active_text(), GOOD_A)
        self.assertEqual(Path(self.active + ".prev").read_text(), GOOD_B)

    def test_a_changed_default_is_not_flashed(self):
        self.restore("default")
        record = avatar.kept_record(avatar.kept_dir("s3"))
        self.assertEqual((record["renderer"], record["renderer_sha256"]), ("default", sha(avatar.DEFAULT_SRC)))
        with open(avatar.DEFAULT_SRC, "a") as f:
            f.write("/* changed since */\n")
        with self.assertRaises(avatar.Stop):
            avatar.verify_kept("s3")
        self.assertIn("doesn't match the avatar here any more", self.status())

    def test_a_default_changed_after_its_check_is_not_used(self):
        Path(self.active + ".prev").write_text(GOOD_B)
        real = self.board_sh

        def edited_while_building(*args, root=avatar.ROOT):
            with open(avatar.DEFAULT_SRC, "a") as f:     # someone edits it after the host check
                f.write("/* edited */\n")
            return real(*args, root=root)
        with mock.patch.object(avatar, "board_sh", edited_while_building):
            with self.assertRaises(avatar.Stop):
                self.restore("default")
        self.assertEqual(self.active_text(), GOOD_A)
        self.assertEqual(Path(self.active + ".prev").read_text(), GOOD_B)
        self.assertFalse(os.path.exists(avatar.kept_dir("s3")))

    def test_status_waits_for_a_run(self):
        holder = subprocess.Popen([sys.executable, "-c", textwrap.dedent(f"""
            import fcntl, os, time
            fd = os.open({os.path.join(self.dir, avatar.LOCK)!r}, os.O_CREAT | os.O_RDWR)
            fcntl.flock(fd, fcntl.LOCK_EX)
            print("held", flush=True)
            time.sleep(30)
        """)], stdout=subprocess.PIPE, text=True)
        try:
            self.assertEqual(holder.stdout.readline().strip(), "held")
            for argv in (["--status"], ["--edit", "bigger ears"]):
                with mock.patch.object(sys, "argv", ["avatar.py", *argv]), \
                        mock.patch.object(avatar, "run", mock.Mock(side_effect=AssertionError("ran"))):
                    with self.assertRaises(avatar.Stop) as stop:
                        avatar.main()
                    self.assertEqual(stop.exception.code, 2)
            self.assertEqual(self.out, [])               # nothing read while the run holds it
        finally:
            holder.kill()
            holder.wait()
            holder.stdout.close()

    def test_one_of_the_ways_at_a_time(self):
        for argv in (["--status", "--restore", "default"], ["--restore", "previous", "--reply", self.reply],
                     ["--edit", "x", "--restore", "default"]):
            with mock.patch.object(sys, "argv", ["avatar.py", *argv]):
                with self.assertRaises(avatar.Stop) as stop:
                    avatar.main()
                self.assertEqual(stop.exception.code, 2)
        self.assertEqual(self.active_text(), GOOD_A)

    def test_status_needs_no_board(self):
        with mock.patch.object(avatar.chat, "Board", mock.Mock(side_effect=AssertionError("opened a board"))), \
                mock.patch.object(avatar.chat, "pick_port", mock.Mock(side_effect=AssertionError("looked"))):
            self.status()

    def test_status_changes_nothing(self):
        # Not even what a run would clear first: a build kept in the tree before (it's named instead), a dead
        # run's scratch, a half-done slot swap; and no lock file of its own.
        self.run_tool("no_flash")
        legacy = Path(avatar.AVATAR_DIR, "firmware-s3")
        legacy.mkdir()
        Path(legacy, "VERIFIED").write_text("board s3\n")
        Path(avatar.avatar_builds(), ".work-dead" + avatar.TMP_SUFFIX).mkdir()
        Path(self.active + ".prev.next").write_text(GOOD_B)
        lock = Path(avatar.AVATAR_DIR, avatar.LOCK)
        lock.unlink(missing_ok=True)

        def snapshot():
            return {str(p): (p.stat().st_mtime_ns, p.read_bytes() if p.is_file() else None)
                    for top in (avatar.AVATAR_DIR, avatar.avatar_builds()) for p in Path(top).rglob("*")}
        before = snapshot()
        del self.out[:]
        with mock.patch.object(sys, "argv", ["avatar.py", "--status"]):
            avatar.main()
        self.assertEqual(snapshot(), before)
        said = "\n".join(self.out)
        self.assertIn(f"{avatar.rel(str(legacy))}: a build this tool kept in the tree before", said)
        self.assertIn("retained checked build for s3", said)
        self.assertIn("left the switch to the previous avatar unfinished", said)

    def test_status_names_a_build_kept_the_old_way(self):
        old = Path(avatar.kept_dir("c6"))
        Path(old, "tools", "muse").mkdir(parents=True)   # the copy itself, its build inside
        Path(old, "VERIFIED").write_text("board c6\n")
        self.assertIn(f"build for c6 in {avatar.rel(str(old))} was kept the old way", self.status())
        self.assertTrue(old.exists())


class Interrupted(unittest.TestCase):
    """A run killed at any write leaves your avatar whole, and the next run carries on."""

    def run_until(self, kind):
        outcomes = []
        for crash_at in range(1, 40):
            with tempfile.TemporaryDirectory() as d:
                active = Path(d, "muse_pixel.c")
                active.write_text(GOOD_A)
                p = subprocess.run([sys.executable, "-c", DRIVER, str(ROOT / "tools" / "muse"), str(ROOT / "tests"),
                                    d, str(crash_at), kind, "install"], capture_output=True, text=True, timeout=120)
                self.assertIn(p.returncode, (0, 70), p.stderr)
                now = active.read_text().strip()
                self.assertIn(now, (GOOD_A.strip(), GOOD_B.strip()))           # whole, old or new
                prev = Path(d, "muse_pixel.c.prev")
                if now == GOOD_B.strip():
                    saved = prev if prev.exists() else Path(str(active) + ".prev.next")
                    self.assertEqual(saved.read_text().strip(), GOOD_A.strip())
                with mock.patch.object(avatar, "AVATAR_DIR", d), \
                        mock.patch.object(avatar, "AVATAR_SRC", str(active)):
                    avatar.recover()
                self.assertEqual([n for n in os.listdir(d) if n.endswith(avatar.TMP_SUFFIX)], [])
                outcomes.append(now == GOOD_B.strip())
                if p.returncode == 0:
                    return outcomes
        self.fail("never finished")

    def test_killed_at_any_rename(self):
        outcomes = self.run_until("replace")
        self.assertGreater(len(outcomes), 2)
        self.assertTrue(outcomes[-1])

    def test_killed_at_any_sync(self):
        outcomes = self.run_until("fsync")
        self.assertGreater(len(outcomes), 2)
        self.assertTrue(outcomes[-1])


class RestoringPreviousInterrupted(unittest.TestCase):
    """Both slots survive a killed swap, including swaps to/from the default."""

    def test_killed_at_any_write(self):
        for before, previous in ((GOOD_A, GOOD_B), (GOOD_A, None), (None, GOOD_B)):
            for kind in ("replace", "fsync", "remove"):
                for crash_at in range(1, 45):
                    with self.subTest(default_before=before is None, default_previous=previous is None,
                                      kind=kind, crash_at=crash_at), tempfile.TemporaryDirectory() as d:
                        active = Path(d, "muse_pixel.c")
                        prev = Path(str(active) + ".prev")
                        marker = Path(str(active) + ".prev-default")
                        if before is not None:
                            active.write_text(before)
                        if previous is None:
                            marker.write_text("")
                        else:
                            prev.write_text(previous)
                        proc = subprocess.run([sys.executable, "-c", DRIVER, str(ROOT / "tools" / "muse"),
                                               str(ROOT / "tests"), d, str(crash_at), kind, "previous"],
                                              capture_output=True, text=True, timeout=60)
                        self.assertIn(proc.returncode, (0, 70), proc.stderr)
                        # A killed process runs no finally. Neither custom renderer may be lost,
                        # even before recovery clears scratch files and finishes the slot swap.
                        for code in (before, previous):
                            if code is not None:
                                self.assertTrue(any(p.is_file() and p.read_text(errors="replace").strip() == code.strip()
                                                    for p in Path(d).rglob("*")), "lost a renderer before recovery")
                        with mock.patch.object(avatar, "AVATAR_DIR", d), \
                                mock.patch.object(avatar, "AVATAR_SRC", str(active)):
                            avatar.recover()
                            avatar.recover()  # startup recovery itself must be repeatable
                        now = active.read_text().strip() if active.exists() else None
                        old = prev.read_text().strip() if prev.exists() else None
                        if marker.exists():
                            old = None
                        want_before = before.strip() if before else None
                        want_previous = previous.strip() if previous else None
                        self.assertIn((now, old), ((want_before, want_previous), (want_previous, want_before)))
                        self.assertFalse(list(Path(d).glob("*.next")))
                        if proc.returncode == 0:
                            self.assertEqual((now, old), (want_previous, want_before))
                            break
                else:
                    self.fail("never finished")


class RestoringPreviousWithCRLFInterrupted(unittest.TestCase):
    """An avatar with CRLF line endings is staged byte for byte, so recovery can tell nothing was swapped."""

    def test_killed_at_any_write(self):
        crlf = GOOD_A.replace("\n", "\r\n").encode()
        for kind in ("replace", "fsync", "remove"):
            for crash_at in range(1, 45):
                with self.subTest(kind=kind, crash_at=crash_at), tempfile.TemporaryDirectory() as d:
                    active, prev = Path(d, "muse_pixel.c"), Path(d, "muse_pixel.c.prev")
                    active.write_bytes(crlf)
                    prev.write_text(GOOD_B)
                    proc = subprocess.run([sys.executable, "-c", DRIVER, str(ROOT / "tools" / "muse"),
                                           str(ROOT / "tests"), d, str(crash_at), kind, "previous"],
                                          capture_output=True, text=True, timeout=60)
                    self.assertIn(proc.returncode, (0, 70), proc.stderr)
                    with mock.patch.object(avatar, "AVATAR_DIR", d), \
                            mock.patch.object(avatar, "AVATAR_SRC", str(active)):
                        avatar.recover()
                    slots = (active.read_text().strip(), prev.read_text().strip())
                    self.assertIn(slots, ((GOOD_A.strip(), GOOD_B.strip()), (GOOD_B.strip(), GOOD_A.strip())))
                    if slots[0] == GOOD_A.strip():
                        self.assertEqual(active.read_bytes(), crlf)     # untouched
                    else:
                        self.assertEqual(prev.read_bytes(), crlf)       # kept as it was
                    if proc.returncode == 0:
                        self.assertEqual(slots, (GOOD_B.strip(), GOOD_A.strip()))
                        break
            else:
                self.fail("never finished")


class RecoveringPreviousInterrupted(unittest.TestCase):
    """Startup recovery can itself be killed, then safely run again."""

    def test_killed_at_any_recovery_write(self):
        # current, previous, staged previous, staged default, previous-is-default, expected slots
        states = ((GOOD_A, GOOD_B, GOOD_A, False, False, GOOD_A, GOOD_B),
                  (GOOD_B, GOOD_B, GOOD_A, False, False, GOOD_B, GOOD_A),
                  (None, None, GOOD_A, False, True, None, GOOD_A),
                  (GOOD_B, GOOD_B, None, True, False, GOOD_B, None),
                  (None, GOOD_B, None, True, False, None, GOOD_B))
        for state in states:
            current, previous, staged, staged_default, prev_default, want, want_prev = state
            for kind in ("replace", "fsync", "remove"):
                for crash_at in range(1, 20):
                    with self.subTest(state=states.index(state), kind=kind, crash_at=crash_at), \
                            tempfile.TemporaryDirectory() as d:
                        active = Path(d, "muse_pixel.c")
                        for suffix, content in (("", current), (".prev", previous), (".prev.next", staged),
                                                (".prev-default", "" if prev_default else None),
                                                (".prev-default.next", "" if staged_default else None)):
                            if content is not None:
                                Path(str(active) + suffix).write_text(content)
                        proc = subprocess.run([sys.executable, "-c", DRIVER, str(ROOT / "tools" / "muse"),
                                               str(ROOT / "tests"), d, str(crash_at), kind, "recover"],
                                              capture_output=True, text=True, timeout=60)
                        self.assertIn(proc.returncode, (0, 70), proc.stderr)
                        with mock.patch.object(avatar, "AVATAR_DIR", d), \
                                mock.patch.object(avatar, "AVATAR_SRC", str(active)):
                            avatar.recover()
                            avatar.recover()
                        self.assertEqual(active.read_text() if active.exists() else None, want)
                        prev = Path(str(active) + ".prev")
                        if want_prev is None:
                            self.assertTrue(Path(str(active) + ".prev-default").exists())
                            self.assertFalse(prev.exists())
                        else:
                            self.assertEqual(prev.read_text(), want_prev)
                            self.assertFalse(Path(str(active) + ".prev-default").exists())
                        self.assertFalse(list(Path(d).glob("*.next")))
                        if proc.returncode == 0:
                            break
                else:
                    self.fail("recovery never finished")


class RestoringDefaultInterrupted(unittest.TestCase):
    """Going back to the default avatar, killed at any write, loses neither avatar."""

    def test_killed_at_any_write(self):
        for kind in ("replace", "fsync"):
            for crash_at in range(1, 20):
                with tempfile.TemporaryDirectory() as d:
                    active = Path(d, "muse_pixel.c")
                    active.write_text(GOOD_A)
                    p = subprocess.run([sys.executable, "-c", DRIVER, str(ROOT / "tools" / "muse"),
                                        str(ROOT / "tests"), d, str(crash_at), kind, "default"],
                                       capture_output=True, text=True, timeout=60)
                    self.assertIn(p.returncode, (0, 70), p.stderr)
                    prev = Path(d, "muse_pixel.c.prev")
                    if active.exists():
                        self.assertEqual(active.read_text(), GOOD_A)        # still yours, whole
                    else:
                        saved = prev if prev.exists() else Path(str(active) + ".prev.next")
                        self.assertEqual(saved.read_text(), GOOD_A)  # durable, possibly still staged
                    with mock.patch.object(avatar, "AVATAR_DIR", d), \
                            mock.patch.object(avatar, "AVATAR_SRC", str(active)):
                        avatar.recover()
                    if not active.exists():
                        self.assertEqual(prev.read_text(), GOOD_A)
                    if p.returncode == 0:
                        self.assertFalse(active.exists())
                        break
            else:
                self.fail("never finished")


class OneAtATime(unittest.TestCase):
    def test_a_second_run_stops_while_the_first_holds_the_lock(self):
        with tempfile.TemporaryDirectory() as d:
            holder = subprocess.Popen([sys.executable, "-c", textwrap.dedent(f"""
                import fcntl, os, sys, time
                fd = os.open({os.path.join(d, avatar.LOCK)!r}, os.O_CREAT | os.O_RDWR)
                fcntl.flock(fd, fcntl.LOCK_EX)
                print("held", flush=True)
                time.sleep(30)
            """)], stdout=subprocess.PIPE, text=True)
            try:
                self.assertEqual(holder.stdout.readline().strip(), "held")
                with mock.patch.object(avatar, "AVATAR_DIR", d):
                    with self.assertRaises(avatar.Stop):
                        with avatar.lock():
                            pass
            finally:
                holder.kill()
                holder.wait()
                holder.stdout.close()
            with mock.patch.object(avatar, "AVATAR_DIR", d):
                with avatar.lock():   # free once its holder is gone, even killed
                    pass


if __name__ == "__main__":
    unittest.main()
