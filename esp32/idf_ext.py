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

"""Make idf.py bmgr available before Component Manager downloads BMGR."""

from contextlib import contextmanager
from pathlib import Path
import subprocess
import sys
import tempfile

from idf_py_actions.errors import FatalError


def ensure_generator(root):
    managed = root / "managed_components"
    generator = managed / "espressif__esp_board_manager/gen_bmgr_config_codes.py"

    def downloaded():
        return generator.is_file() and (managed / "espressif__esp_boards").is_dir()

    if not downloaded():
        with tempfile.TemporaryDirectory(prefix="muse-bmgr-bootstrap-") as scratch:
            subprocess.run([
                "idf.py", "-B", scratch, "-DIDF_TARGET=esp32s3",
                f"-DSDKCONFIG={Path(scratch) / 'sdkconfig'}", "-DMUSE_BMGR_BOOTSTRAP=1",
                "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-bmgr",
                "reconfigure",
            ], cwd=root, check=True)
        if not downloaded():
            raise FatalError("ESP-IDF did not download the BMGR packages")
    return generator


def board_config(path):
    values = {}
    if path.is_file():
        for line in path.read_text().splitlines():
            key, _, value = line.partition("=")
            if key in ("CONFIG_ESP_BOARD_NAME", "CONFIG_IDF_TARGET", "CONFIG_MUSE_BOARD_ID",
                       "CONFIG_MUSE_BOARD_BMGR_GENERIC"):
                values[key] = value.strip('"')
    return values


def update_build_config(root, args):
    build_dir = Path(getattr(args, "build_dir", None) or root / "build").resolve()
    selected = board_config(root / "components/gen_bmgr_codes/board_manager.defaults")
    board = selected.get("CONFIG_ESP_BOARD_NAME")
    target = selected.get("CONFIG_IDF_TARGET")
    if not board or not target:
        raise FatalError("Missing BMGR board or target. Run idf.py bmgr -b <board> again.")

    # A project-root sdkconfig can belong to the default build. A custom
    # -B selection must never invalidate another build's configuration.
    configs = [build_dir / "sdkconfig"]
    if build_dir == root / "build":
        configs.append(root / "sdkconfig")
    for config in configs:
        old = board_config(config)
        if (old.get("CONFIG_MUSE_BOARD_ID") != "bmgr_generic" and
                old.get("CONFIG_MUSE_BOARD_BMGR_GENERIC") != "y"):
            continue
        old_target = old.get("CONFIG_IDF_TARGET")
        if old_target != target:
            print(f"BMGR target changed from {old_target} to {target}. "
                  "Run idf.py fullclean or use a different -B build directory before building.")
        elif old.get("CONFIG_ESP_BOARD_NAME") != board:
            config.unlink()
            if config.parent == build_dir:
                config.with_suffix(".old").unlink(missing_ok=True)
            if not (build_dir / "sdkconfig").exists():
                (build_dir / "CMakeCache.txt").unlink(missing_ok=True)


@contextmanager
def preserve_project_config(root):
    # BMGR 0.7.6 deletes these paths even with -B. Restore them on failure
    # too, then invalidate only the selected build after successful generation.
    files = [path for path in (root / "sdkconfig", root / "build/CMakeCache.txt")
             if path.is_file() or path.is_symlink()]
    if not files:
        yield
        return
    backup = Path(tempfile.mkdtemp(prefix=".bmgr-config-", dir=root))
    saved = {}
    try:
        for path in files:
            saved[path] = path.rename(backup / path.name)
        yield
    finally:
        for path, saved_path in saved.items():
            saved_path.rename(path)
        backup.rmdir()


def action_extensions(base_actions, project_path):
    root = Path(project_path).resolve()
    extension = {"version": "1", "actions": {}}
    if "bmgr" in base_actions["actions"]:
        # BMGR 0.7.6 injects board_manager.defaults into non-BMGR builds
        # and preempts Muse's native auto-selection. Let bmgr.cmake decide.
        managed_extension = (root / "managed_components/espressif__esp_board_manager/idf_ext.py").resolve()
        callbacks = base_actions["global_action_callbacks"]
        callbacks[:] = [callback for callback in callbacks
                        if not (getattr(callback, "__name__", "") == "board_manager_global_callback"
                                and Path(callback.__code__.co_filename).resolve() == managed_extension)]
        managed_callback = base_actions["actions"]["bmgr"]["callback"]

        def bmgr_with_isolated_config(target, ctx, args, **kwargs):
            with preserve_project_config(root):
                result = managed_callback(target, ctx, args, **kwargs)
            if kwargs.get("board") and not kwargs.get("list_boards") and not kwargs.get("kconfig_only"):
                update_build_config(root, args)
            return result

        base_actions["actions"]["bmgr"]["callback"] = bmgr_with_isolated_config
        return extension

    def bmgr(target, ctx, args, board, list_boards, customer_path, amend):
        if not (board or list_boards):
            raise FatalError("Select a board with idf.py bmgr -b <board> or list boards with idf.py bmgr -l")
        options = ["-l"] if list_boards else ["-b", board]
        if customer_path:
            options += ["-c", customer_path]
        if amend:
            options += ["-a", amend]
        try:
            generator = ensure_generator(root)
            with preserve_project_config(root):
                subprocess.run([sys.executable, str(generator), "--project-dir", str(root), *options],
                               cwd=root, check=True)
            if not list_boards:
                update_build_config(root, args)
        except (OSError, subprocess.CalledProcessError) as error:
            raise FatalError(f"BMGR: {error}") from error

    extension["actions"]["bmgr"] = {
        "callback": bmgr,
        "help": "Select or list an ESP Board Manager board",
        "options": [
            {"names": ["-b", "--board"], "help": "Select a board"},
            {"names": ["-l", "--list-boards"], "is_flag": True, "help": "List available boards"},
            {"names": ["-c", "--customer-path"], "help": "Board search directory"},
            {"names": ["-a", "--amend"], "help": "Board amend directory"},
        ],
    }
    return extension
