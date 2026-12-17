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

"""The SDK token of a build (AGENTS.md, Muse Gadgets SDK token): tools/board.sh and tools/muse/board.sh build
with the token of the protected fragment, or none without one, even in a build directory configured with another,
say what the image holds, never use an image holding a token they weren't given, build only outside the checkout,
and mask tokens in what they print. The scripts run for real against a fake idf.py that keeps ESP-IDF's rules: a
later defaults file wins over an earlier one, and a build directory's sdkconfig over SDKCONFIG_DEFAULTS. Made-up
tokens only."""

import hashlib
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools" / "muse"))

import avatar  # noqa: E402

TOKEN_A = "mgst_" + ("madeupA" * 6) + "A"     # the firmware's form: 42 base64url characters, then one of 16
TOKEN_B = "mgst_" + ("madeupB" * 6) + "Q"
MONITOR_TOKEN = "mgst_" + ("consoleC" * 6)[:42] + "w"

# idf.py as far as these scripts see it: kconfgen's order (the defaults, then the build directory's sdkconfig
# over them), an app image holding the token the config ends with, and the config echoed into the output.
FAKE_IDF = f"""#!{sys.executable}
import os, re, sys
args = sys.argv[1:]
opt = lambda name: next(a.split("=", 1)[1] for a in args if a.startswith(name + "="))
build, config = args[args.index("-B") + 1], opt("-DSDKCONFIG")
def read(path):   # kconfgen's reading of a defaults file: blanks around a line don't count
    try:
        with open(path) as f:
            return dict(re.match(r"(CONFIG_\\w+)=(.*)", l.strip()).groups() for l in f if l.strip().startswith("CONFIG_"))
    except OSError:
        return {{}}
values = {{"CONFIG_GADGET_SDK_TOKEN": '""'}}
for d in opt("-DSDKCONFIG_DEFAULTS").split(";"):
    values.update(read(d))
values.update(read(config))
os.makedirs(build, exist_ok=True)
with open(config, "w") as f:
    f.writelines(f"{{k}}={{v}}\\n" for k, v in values.items())
quoted = re.match(r'"([^"]*)"', values["CONFIG_GADGET_SDK_TOKEN"])   # kconfgen takes the leading quoted string
token = quoted.group(1) if quoted else ""
if "build" in args or "flash" in args:
    with open(os.path.join(build, "muse-gadget.bin"), "wb") as f:
        f.write(b"\\x00app\\x00" + token.encode() + b"\\x00end")
        if os.environ.get("FAKE_IDF_IMAGE_EXTRA"):   # an image holding more than its config says
            with open(os.environ["FAKE_IDF_IMAGE_EXTRA"], "rb") as extra:
                f.write(extra.read())
    print("-- CONFIG_GADGET_SDK_TOKEN=" + token, flush=True)
    print("defaults: " + opt("-DSDKCONFIG_DEFAULTS"), flush=True)   # paths only
    # Without --no-hints idf.py keeps its own unmasked copy of the output in the build's log/.
    print("ran: " + " ".join(a for a in args if a in ("build", "flash")) + ("" if "--no-hints" in args else " (hints)"),
          flush=True)
if "monitor" in args:
    print("I (42) console: sdk_token={MONITOR_TOKEN} stored", flush=True)
    print("W (43) on stderr: sdk_token={MONITOR_TOKEN}", file=sys.stderr, flush=True)
    print("ran: monitor" + (" (no hints)" if "--no-hints" in args else ""), flush=True)
"""


def token_in(path):
    """Which made-up token the file holds, by name: never the value in a failure message."""
    data = Path(path).read_bytes() if Path(path).exists() else b""
    return [name for name, t in (("A", TOKEN_A), ("B", TOKEN_B)) if t.encode() in data] or ["none"]


class Scripts(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp)
        (self.tmp / "bin").mkdir()
        idf = self.tmp / "bin" / "idf.py"
        idf.write_text(FAKE_IDF)
        idf.chmod(0o755)
        self.fragment = self.tmp / "config" / "sdkconfig.sdk_token"
        self.fragment.parent.mkdir(mode=0o700)
        self.env = {**os.environ, "PATH": f"{self.tmp / 'bin'}{os.pathsep}{os.environ['PATH']}",
                    "HOME": str(self.tmp / "home"), "MUSE_BUILD_ROOT": str(self.tmp / "builds"),
                    "MUSE_SDK_TOKEN_FRAGMENT": str(self.fragment)}
        for var in ("IDF_PATH", "IDF_EXPORT", "MUSE_BUILD_LOG", "MUSE_VIDEO", "MUSE_MIRROR", "MUSE_BENCH",
                    "MUSE_CAMERA", "MUSE_WAKEWORD", "MUSE_HID", "MUSE_APPS", "MUSE_POWER_TEST", "FAKE_IDF_IMAGE_EXTRA"):
            self.env.pop(var, None)

    def image_also_holds(self, token):
        """Every image the fake idf.py builds from now on also holds `token`, whatever its config says."""
        extra = self.tmp / "extra"
        extra.write_bytes(b"\x00" + token.encode() + b"\x00")
        self.env["FAKE_IDF_IMAGE_EXTRA"] = str(extra)

    def your_default_fragment_holds(self, token):
        """The fragment a build takes when MUSE_SDK_TOKEN_FRAGMENT isn't set holds `token`; the variable is unset."""
        default = Path(self.env["HOME"], ".config", "muse-gadgets", "sdkconfig.sdk_token")
        default.parent.mkdir(parents=True, exist_ok=True)
        default.write_text(f'CONFIG_GADGET_SDK_TOKEN="{token}"\n')
        del self.env["MUSE_SDK_TOKEN_FRAGMENT"]

    def use(self, token):
        """The fragment with `token`, or no fragment (None)."""
        if token is None:
            self.fragment.unlink(missing_ok=True)
        else:
            self.fragment.write_text(f'CONFIG_GADGET_SDK_TOKEN="{token}"\n')

    def run_script(self, *argv, cwd=None, trace=False):
        p = subprocess.run(["bash", *(["-x"] if trace else []), *map(str, argv)], cwd=cwd, env=self.env,
                           capture_output=True, text=True, timeout=60)
        out = p.stdout + p.stderr
        for name, t in (("A", TOKEN_A), ("B", TOKEN_B), ("C", MONITOR_TOKEN)):
            self.assertFalse(t in out, f"token {name} printed")   # never the value in the failure message
            self.assertFalse(t[:12] in out, f"start of token {name} printed")
        return p.returncode, out

    def token_lines(self, out):
        return [line for line in out.splitlines() if "SDK token:" in line]


class BenchBoards(Scripts):
    """tools/board.sh, run in this tree (it builds outside it, in MUSE_BUILD_ROOT)."""

    def build(self, action="build", trace=False):
        rc, out = self.run_script(ROOT / "tools" / "board.sh", "devkit", action,
                                  *(("PORTX",) if action != "build" else ()), trace=trace)
        self.assertEqual(rc, 0, out)
        return out

    def helper(self, function, *args):
        script = f'. "{ROOT / "tools" / "sdk_token.sh"}"; {function} "$@"'
        return subprocess.run(["bash", "-c", script, "-", *map(str, args)], env=self.env, capture_output=True,
                              text=True, check=True).stdout

    @property
    def build_dir(self):
        return self.tmp / "builds" / "build-devkit"

    def test_a_rotated_or_removed_fragment_reaches_the_image(self):
        for token, want, line in ((TOKEN_A, "A", f"SDK token: from {self.fragment}"),
                                  (TOKEN_B, "B", f"SDK token: from {self.fragment}"),
                                  (None, "none", f"SDK token: none ({self.fragment} not found"),
                                  (TOKEN_A, "A", f"SDK token: from {self.fragment}")):
            with self.subTest(fragment=want):
                self.use(token)
                out = self.build()
                self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), [want])
                self.assertEqual(token_in(self.build_dir / "sdkconfig"), [want])
                lines = self.token_lines(out)
                self.assertEqual(len(lines), 1, out)
                self.assertTrue(lines[0].startswith(">> " + line), out)

    def test_an_empty_fragment_variable_is_no_token_not_your_default(self):
        self.your_default_fragment_holds(TOKEN_A)
        self.build()
        self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), ["A"])
        self.env["MUSE_SDK_TOKEN_FRAGMENT"] = ""   # asked for a build without a token
        out = self.build("flash")
        self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), ["none"])
        self.assertTrue(all(" none (" in line for line in self.token_lines(out)), out)

    def test_only_the_token_leaves_your_build_configuration(self):
        self.use(TOKEN_A)
        self.build()
        config = self.build_dir / "sdkconfig"
        config.write_text(config.read_text() + "CONFIG_YOUR_OPTION=y\n")
        self.use(TOKEN_B)
        self.build()
        self.assertIn("CONFIG_YOUR_OPTION=y\n", config.read_text())
        self.assertEqual(token_in(config), ["B"])

    def sync(self):
        self.helper("sdk_token_sync", self.build_dir, self.fragment)

    def test_an_unchanged_fragment_leaves_the_configuration_alone(self):
        # ESP-IDF configures again whenever the sdkconfig changes: only a token change may touch it.
        for token in (TOKEN_A, None):
            with self.subTest(fragment=token and "A"):
                self.use(token)
                self.build()
                config = self.build_dir / "sdkconfig"
                os.utime(config, ns=(10**18, 10**18))
                self.sync()
                self.assertEqual(config.stat().st_mtime_ns, 10**18)

    def test_the_fragment_s_line_as_kconfgen_reads_it(self):
        # Blanks around it, a Windows line end or a comment after the quoted token: the same token to kconfgen,
        # which strips a defaults file's lines.
        for line in (f'  CONFIG_GADGET_SDK_TOKEN="{TOKEN_A}"  \r\n', f'CONFIG_GADGET_SDK_TOKEN="{TOKEN_A}" # mine\n',
                     f'# CONFIG_GADGET_SDK_TOKEN="{TOKEN_B}" was the old one\nCONFIG_GADGET_SDK_TOKEN="{TOKEN_A}"\n'):
            with self.subTest(line=line[-12:]):
                self.fragment.write_text(line)
                out = self.build()
                self.assertIn(f">> SDK token: from {self.fragment}", out)
                self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), ["A"])
                config = self.build_dir / "sdkconfig"
                os.utime(config, ns=(10**18, 10**18))
                self.sync()
                self.assertEqual(config.stat().st_mtime_ns, 10**18)

    def test_the_token_copy_goes_nowhere_else(self):
        # In the build directory a link where the copy goes is replaced, never written through; a directory there,
        # or the copy given as the fragment, stops the build.
        self.use(TOKEN_A)
        self.build_dir.mkdir(parents=True)
        target = self.tmp / "elsewhere.txt"
        target.write_text("not yours\n")
        copy = self.build_dir / "sdkconfig.sdk_token"
        os.symlink(target, copy)
        self.build()
        self.assertEqual(target.read_text(), "not yours\n")
        self.assertFalse(copy.is_symlink())
        self.assertEqual(token_in(copy), ["A"])
        self.env["MUSE_SDK_TOKEN_FRAGMENT"] = str(copy)
        rc, out = self.run_script(ROOT / "tools" / "board.sh", "devkit", "build")
        self.assertEqual(rc, 1, out)
        self.assertIn("is the copy the build makes", out)
        self.env["MUSE_SDK_TOKEN_FRAGMENT"] = str(self.fragment)
        copy.unlink()
        copy.mkdir()
        rc, out = self.run_script(ROOT / "tools" / "board.sh", "devkit", "build")
        self.assertEqual(rc, 1, out)
        self.assertIn("couldn't set up the SDK token", out)
        self.assertNotIn("ran: build", out)
        self.assertEqual([p.name for p in self.build_dir.iterdir() if p.name.startswith(".sdk_token.")], [])

    def test_a_fragment_holding_a_token_it_cannot_use_is_refused_unshown(self):
        # A bare token (the sdk_token file given as the fragment), a misspelled option, an unquoted value, an
        # invalid token: refused before anything is built, showing none of it.
        for text, said in ((TOKEN_A + "\n", "its last CONFIG_GADGET_SDK_TOKEN=\"...\" line doesn't set it"),
                           (f'CONFIG_GADGET_SDK_TOKN="{TOKEN_A}"\n', "its last CONFIG_GADGET_SDK_TOKEN=\"...\" line doesn't set it"),
                           (f"CONFIG_GADGET_SDK_TOKEN={TOKEN_A}\n", "its last CONFIG_GADGET_SDK_TOKEN=\"...\" line doesn't set it"),
                           (f'CONFIG_GADGET_SDK_TOKEN="{TOKEN_A[:-1]}"\n', "isn't a valid token"),
                           # the last line, the one kconfgen takes, sets none: the one above was meant
                           (f'CONFIG_GADGET_SDK_TOKEN="{TOKEN_A}"\n\fCONFIG_GADGET_SDK_TOKEN=""\n',
                            "its last CONFIG_GADGET_SDK_TOKEN=\"...\" line doesn't set it")):
            with self.subTest(text=text[:8], said=said):
                self.fragment.write_text(text)
                rc, out = self.run_script(ROOT / "tools" / "board.sh", "devkit", "build")   # shows none of it
                self.assertEqual(rc, 1, out)
                self.assertIn(said, out)
                self.assertNotIn("ran: build", out)
        self.env["MUSE_SDK_TOKEN_FRAGMENT"] = TOKEN_A   # the token itself where its path goes
        rc, out = self.run_script(ROOT / "tools" / "board.sh", "devkit", "build")
        self.assertEqual(rc, 1, out)
        self.assertIn("holds a token, not the path of a fragment", out)

    def test_only_the_fragment_s_token_reaches_esp_idf(self):
        # kconfgen prints a line it can't read and both values of an option set twice (and a "# default:" value),
        # into ESP-IDF's own log files too: it never reads the fragment, only a one-line copy of its token, the
        # one kconfgen would take (the last line's).
        escaped = TOKEN_A.replace("mgst_", "mg\\st_", 1)
        for text, want in ((f'# default:\nCONFIG_GADGET_SDK_TOKEN="{TOKEN_A}"\n', "A"),
                           (f'CONFIG_GADGET_SDK_TOKEN="{TOKEN_A}"\n# CONFIG_GADGET_SDK_TOKEN is not set\n', "A"),
                           (f'CONFIG_GADGET_SDK_TOKEN="{TOKEN_B}"\nCONFIG_GADGET_SDK_TOKEN="{TOKEN_A}"\n', "A"),
                           (f'CONFIG_GADGET_SDK_TOKN="{escaped}"\n', "none")):
            with self.subTest(text=text[:14], want=want):
                self.fragment.write_text(text)
                out = self.build()
                defaults = next(l for l in out.splitlines() if l.startswith("defaults: "))
                self.assertNotIn(str(self.fragment), defaults)
                self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), [want])
                copy = self.build_dir / "sdkconfig.sdk_token"
                if want == "none":
                    self.assertFalse(copy.exists())
                    self.assertTrue(defaults.endswith(";tools/sdkconfig.no_sdk_token"), defaults)
                else:
                    self.assertTrue(defaults.endswith(";" + str(copy)), defaults)
                    self.assertEqual(len(copy.read_text().splitlines()), 1)
                    self.assertEqual(token_in(copy), [want])
                    self.assertEqual(stat.S_IMODE(copy.stat().st_mode), 0o600)

    def test_avatar_py_knows_a_refusal_for_the_token(self):
        # avatar.py tells a flash refused for its SDK token from one that failed at the port by this text.
        refusals = [l for l in (ROOT / "tools" / "sdk_token.sh").read_text().splitlines() if "isn't used" in l]
        self.assertEqual(len(refusals), 2)
        for line in refusals:
            self.assertIn(avatar.TOKEN_REFUSED, line.replace('" \\', "").replace('"', ""))

    def test_the_default_mark_goes_with_the_token(self):
        # ESP-IDF writes "# default:" before an option at its Kconfig default. Left behind, it would mark the
        # option after the token as a default, and ESP-IDF could then reset it.
        self.build_dir.mkdir(parents=True)
        config = self.build_dir / "sdkconfig"
        config.write_text('# default:\nCONFIG_GADGET_SDK_TOKEN=""\n# CONFIG_GADGET_SDK_TOKEN_WARN is not set\n'
                          '# default:\nCONFIG_OTHER=y\n')
        self.use(TOKEN_A)
        self.sync()
        self.assertEqual(config.read_text(), "# CONFIG_GADGET_SDK_TOKEN_WARN is not set\n# default:\nCONFIG_OTHER=y\n")

    def test_the_trace_never_shows_the_token(self):
        self.use(TOKEN_A)
        self.build(trace=True)   # run_script fails on any part of it in stdout or stderr
        self.use(TOKEN_B)
        self.build(trace=True)

    def test_a_token_from_somewhere_else_is_named_as_such(self):
        self.use(None)
        self.build()
        (self.build_dir / "muse-gadget.bin").write_bytes(b"\x00" + TOKEN_B.encode() + b"\x00")
        out = self.helper("sdk_token_status", self.build_dir, self.fragment)
        self.assertIn(f"SDK token: the image holds one other than {self.fragment}'s", out)
        self.assertNotIn(TOKEN_B[5:], out)

    def test_each_image_is_named_for_what_it_holds(self):
        self.use(TOKEN_A)
        self.build()
        image = self.build_dir / "muse-gadget.bin"
        for data, fragment, said in ((b"no token here", TOKEN_A, "none (this build doesn't keep the one in"),
                                     (b"no token here", "", "none ("),
                                     (b"\x00" + TOKEN_A.encode(), TOKEN_A, "from"),
                                     # the docs' placeholder is in the firmware's own help text: not a match
                                     (b"send >sdk_token=mgst_... on the console", "mgst_...",
                                      "none (" + str(self.fragment) + " sets one that isn't a valid token)")):
            with self.subTest(said=said):
                image.write_bytes(data)
                self.fragment.write_text(f'CONFIG_GADGET_SDK_TOKEN="{fragment}"\n' if fragment else "# none\n")
                out = self.helper("sdk_token_status", self.build_dir, self.fragment)
                self.assertTrue(out.startswith("SDK token: " + said), out)

    def test_flash_monitor_masks_tokens_in_the_flash_and_the_monitor(self):
        self.use(TOKEN_A)
        out = self.build("flash-monitor")
        ran = [line for line in out.splitlines() if line.startswith("ran: ") or "SDK token:" in line]
        self.assertEqual(ran, ["ran: build", f">> SDK token: from {self.fragment}", "ran: flash",
                               "ran: monitor (no hints)"], out)   # checked before it's flashed
        self.assertIn("mgst_<masked>", out)       # the flash's echo of the config
        self.assertEqual(out.count("sdk_token=<redacted:"), 2)  # the console and idf.py's stderr, through redact.py

    def test_monitor_masks_tokens(self):
        out = self.build("monitor")
        self.assertEqual(out.count("sdk_token=<redacted:"), 2)
        self.assertEqual(self.token_lines(out), [])   # nothing built, nothing to say about an image

    def test_monitor_syncs_first_for_its_own_build_and_flash(self):
        self.use(TOKEN_A)
        self.build()
        self.use(TOKEN_B)
        self.build("monitor")
        self.assertEqual(token_in(self.build_dir / "sdkconfig"), ["B"])   # what its rebuild builds with: not A

    def test_an_image_holding_a_token_it_was_not_given_is_never_flashed(self):
        for fragment, extra in ((None, TOKEN_B), (TOKEN_A, TOKEN_B)):
            for action in ("build", "flash", "flash-monitor"):
                with self.subTest(fragment=fragment and "A", action=action):
                    self.use(fragment)
                    self.image_also_holds(extra)
                    rc, out = self.run_script(ROOT / "tools" / "board.sh", "devkit", action,
                                              *(("PORTX",) if action != "build" else ()))
                    self.assertEqual(rc, 1, out)
                    self.assertIn(f"holds an SDK token that {self.fragment} doesn't give", out)
                    ran = [line for line in out.splitlines() if line.startswith("ran: ")]
                    self.assertEqual(ran, ["ran: build"], out)   # never flashed, no monitor
        self.env.pop("FAKE_IDF_IMAGE_EXTRA")
        self.use(TOKEN_A)
        self.build("flash")   # just its own token: flashed

    def test_the_check_reads_the_image(self):
        self.use(TOKEN_A)
        self.build()
        image = self.build_dir / "muse-gadget.bin"
        for data, fragment, ok in ((b"\x00" + TOKEN_A.encode(), TOKEN_A, True),
                                   (b"no token", TOKEN_A, True),       # a build without it: nothing unasked for
                                   (b"no token", None, True),
                                   (b"\x00" + TOKEN_B.encode(), TOKEN_A, False),
                                   (b"\x00" + TOKEN_A.encode() + b"\x00" + TOKEN_B.encode(), TOKEN_A, False),
                                   (b"\x00" + TOKEN_A.encode(), None, False),
                                   (b"\x00" + TOKEN_A.encode(), "mgst_...", False),   # not a valid token: none
                                   (b"send >sdk_token=mgst_... on the console", None, True),
                                   (None, TOKEN_A, False)):   # no image: nothing checked, nothing used
            with self.subTest(data=data and data[:12], fragment=fragment and fragment[:6], ok=ok):
                if data is None:
                    image.unlink()
                else:
                    image.write_bytes(data)
                self.use(fragment)
                p = subprocess.run(["bash", "-c", f'. "{ROOT / "tools" / "sdk_token.sh"}"; sdk_token_check "$@"',
                                    "-", str(self.build_dir), str(self.fragment)], env=self.env, capture_output=True,
                                   text=True)
                self.assertEqual(p.returncode == 0, ok, p.stderr)
                for t in (TOKEN_A, TOKEN_B):
                    self.assertFalse(t[:12] in p.stdout + p.stderr, "token printed")
                if not ok and data:   # and the status line says the same
                    self.assertIn("the image holds one other than", self.helper("sdk_token_status", self.build_dir,
                                                                                self.fragment))

    @unittest.skipIf(os.geteuid() == 0, "root reads any file")
    def test_an_image_it_cannot_read_is_not_used(self):
        self.use(TOKEN_A)
        self.build()
        image = self.build_dir / "muse-gadget.bin"
        image.chmod(0)
        self.addCleanup(image.chmod, 0o600)
        self.use(TOKEN_B)
        p = subprocess.run(["bash", "-c", f'. "{ROOT / "tools" / "sdk_token.sh"}"; sdk_token_check "$@"', "-",
                            str(self.build_dir), str(self.fragment)], env=self.env, capture_output=True, text=True)
        self.assertEqual(p.returncode, 1)
        self.assertIn("can't read", p.stderr)

    def test_a_relative_build_root_is_from_where_you_run_it(self):
        self.env["MUSE_BUILD_ROOT"] = "rel-builds"
        self.use(TOKEN_A)
        rc, out = self.run_script(ROOT / "tools" / "board.sh", "devkit", "build", cwd=self.tmp)
        self.assertEqual(rc, 0, out)
        self.assertEqual(token_in(self.tmp / "rel-builds" / "build-devkit" / "muse-gadget.bin"), ["A"])
        self.assertFalse((ROOT / "rel-builds").exists())


class MuseBoards(Scripts):
    """tools/muse/board.sh, run in a copy of the parts of the tree it needs: a build clears managed_components/
    and dependencies.lock in its tree."""

    def setUp(self):
        super().setUp()
        self.root = self.tmp / "checkout" / "esp32"
        (self.root / "tools" / "muse").mkdir(parents=True)
        (self.root / "devices").mkdir()
        for name in ("tools/muse/board.sh", "tools/idf_env.sh", "tools/sdk_token.sh", "tools/sdkconfig.no_sdk_token"):
            shutil.copyfile(ROOT / name, self.root / name)
        (self.root / "tools" / "muse" / "ports.py").write_text("import sys\nsys.exit(1)   # no board\n")

    @property
    def build_dir(self):
        return self.tmp / "builds" / "build-muse-waveshare-s3-175c"

    def test_a_rotated_or_removed_fragment_reaches_the_image(self):
        for token, want, line in ((TOKEN_A, "A", f"SDK token: from {self.fragment}"),
                                  (TOKEN_B, "B", f"SDK token: from {self.fragment}"),
                                  (None, "none", f"SDK token: none ({self.fragment} not found")):
            with self.subTest(fragment=want):
                self.use(token)
                rc, out = self.run_script(self.root / "tools" / "muse" / "board.sh", "build", "s3")
                self.assertEqual(rc, 0, out)
                self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), [want])
                lines = self.token_lines(out)
                self.assertEqual(len(lines), 1, out)
                self.assertTrue(lines[0].startswith(line), out)
                if token:   # the config's echo in the build output, masked in the log
                    self.assertIn("mgst_<masked>", (self.build_dir / "muse_build.log").read_text())

    def test_an_empty_fragment_variable_is_no_token_not_your_default(self):
        self.your_default_fragment_holds(TOKEN_A)
        board = self.root / "tools" / "muse" / "board.sh"
        self.assertEqual(self.run_script(board, "build", "s3")[0], 0)
        self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), ["A"])
        self.env["MUSE_SDK_TOKEN_FRAGMENT"] = ""   # asked for no token: the image built with A isn't flashed
        rc, out = self.run_script(board, "flash", "s3")
        self.assertEqual(rc, 1, out)
        self.assertIn("so it isn't used", out)
        rc, out = self.run_script(board, "build", "s3")
        self.assertEqual(rc, 0, out)
        self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), ["none"])

    def test_a_build_root_with_spaces_works(self):
        root = self.tmp / "a build root"
        self.env["MUSE_BUILD_ROOT"] = str(root)
        self.use(TOKEN_A)
        rc, out = self.run_script(self.root / "tools" / "muse" / "board.sh", "build", "s3")
        self.assertEqual(rc, 0, out)
        self.assertEqual(token_in(root / "build-muse-waveshare-s3-175c" / "muse-gadget.bin"), ["A"])
        self.assertIn(f"SDK token: from {self.fragment}", out)

    def test_a_mosaico_flash_needs_the_bundle_of_this_app(self):
        board = (ROOT / "tools" / "muse" / "board.sh").read_text()
        check = next(l for l in board.splitlines() if "muse-gadget-system-update.irisfw\" ] ||" in l).strip()
        b = self.tmp / "b"
        b.mkdir()
        script = f'B={b}; board=mosaico; {check} {{ echo stale; exit 7; }}; echo ok'
        run = lambda: subprocess.run(["bash", "-c", script], capture_output=True, text=True).stdout.strip()
        bundle = b / "muse-gadget-system-update.irisfw"
        bundle.write_bytes(b"bundle")
        self.assertEqual(run(), "stale")                       # no app: nothing says what the bundle holds
        bundle.unlink()
        (b / "muse-gadget.bin").write_bytes(b"app")
        self.assertEqual(run(), "stale")                       # no bundle
        bundle.write_bytes(b"bundle")
        os.utime(b / "muse-gadget.bin", (1, 1))
        self.assertEqual(run(), "ok")                          # bundle built after the app
        os.utime(bundle, (0, 0))
        self.assertEqual(run(), "stale")                       # app rebuilt since

    def test_flash_says_what_the_image_it_flashes_holds(self):
        self.use(TOKEN_A)
        self.assertEqual(self.run_script(self.root / "tools" / "muse" / "board.sh", "build", "s3")[0], 0)
        for token in (TOKEN_B, None):   # rotated or removed after that build: the image still has A
            with self.subTest(fragment=token and "B"):
                self.use(token)
                rc, out = self.run_script(self.root / "tools" / "muse" / "board.sh", "flash", "s3")
                self.assertEqual(rc, 1)
                self.assertEqual(self.token_lines(out), [f"SDK token: the image holds one other than {self.fragment}'s "
                                                         "(an older build, or one set in a config file)"])
                self.assertIn("so it isn't used", out)   # refused before looking for the board

    def test_no_fragment_is_no_token_whatever_another_defaults_file_sets(self):
        # A token someone put in an overlay (or a local defaults file) once: without the fragment, the build has
        # none, and with it, the fragment's.
        (self.root / "devices" / "sdkconfig.muse").write_text(f'CONFIG_GADGET_SDK_TOKEN="{TOKEN_A}"\n')
        for token, want in ((None, "none"), (TOKEN_B, "B"), (None, "none")):
            with self.subTest(fragment=want):
                self.use(token)
                rc, out = self.run_script(self.root / "tools" / "muse" / "board.sh", "build", "s3")
                self.assertEqual(rc, 0, out)
                self.assertEqual(token_in(self.build_dir / "muse-gadget.bin"), [want])

    def test_a_fragment_kconfgen_would_print_is_refused_unshown(self):
        self.fragment.write_text(TOKEN_A + "\n")
        for action in ("build", "flash"):
            with self.subTest(action=action):
                rc, out = self.run_script(self.root / "tools" / "muse" / "board.sh", action, "s3")
                self.assertEqual(rc, 1, out)
                self.assertIn("its last CONFIG_GADGET_SDK_TOKEN=\"...\" line doesn't set it", out)
                self.assertFalse(self.build_dir.exists())

    def test_a_token_copy_it_cannot_make_stops_the_build(self):
        # Never a build without the token the fragment gives because its copy couldn't be written.
        self.use(TOKEN_A)
        (self.build_dir / "sdkconfig.sdk_token").mkdir(parents=True)
        rc, out = self.run_script(self.root / "tools" / "muse" / "board.sh", "build", "s3")
        self.assertEqual(rc, 1, out)
        self.assertIn("couldn't set up the SDK token", out)
        self.assertFalse((self.build_dir / "muse-gadget.bin").exists())

    def test_a_build_holding_a_token_it_was_not_given_fails(self):
        for fragment in (None, TOKEN_A):
            with self.subTest(fragment=fragment and "A"):
                self.use(fragment)
                self.image_also_holds(TOKEN_B)
                rc, out = self.run_script(self.root / "tools" / "muse" / "board.sh", "build", "s3")
                self.assertEqual(rc, 1, out)
                self.assertEqual(len(self.token_lines(out)), 1, out)   # what it holds, then why it failed
                self.assertIn(f"holds an SDK token that {self.fragment} doesn't give", out)
                self.assertIn("build log:", out)

    def test_the_mosaico_bundle_log_is_masked(self):
        board = (ROOT / "tools" / "muse" / "board.sh").read_text()
        start = board.index("mosaico_bundle() {")
        code = board[start:board.index("\n}\n", start) + 3]
        tools = self.tmp / "utils" / "ESP-Iris" / "components" / "esp_iris" / "tools"
        tools.mkdir(parents=True)
        (self.tmp / "utils" / "mosaico-tools" / "tools").mkdir(parents=True)
        venv = self.tmp / "venv" / "bin"
        venv.mkdir(parents=True)
        (venv / "python").write_text(f'#!/bin/sh\necho "packing CONFIG_GADGET_SDK_TOKEN={TOKEN_A}"\n'
                                     f'echo "stderr {TOKEN_B}" >&2\n')
        (venv / "python").chmod(0o755)
        b = self.tmp / "b"
        b.mkdir()
        (self.tmp / "version.txt").write_text("1.0\n")
        script = (f'B={b}; log=$B/muse_build.log; MOSAICO_UTILS={self.tmp / "utils"}; '
                  f'MOSAICO_IRIS_VENV={self.tmp / "venv"}\n'
                  'mask_tokens() { sed -E "s/mgst_[A-Za-z0-9_-]{6,}/mgst_<masked>/g"; }\n'
                  'mosaico_parts() { echo parts.csv; }\n' + code + "mosaico_bundle\n")
        out = subprocess.run(["bash", "-c", script], cwd=self.tmp, capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr)
        log = (b / "muse_build.log").read_text()
        self.assertEqual(log.count("mgst_<masked>"), 4, log)   # both steps, stdout and stderr
        self.assertEqual(token_in(b / "muse_build.log"), ["none"])

    def test_a_copy_avatar_py_builds_has_its_build_root_beside_its_checkout(self):
        # avatar.py's candidate copies: board.sh refuses a build root in a checkout, theirs included.
        with mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": str(self.tmp / "builds")}):
            base = avatar.new_work()
            copy = Path(avatar.copy_root(base))
            shutil.copytree(self.root, copy)
            (copy / "tools" / "muse" / "board.sh").chmod(0o755)   # as in the tree, which copy_tree copies
            self.use(TOKEN_A)
            with mock.patch.dict(os.environ, self.env):
                ok, out = avatar.board_sh("build", "s3", root=str(copy))
            self.assertTrue(ok, out)
            self.assertFalse(TOKEN_A[:12] in out, "token printed")
            self.assertEqual(token_in(Path(avatar.copy_builds(base), "build-muse-waveshare-s3-175c",
                                           "muse-gadget.bin")), ["A"])
            self.assertFalse(any(p.name.startswith("build-") for p in copy.iterdir()))

    def test_the_build_directory_code_runs_on_its_own(self):
        # test_avatar_install's drift test (test_profile_env_follows_board_sh) runs board.sh's build directory
        # code, from `defaults=` to the log line, in bash with only B, profile and board set: nothing there may need
        # the build root or the token.
        board = (ROOT / "tools" / "muse" / "board.sh").read_text()
        start = board.index('defaults="sdkconfig.defaults;')
        code = board[start:re.compile(r"^log=", re.M).search(board, start).start()]
        self.assertNotRegex(code, r"build_root|token")
        out = subprocess.run(["bash", "-c", "set -u\nB=build-muse-x; profile=x; board=x\n" + code + 'echo "$B"'],
                             cwd=self.tmp, env={"PATH": os.environ["PATH"]}, capture_output=True, text=True)
        self.assertEqual((out.returncode, out.stdout), (0, "build-muse-x\n"), out.stderr)


class BuildRootInTheCheckout(Scripts):
    """Builds hold the token: both helpers, like avatar.py, refuse a build root inside the checkout, however it's
    named, before they make anything."""

    def setUp(self):
        super().setUp()
        self.checkout = self.tmp / "sdk"
        self.root = self.checkout / "esp32"
        (self.root / "tools" / "muse").mkdir(parents=True)
        (self.root / "devices").mkdir()
        for name in ("tools/board.sh", "tools/muse/board.sh", "tools/idf_env.sh", "tools/sdk_token.sh",
                     "tools/sdkconfig.no_sdk_token", "tools/redact.py"):
            shutil.copyfile(ROOT / name, self.root / name)
        os.symlink(self.checkout, self.tmp / "link-to-sdk")
        self.use(TOKEN_A)

    def scripts(self):
        return ((self.root / "tools" / "board.sh", "devkit", "build"),
                (self.root / "tools" / "muse" / "board.sh", "build", "s3"))

    def test_inside_is_refused(self):
        for override, cwd in ((str(self.checkout), self.tmp), (str(self.root / "build"), self.tmp),
                              (str(self.checkout / "builds"), self.tmp), ("builds", self.root),
                              ("../x", self.root), (str(self.tmp / "link-to-sdk" / "b"), self.tmp),
                              (str(self.tmp / "nope" / ".." / "sdk" / "b"), self.tmp),
                              (str(self.tmp / "outside" / ".." / "sdk" / "c" / ".." / "d"), self.tmp)):
            for script in self.scripts():
                with self.subTest(override=override, cwd=cwd.name, script=script[0].name):
                    self.env["MUSE_BUILD_ROOT"] = override
                    before = sorted(map(str, self.tmp.rglob("*")))
                    rc, out = self.run_script(*script, cwd=cwd)
                    self.assertNotEqual(rc, 0, out)
                    self.assertIn("is inside this checkout", out)
                    self.assertNotIn("ran: build", out)
                    self.assertEqual(sorted(map(str, self.tmp.rglob("*"))), before)   # nothing made

    def test_a_build_directory_leading_back_in_is_refused(self):
        # The build root is outside, but a build directory in it is a link into the checkout.
        (self.checkout / "x").mkdir()
        builds = self.tmp / "builds"
        builds.mkdir()
        for script, build in zip(self.scripts(), ("build-devkit", "build-muse-waveshare-s3-175c")):
            with self.subTest(build=build):
                os.symlink(self.checkout / "x", builds / build)
                rc, out = self.run_script(*script, cwd=self.tmp)
                self.assertNotEqual(rc, 0, out)
                self.assertIn("is inside this checkout", out)
                self.assertEqual(list((self.checkout / "x").iterdir()), [])

    def test_another_name_for_the_checkout_is_refused(self):
        # Names the file system takes for the same directory: a case variant (macOS, Windows file systems) and,
        # on macOS, the data volume's firmlinked path.
        real = os.path.realpath(self.checkout)
        aliases = [p for p in (os.path.join(os.path.dirname(real), "SDK"), "/System/Volumes/Data" + real)
                   if os.path.isdir(p) and os.path.samefile(p, real)]
        if not aliases:
            self.skipTest("no other name for a directory on this file system")
        for alias in aliases:
            for script in self.scripts():
                with self.subTest(alias=alias, script=script[0].name):
                    self.env["MUSE_BUILD_ROOT"] = os.path.join(alias, "out")
                    rc, out = self.run_script(*script, cwd=self.tmp)
                    self.assertNotEqual(rc, 0, out)
                    self.assertIn("is inside this checkout", out)
                    self.assertFalse((self.checkout / "out").exists())
            with self.subTest(alias=alias, tool="avatar.py"), \
                    mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": os.path.join(alias, "out")}), \
                    mock.patch.object(avatar, "ROOT", str(self.root)):
                with self.assertRaises(avatar.Stop):
                    avatar.avatar_builds()

    def test_a_link_to_nothing_yet_leading_back_in_is_refused(self):
        # idf.py takes the build directory's real path, so a dangling link would have it made in the checkout.
        builds = self.tmp / "builds"
        builds.mkdir()
        for script, build in zip(self.scripts(), ("build-devkit", "build-muse-waveshare-s3-175c")):
            with self.subTest(build=build):
                os.symlink(self.checkout / ("gone-" + build), builds / build)
                rc, out = self.run_script(*script, cwd=self.tmp)
                self.assertNotEqual(rc, 0, out)
                self.assertIn("is inside this checkout", out)
                self.assertFalse((self.checkout / ("gone-" + build)).exists())

    def test_beside_it_is_fine(self):
        (self.tmp / "outside").mkdir()
        for override in (str(self.tmp / "sdk-builds"), str(self.tmp / "sdk" / ".." / "elsewhere"),
                         str(self.tmp / "outside" / ".." / "elsewhere2"), "rel-builds"):
            for script, build in zip(self.scripts(), ("build-devkit", "build-muse-waveshare-s3-175c")):
                with self.subTest(override=override, build=build):
                    self.env["MUSE_BUILD_ROOT"] = override
                    rc, out = self.run_script(*script, cwd=self.tmp)
                    self.assertEqual(rc, 0, out)
                    image = Path(os.path.normpath(self.tmp / override), build, "muse-gadget.bin")
                    self.assertEqual(token_in(image), ["A"])

    def test_the_real_path_is_python_s(self):
        (self.tmp / "d").mkdir()
        os.symlink(self.tmp / "d", self.tmp / "ld")
        os.symlink(self.tmp / "nowhere" / "x", self.tmp / "dangling")   # a link to nothing yet
        os.symlink("ld/rel", self.tmp / "dangling-rel")
        for path in ("d", "ld", "ld/new", "ld/new/../x", "ld/../d/y", "nope/../ld/z", "./d/./q/", "../", "/",
                     str(self.tmp / "ld" / "a" / "b"), "a//b", "ld/..", "ld/new/..", "dangling", "dangling/y",
                     "dangling/../z", "dangling-rel/q"):
            with self.subTest(path=path):
                got = subprocess.run(["bash", "-c", f'. "{ROOT / "tools" / "sdk_token.sh"}"; muse_real_path "$1"',
                                      "-", path], cwd=self.tmp, capture_output=True, text=True, check=True)
                want = os.path.realpath(os.path.join(self.tmp, path))
                self.assertEqual(got.stdout.strip(), want)


class AvatarBuildRoot(unittest.TestCase):
    """avatar.py finds your builds, and puts its own, where board.sh builds: outside the tree."""

    def test_it_names_board_sh_s_build_root(self):
        # Both board.sh scripts build where muse_build_root says (tools/sdk_token.sh); avatar.py must look there,
        # whichever way the checkout is reached.
        for script in ("tools/board.sh", "tools/muse/board.sh"):
            self.assertIn('muse_build_root "$', (ROOT / script).read_text())
        here = os.getcwd()
        self.addCleanup(os.chdir, here)
        with tempfile.TemporaryDirectory() as tmp:
            os.chdir(tmp)   # a relative MUSE_BUILD_ROOT is from here, for both
            os.symlink(tmp, os.path.join(tmp, "link"))
            for checkout in ("muse-gadget-sdk", "with space", "ünïcode", "link/via-a-link"):
                root = Path(tmp, checkout, "esp32")
                root.mkdir(parents=True, exist_ok=True)
                for override in (None, os.path.join(tmp, "elsewhere"), "relative/builds"):
                    env = {"PATH": os.environ["PATH"], "HOME": os.path.join(tmp, "home")}
                    if override:
                        env["MUSE_BUILD_ROOT"] = override
                    with self.subTest(checkout=checkout, override=override):
                        script = f'. "{ROOT / "tools" / "sdk_token.sh"}"; muse_build_root "$1"'
                        shell = subprocess.run(["bash", "-c", script, "-", str(root)], env=env, cwd=tmp,
                                               capture_output=True, text=True, check=True).stdout.strip()
                        with mock.patch.dict(os.environ, env, clear=True):
                            self.assertEqual(os.path.realpath(avatar.build_root(str(root))), os.path.realpath(shell))
                            self.assertEqual(avatar.build_root(str(root)), avatar.build_root(os.path.realpath(root)))
                        self.assertEqual(os.stat(shell).st_mode & 0o777, 0o700)

    def test_an_avatar_directory_leading_into_the_checkout_is_refused(self):
        with tempfile.TemporaryDirectory() as home, mock.patch.dict(os.environ, {"HOME": home}):
            os.environ.pop("MUSE_BUILD_ROOT", None)
            builds = avatar.build_root()
            os.makedirs(builds)
            checkout = os.path.dirname(avatar.ROOT)
            os.symlink(checkout, os.path.join(builds, "avatar"))   # a link someone left in the build root
            before = sorted(os.listdir(checkout))
            with self.assertRaises(avatar.Stop):
                avatar.new_work()
            self.assertEqual(sorted(os.listdir(checkout)), before)

    def test_a_build_root_in_the_checkout_is_refused(self):
        for inside in (os.path.join(avatar.ROOT, "relative", "builds"),
                       os.path.join(os.path.dirname(avatar.ROOT), ".cache", "builds")):
            with self.subTest(inside=inside), mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": inside}):
                with self.assertRaises(avatar.Stop):
                    avatar.new_work()
        self.assertFalse(os.path.exists(os.path.join(avatar.ROOT, "relative")))

    def test_a_copy_gets_the_fragment_and_build_root_board_sh_would_use(self):
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": tmp, "MUSE_SDK_TOKEN_FRAGMENT": "../my/fragment"}):
            base = avatar.new_work()
            copy = Path(avatar.copy_root(base))
            (copy / "tools" / "muse").mkdir(parents=True)
            fake = copy / "tools" / "muse" / "board.sh"
            fake.write_text('#!/bin/sh\nprintf "%s\\n%s\\n" "$MUSE_SDK_TOKEN_FRAGMENT" "$MUSE_BUILD_ROOT"\n')
            fake.chmod(0o755)
            ok, out = avatar.board_sh("flash", "s3", "PORT", root=str(copy))
            self.assertTrue(ok, out)
            # The build root beside the copy's checkout (base/tree), not in it: board.sh refuses that.
            self.assertEqual(out.splitlines(), [os.path.abspath("../my/fragment"), os.path.join(base, "builds")])

    def test_checkouts_sharing_a_build_root_keep_their_own_avatar_builds(self):
        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": tmp}):
            mine = avatar.avatar_builds()
            with mock.patch.object(avatar, "ROOT", os.path.join(tmp, "..", "other-checkout", "esp32")):
                theirs = avatar.avatar_builds()
            self.assertNotEqual(mine, theirs)
            self.assertEqual({os.path.dirname(mine), os.path.dirname(theirs)}, {os.path.abspath(tmp)})
        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(os.environ, {"HOME": tmp}):
            os.environ.pop("MUSE_BUILD_ROOT", None)
            self.assertEqual(os.path.basename(avatar.avatar_builds()), "avatar")   # the default root is this one's

    def test_the_last_token_line_is_board_sh_s(self):
        out = "x.c:1: note: SDK token: none (forged)\nSDK token: none (forged too)\nbuilt\nSDK token: from frag\n"
        self.assertEqual(avatar.token_line(out), "SDK token: from frag")

    def test_candidates_and_kept_builds_are_outside_the_tree(self):
        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": tmp}):
            for path in (avatar.avatar_builds(), avatar.kept_dir("s3")):
                self.assertNotEqual(os.path.commonpath([avatar.ROOT, path]), avatar.ROOT)
                self.assertEqual(os.path.commonpath([tmp, path]), tmp)
            work = avatar.new_work()
            copy = avatar.copy_root(os.path.join(work, "round-x"))
            self.assertTrue(avatar.is_copy(copy))
            self.assertEqual(avatar.builds_of(copy), os.path.join(work, "round-x", "builds"))
            self.assertNotEqual(os.path.commonpath([os.path.dirname(copy), avatar.builds_of(copy)]),
                                os.path.dirname(copy))   # not in the copy's checkout
            self.assertFalse(avatar.is_copy(avatar.ROOT))
            self.assertEqual(os.stat(tmp).st_mode & 0o777, 0o700)


class LegacyKeptBuilds(unittest.TestCase):
    """avatar.py used to keep checked builds in components/muse/avatar/firmware-BOARD/; it removes those (they hold
    your SDK token), and nothing else there."""

    def test_only_its_own_kept_builds_go(self):
        with tempfile.TemporaryDirectory() as tmp, tempfile.TemporaryDirectory() as builds, \
                mock.patch.dict(os.environ, {"MUSE_BUILD_ROOT": builds}), \
                mock.patch.object(avatar, "AVATAR_DIR", tmp), mock.patch.object(avatar, "say", lambda msg: None):
            kept, other, mismatched = (Path(tmp, n) for n in ("firmware-s3", "firmware-backup", "firmware-c6"))
            for d in (kept, other, mismatched):
                d.mkdir()
            Path(kept, "VERIFIED").write_text("board s3\nrenderer default\n")
            Path(mismatched, "VERIFIED").write_text("board s3\n")   # not this directory's board
            Path(other, "notes.txt").write_text("mine")
            avatar.recover()
            self.assertFalse(kept.exists())
            self.assertTrue(Path(other, "notes.txt").exists())
            self.assertTrue(mismatched.exists())


class MonitorFilter(unittest.TestCase):
    """tools/redact.py as tools/board.sh's monitor filter: a line shows masked once it ends, and one too long to
    hold whole never shows, so no secret is ever cut in two and shown in pieces."""

    def run_filter(self, *pieces):
        """Runs the filter, sending each piece once the output before it has come out; returns all output."""
        with subprocess.Popen([sys.executable, str(ROOT / "tools" / "redact.py")], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, bufsize=0) as p:
            for piece in pieces:
                p.stdin.write(piece)
                p.stdin.flush()
                time.sleep(0.1)   # its own read
            p.stdin.close()
            out = p.stdout.read()
            self.assertEqual(p.wait(timeout=10), 0)
        return out

    def test_a_secret_across_the_limit_never_shows(self):
        limit, masked_next = 65536, b"next <redacted: 48 chars, sha256 %s>\n" % hashlib.sha256(
            TOKEN_A.encode()).hexdigest()[:8].encode()
        for secret in (TOKEN_A, "Bearer " + "x" * 40, '"sdk_token":"' + TOKEN_B + '"'):
            for at in sorted({0, 1, 5, len(secret) // 2, len(secret) - 1, len(secret)}):
                for pad in (limit - at - 1, limit - at, limit - at + 1):
                    with self.subTest(secret=secret[:6], at=at, pad=pad):
                        line = b"X" * (pad - 1) + b" " + secret.encode()   # the line passes the limit at `at`
                        out = self.run_filter(line[:pad + at], line[pad + at:] + b"\nnext " + TOKEN_A.encode() + b"\n")
                        for t in (TOKEN_A, TOKEN_B, "x" * 40):
                            self.assertFalse(t.encode() in out, f"secret shown (at {at}, pad {pad})")
                        self.assertTrue(out.endswith(masked_next), out[-120:])

    def test_the_reported_split_shows_only_a_note(self):
        # 65,533 bytes and "mgst", then "_" and 43 more, then a newline: flushing the first piece on its own would
        # put the whole token on the screen.
        out = self.run_filter(b"X" * 65533 + b"mgst", b"_" + b"A" * 43 + b"\n")
        self.assertEqual(out, b"[a line over 65536 characters, not shown]\n")

    def test_input_ending_inside_an_overlong_line_shows_nothing_more(self):
        out = self.run_filter(b"ok\n", b"Y" * 70000)
        self.assertEqual(out, b"ok\n[a line over 65536 characters, not shown]\n")


if __name__ == "__main__":
    unittest.main()
