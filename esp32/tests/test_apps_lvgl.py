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

"""LVGL's own functions for apps (the gadget's "lvgl" import module): the
generated table and headers are current and from the LVGL the firmware pins;
an app written with LVGL's calls builds against that release's headers and
imports only what the gadget serves; build.py names what it doesn't.

The firmware side (muse_apps_lvgl.c against real LVGL: conversions, checks
and traps) is the simulator's muse_apps_lvgl ctest."""

import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SDK = ROOT / "components/muse_apps/sdk"
CAPS = json.loads((SDK / "api/lvgl.capabilities.json").read_text())


def have_wasm_compiler():
    for d in (os.environ.get("WASI_SDK"), os.path.expanduser("~/wasi-sdk"), "/opt/wasi-sdk"):
        if d and (Path(d) / "bin" / "clang").exists():
            return True
    return importlib.util.find_spec("ziglang") is not None


def pinned_lvgl():
    """An LVGL tree at the firmware's pin: a Muse build's managed component, or $GADGET_LVGL."""
    for d in (ROOT / "managed_components/lvgl__lvgl", os.environ.get("GADGET_LVGL")):
        if d and (Path(d) / "lvgl.h").exists():
            return Path(d)
    return None


def build(*args):
    return subprocess.run([sys.executable, str(SDK / "build.py"), *map(str, args)],
                          capture_output=True, text=True, cwd=ROOT)


class AppsLvglTest(unittest.TestCase):
    def test_capabilities_name_the_pinned_lvgl(self):
        manifest = (ROOT / "components/muse/idf_component.yml").read_text()
        pin = re.search(r"lvgl/lvgl:\s*\n\s*version:\s*\"([^\"]+)\"", manifest).group(1)
        self.assertEqual(pin, CAPS["lvgl"], "the LVGL pin moved: run gen_lvgl.py")

    def test_generated_files_are_current(self):
        """Read again from the pinned LVGL, the table, imports, font stand-ins and capabilities are the same."""
        if not have_wasm_compiler():
            self.skipTest("no wasm compiler (set WASI_SDK, or run with a Python that has ziglang)")
        lvgl = pinned_lvgl()
        if not lvgl:
            self.skipTest("configure a Muse LVGL build to fetch the pinned LVGL source")
        r = subprocess.run([sys.executable, str(SDK / "api/gen_lvgl.py"), "--lvgl", str(lvgl), "--check"],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_an_lvgl_app_builds_and_imports_only_what_the_gadget_serves(self):
        if not have_wasm_compiler():
            self.skipTest("no wasm compiler (set WASI_SDK, or run with a Python that has ziglang)")
        lvgl = pinned_lvgl()
        if not lvgl:
            self.skipTest("configure a Muse LVGL build to fetch the pinned LVGL source")
        sys.path.insert(0, str(SDK))
        try:
            from build import read_module, wamr_to_wasm
        finally:
            sys.path.remove(str(SDK))
        for example, app in (("stopwatch_lvgl", "stopwatch-lvgl"), ("charts_lvgl", "signals")):
            with self.subTest(example), tempfile.TemporaryDirectory() as d:
                out = Path(d) / (example + ".wasm")
                r = build(SDK / "examples" / (example + ".c"), "-o", out, "--lvgl", lvgl)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertNotIn("warning", r.stderr)
                imports, exports, customs = read_module(out.read_bytes())
                lvgl_imports = {(n, p, res) for m, n, _, p, res in imports if m == "lvgl"}
                self.assertTrue(lvgl_imports)
                for name, params, results in lvgl_imports:
                    self.assertEqual((params, results), wamr_to_wasm(CAPS["functions"][name]), name)
                self.assertEqual({m for m, *_ in imports}, {"gadget", "lvgl"})
                self.assertIn("on_start", exports)
                self.assertEqual(json.loads(customs["gadget.manifest"].rstrip(b"\0"))["name"], app)

    def test_the_guides_lvgl_app_builds_as_muse_builds_it(self):
        """MUSE.md's files and LVGL example, with lvgl.capabilities.json as the gadget serves it (app.api:
        the functions, the headers' digests' starts and lvgl_app's files): build.py needs nothing else."""
        if not have_wasm_compiler():
            self.skipTest("no wasm compiler (set WASI_SDK, or run with a Python that has ziglang)")
        lvgl = pinned_lvgl()
        if not lvgl:
            self.skipTest("configure a Muse LVGL build to fetch the pinned LVGL source")
        guide = (SDK / "MUSE.md").read_text()
        served = {"lvgl": CAPS["lvgl"], "module": "lvgl", "functions": CAPS["functions"],
                  "headers": {p: d[:16] for p, d in CAPS["headers"].items()},
                  "files": {n: (SDK / "lvgl_app" / n).read_text()
                            for n in ("lv_conf.h", "lvgl.h", "gadget_lvgl.c", "gadget_lvgl_support.c")}}
        with tempfile.TemporaryDirectory() as d:
            folder = Path(d)
            for name, lang in (("gadget.h", "c"), ("build.py", "python")):
                body = re.search(r"<!-- BEGIN %s -->\n```%s\n(.*?)\n```\n<!-- END %s -->"
                                 % (re.escape(name), lang, re.escape(name)), guide, re.S).group(1)
                (folder / name).write_text(body + "\n")
            (folder / "lvgl.capabilities.json").write_text(json.dumps(served))
            app = folder / "seconds"
            app.mkdir()
            example = re.search(r"### LVGL's own API.*?```c\n(.*?)\n```", guide, re.S).group(1)
            (app / "seconds.c").write_text(example + "\n")
            env = dict(os.environ, HOME=str(folder))   # its own cache: lvgl_app's files from the JSON
            r = subprocess.run([sys.executable, str(folder / "build.py"), str(app), "--lvgl", lvgl],
                               capture_output=True, text=True, env=env)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertNotIn("warning", r.stderr)
            self.assertTrue((app / "app.wasm").exists())
            self.assertTrue(list((folder / ".cache/muse-gadget-sdk").glob("lvgl-app-*/gadget_lvgl_support.c")))

    def test_build_names_lvgl_calls_the_gadget_doesnt_serve(self):
        if not have_wasm_compiler():
            self.skipTest("no wasm compiler (set WASI_SDK, or run with a Python that has ziglang)")
        lvgl = pinned_lvgl()
        if not lvgl:
            self.skipTest("configure a Muse LVGL build to fetch the pinned LVGL source")
        cases = {
            "a widget it doesn't serve": ("GADGET_EXPORT(on_start) void on_start(void) {\n"
                                          "    lv_menu_create(lv_screen_active());\n}\n",
                                          "lv_menu_create: not among the LVGL"),
            "another signature": ('__attribute__((import_module("lvgl"), import_name("lv_obj_create"))) '
                                  "void make(int, int);\n"
                                  "GADGET_EXPORT(on_start) void on_start(void) { make(1, 2); }\n",
                                  "the gadget's is"),
            "a drop shadow (an unclipped layer the object's size)": (
                "GADGET_EXPORT(on_start) void on_start(void) {\n"
                "    lv_obj_set_style_drop_shadow_opa(lv_screen_active(), LV_OPA_50, 0);\n}\n",
                "lv_obj_set_style_drop_shadow_opa: not among the LVGL"),
            "a blur (rows copied past a short layer)": (
                "GADGET_EXPORT(on_start) void on_start(void) {\n"
                "    lv_obj_set_style_blur_radius(lv_screen_active(), 24, 0);\n}\n",
                "lv_obj_set_style_blur_radius: not among the LVGL"),
            "a function LVGL has but the gadget doesn't serve": (
                '__attribute__((import_module("lvgl"), import_name("lv_obj_dump_tree"))) void make(void);\n'
                "GADGET_EXPORT(on_start) void on_start(void) { make(); }\n",
                "doesn't serve"),
        }
        with tempfile.TemporaryDirectory() as d:
            for what, (body, message) in cases.items():
                with self.subTest(what):
                    src, out = Path(d) / "t.c", Path(d) / "t.wasm"
                    src.write_text('#include "gadget.h"\n#include "lvgl.h"\n'
                                   'GADGET_MANIFEST("{\\"api\\":\\"1.3\\",\\"name\\":\\"t\\"}");\n' + body)
                    r = build(src, "-o", out, "--lvgl", lvgl)
                    self.assertEqual(r.returncode, 1, r.stderr)
                    self.assertIn(message, r.stderr)
                    self.assertFalse(out.exists())

    def test_build_refuses_a_gadgets_lvgl_file_naming_paths_outside_lvgl(self):
        """The gadget's lvgl.capabilities.json names the cache folder, the URLs fetched and files written:
        a release, header or name that isn't LVGL's stops build.py before it fetches or writes anything."""
        good = dict(CAPS)
        cases = {
            "release": dict(good, lvgl="../../../../tmp/x"),
            "header": dict(good, headers={"../../../../.profile": "0" * 64}),
            "unchecked header": dict(good, headers={"lvgl.h": ""}),
            "name": dict(good, functions={'lv_x;\n#include "/etc/passwd"': "(i)"}),
        }
        with tempfile.TemporaryDirectory() as d:
            for what, caps in cases.items():
                with self.subTest(what):
                    folder = Path(d) / what.replace(" ", "_")
                    folder.mkdir()
                    shutil.copy(SDK / "build.py", folder)
                    shutil.copy(SDK / "gadget.h", folder)
                    (folder / "lvgl.capabilities.json").write_text(json.dumps(caps))
                    src = folder / "t.c"
                    src.write_text('#include "gadget.h"\n#include "lvgl.h"\n')
                    env = {k: v for k, v in os.environ.items() if k != "GADGET_LVGL"}
                    env["HOME"] = str(folder)
                    r = subprocess.run([sys.executable, str(folder / "build.py"), str(src)], capture_output=True,
                                       text=True, cwd=folder, env=env)
                    self.assertEqual(r.returncode, 1, r.stderr)
                    self.assertIn("isn't LVGL's", r.stderr)
                    self.assertFalse((folder / ".cache").exists())

    def test_formatting_matches_libc(self):
        """lv_snprintf (gadget_lvgl_support.c, which apps link instead of libc's stdio) against the host's."""
        lvgl = pinned_lvgl()
        if not lvgl or not shutil.which("cc"):
            self.skipTest("needs the pinned LVGL and a host compiler")
        checks = [
            '"%d", 42', '"%5d|%-5d|%05d", 42, 42, 42', '"%+d % d", 5, 5', '"%x %X %#x %#o %o", 255, 255, 255, 8, 8',
            '"%u", 4000000000u', '"%ld %lld", 123456789L, -1234567890123LL', '"%hhd %hd", 300, 70000',
            '"%s|%10s|%-10s|%.2s", "abc", "abc", "abc", "abc"', '"%c%c", 97, 98', '"100%%"',
            '"%f %.2f %8.3f %-8.1f|", 3.14159, 2.25, -1.0004, 7.26', '"%e %.3E", 12345.678, 0.000123',
            '"%g %g %g %g", 100000.0, 1e-5, 0.0001, 123.456', '"%.3g %#.3g", 1.5, 1.5', '"%*d|%-*d|%.*f", 6, 7, 3, 8, 2, 1.004',
            '"%p", (void *)0x1234', '"%02u:%02u.%02u", 5u, 7u, 9u', '"%s", ""', '"%.0f %.1f", 0.4, 99.96',
        ]
        main = ["#include <stdio.h>", "#include <string.h>", "#include <stddef.h>",
                "int lv_snprintf(char *, size_t, const char *, ...);",
                "void lv_label_set_text(void *o, const char *t) { (void)o; (void)t; }",
                "void lv_table_set_cell_value(void *o, unsigned r, unsigned c, const char *t) "
                "{ (void)o; (void)r; (void)c; (void)t; }",
                "int main(void) {", "    int bad = 0; char a[256], b[256]; int na, nb;"]
        for c in checks:
            main.append("    na = lv_snprintf(a, sizeof(a), %s); nb = snprintf(b, sizeof(b), %s);" % (c, c))
            main.append('    if (na != nb || strcmp(a, b)) { printf("[%%s] lv \\"%%s\\" (%%d), libc \\"%%s\\" (%%d)\\n", %s, a, na, b, nb); bad++; }'
                        % json.dumps(c))
        main += ['    na = lv_snprintf(a, 5, "%d", 123456);',
                 '    if (na != 6 || strcmp(a, "1234")) { printf("cut: \\"%s\\" (%d)\\n", a, na); bad++; }',
                 "    return bad;", "}"]
        with tempfile.TemporaryDirectory() as d:
            os.symlink(lvgl, os.path.join(d, "lvgl"))
            (Path(d) / "gadget_lvgl_imports.h").write_text("")   # build.py's; nothing here imports
            (Path(d) / "main.c").write_text("\n".join(main) + "\n")
            exe = Path(d) / "fmt"
            r = subprocess.run(["cc", "-std=c11", "-w", "-DLV_CONF_INCLUDE_SIMPLE", "-I", d, "-I", str(SDK / "lvgl_app"),
                                "-isystem", d, str(SDK / "lvgl_app/gadget_lvgl_support.c"), str(Path(d) / "main.c"),
                                "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-3000:])
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout)

    def test_why_explains_what_is_and_isnt_served(self):
        if not have_wasm_compiler():
            self.skipTest("no wasm compiler (set WASI_SDK, or run with a Python that has ziglang)")
        lvgl = pinned_lvgl()
        if not lvgl:
            self.skipTest("configure a Muse LVGL build to fetch the pinned LVGL source")

        def why(name):
            return subprocess.run([sys.executable, str(SDK / "api/gen_lvgl.py"), "--lvgl", str(lvgl), "--why", name],
                                  capture_output=True, text=True).stdout
        self.assertIn("served", why("lv_label_set_text"))
        self.assertIn("denied (*_static)", why("lv_label_set_text_static"))
        self.assertIn("takes an array", why("lv_obj_transform_point_array"))


if __name__ == "__main__":
    unittest.main()
