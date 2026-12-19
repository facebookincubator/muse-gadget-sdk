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

"""WebAssembly apps (CONFIG_MUSE_WASM_APPS, components/muse_apps), API 1.0: the
component stays optional and Link reaches it only under the option; the app.*
commands are advertised and dispatched; the firmware's import table is the
generated one, and nothing of API 0 is left; the apps build with components/muse_apps/sdk/build.py,
which refuses what the gadget refuses; apps keep out of internal RAM; and
MUSE.md, the guide for Muse, is current and fits in one message. The API's own
files are tests/test_app_api.py's."""

import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
APPS = ROOT / "components/muse_apps/sdk"
COMPONENT = ROOT / "components/muse_apps"
EXAMPLES = ["components/muse_apps/sdk/examples/hello.c", "components/muse_apps/sdk/examples/stopwatch.c", "components/muse_apps/sdk/examples/chat.c", "components/muse_apps/sdk/examples/dashboard.c",
            "components/muse_apps/sdk/examples/canvas_effects.c", "components/muse_apps/sdk/examples/timer.c",
            "components/muse_apps/sdk/examples/orientation_test.c",
            "components/muse_apps/sdk/examples/capacitive_touch_test.c"]


def read(path):
    return (ROOT / path).read_text()


def block(text, start, end="#endif"):
    i = text.index(start)
    return text[i:text.index(end, i)]


def function(text, signature):
    i = text.index(signature)
    return text[i:text.index("\n}\n", i)]


def capabilities():
    return json.loads(read("components/muse_apps/sdk/api/api.capabilities.json"))


def have_wasm_compiler():
    """What components/muse_apps/sdk/build.py looks for: wasi-sdk, or the ziglang package of this Python."""
    for d in (os.environ.get("WASI_SDK"), os.path.expanduser("~/wasi-sdk"), "/opt/wasi-sdk"):
        if d and (Path(d) / "bin" / "clang").exists():
            return True
    return importlib.util.find_spec("ziglang") is not None


def build(*args):
    return subprocess.run([sys.executable, str(APPS / "build.py"), *map(str, args)],
                          capture_output=True, text=True, cwd=ROOT)


def enum_values(text, prefix):
    """NAME -> value for the enum members starting with prefix, counting as C does."""
    out = {}
    for body in re.findall(r"enum\s*\{([^}]*)\}", re.sub(r"/\*.*?\*/", "", text, flags=re.S)):
        value = -1
        for item in filter(None, (i.strip() for i in body.split(","))):
            name, _, given = (p.strip() for p in item.partition("="))
            value = int(given, 0) if given else value + 1
            if name.startswith(prefix):
                out[name[len(prefix):]] = value
    return out


class WasmAppsTest(unittest.TestCase):
    def test_examples_are_grouped_and_guide_hello_is_standalone(self):
        if not have_wasm_compiler():
            self.skipTest("no wasm32 compiler")
        guide = read("components/muse_apps/sdk/MUSE.md")
        with tempfile.TemporaryDirectory() as d:
            folder = Path(d)
            for name, lang in (("gadget.h", "c"), ("hello.c", "c"), ("build.py", "python")):
                pattern = r"<!-- BEGIN %s -->\n```%s\n(.*?)\n```\n<!-- END %s -->" % (
                    re.escape(name), lang, re.escape(name))
                body = re.search(pattern, guide, re.S).group(1)
                (folder / name).write_text(body + "\n")
            self.assertIn('#include "gadget.h"', (folder / "hello.c").read_text())
            r = subprocess.run([sys.executable, str(folder / "build.py"), str(folder / "hello.c"),
                                "-o", str(folder / "hello.wasm")], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)

    def test_component_is_optional(self):
        manifest = read("components/muse_apps/idf_component.yml")
        # WAMR 2.4.5 or later: earlier fast-interpreter loaders overflow
        # (CVE-2026-54912, CVE-2025-64713).
        wamr = block(manifest, "  wasm-micro-runtime:", "rules:")
        self.assertIn("git: https://github.com/bytecodealliance/wasm-micro-runtime.git", wamr)
        self.assertIn("version: 25bd7eb63e828e4bd242cc9b38d260b4b31c6605", wamr)
        self.assertNotIn("espressif/wasm-micro-runtime", manifest)

    def test_apps_are_installed_on_the_gadget(self):
        # apps and files sit where they always have (a board reflashed over USB
        # keeps them); only the BLE offline clips' mg_queue follows, to 16 MB.
        rows = [[c.strip() for c in line.split(",")] for line in read("partitions_muse.csv").splitlines()
                if line.strip() and not line.startswith("#")]
        self.assertEqual([r[:5] for r in rows[-3:-1]],
                         [["apps", "data", "littlefs", "0x830000", "2M"],
                          ["files", "data", "littlefs", "0xA30000", "4M"]])
        self.assertEqual(rows[-4][0], "prod_bak")
        self.assertEqual(rows[-1][0], "mg_queue")
        offsets = [int(r[3], 16) for r in rows]
        self.assertEqual(offsets, sorted(offsets))
        self.assertEqual(int(rows[-1][3], 16) + int(rows[-1][4], 16), 16 * 1024 * 1024)
        # An install still downloading doesn't land after an unpair (test_owner_data: every unpair asks the store).
        store = read("components/muse_apps/muse_apps_store.c")
        install = function(store, "static void install(")
        self.assertIn("forget_if_asked()", install)
        self.assertIn("muse_apps_flash_wipe(FILES_ROOT)", function(store, "static bool forget_if_asked("))

    def test_gadget_files(self):
        # Apps reach them only with the files.gadget permission.
        apps = read("components/muse_apps/muse_apps.c")
        self.assertIn('muse_apps_permitted("files.gadget")', function(apps, "int32_t muse_apps_gadget_path("))

    def test_budget_follows_free_psram(self):
        apps = read("components/muse_apps/muse_apps.c")
        for alloc in ["static void *mem_alloc(", "bool muse_apps_charge(", "void *muse_apps_alloc("]:
            self.assertIn("fits_locked(", function(apps, alloc))
        # Checked without wrapping around: a size near SIZE_MAX never passes.
        fits = function(apps, "static bool fits_locked(")
        self.assertIn("used <= s_budget && bytes <= s_budget - used", fits)
        self.assertNotRegex(apps, r"used_locked\(\) \+ \w+ (<=|>) s_budget")
        self.assertIn("size > UINT32_MAX - sizeof(block_t)", function(apps, "static void *mem_alloc("))
        self.assertIn("bytes > SIZE_MAX - sizeof(block_t)", function(apps, "void *muse_apps_alloc("))

    def test_import_table_comes_from_the_generated_header(self):
        apps = read("components/muse_apps/muse_apps.c")
        # The table, components/muse_apps/sdk/gadget.h and api.capabilities.json name the same functions.
        table = dict(re.findall(r'GADGET_FN\((\w+), "([^"]*)"', read("components/muse_apps/muse_apps_api.h")))
        self.assertEqual(table, capabilities()["functions"])
        imports = re.findall(r"^GADGET_IMPORT\((\w+)\)", read("components/muse_apps/sdk/gadget.h"), re.M)
        self.assertEqual(sorted(imports), sorted(table))
        # The firmware checks a module's imports against what it registered.
        self.assertIn("strcmp(imp.module_name, \"gadget\")", function(apps, "static bool imports_allowed("))

    def test_view_events_are_the_apis(self):
        api = json.loads(read("components/muse_apps/sdk/api/api.json"))
        enums = {e["name"]: {n: v for n, v, _ in e["values"]} for e in api["enums"]}
        events = {name: v for name, v, _, _, _ in api["events"]}
        view = read("components/muse/muse_app_view.h")
        for name, value in enum_values(view, "MUSE_APP_EV_").items():
            self.assertEqual(events[name], value, name)
        prefixes = {"button": "MUSE_APP_BUTTON_", "button_action": "MUSE_APP_BTN_",
                    "gesture": "MUSE_APP_GESTURE_", "stop_reason": "MUSE_APP_STOP_"}
        for enum in api["enums"]:
            prefix = prefixes.get(enum["name"])
            if not prefix:
                continue
            ours = enum_values(view, prefix)
            self.assertTrue(ours, prefix)
            for name, value in ours.items():
                self.assertEqual(enums[enum["name"]][name], value, prefix + name)

    def test_build_refuses_what_the_gadget_refuses(self):
        if not have_wasm_compiler():
            self.skipTest("no wasm compiler (set WASI_SDK, or run with a Python that has ziglang)")
        cases = {
            "wasi": ('__attribute__((import_module("wasi_snapshot_preview1"), import_name("fd_write"))) '
                     "int fd_write(int, int, int, int);\n"
                     'GADGET_MANIFEST("{\\"api\\":\\"1.0\\",\\"name\\":\\"t\\"}");\n'
                     "GADGET_EXPORT(on_start) void on_start(void) { fd_write(1, 0, 0, 0); }\n",
                     "gadgets don't offer"),
            "not in the API": ('__attribute__((import_module("gadget"), import_name("gfx_clear"))) void gfx_clear(int);\n'
                               "GADGET_EXPORT(on_start) void on_start(void) { gfx_clear(0); }\n", "doesn't have"),
            "wrong signature": ('__attribute__((import_module("gadget"), import_name("sys_log"))) void my_log(int, int);\n'
                                "GADGET_EXPORT(on_start) void on_start(void) { my_log(1, 2); }\n", "the API's is"),
            "no on_start": ('GADGET_MANIFEST("{\\"api\\":\\"1.0\\",\\"name\\":\\"t\\"}");\n'
                            "GADGET_EXPORT(on_frame) void on_frame(int32_t t) { (void)t; }\n", "exports no on_start"),
            "int on_start": ('GADGET_MANIFEST("{\\"api\\":\\"1.0\\",\\"name\\":\\"t\\"}");\n'
                             "GADGET_EXPORT(on_start) int on_start(void) { return 1; }\n", "the gadget calls it as"),
            "another major API": ('GADGET_MANIFEST("{\\"api\\":\\"2.0\\",\\"name\\":\\"t\\"}");\n'
                                  "GADGET_EXPORT(on_start) void on_start(void) {}\n", "asks for API 2.0"),
            "bad name": ('GADGET_MANIFEST("{\\"api\\":\\"1.0\\",\\"name\\":\\"My App\\"}");\n'
                         "GADGET_EXPORT(on_start) void on_start(void) {}\n", "name must be"),
            "not JSON": ('GADGET_MANIFEST("{api: 1.0}");\nGADGET_EXPORT(on_start) void on_start(void) {}\n',
                         "isn't JSON"),
        }
        with tempfile.TemporaryDirectory() as d:
            for what, (body, message) in cases.items():
                with self.subTest(what):
                    src, out = Path(d) / "t.c", Path(d) / "t.wasm"
                    src.write_text('#include "gadget.h"\n' + body)
                    r = build(src, "-o", out)
                    self.assertEqual(r.returncode, 1, r.stderr)
                    self.assertIn(message, r.stderr)
                    self.assertFalse(out.exists(), "the refused module is removed")
            # Allowed, with warnings: no manifest; a call without its permission.
            folder = Path(d) / "warn"
            folder.mkdir()
            (folder / "warn.c").write_text('#include "gadget.h"\n'
                                           'GADGET_MANIFEST("{\\"api\\":\\"1.0\\",\\"name\\":\\"warn\\"}");\n'
                                           "GADGET_EXPORT(on_start) void on_start(void) { chat_open(); }\n")
            r = build(folder)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertTrue((folder / "app.wasm").exists(), "a folder builds into its app.wasm")
            self.assertIn('add "chat.read" to the manifest', r.stderr)
            (folder / "warn.c").write_text('#include "gadget.h"\nGADGET_EXPORT(on_start) void on_start(void) {}\n')
            r = build(folder)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("no manifest", r.stderr)

    def test_example_apps_build(self):
        if not have_wasm_compiler():
            self.skipTest("no wasm compiler (set WASI_SDK, or run with a Python that has ziglang)")
        sys.path.insert(0, str(APPS))
        try:
            from build import read_module
        finally:
            sys.path.remove(str(APPS))
        with tempfile.TemporaryDirectory() as d:
            for path in EXAMPLES:
                with self.subTest(path):
                    out = Path(d) / (Path(path).stem + ".wasm")
                    r = build(path, "-o", out)
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertNotIn("warning", r.stderr)
                    imports, _, customs, _ = read_module(out.read_bytes())
                    manifest = json.loads(customs["gadget.manifest"].rstrip(b"\0"))
                    required_api = tuple(map(int, manifest["api"].split(".")))
                    served_api = tuple(map(int, capabilities()["api"].split(".")))
                    self.assertEqual(required_api[0], served_api[0])
                    self.assertLessEqual(required_api[1], served_api[1])
                    self.assertEqual(manifest["name"], Path(path).stem.replace("_", "-"))

    def test_apps_keep_out_of_internal_ram(self):
        """Internal RAM is what Wi-Fi, Noise and the panel's DMA run short of
        (display.draw_file needs about 30 KB of it): apps take theirs from PSRAM.
        Every file of the component is checked, the modules to come included."""
        files = [ROOT / "components/muse/muse_app_view.c"] + sorted(COMPONENT.glob("*.c"))
        self.assertGreater(len(files), 4)
        for path in files:
            source = path.read_text()
            name = path.relative_to(ROOT)
            defines = {k: int(v) for k, v in re.findall(r"#define\s+(\w+)\s+\(?(\d+)\)?\s", source)}
            for kind, var, size in re.findall(
                    r"^[ \t]*static\s+(?!const)([\w ]+?)\s+\**(\w+)\[(\w+)\]\s*[;=\[]", source, re.M):
                count = int(size) if size.isdigit() else defines.get(size, 0)
                width = 1 if "char" in kind or "int8" in kind else 4
                self.assertLess(count * width, 512, "%s: static %s[%s] belongs in PSRAM" % (name, var, size))
            if path.name == "muse_apps_store.c":
                # The store writes flash, which turns the caches off: without
                # XIP from PSRAM its stack has to be internal, and only then.
                xip = ("#if CONFIG_SPIRAM_FETCH_INSTRUCTIONS && CONFIG_SPIRAM_RODATA\n"
                       "#define TASK_STACK_CAPABILITIES (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)\n#else\n"
                       "#define TASK_STACK_CAPABILITIES (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)\n#endif\n")
                self.assertIn(xip, source, name)
                source = source.replace(xip, "")
            # Queues and task stacks from internal RAM: none.
            for call in ["xQueueCreate(", "xQueueCreateStatic(", "xTaskCreate(", "xTaskCreatePinnedToCore(",
                         "MALLOC_CAP_INTERNAL", "MALLOC_CAP_DMA"]:
                self.assertNotIn(call, source, "%s: %s" % (name, call))
            for args in re.findall(r"xQueueCreateWithCaps\(([^;]*)\);", source):
                self.assertIn("MALLOC_CAP_SPIRAM", args, name)
            for args in re.findall(r"heap_caps_(?:malloc|calloc|realloc|aligned_alloc)\(([^;]*)\);", source):
                self.assertIn("MALLOC_CAP_SPIRAM", args, "%s: heap_caps_*(%s)" % (name, args))
        apps = read("components/muse_apps/muse_apps.c")
        # The app task's stack, WAMR's memory and the import table are in PSRAM.
        self.assertIn("cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM", apps)
        self.assertIn("static const NativeSymbol natives[]", apps)
        self.assertIn("init.mem_alloc_option.allocator.malloc_func = (void *)mem_alloc;", apps)

    def test_linear_memory_is_psram_and_budgeted(self):
        """WAMR maps linear memory through its platform layer, not the runtime
        allocator. ESP-IDF's layer would take it from internal RAM first and
        outside the budget; the component's replaces it."""
        shim = read("components/muse_apps/muse_apps_wamr_mem.c")
        self.assertIn("prot & MMAP_PROT_EXEC ? NULL : muse_apps_linear_map(size)", shim)
        self.assertNotRegex(re.sub(r"/\*.*?\*/", "", shim, flags=re.S), r"heap_caps_\w+\(")
        apps = read("components/muse_apps/muse_apps.c")
        self.assertIn("mem_alloc((unsigned)size)", function(apps, "void *muse_apps_linear_map("))
        self.assertIn("memset(p, 0, size)", function(apps, "void *muse_apps_linear_map("))
        grow = function(apps, "void *muse_apps_linear_remap(")
        self.assertIn("fits_locked(more)", grow)
        self.assertIn("MALLOC_CAP_SPIRAM", grow)
        self.assertIn("memset((uint8_t *)(n + 1) + keep, 0, new_size - keep)", grow)

    def test_a_frame_rate_set_to_zero_in_on_frame_divides_nothing(self):
        turn = function(read("components/muse_apps/muse_apps.c"), "static void turn(")
        self.assertNotIn("/ s_app.frame_rate", turn)
        self.assertIn("int rate = s_app.frame_rate;", turn)
        self.assertIn("if (rate > 0) {", turn)

    def test_lvgl_layouts_and_ranges_stay_in_bounds(self):
        """LVGL's grid indexes its tracks with each child's cell unchecked,
        drops every scale's needle hook when one scale goes, and divides by a
        scale's or chart's range: the wrapper keeps them in bounds."""
        ui = read("components/muse_apps/muse_apps_ui.c")
        fits = function(ui, "static bool track_fits(")
        self.assertIn("(uint32_t)span <= tracks - (uint32_t)pos", fits)
        # ui_grid and ui_grid_cell, and LVGL's own calls for them (muse_apps_lvgl_draw.c), share these.
        cell = function(ui, "static int32_t grid_cell(")
        self.assertIn("grid_tracks(p->grid, false)", cell)
        self.assertIn("!track_fits(col, col_span, cols) || !track_fits(row, row_span, rws)", cell)
        self.assertNotIn("col + col_span", cell)
        self.assertIn("return grid_cell(obj_arg(obj)", function(ui, "int32_t gadget_ui_grid_cell("))
        self.assertIn("return grid_cell(obj_arg(obj)", function(ui, "int32_t muse_apps_ui_grid_cell("))
        grid = function(ui, "static int32_t grid_set(")
        self.assertLess(grid.index("first_cell(child)"), grid.index("lv_obj_set_grid_dsc_array("))
        self.assertIn("memcpy(grid, cols, half)", grid)   # whole arrays: a parameter's sizeof is a pointer's
        self.assertIn("return grid_set(s, cols, rws)", function(ui, "int32_t gadget_ui_grid("))
        tracks = function(ui, "int32_t muse_apps_ui_grid_tracks(")
        self.assertIn("!track_ok(cols[i])", tracks)
        self.assertIn("!track_ok(rows[i])", tracks)
        self.assertIn("return grid_set(s, c, r)", tracks)
        self.assertIn("first_cell(s->obj)", function(ui, "int32_t gadget_ui_set_parent("))
        self.assertIn("m == LV_LAYOUT_GRID && !s->grid", function(ui, "static int32_t obj_set("))
        needle = function(ui, "int32_t gadget_ui_scale_needle(")
        self.assertIn("l->needle_of && l->needle_of != h && find(l->needle_of)", needle)
        self.assertLess(needle.index("range_ok("), needle.index("lv_scale_set_line_needle_value("))
        self.assertIn("return lo < hi && (int64_t)hi - lo <= INT32_MAX;", function(ui, "static bool range_ok("))
        widget = function(ui, "static int32_t widget_set(")
        self.assertIn("!range_ok(lo, hi) && has_needle(s)", widget)
        self.assertIn("if (range_ok(c->min, c->max)) {", widget)

    def test_store_requests_from_before_an_unpairing_are_dropped(self):
        store = read("components/muse_apps/muse_apps_store.c")
        self.assertIn("r->epoch = atomic_load(&s_epoch);", function(store, "static bool post("))
        task = function(store, "static void store_task(")
        self.assertIn("r.epoch != atomic_load(&s_epoch)", task)
        self.assertLess(task.index("r.epoch != atomic_load(&s_epoch)"), task.index("case ST_INSTALL"))
        forget = function(store, "bool muse_apps_store_forget_all(")
        self.assertLess(forget.index("atomic_fetch_add(&s_epoch, 1);"), forget.index("xQueueSend("))

    def test_a_release_the_app_never_saw_pressed_goes_to_the_firmware(self):
        """Holding push-to-talk (or recording) while an app opens: the release
        must still reach the firmware, or the mic stays open."""
        view = read("components/muse/muse_app_view.c")
        buttons = function(view, "unsigned muse_app_view_buttons(unsigned ev)")
        self.assertIn("bool was_down = atomic_load(&s_app_down) & row;", buttons)
        guard = "if (!(bits & held[i].press) && !was_down) {"
        self.assertIn(guard, buttons)
        self.assertLess(buttons.index(guard), buttons.index("ev &= ~bits;"))
        self.assertIn("atomic_fetch_or(&s_app_down, row);", buttons)
        self.assertIn("atomic_store(&s_app_down, 0);", function(view, "bool muse_app_view_open("))

    def test_console_install_line_is_parsed_by_its_blanks(self):
        """A word too long for its buffer, or words split by a tab, once made
        the name lookup step through a NULL pointer."""
        console = function(read("components/muse_apps/muse_apps.c"), "bool muse_apps_console(")
        install = console[console.index('if (!strncmp(line, "app.install=", 12))'):]
        install = install[:install.index("return true;")]
        self.assertNotIn("strchr(strchr(", install)
        self.assertIn("n1 >= sizeof(a) || n2 > 179 ? 0 :", install)
        self.assertIn('name = w2 + n2;', install)

    def test_an_unpairing_s_wipe_survives_a_restart(self):
        store = read("components/muse_apps/muse_apps_store.c")
        forget = function(store, "bool muse_apps_store_forget_all(")
        self.assertLess(forget.index("forget_mark(true, no_room);"), forget.index("xQueueSend("))
        self.assertIn("forget_mark(false, NULL);", function(store, "static bool forget_if_asked("))
        task = function(store, "static void store_task(")
        self.assertLess(task.index("if (forget_marked()) {"), task.index("for (st_req_t r;;)"))
        self.assertIn("nvs_flash", read("components/muse_apps/CMakeLists.txt"))

    def test_png_pixels_come_from_lvgl_s_draw_buffer(self):
        """LVGL's lodepng returns an lv_draw_buf_t, not bare RGBA: reading
        width*height*4 bytes from it read past the descriptor."""
        png = function(read("components/muse_apps/muse_apps_ui.c"), "static int32_t decode_png(")
        self.assertIn("lv_draw_buf_t *decoded = NULL;", png)
        self.assertIn("decoded->data + (size_t)y * stride", png)
        self.assertIn("(uint64_t)stride * h > decoded->data_size", png)
        self.assertIn("lv_draw_buf_destroy(decoded);", png)
        self.assertNotIn("lv_free(rgba)", png)

    def test_png_with_16_bit_channels_is_refused(self):
        """LVGL's lodepng unfilters into its 4-byte-a-pixel buffer before
        converting: 16-bit channels overran it."""
        png = function(read("components/muse_apps/muse_apps_ui.c"), "static int32_t decode_png(")
        self.assertIn("unsigned depth = st.info_png.color.bitdepth;", png)
        self.assertIn("depth > 8", png)
        self.assertLess(png.index("depth > 8"), png.index("lodepng_decode("))

    def test_png_inflate_stops_at_the_rows_its_header_declares(self):
        """A 1x1 PNG whose image data inflated to 64 MB was inflated whole
        before it was refused, outside the app's budget."""
        png = function(read("components/muse_apps/muse_apps_ui.c"), "static int32_t decode_png(")
        self.assertNotIn("lodepng_decode32(", png)
        self.assertNotIn("lodepng_decode_memory(", png)
        cap = png.index("st.decoder.zlibsettings.max_output_size = (size_t)rows;")
        self.assertLess(png.index("(uint64_t)w * h > max_pixels"), cap)
        self.assertLess(cap, png.index("lodepng_decode("))
        self.assertIn("uint64_t rows = png_scanlines(w, h, bpp, adam7);", png)
        self.assertIn("st.decoder.read_text_chunks = 0;", png)
        self.assertIn("st.decoder.max_icc_size = 64 * 1024;", png)
        self.assertIn("w != hw || h != hh", png)

    def test_an_unpairing_wipe_that_left_a_file_is_tried_again(self):
        forget = function(read("components/muse_apps/muse_apps_store.c"), "static bool forget_if_asked(")
        self.assertIn("(s_files && !muse_apps_flash_wipe(FILES_ROOT)) || unmounted(LABEL, s_persistent) ||", forget)
        self.assertIn("unmounted(FILES_LABEL, s_files)", forget)
        self.assertLess(forget.index("!muse_apps_flash_wipe(FILES_ROOT)"), forget.index("forget_mark(false, NULL);"))

    def test_the_store_waits_for_nvs_and_its_wipe_before_files_are_read(self):
        """The store starts before the firmware initializes NVS: an unpairing's
        mark mustn't be missed, and no file is read until it's wiped."""
        store = read("components/muse_apps/muse_apps_store.c")
        marked = function(store, "static bool forget_marked(")
        self.assertIn("== ESP_ERR_NVS_NOT_INITIALIZED) {", marked)
        task = function(store, "static void store_task(")
        self.assertLess(task.index("forget_marked()"), task.index("atomic_store(&s_ready, true);"))
        reader = function(store, "static void reader_task(")
        self.assertIn("!atomic_load(&s_ready) || atomic_load(&s_unwiped)", reader)
        self.assertIn("atomic_store(&s_unwiped, true);", function(store, "bool muse_apps_store_forget_all("))

    def test_a_toggled_voice_note_keeps_the_talk_key(self):
        """Its next press stops the recording: an app opening meanwhile mustn't take it."""
        task = function(read("components/muse/muse_input.c"), "static void input_task(")
        self.assertIn("unsigned keep = NOTE_TOGGLED() ? ev & (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE) : 0;", task)
        self.assertIn("ev = muse_app_view_buttons(ev & ~keep) | keep;", task)

    def test_a_degenerate_crowded_line_chart_is_not_drawn(self):
        """LVGL allocates (w + 2 * extra) * 3 points, in 32 bits, for up to w + 1 columns, and divides a
        press's x by the content width."""
        ui = read("components/muse_apps/muse_apps_ui.c")
        guard = function(ui, "static void chart_guard(")
        self.assertIn("if (w < 1 || extra < 1 || bytes > INT32_MAX) {", guard)
        self.assertIn("lv_event_stop_processing(e);", guard)
        self.assertIn("lv_obj_add_event_cb(o, chart_guard, LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS, NULL);", ui)
        self.assertIn("lv_obj_add_event_cb(o, chart_guard, LV_EVENT_PRESSED | LV_EVENT_PREPROCESS, NULL);", ui)

    def test_unpairing_stops_any_running_app(self):
        """An app run from the VM (app.run {path}) has no installed id, and
        unpairing over BLE doesn't restart the gadget: it must stop too."""
        apps = read("components/muse_apps/muse_apps.c")
        stop = function(apps, "static void handle_stop(")
        removed = stop[stop.index("if (r->removed) {"):stop.index("if (r->o.from == MUSE_APPS_FROM_VIEW) {")]
        self.assertIn("if (!s_app.running || (r->id[0] && strcmp(r->id, s_app.id))) {", removed)
        self.assertNotIn("!s_app.id[0]", removed)
        self.assertIn("muse_apps_stop_installed(NULL);", function(read("components/muse_apps/muse_apps_store.c"),
                                                                 "static bool forget_if_asked("))

    def test_a_vertical_slider_with_no_track_takes_no_drag(self):
        """LVGL 9.5 and 9.6 divide by a vertical slider's height less its top and bottom padding."""
        ui = read("components/muse_apps/muse_apps_ui.c")
        guard = function(ui, "static void slider_guard(")
        for code in ("LV_EVENT_PRESSING", "LV_EVENT_RELEASED", "LV_EVENT_PRESS_LOST"):
            self.assertIn(code, guard)
        self.assertIn("lv_obj_get_style_pad_top(o, LV_PART_MAIN) + lv_obj_get_style_pad_bottom(o, LV_PART_MAIN)", guard)
        self.assertIn("lv_event_stop_processing(e);", guard)
        # Measured in the state LVGL measures it in: not pressed, on release.
        self.assertLess(guard.index("lv_obj_remove_state(o, LV_STATE_PRESSED);"), guard.index("lv_obj_get_height(o)"))
        self.assertIn("lv_obj_add_event_cb(o, slider_guard, LV_EVENT_ALL | LV_EVENT_PREPROCESS, NULL);", ui)
        # LVGL toggles a checkable object's state on release, after the guard: no checkable sliders.
        self.assertIn("s->type == GADGET_W_SLIDER && v ? GADGET_ERR_UNSUPPORTED : set_flag(o, LV_OBJ_FLAG_CHECKABLE, v);", ui)

    def test_unpair_records_the_apps_wipe_before_its_worker_starts(self):
        """A worker that can't start reboots: the wipe must already be recorded, before the pairing's erase."""
        app = read("main/app.c")
        unpair = app[app.index("if (action == WS_CONTROL_UNPAIR) {"):]
        unpair = unpair[:unpair.index('xTaskCreate(ws_control_task')]
        self.assertLess(unpair.index("owner_data_forget_making_room("), unpair.index("clear_setup_credentials("))

    def test_a_wipe_root_that_cant_be_opened_isnt_wiped(self):
        sweep = function(read("components/muse_apps/muse_apps_flash.c"), "static bool sweep(")
        self.assertIn("if (!dir) return !all || (depth == 0 && errno == ENOENT);", sweep)

    def test_an_id_too_long_is_refused_not_cut(self):
        """Cut to 31 bytes, it could name another installed app."""
        store = read("components/muse_apps/muse_apps_store.c")
        for name in ["bool muse_apps_store_remove(", "bool muse_apps_store_open("]:
            self.assertIn("if (strlen(id) >= sizeof(r.id)) return false;", function(store, name), name)
        for name in ["bool muse_apps_store_install(", "bool muse_apps_store_install_bytes("]:
            self.assertIn("if (id && strlen(id) >= sizeof(r.id)) return false;", function(store, name), name)

    def test_no_app_object_goes_inside_a_roller(self):
        """LVGL takes a roller's first child as its label: an app object
        moved ahead of it was read as a label (type confusion)."""
        ui = read("components/muse_apps/muse_apps_ui.c")
        self.assertIn("return p->type != GADGET_W_ROLLER;", function(ui, "static bool takes_children("))
        for name in ["int32_t gadget_ui_create(", "int32_t gadget_ui_set_parent("]:
            body = function(ui, name)
            self.assertLess(body.index("if (!takes_children(p)) {"), body.index("lv_obj_") if "lv_obj_" in body else len(body), name)

    def test_a_manifest_name_too_long_is_not_cut_into_an_id(self):
        info = function(read("components/muse_apps/muse_apps.c"), "bool muse_apps_manifest_info(")
        self.assertIn('if (!copy_string(j, "name", name, name_cap) && name_cap) {', info)

    def test_a_put_path_too_long_is_refused_not_cut(self):
        console = function(read("components/muse_apps/muse_apps.c"), "bool muse_apps_console(")
        put = console[console.index('if (!strncmp(line, "app.put=", 8)) {'):]
        self.assertLess(put.index("strlen(line + 8) >= sizeof(r.path)"), put.index("snprintf(r.path"))

    def test_a_vm_switch_stops_the_running_app(self):
        """An app run for one VM doesn't carry on with the next."""
        app = read("main/app.c")
        for name in ["static void set_vm_with_gate_held(", "static void reset_default_vm_with_gate_held("]:
            self.assertIn("muse_apps_vm_changed();", function(app, name)[:300], name)
        changed = function(read("components/muse_apps/muse_apps.c"), "void muse_apps_vm_changed(")
        self.assertLess(changed.index("muse_apps_vm_close_all();"), changed.index("on_view_exit(GADGET_STOP_USER);"))

    def test_apps_are_off_until_the_person_turns_them_on(self):
        """Run apps in Settings, saved, off by default: off, Muse isn't offered
        the app commands and they're refused; changing it restarts the gadget."""
        settings = read("components/muse/muse_settings.c")
        self.assertIn('nvs_get_u8(s_nvs, "apps_on", &b)', settings)
        self.assertIn("static bool s_apps_on;", settings)
        self.assertIn('save_u8("apps_on", on);', function(settings, "void muse_settings_set_apps_on("))
        self.assertIn("muse_restart_soon(MUSE_RESTART_OTHER);", function(settings, "void muse_settings_set_apps_on("))
        apps = read("components/muse_apps/muse_apps.c")
        self.assertIn("if (!muse_settings_apps_on()) {", function(apps, "void muse_apps_advertise(")[:120])
        command = function(apps, "cJSON *muse_apps_command(")
        self.assertLess(command.index('muse_apps_error("apps_off"'), command.index("app.status"))
        self.assertIn('apps_off', function(apps, "bool muse_apps_console("))
        self.assertIn('cJSON_AddBoolToObject(wasm, "enabled", muse_settings_apps_on())',
                      read("components/muse_apps/muse_apps_capabilities.c"))

    def test_gadget_files_read_and_replace_safely(self):
        flash = read("components/muse_apps/muse_apps_flash.c")
        reading = function(flash, "const char *muse_apps_flash_read(")
        self.assertLess(reading.index("fopen(path, \"rb\")"), reading.index("fstat(fileno(f), &st)"))
        self.assertNotIn("stat(path, &st)", reading)
        self.assertIn("errno == EEXIST && remove(dest) == 0", function(flash, "const char *muse_apps_flash_commit("))

    def test_a_run_path_too_long_is_refused_not_cut(self):
        console = function(read("components/muse_apps/muse_apps.c"), "bool muse_apps_console(")
        run = console[console.index('if (!strncmp(line, "app.run=", 8)) {'):]
        self.assertLess(run.index("strlen(line + 8) >= sizeof(r.path) - 12"), run.index("snprintf(r.path"))

    def test_an_arc_range_is_never_empty(self):
        """LVGL divides by an arc's range when it's dragged."""
        widget = function(read("components/muse_apps/muse_apps_ui.c"), "static int32_t widget_set(")
        arc = widget[widget.index("if (t == GADGET_W_ARC) {"):]
        self.assertLess(arc.index("lv_arc_get_max_value(o) : lv_arc_get_min_value(o))"), arc.index("lv_arc_set_min_value("))

    def test_files_put_words_too_long_are_refused(self):
        console = function(read("components/muse_apps/muse_apps.c"), "bool muse_apps_console(")
        put = console[console.index('if (!strncmp(line, "files.put=", 10)) {'):]
        self.assertLess(put.index("if (n1 > 179 || n2 > 96) {"), put.index("sscanf(line + 10"))

    def test_callbacks_are_checked_before_running(self):
        """A callback declared with results (or other parameters) by mistake:
        WAMR writes results over the arguments it's given."""
        apps = read("components/muse_apps/muse_apps.c")
        check = function(apps, "static bool callback_is(")
        self.assertIn("wasm_func_get_result_count(fn, s_app.inst) || wasm_func_get_param_count(fn, s_app.inst) != n", check)
        self.assertIn("types[i] != WASM_I32", check)
        run = function(apps, "static void run(")
        for call in ["callback_is(on_start, 0)", "callback_is(init, 0)", "callback_is(s_app.on_frame, 1)",
                     "callback_is(s_app.on_event, 3)", "callback_is(s_app.on_stop, 1)"]:
            self.assertLess(run.index(call), run.index("muse_app_view_open(&cbs)"), call)

    def test_build_checks_callbacks_as_the_gadget_does(self):
        """build.py refuses the callback signatures, start function and exports the loader refuses, and
        holds the same contract: callback_is's parameter counts, api.json's exports."""
        sys.path.insert(0, str(APPS))
        try:
            import build
        finally:
            sys.path.remove(str(APPS))
        apps = read("components/muse_apps/muse_apps.c")
        run = function(apps, "static void run(")
        names = {"on_start": "on_start", "_initialize": "init"}
        for name, params in build.CALLBACKS.items():
            self.assertIn("callback_is(%s, %d)" % (names.get(name, "s_app." + name), len(params)), run)
            self.assertEqual(params, "i" * len(params), name)
        api = json.loads((APPS / "api" / "api.json").read_text())
        self.assertEqual({e["name"]: "i" * len(e["args"]) for e in api["exports"]},
                         {n: p for n, p in build.CALLBACKS.items() if n != "_initialize"})
        itself = function(apps, "static const char *runs_itself(")
        for name in build.RUNS_ITSELF:
            self.assertIn('"%s"' % name, itself)

        def module(funcs, exports, start=None):
            """A module of funcs (params, results as "i"s), exporting (name, index) pairs."""
            def vec(items):
                return bytes([len(items)]) + b"".join(items)
            def section(sid, body):
                return bytes([sid, len(body)]) + body
            types = vec([b"\x60" + vec([b"\x7f"] * len(p)) + vec([b"\x7f"] * len(r)) for p, r in funcs])
            body = [vec([]) + (b"\x41\x00" * len(r)) + b"\x0b" for _, r in funcs]
            out = b"\0asm\x01\0\0\0" + section(1, types) + section(3, vec([bytes([i]) for i in range(len(funcs))]))
            out += section(7, vec([vec([bytes([c]) for c in n.encode()]) + bytes([0, i]) for n, i in exports]))
            if start is not None:
                out += section(8, bytes([start]))
            return out + section(10, vec([bytes([len(b)]) + b for b in body]))

        api = build.Api()
        cases = {
            "int on_start(void)": (module([("", "i")], [("on_start", 0)]), "exports on_start as ()i"),
            "on_frame(void)": (module([("", ""), ("", "")], [("on_start", 0), ("on_frame", 1)]),
                               "void on_frame(int32_t)"),
            "on_event with two": (module([("", ""), ("ii", "")], [("on_start", 0), ("on_event", 1)]),
                                  "void on_event(int32_t, int32_t, int32_t)"),
            "int _initialize(void)": (module([("", ""), ("", "i")], [("on_start", 0), ("_initialize", 1)]),
                                      "exports _initialize as ()i"),
            "a start function": (module([("", "")], [("on_start", 0)], start=0), "has a start function"),
            "__wasm_call_ctors": (module([("", "")], [("on_start", 0), ("__wasm_call_ctors", 0)]),
                                  "has __wasm_call_ctors"),
        }
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "t.wasm"
            for what, (data, message) in cases.items():
                with self.subTest(what):
                    path.write_bytes(data)
                    errors, _ = build.check(str(path), api)
                    self.assertTrue(any(message in e for e in errors), errors)
            path.write_bytes(module([("", ""), ("i", ""), ("iii", ""), ("i", "")],
                                    [("on_start", 0), ("on_frame", 1), ("on_event", 2), ("on_stop", 3)]))
            self.assertEqual(build.check(str(path), api)[0], [])

    def test_nothing_runs_before_the_instruction_limit(self):
        """A start function, __post_instantiate or __wasm_call_ctors would run
        while instantiating, unmetered: such an app is refused."""
        apps = read("components/muse_apps/muse_apps.c")
        itself = function(apps, "static const char *runs_itself(")
        self.assertIn("if (id == 8) {", itself)
        self.assertIn('"__post_instantiate"', itself)
        self.assertIn('"__wasm_call_ctors"', itself)
        run = function(apps, "static void run(")
        self.assertLess(run.index("runs_itself(bytes, len)"), run.index("free(bytes);\n    if (!s_app.module)"))
        self.assertLess(run.index("if (itself) {"), run.index("wasm_runtime_instantiate_ex("))

    def test_a_refused_modules_reason_is_written_before_it_unloads(self):
        run = function(read("components/muse_apps/muse_apps.c"), "static void run(")
        refusal = run[run.index("if (itself) {"):]
        self.assertLess(refusal.index("snprintf(err"), refusal.index("unload();"))

    def test_buggy_values_dont_divide_by_zero(self):
        ui = read("components/muse_apps/muse_apps_ui.c")
        self.assertIn("[GADGET_P_LINE_DASH_GAP - 100] = {LV_STYLE_LINE_DASH_GAP, K_SHADOW},", ui)
        self.assertIn("[GADGET_P_LINE_DASH_WIDTH - 100] = {LV_STYLE_LINE_DASH_WIDTH, K_SHADOW},", ui)
        self.assertIn("[GADGET_P_TEXT_LINE_SPACE - 100] = {LV_STYLE_TEXT_LINE_SPACE, K_SPACE},", ui)
        self.assertIn("case K_SPACE: out->num = v < 0 ? 0 : v;", function(ui, "static int32_t style_value("))
        roller = function(ui, "static int32_t roller_set(")
        self.assertLess(roller.index("!muse_apps_ui_roller_can_loop(s->obj)"), roller.index("lv_roller_set_options("))
        self.assertIn("lv_obj_get_style_text_letter_space(roller, LV_PART_MAIN) > 0",
                      function(ui, "bool muse_apps_ui_roller_can_loop("))

    def test_style_attachments_per_object_are_capped(self):
        """LVGL asserts (and so aborts) past 63 styles on one object: shared
        styles and local selectors count together, the theme's don't."""
        ui = read("components/muse_apps/muse_apps_ui.c")
        room = function(ui, "bool muse_apps_ui_style_room(")
        self.assertIn("if (local && st->is_local && st->selector == sel) {", room)
        self.assertIn("n += !st->is_theme && !st->is_trans;", room)
        self.assertIn("return n < STYLES_PER_OBJECT;", room)
        add = function(ui, "int32_t gadget_ui_style_add(")
        self.assertLess(add.index("if (!muse_apps_ui_style_room(s->obj, false, sel)) {"), add.index("lv_obj_add_style("))
        local = function(ui, "int32_t gadget_ui_style(")
        self.assertLess(local.index("if (!muse_apps_ui_style_room(s->obj, true, sel)) {"), local.index("style_set("))

    def test_the_unpair_mark_waits_for_the_apps_to_go(self):
        catalog = read("components/muse_apps/muse_apps_catalog.c")
        self.assertIn("return delete_unnamed() && saved;", function(catalog, "bool muse_apps_catalog_wipe("))
        self.assertIn("if (remove(path) != 0) {", function(catalog, "static bool delete_unnamed("))
        forget = function(read("components/muse_apps/muse_apps_store.c"), "static bool forget_if_asked(")
        self.assertIn("bool apps_gone = muse_apps_catalog_wipe();", forget)
        self.assertIn("if (!apps_gone ||", forget)

    def test_app_py_checks_lengths_and_acknowledged_bytes(self):
        console = function(read("components/muse_apps/muse_apps.c"), "bool muse_apps_console(")
        remove = console[console.index('} else if (!strncmp(line, "files.remove=", 13)) {'):]
        self.assertLess(remove.index("if (strlen(line + 13) >= sizeof(name)) {"), remove.index("snprintf(name"))

    def test_app_downloads_are_ranged_and_bounded(self):
        vm = read("components/muse_apps/muse_apps_vm.c")
        self.assertIn('#define PATH_PREFIX "/fs/raw/"', vm)
        self.assertIn("muse_link_req_max_body()", vm)
        self.assertIn('"Range"', vm)
        self.assertIn("max_bytes + 1 - have", vm)   # one byte past the limit tells a file that's too large
        self.assertIn(".req_max_body = noise_ctrl_req_max_body", read("main/muse_glue.c"))
        self.assertIn("#define APP_MAX_BYTES (256 * 1024)", read("components/muse_apps/muse_apps.c"))
        self.assertEqual(capabilities()["limits"]["module_bytes"], 256 * 1024)

    def test_every_ziglang_install_is_the_pinned_release(self):
        # sdk/zig.txt pins the apps' compiler, one hash per wheel; every release the repository names, and every install
        # it tells someone (or Muse) to run, is that one, so the same source makes the same app.
        pin = (APPS / "zig.txt").read_text()
        reqs = [l for l in pin.replace("\\\n", " ").splitlines() if l.strip() and not l.lstrip().startswith("#")]
        self.assertEqual(len(reqs), 1, reqs)
        m = re.match(r"ziglang==(\d+\.\d+\.\d+)((?:\s+--hash=sha256:[0-9a-f]{64})+)\s*$", reqs[0])
        self.assertIsNotNone(m, reqs[0])
        version = m.group(1)
        hashes = re.findall(r"[0-9a-f]{64}", m.group(2))
        self.assertEqual(len(hashes), len(set(hashes)))
        tracked = subprocess.run(["git", "-C", str(ROOT.parent), "ls-files", "-z"], capture_output=True,
                                 check=True).stdout.decode().split("\0")
        named, installs = [], []
        for f in tracked:
            if not f.endswith((".md", ".py", ".sh", ".yml", ".yaml", ".txt")) or f.endswith("zig.txt"):
                continue
            for line in (ROOT.parent / f).read_text(errors="replace").splitlines():
                named += [(f, v) for v in re.findall(r"\bziglang(?:==|\s+)v?(\d+(?:\.\d+)+)(?![\w.])", line)]
                if re.search(r"pip3?\s+install\b", line) and re.search(r"\bziglang\b|\bzig\.txt\b", line):
                    installs.append((f, line.strip()))
        self.assertTrue(installs)
        for f, v in named:
            self.assertEqual(v, version, f)
        for f, line in installs:
            with self.subTest(f=f, line=line):
                self.assertTrue(re.search(r"\bziglang==%s(?![\w.])" % re.escape(version), line)
                                or re.search(r"-r\s+\S*zig\.txt\b", line), line)

    def test_muse_guide_is_current_and_fits_one_message(self):
        check = subprocess.run([sys.executable, str(APPS / "muse_brief.py"), "--check"],
                               capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stderr)
        # chat.py --file sends it as one typed message, which the board collects up to CHAT_MAX.
        chat_max = re.search(r"#define CHAT_MAX \((\d+) \* 1024\)", read("components/muse/muse_input.c"))
        brief = read("components/muse_apps/sdk/muse_brief.py")
        self.assertIn("MAX_BYTES = %s * 1024 - 1" % chat_max.group(1), brief)
        guide = read("components/muse_apps/sdk/MUSE.md")
        self.assertLess(len(guide.encode()), int(chat_max.group(1)) * 1024)
        # Every glyph and colour the launcher knows, for the manifest's icon and color.
        design = guide[guide.index("## Design\n"):guide.index("### Style\n")]
        icons = read("components/muse_apps/muse_apps_icons.c")
        glyphs = re.findall(r"GLYPH\((\w+)\)", icons[icons.index("muse_apps_glyphs[] = {"):])
        colors = re.findall(r'\{"(\w+)", 0x[0-9A-F]{6},', icons)
        self.assertTrue(glyphs and colors)
        for name in glyphs + colors:
            self.assertRegex(design, r"\b%s\b" % name)


if __name__ == "__main__":
    unittest.main()
