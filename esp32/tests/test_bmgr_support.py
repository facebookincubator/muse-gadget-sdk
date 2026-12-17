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

"""Run Muse's CMake selection and idf.py hooks without an ESP-IDF installation."""

from contextlib import redirect_stdout
import importlib.util
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
GENERIC = 'CONFIG_MUSE_BOARD_ID="bmgr_generic"'
OVERLAY = "devices/sdkconfig.muse-bmgr"


def board_config(board, target):
    return f'CONFIG_ESP_BOARD_NAME="{board}"\nCONFIG_IDF_TARGET="{target}"\n'


class BmgrProject(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.build = self.root / "build"
        self.generated = self.root / "components/gen_bmgr_codes/board_manager.defaults"
        self.generated.parent.mkdir(parents=True)
        self.generated.write_text(board_config("new", "esp32s3"))


class BmgrDefaultsTests(BmgrProject):
    def configure(self, defaults="", *, external=False, bootstrap=False, target="", env_defaults="", env_target=""):
        script = self.root / "test.cmake"
        output = self.root / "result.txt"
        script.write_text(f"""
cmake_minimum_required(VERSION 3.16)
set(GADGET_SOURCE_DIR "{self.root}")
set(CMAKE_SOURCE_DIR "{self.root / 'product' if external else self.root}")
set(SDKCONFIG "{self.build / 'sdkconfig'}")
set(SDKCONFIG_DEFAULTS "{defaults}")
set(IDF_TARGET "{target}")
set(MUSE_BMGR_BOOTSTRAP {"ON" if bootstrap else "OFF"})
include("{ROOT / 'cmake/bmgr.cmake'}")
file(WRITE "{output}" "${{MUSE_BMGR_GENERATED}}\n${{IDF_TARGET}}\n${{EXCLUDE_COMPONENTS}}\n${{SDKCONFIG_DEFAULTS}}")
""")
        env = dict(os.environ, SDKCONFIG_DEFAULTS=env_defaults, IDF_TARGET=env_target)
        subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True, check=True,
                       timeout=10, env=env)
        return output.read_text().split("\n")

    def test_native_selection_uses_generic_overlay_and_generated_target(self):
        expected = ["ON", "esp32s3", "", f"sdkconfig.defaults;{self.generated};devices/sdkconfig.muse;{OVERLAY}"]
        self.assertEqual(self.configure(), expected)
        self.build.mkdir()
        (self.build / "sdkconfig").write_text(GENERIC + "\n" + self.generated.read_text())
        self.assertEqual(self.configure(), expected)

    def test_explicit_defaults_insert_generated_file_once(self):
        defaults = f"{self.generated};sdkconfig.defaults;{OVERLAY};components/gen_bmgr_codes/board_manager.defaults"
        self.assertEqual(self.configure(defaults), ["ON", "esp32s3", "", f"sdkconfig.defaults;{self.generated};{OVERLAY}"])
        self.assertEqual(self.configure(env_defaults=OVERLAY), ["ON", "esp32s3", "", f"{self.generated};{OVERLAY}"])

    def test_legacy_link_external_and_bootstrap_exclude_generated_component(self):
        for defaults, kwargs in (
            ("sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-espressif-box-3", {}),
            ("sdkconfig.defaults", {}),
            ("", {"env_defaults": "sdkconfig.defaults"}),
            ("", {"external": True}),
            (OVERLAY, {"bootstrap": True}),
        ):
            with self.subTest(defaults=defaults, **kwargs):
                self.assertEqual(self.configure(defaults, **kwargs), ["OFF", "", "gen_bmgr_codes", defaults])

    def test_native_selection_respects_existing_legacy_and_link_configs(self):
        self.build.mkdir()
        for marker in ('CONFIG_MUSE_BOARD_ID="custom-board"', 'CONFIG_MUSE_BOARD_ID="espressif_box_3"',
                       "CONFIG_MUSE_BOARD_NONE=y"):
            with self.subTest(marker=marker):
                (self.build / "sdkconfig").write_text(marker + "\n" + board_config("old", "esp32s3"))
                self.assertEqual(self.configure(), ["OFF", "", "gen_bmgr_codes", ""])

    def test_missing_selection(self):
        self.generated.unlink()
        self.assertEqual(self.configure(), ["OFF", "", "gen_bmgr_codes", ""])
        with self.assertRaises(subprocess.CalledProcessError) as error:
            self.configure(OVERLAY)
        self.assertIn("idf.py bmgr -b", error.exception.stderr)

    def test_stale_board_rejected(self):
        self.build.mkdir()
        (self.build / "sdkconfig").write_text(GENERIC + "\n" + board_config("old", "esp32s3"))
        for defaults in ("", OVERLAY):
            with self.subTest(defaults=defaults), self.assertRaises(subprocess.CalledProcessError) as error:
                self.configure(defaults)
            message = " ".join(error.exception.stderr.split())
            self.assertIn('CONFIG_ESP_BOARD_NAME="old"', message)
            self.assertIn("new", message)
            self.assertIn("idf.py fullclean", message)

    def test_target_mismatch_rejected(self):
        for key in ("target", "env_target"):
            with self.subTest(key=key), self.assertRaises(subprocess.CalledProcessError) as error:
                self.configure(**{key: "esp32p4"})
            message = " ".join(error.exception.stderr.split())
            self.assertIn("IDF_TARGET=esp32s3", message)
            self.assertIn("idf.py fullclean", message)


class BmgrExtensionTests(BmgrProject):
    def setUp(self):
        super().setUp()
        spec = importlib.util.spec_from_file_location("muse_idf_ext", ROOT / "idf_ext.py")
        self.extension = importlib.util.module_from_spec(spec)
        with patch.dict(sys.modules, {"idf_py_actions.errors": SimpleNamespace(FatalError=RuntimeError)}):
            spec.loader.exec_module(self.extension)
        self.managed = self.root / "managed_components"
        self.component = self.managed / "espressif__esp_board_manager"

    def managed_action(self, callback):
        namespace = {}
        exec(compile("def board_manager_global_callback(): pass", str(self.component / "idf_ext.py"), "exec"),
             namespace)
        base = {"actions": {"bmgr": {"callback": callback}},
                "global_action_callbacks": [namespace["board_manager_global_callback"], callback]}
        self.extension.action_extensions(base, self.root)
        self.assertEqual(base["global_action_callbacks"], [callback])
        return base["actions"]["bmgr"]["callback"]

    def seed_build(self, directory, marker=GENERIC, board="old", target="esp32s3"):
        directory.mkdir()
        files = {"sdkconfig": marker + "\n" + board_config(board, target),
                 "sdkconfig.old": "backup", "CMakeCache.txt": "cache"}
        for name, data in files.items():
            (directory / name).write_text(data)
        return files

    def test_managed_switch_cleans_only_active_generic_build(self):
        other = self.root / "custom"
        self.seed_build(other)
        self.seed_build(self.build)
        root_config = self.root / "sdkconfig"
        root_config.write_text("CONFIG_MUSE_BOARD_NONE=y\n")
        self.generated.write_text(board_config("old", "esp32s3"))

        def generate(*args, **kwargs):
            self.assertFalse(root_config.exists())
            self.assertFalse((self.build / "CMakeCache.txt").exists())
            self.generated.write_text(board_config("new", "esp32s3"))

        self.managed_action(generate)("bmgr", None, SimpleNamespace(build_dir=str(other)), board="new")
        self.assertEqual(list(other.iterdir()), [])
        self.assertEqual(root_config.read_text(), "CONFIG_MUSE_BOARD_NONE=y\n")
        self.assertEqual((self.build / "CMakeCache.txt").read_text(), "cache")

    def test_default_build_switch_discards_stale_cache_and_generic_config(self):
        self.seed_build(self.build, marker="CONFIG_MUSE_BOARD_BMGR_GENERIC=y")
        (self.root / "sdkconfig").write_text((self.build / "sdkconfig").read_text())
        self.managed_action(lambda *a, **kw: None)("bmgr", None, SimpleNamespace(), board="new")
        self.assertEqual(list(self.build.iterdir()), [])
        self.assertFalse((self.root / "sdkconfig").exists())

    def test_same_board_legacy_and_link_keep_build_files(self):
        action = self.managed_action(lambda *a, **kw: None)
        for marker, board in ((GENERIC, "new"), ('CONFIG_MUSE_BOARD_ID="legacy"', "old"),
                              ("CONFIG_MUSE_BOARD_NONE=y", "old")):
            with self.subTest(marker=marker):
                directory = self.root / marker.split("=")[0] / board
                directory.parent.mkdir(exist_ok=True)
                files = self.seed_build(directory, marker, board)
                action("bmgr", None, SimpleNamespace(build_dir=directory), board="new")
                for name, data in files.items():
                    self.assertEqual((directory / name).read_text(), data)

    def test_cross_target_warns_and_preserves_config(self):
        files = self.seed_build(self.build, target="esp32p4")
        with redirect_stdout(io.StringIO()) as output:
            self.managed_action(lambda *a, **kw: None)("bmgr", None, SimpleNamespace(), board="new")
        self.assertIn("from esp32p4 to esp32s3", output.getvalue())
        self.assertIn("idf.py fullclean", output.getvalue())
        self.assertIn("-B", output.getvalue())
        for name, data in files.items():
            self.assertEqual((self.build / name).read_text(), data)

    def test_failed_selection_restores_root_files(self):
        self.seed_build(self.build)
        (self.root / "sdkconfig").write_text("saved")

        def fail(*args, **kwargs):
            raise RuntimeError("generation failed")

        with self.assertRaisesRegex(RuntimeError, "generation failed"):
            self.managed_action(fail)("bmgr", None, SimpleNamespace(), board="new")
        self.assertEqual((self.root / "sdkconfig").read_text(), "saved")
        self.assertEqual((self.build / "CMakeCache.txt").read_text(), "cache")

    def test_bootstrap_uses_system_temp_then_switches_custom_build(self):
        directory = self.root / "custom"
        files = self.seed_build(directory)
        self.generated.unlink()
        generator = self.component / "gen_bmgr_config_codes.py"

        def run(command, *, cwd, check):
            self.assertEqual(cwd, self.root)
            if command[0] == "idf.py":
                scratch = Path(command[command.index("-B") + 1])
                self.assertEqual(scratch.parent, Path(tempfile.gettempdir()))
                self.assertTrue(scratch.name.startswith("muse-bmgr-bootstrap-"))
                self.assertIn("-DIDF_TARGET=esp32s3", command)
                self.assertNotIn("--preview", command)
                self.assertIn(f"-DSDKCONFIG={scratch / 'sdkconfig'}", command)
                self.component.mkdir(parents=True)
                generator.touch()
                (self.managed / "espressif__esp_boards").mkdir()
            else:
                self.assertEqual(command[1], str(generator))
                self.assertEqual(command[-2:], ["-b", "new"])
                self.assertEqual({p.name: p.read_text() for p in directory.iterdir()}, files)
                self.generated.write_text(board_config("new", "esp32s3"))

        action = self.extension.action_extensions({"actions": {}}, self.root)["actions"]["bmgr"]["callback"]
        with patch.object(self.extension.subprocess, "run", side_effect=run) as runner:
            action("bmgr", None, SimpleNamespace(build_dir=directory), "new", False, None, None)
        self.assertEqual(runner.call_count, 2)
        self.assertFalse(self.build.exists())
        self.assertEqual(list(directory.iterdir()), [])
