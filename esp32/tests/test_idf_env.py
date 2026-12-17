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

"""One build is one idf.py: the build helpers take ESP-IDF's environment without its bash completion, in a UTF-8 locale.

Two ways one build can become thousands of idf.py processes on a shared build host: idf.py without a usable
UTF-8 locale sets LC_CTYPE=C.utf8 and starts itself again, forever where C.utf8 isn't usable by ESP-IDF's Python;
and ESP-IDF v6's `. export.sh` evals a script whose last part sets up bash completion by running idf.py
(`_IDF.PY_COMPLETE=bash_source idf.py`). tools/idf_env.sh sets LC_ALL=en_US.UTF-8 and takes only the script's
`export` lines. Here a made-up ESP-IDF tree whose activate.py writes the same kind of script, and whose idf.py
records each start (and starts itself again without a UTF-8 LC_ALL, or run for completion, as the real chains did):
a build through tools/board.sh or tools/muse/board.sh starts idf.py exactly once, for the build; each old way is
shown to start it more than once, so the test watches the property. A helper started inside another helper's
build is refused, and no helper sources export.sh.
"""

import getpass
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

ACTIVATE = textwrap.dedent('''\
    import getpass, os, sys, tempfile
    idf = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    # where ESP-IDF's activate.py writes its script: a directory named for the user in the temporary directory, taken
    # as it is when it's there already (tools/export_utils/shell_types.py)
    shared = os.path.join(tempfile.gettempdir(), "esp_idf_activate_" + getpass.getuser())
    os.makedirs(shared, exist_ok=True)
    fd, path = tempfile.mkstemp(prefix="activate_", dir=shared)
    if os.environ.get("IDF_TEST_SCRIPTS"):
        with open(os.environ["IDF_TEST_SCRIPTS"], "a") as f:
            f.write(path + "\\n")
    with os.fdopen(fd, "w") as f:
        f.write("idf_deactivate_unused=1\\n")
        f.write('export IDF_PATH="%s"\\n' % idf)
        f.write('export PATH="%s/tools:$PATH"\\n' % idf)
        f.write('export ESP_IDF_VERSION="6.0"\\n')
        if os.environ.get("IDF_TEST_PLANT"):
            # a line someone who could swap the script would write: an export, then any command
            f.write('export IDF_TEST_X=1; touch "%s"\\n' % os.environ["IDF_TEST_PLANT"])
            # then plain exports well past a pipe's buffer
            for i in range(int(os.environ.get("IDF_TEST_PAD", "0"))):
                f.write('export IDF_TEST_PAD_%d="%s"\\n' % (i, "x" * 100))
        # what ESP-IDF's BashShell.autocompletion() writes: it runs idf.py
        f.write('if ! eval "$(env LANG=en _IDF.PY_COMPLETE=bash_source idf.py)"\\nthen\\n  echo warn\\nfi\\n')
        f.write('echo "Done! You can now compile ESP-IDF projects."\\n')
    print(". " + path)
''')

IDF_PY = textwrap.dedent('''\
    #!/usr/bin/env python3
    import os, subprocess, sys
    log = os.environ["IDF_TEST_LOG"]
    complete = os.environ.get("_IDF.PY_COMPLETE")
    usable = os.environ.get("LC_ALL", "").lower().replace("-", "") in ("en_us.utf8",)
    with open(log, "a") as f:
        f.write(("complete " if complete else "run " if usable else "respawn ") + " ".join(sys.argv[1:]) + "\\n")
    depth = int(os.environ.get("IDF_TEST_DEPTH", "0"))
    if not usable and not complete:
        # what idf.py does without a usable UTF-8 locale: LC_CTYPE=C.utf8 and start again (here C.utf8 is no
        # better, as on some hosts; bounded)
        if depth < 3:
            env = dict(os.environ, LC_CTYPE="C.utf8", IDF_TEST_DEPTH=str(depth + 1))
            sys.exit(subprocess.run([sys.argv[0]] + sys.argv[1:], env=env).returncode)
        sys.exit(1)
    if complete:
        # the completion chain: each completion run starts another (bounded here)
        if depth < 3:
            env = dict(os.environ, IDF_TEST_DEPTH=str(depth + 1))
            subprocess.run([sys.argv[0]], env=env)
        sys.exit(0)
    if "-B" in sys.argv:
        # the build directory and, for a build, its app image (no SDK token: the helpers check what it holds)
        b = sys.argv[sys.argv.index("-B") + 1]
        os.makedirs(b, exist_ok=True)
        if "build" in sys.argv:
            open(os.path.join(b, "muse-gadget.bin"), "wb").close()
''')

EXPORT_SH = textwrap.dedent('''\
    idf_path=$(dirname "${BASH_SOURCE[0]}")
    . "${idf_path}/tools/detect_python.sh"
    idf_exports=$("$ESP_PYTHON" "${idf_path}/tools/activate.py" --export --shell bash)
    eval "${idf_exports}"
''')


class OneBuildOneIdf(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.home = self.tmp / "home"
        idf = self.home / "esp" / "esp-idf-v6.0.3"
        (idf / "tools").mkdir(parents=True)
        (idf / "export.sh").write_text(EXPORT_SH)
        (idf / "tools" / "activate.py").write_text(ACTIVATE)
        (idf / "tools" / "idf_tools.py").write_text("")
        (idf / "tools" / "detect_python.sh").write_text("ESP_PYTHON=python3\n")
        idf_py = idf / "tools" / "idf.py"
        idf_py.write_text(IDF_PY)
        idf_py.chmod(idf_py.stat().st_mode | stat.S_IXUSR)
        self.idf = idf
        # a copy of the helpers (tools/muse/board.sh clears managed_components/ in its tree), in a checkout of its
        # own: the builds (MUSE_BUILD_ROOT) go outside it
        self.proj = self.tmp / "sdk" / "esp32"
        for rel in ("tools/board.sh", "tools/idf_env.sh", "tools/muse/board.sh", "tools/sdk_token.sh",
                    "tools/sdkconfig.no_sdk_token"):
            (self.proj / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / rel, self.proj / rel)
        self.log = self.tmp / "idf.log"
        (self.tmp / "t").mkdir()
        self.env = {
            "HOME": str(self.home), "PATH": "/usr/bin:/bin", "TMPDIR": str(self.tmp / "t"),
            "IDF_TEST_LOG": str(self.log), "MUSE_BUILD_ROOT": str(self.tmp / "builds"),
            "MUSE_SDK_TOKEN_FRAGMENT": str(self.tmp / "no-token"), "LANG": "C",
        }

    def starts(self):
        return self.log.read_text().splitlines() if self.log.exists() else []

    def run_helper(self, *args, extra=None):
        env = dict(self.env, **(extra or {}))
        return subprocess.run(["bash", *args], cwd=self.proj, env=env, capture_output=True, text=True, timeout=60)

    def test_board_sh_build_starts_idf_py_once(self):
        r = self.run_helper("tools/board.sh", "devkit", "build")
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        starts = self.starts()
        self.assertEqual(len(starts), 1, starts)
        self.assertTrue(starts[0].startswith("run ") and starts[0].endswith(" build"), starts)

    def test_muse_board_sh_build_starts_idf_py_once(self):
        r = self.run_helper("tools/muse/board.sh", "build", "s3")
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        starts = self.starts()
        self.assertEqual(len(starts), 1, starts)
        self.assertTrue(starts[0].startswith("run ") and starts[0].endswith(" build"), starts)

    def test_activation_takes_only_the_exports(self):
        r = subprocess.run(["bash", "-c", '. tools/idf_env.sh; idf_env_activate "" && command -v idf.py && '
                            'echo "IDF_PATH=$IDF_PATH"; echo "VER=${ESP_IDF_VERSION:-}"; '
                            'echo "LEFT=$(ls "$TMPDIR" | wc -l)"'],
                           cwd=self.proj, env=self.env, capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(str(self.idf / "tools" / "idf.py"), r.stdout)
        self.assertIn(f"IDF_PATH={self.idf}", r.stdout)
        self.assertIn("VER=6.0", r.stdout)
        self.assertIn("LEFT=0", r.stdout)       # the activate script is removed
        self.assertNotIn("Done!", r.stdout)     # nothing but the exports ran
        self.assertEqual(self.starts(), [])     # no completion idf.py

    def test_planted_export_sh_starts_more_than_once(self):
        # the old way, `. export.sh`: the completion chain starts idf.py again and again
        r = subprocess.run(["bash", "-c", f'. "{self.idf}/export.sh" >/dev/null 2>&1; true'],
                           cwd=self.proj, env=self.env, capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertGreater(len([s for s in self.starts() if s.startswith("complete")]), 1, self.starts())

    def test_planted_no_locale_starts_more_than_once(self):
        # idf.py without a usable UTF-8 locale (LANG=C, no LC_ALL): it starts itself again and again
        subprocess.run([str(self.idf / "tools" / "idf.py"), "-B", str(self.tmp / "b"), "build"], cwd=self.proj,
                       env=self.env, capture_output=True, text=True, timeout=60)
        self.assertGreater(len([s for s in self.starts() if s.startswith("respawn")]), 1, self.starts())

    def test_the_helpers_set_a_utf8_locale(self):
        r = self.run_helper("tools/board.sh", "devkit", "build", extra={"LC_ALL": "C"})
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertEqual([s.split()[0] for s in self.starts()], ["run"])

    def test_a_helper_inside_another_build_is_refused(self):
        r = self.run_helper("tools/board.sh", "devkit", "build", extra={"IDF_ENV_HELPER": "12345"})
        self.assertEqual(r.returncode, 3, r.stderr + r.stdout)
        self.assertIn("inside another build", r.stderr)
        self.assertEqual(self.starts(), [])

    def test_activation_writes_no_script_in_the_shared_temporary_directory(self):
        # another account can create activate.py's esp_idf_activate_<user> first and swap the script in it
        shared = self.tmp / "t" / ("esp_idf_activate_" + getpass.getuser())
        shared.mkdir(mode=0o777)
        os.chmod(shared, 0o777)
        scripts = self.tmp / "scripts.log"
        r = self.run_helper("tools/board.sh", "devkit", "build", extra={"IDF_TEST_SCRIPTS": str(scripts)})
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        written = scripts.read_text().splitlines()
        self.assertEqual(len(written), 1, written)
        self.assertFalse(Path(written[0]).is_relative_to(shared), written)
        self.assertEqual(list(shared.iterdir()), [])

    def test_an_export_line_that_runs_a_command_stops_activation(self):
        mark = self.tmp / "ran"
        r = subprocess.run(["bash", "-c", '. tools/idf_env.sh; idf_env_activate ""; echo "rc=$?"; '
                            'command -v idf.py || echo "no idf.py"'],
                           cwd=self.proj, env=dict(self.env, IDF_TEST_PLANT=str(mark)), capture_output=True,
                           text=True, timeout=60)
        self.assertFalse(mark.exists(), "the planted command ran")
        self.assertIn("rc=1", r.stdout)
        self.assertIn("no idf.py", r.stdout)

    def test_a_planted_command_ahead_of_many_exports_stops_activation_under_pipefail(self):
        # the helpers run with pipefail: the check must not pass because its reader stopped early
        mark = self.tmp / "ran"
        r = subprocess.run(["bash", "-c", 'set -o pipefail; . tools/idf_env.sh; idf_env_activate ""; echo "rc=$?"'],
                           cwd=self.proj, env=dict(self.env, IDF_TEST_PLANT=str(mark), IDF_TEST_PAD="3000"),
                           capture_output=True, text=True, timeout=60)
        self.assertFalse(mark.exists(), "the planted command ran")
        self.assertIn("rc=1", r.stdout)

    @unittest.skipUnless(os.path.isdir("/proc/self"), "counts idf.py by /proc/PID/cwd")
    def test_the_guard_counts_builds_of_a_tree_reached_through_a_link(self):
        real = self.tmp / "real"
        real.mkdir()
        link = self.tmp / "link"
        link.symlink_to(real)
        sleeper = self.tmp / "other" / "tools" / "idf.py"   # an idf.py still running for the tree
        sleeper.parent.mkdir(parents=True)
        sleeper.write_text("import time\ntime.sleep(120)\n")
        procs = [subprocess.Popen([sys.executable, str(sleeper)], cwd=real) for _ in range(2)]
        for p in procs:
            self.addCleanup(p.wait)
            self.addCleanup(p.kill)
        r = subprocess.run(["bash", "-c", '. tools/idf_env.sh; idf_env_guard "$1"', "_", str(link)],
                           cwd=self.proj, env=dict(self.env, IDF_ENV_MAX_IDF="1"), capture_output=True, text=True,
                           timeout=60)
        self.assertEqual(r.returncode, 3, r.stderr + r.stdout)
        self.assertIn("2 idf.py processes of yours", r.stderr)

    def test_no_helper_sources_export_sh(self):
        sourced = re.compile(r'^\s*(\.|source)\s+[^#\n]*export\.sh', re.M)
        found = [str(p.relative_to(ROOT)) for p in (ROOT / "tools").rglob("*.sh")
                 if sourced.search(p.read_text(errors="replace"))]
        self.assertEqual(found, [], "these source ESP-IDF's export.sh: use tools/idf_env.sh")


if __name__ == "__main__":
    unittest.main()
