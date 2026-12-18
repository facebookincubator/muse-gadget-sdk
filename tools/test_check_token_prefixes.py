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
"""check_token_prefixes.py against small repositories made here: what it refuses and what it lets through.

    python3 tools/test_check_token_prefixes.py
"""
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

CHECK = os.path.join(os.path.dirname(os.path.abspath(__file__)), "check_token_prefixes.py")
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def checker():
    spec = importlib.util.spec_from_file_location("check_token_prefixes", CHECK)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def repo(test, files):
    """A git repository holding FILES ({path: text}), removed after TEST; its directory returned."""
    d = tempfile.mkdtemp(prefix="token-prefixes-")
    test.addCleanup(shutil.rmtree, d, True)
    for path, text in files.items():
        p = os.path.join(d, path)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(text)
    subprocess.run(["git", "init", "-q", d], check=True)
    subprocess.run(["git", "-C", d, "add", "-A"], check=True)
    return d


def check(d):
    r = subprocess.run([sys.executable, CHECK, d], capture_output=True, text=True)
    return r.returncode, r.stdout


class TokenPrefixes(unittest.TestCase):
    def test_code_name_with_a_credential_prefix_fails(self):
        rc, out = check(repo(self, {"src/a.c": "int ok;\nstatic int mga_len(void) { return 0; }\n"}))
        self.assertEqual(rc, 1)
        self.assertIn("src/a.c:2: mga_len", out)

    def test_file_name_with_a_credential_prefix_fails(self):
        rc, out = check(repo(self, {"src/MGST_store.h": "#pragma once\n"}))
        self.assertEqual(rc, 1)
        self.assertIn("src/MGST_store.h", out)

    def test_names_in_each_kind_of_code_and_directories_fail(self):
        rc, out = check(repo(self, {"tools/a.py": "MGR_TIMEOUT = 3\n",
                              "tools/b.sh": "mgst_path=/tmp/x\n",
                              "web/c.js": "const mga_cache = {};\n",
                              "esp32/d.h": "#define MGA_HEADER 1\n",
                              "mgr_tools/e.txt": "notes\n"}))
        self.assertEqual(rc, 1)
        for hit in ("tools/a.py:1: MGR_TIMEOUT", "tools/b.sh:1: mgst_path", "web/c.js:1: mga_cache",
                    "esp32/d.h:1: MGA_HEADER", "mgr_tools/e.txt: mgr_tools"):
            self.assertIn(hit, out)

    def test_names_in_kconfig_yaml_gradle_html_and_devicetree_fail(self):
        kinds = {"esp32/main/Kconfig.projbuild": ("menu \"x\"\n    config MGST_FRAGMENT\n        bool \"y\"\nendmenu\n", 2,
                                                  "MGST_FRAGMENT"),
                 "zephyr/Kconfig": ("config MGA_RETRY\n\tint \"retries\"\n", 1, "MGA_RETRY"),
                 ".github/workflows/ci.yml": ("jobs:\n  mgr_build:\n    runs-on: ubuntu-latest\n", 2, "mgr_build"),
                 "tools/c.yaml": ("env:\n  MGST_HOME: /tmp/x\n", 2, "MGST_HOME"),
                 "android/app/build.gradle.kts": ("val mga_flavor = \"lite\"\n", 1, "mga_flavor"),
                 "android/build.gradle": ("def mgr_version = '1.0'\n", 1, "mgr_version"),
                 "web-flasher/index.html": ("<script>\nconst mgst_board = null;\n</script>\n", 2, "mgst_board"),
                 "zephyr/boards/b.overlay": ("/ {\n\tmga_led: led { };\n};\n", 2, "mga_led"),
                 "zephyr/dts/b.dts": ("/ {\n\tmgr_node { };\n};\n", 2, "mgr_node")}
        for path, (text, line, name) in kinds.items():
            with self.subTest(path=path):
                rc, out = check(repo(self, {path: text}))
                self.assertEqual(rc, 1, out)
                self.assertIn(f"{path}:{line}: {name}", out)

    def test_token_values_and_prose_in_those_files_pass(self):
        rc, out = check(repo(self, {"esp32/Kconfig": 'config SDK_TOKEN\n\tstring "mgst_... token"\n\thelp\n'
                                                     '\t  mgst_example goes here\n',
                              ".github/workflows/ci.yml": "env:\n  TOKEN: mgst_fake-token\n  X: \"mga_x\"\n",
                              "android/build.gradle": 'def token = "mgr_example" // mga_comment\n',
                              "web-flasher/index.html": '<input placeholder="mgst_...">\n',
                              "zephyr/b.overlay": '/ { label = "mga_x"; /* mgr_c */ };\n'}))
        self.assertEqual(rc, 0, out)

    def test_token_strings_comments_prose_and_mid_name_matches_pass(self):
        rc, out = check(repo(self, {"src/a.c": 'const char *t = "mgst_fake-token"; /* mgr_refresh in a comment */\n'
                                               "// mga_access too\nint mcumgr_params;\n",
                              "tools/a.py": 'TOKEN = "mga_example"  # mgr_example\nmcumgr_params = 1\n',
                              "README.md": "A device token looks like `mga_example`.\n\n    mgst_dir=/tmp/x\n",
                              "protocols/test-vectors/v.py": "mga_vector = 1\n"}))
        self.assertEqual(rc, 0, out)


class Vendored(unittest.TestCase):
    def test_a_vendored_tree_is_not_checked_but_the_same_name_in_first_party_code_is(self):
        vendored = next(p for p in checker().VENDORED if p.endswith("/"))
        name = "static int mgr_state;\n"
        rc, out = check(repo(self, {vendored + "src/a.c": name}))
        self.assertEqual(rc, 0, out)
        rc, out = check(repo(self, {vendored + "src/a.c": name, "src/glue.c": name}))
        self.assertEqual(rc, 1)
        self.assertIn("src/glue.c:1: mgr_state", out)
        self.assertNotIn(vendored, out)

    def test_every_vendored_entry_is_in_this_repository(self):
        # The list stays the reviewed one: an entry whose tree moved or went names nothing.
        tracked = subprocess.run(["git", "-C", REPO, "ls-files"], capture_output=True, text=True, check=True).stdout
        tracked = tracked.splitlines()
        for entry in checker().VENDORED:
            self.assertTrue(any(f == entry or (entry.endswith("/") and f.startswith(entry)) for f in tracked), entry)


class Links(unittest.TestCase):
    def test_a_tracked_link_is_never_read(self):
        outside = tempfile.mkdtemp(prefix="token-prefixes-outside-")
        self.addCleanup(shutil.rmtree, outside, True)
        with open(os.path.join(outside, "token"), "w") as f:
            f.write("mga_not_code_at_all\n")
        d = repo(self, {"README.md": "\n"})
        os.symlink(os.path.join(outside, "token"), os.path.join(d, "a.c"))
        subprocess.run(["git", "-C", d, "add", "-A"], check=True)
        rc, out = check(d)
        self.assertEqual(rc, 0, out)
        self.assertNotIn("mga_not_code_at_all", out)


if __name__ == "__main__":
    unittest.main()
