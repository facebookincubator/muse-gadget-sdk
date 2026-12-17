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

"""Explicit product control component selection, registration and dispatch."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_link_ota import function_source
from host_sanitizers import sanitizer_flags

ROOT = Path(__file__).resolve().parents[1]


class ProductHooksTest(unittest.TestCase):
    def test_one_shared_updater_and_complete_control_selection(self):
        import itertools
        cases = [(component, header, impl, not any((component, header, impl)) or all((component, header, impl)))
                 for component, header, impl in itertools.product(("", "my_product_control"), ("", "x.h"), ("", "x.inc"))]
        cases += [(component, "x.h", "x.inc", False)
                  for component in ("main", "ota;other", "../ota", "ota/name")]
        for component, header, impl, accepted in cases:
            with self.subTest(component=component, header=header, impl=impl), tempfile.TemporaryDirectory() as name:
                script = Path(name) / "check.cmake"
                script.write_text('''
cmake_policy(SET CMP0057 NEW)
function(idf_build_get_property out property)
    set(${out} "${${property}}" PARENT_SCOPE)
endfunction()
macro(idf_component_register)
    cmake_parse_arguments(R "" "" "SRCS;REQUIRES;INCLUDE_DIRS;PRIV_INCLUDE_DIRS" ${ARGN})
    list(FILTER R_SRCS INCLUDE REGEX "(^|/)ota[.]c$")
    list(LENGTH R_SRCS count)
    if(NOT count EQUAL 1)
        message(FATAL_ERROR "every product must compile exactly one shared ota.c")
    endif()
    if(PRODUCT_CONTROL_COMPONENT AND NOT "${PRODUCT_CONTROL_COMPONENT}" IN_LIST R_REQUIRES)
        message(FATAL_ERROR "selected control component must be a dependency")
    endif()
    return()
endmacro()
''' + f'set(PRODUCT_CONTROL_COMPONENT "{component}")\n'
                     + f'set(PRODUCT_CONTROL_EXTENSION_HEADER "{header}")\n'
                     + f'set(PRODUCT_CONTROL_EXTENSION_IMPL "{impl}")\n'
                     + f'include("{ROOT}/main/CMakeLists.txt")\n')
                ran = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True)
                self.assertEqual(ran.returncode == 0, accepted, ran.stdout + ran.stderr)

    def test_error_report_component_replaces_the_built_in_source(self):
        cases = [("", "ON", True, True), ("", "OFF", True, False),
                 ("my_error_report", "ON", True, False), ("my_error_report", "OFF", True, False)]
        cases += [(component, "ON", False, False)
                  for component in ("main", "report;other", "../report", "report/name")]
        for component, enabled, accepted, built_in in cases:
            with self.subTest(component=component, enabled=enabled), tempfile.TemporaryDirectory() as name:
                script = Path(name) / "check.cmake"
                script.write_text('''
cmake_policy(SET CMP0057 NEW)
function(idf_build_get_property out property)
    set(${out} "${${property}}" PARENT_SCOPE)
endfunction()
macro(idf_component_register)
    cmake_parse_arguments(R "" "" "SRCS;REQUIRES;INCLUDE_DIRS;PRIV_INCLUDE_DIRS" ${ARGN})
    list(FIND R_SRCS "error_report.c" report_index)
    list(FIND R_SRCS "ota.c" ota_index)
    if(report_index EQUAL -1)
        set(built_in FALSE)
    else()
        set(built_in TRUE)
        # The crash record links before ota.c's retained OTA boot request.
        math(EXPR next "${report_index} + 1")
        if(NOT next EQUAL ota_index)
            message(FATAL_ERROR "error_report.c must come just before ota.c")
        endif()
    endif()
    if(NOT built_in STREQUAL EXPECT_BUILT_IN)
        message(FATAL_ERROR "built-in error_report.c: ${built_in}, expected ${EXPECT_BUILT_IN}")
    endif()
    if(PRODUCT_ERROR_REPORT_COMPONENT AND NOT "${PRODUCT_ERROR_REPORT_COMPONENT}" IN_LIST R_REQUIRES)
        message(FATAL_ERROR "selected crash-report component must be a dependency")
    endif()
    return()
endmacro()
''' + f'set(PRODUCT_ERROR_REPORT_COMPONENT "{component}")\n'
                     + f'set(CONFIG_HOMEHUB_ERROR_REPORT {enabled})\n'
                     + f'set(EXPECT_BUILT_IN {"TRUE" if built_in else "FALSE"})\n'
                     + f'include("{ROOT}/main/CMakeLists.txt")\n')
                ran = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True)
                self.assertEqual(ran.returncode == 0, accepted, ran.stdout + ran.stderr)
        # Either implementation's hook is pulled in from muse_restart's panic wrapper.
        self.assertRegex((ROOT / "main/CMakeLists.txt").read_text(),
                         r'\nif\(CONFIG_HOMEHUB_ERROR_REPORT\)\n(    #.*\n)*'
                         r'    target_link_libraries\(\$\{COMPONENT_LIB\} INTERFACE "-Wl,-u,muse_crashrec_panic_hook"\)')
        self.assertIn("PRODUCT_ERROR_REPORT_COMPONENT)", (ROOT / "cmake/project.cmake").read_text())

    def test_the_crash_report_s_panic_hook_links_from_any_of_its_files(self):
        # muse_restart's real panic wrapper, linked as the image links it: its
        # library, then the crash report's (the archive order the map shows).
        # With reporting on, the implementation's hook must be the one the
        # wrapper calls, even alone in a file nothing else needs; without one
        # the link fails. With reporting off the wrapper runs as before.
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None or shutil.which("ar") is None:
            self.skipTest("C compiler or ar unavailable")
        fakes = {
            "esp_attr.h": "#pragma once\n#define IRAM_ATTR\n#define DRAM_ATTR\n#define RTC_NOINIT_ATTR\n"
                          "#define __NOINIT_ATTR\n",
            "sdkconfig.h": "#pragma once\n#define CONFIG_FREERTOS_NUMBER_OF_CORES 2\n",
            "esp_timer.h": "#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
            "freertos/FreeRTOS.h": "#pragma once\n",
            "freertos/task.h": "#pragma once\ntypedef void *TaskHandle_t;\n"
                               "TaskHandle_t xTaskGetCurrentTaskHandleForCore(int core);\n"
                               "const char *pcTaskGetName(TaskHandle_t task);\n",
            "esp_private/cache_utils.h": "#pragma once\n#include <stdbool.h>\nbool spi_flash_cache_enabled(void);\n",
            "esp_private/system_internal.h": "#pragma once\nint esp_reset_reason_get_hint(void);\n",
            "esp_private/panic_internal.h": "#pragma once\n"
                                            "typedef struct { int core; int exception; void *addr; } panic_info_t;\n",
        }
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include "esp_private/panic_internal.h"
#include "freertos/task.h"
int64_t esp_timer_get_time(void) { return 0; }
TaskHandle_t xTaskGetCurrentTaskHandleForCore(int core) { (void)core; return NULL; }
const char *pcTaskGetName(TaskHandle_t task) { (void)task; return ""; }
_Bool spi_flash_cache_enabled(void) { return 1; }
int esp_reset_reason_get_hint(void) { return 0; }
void __real_esp_panic_handler(panic_info_t *info) { (void)info; puts("handler"); }
void __wrap_esp_panic_handler(panic_info_t *info);
#if REPORT
void report_init(void);   /* what main calls at boot: it pulls in that file */
#endif
int main(void)
{
#if REPORT
    report_init();
#endif
    panic_info_t info = {0, 1, NULL};
    __wrap_esp_panic_handler(&info);
    return 0;
}
'''
        hook = ('#include <stdio.h>\n#include "esp_private/panic_internal.h"\n'
                'void muse_crashrec_panic_hook(panic_info_t *info) { (void)info; puts("hook"); }\n')
        init = "void report_init(void) {}\n"
        # (reporting, the implementation's files, links, what the panic prints)
        cases = [
            (True, {"report.c": init, "hook.c": hook}, True, "hook\nhandler\n"),
            (True, {"report.c": init + hook}, True, "hook\nhandler\n"),
            (True, {"report.c": init}, False, None),
            (False, {}, True, "handler\n"),
        ]
        for reporting, files, links, printed in cases:
            with self.subTest(reporting=reporting, files=sorted(files), hook=any("hook" in t for t in files.values())), \
                    tempfile.TemporaryDirectory() as name:
                tmp = Path(name)
                for path, text in fakes.items():
                    (tmp / "include" / path).parent.mkdir(parents=True, exist_ok=True)
                    (tmp / "include" / path).write_text(text)
                flags = ["-std=c11", "-D_DEFAULT_SOURCE", "-Wall", "-Werror", *sanitizer_flags(),
                         f"-DCONFIG_HOMEHUB_ERROR_REPORT={int(reporting)}", f"-DREPORT={int(reporting)}",
                         "-I", str(tmp / "include"), "-I", str(ROOT / "components/muse_restart/include"),
                         "-I", str(ROOT / "components/muse_restart")]

                def library(lib, sources):
                    objects = []
                    for source in sources:
                        obj = tmp / (Path(source).stem + ".o")
                        built = subprocess.run([*cc, *flags, "-c", str(source), "-o", str(obj)],
                                               capture_output=True, text=True)
                        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                        objects.append(str(obj))
                    archived = subprocess.run(["ar", "rcs", str(tmp / lib), *objects], capture_output=True, text=True)
                    self.assertEqual(archived.returncode, 0, archived.stdout + archived.stderr)
                    return str(tmp / lib)

                libs = [library("librestart.a", [ROOT / "components/muse_restart/muse_crashrec.c",
                                                  ROOT / "components/muse_restart/muse_crashrec_core.c"])]
                for path, text in files.items():
                    (tmp / path).write_text(text)
                if files:
                    libs.append(library("libreport.a", [tmp / path for path in files]))
                (tmp / "harness.c").write_text(harness)
                linked = subprocess.run([*cc, *flags, str(tmp / "harness.c"), *libs, "-o", str(tmp / "panic")],
                                        capture_output=True, text=True)
                self.assertEqual(linked.returncode == 0, links, linked.stdout + linked.stderr)
                if not links:   # for the missing hook, not some other link error
                    self.assertIn("muse_crashrec_panic_hook", linked.stdout + linked.stderr)
                if links:
                    ran = subprocess.run([str(tmp / "panic")], capture_output=True, text=True)
                    self.assertEqual((ran.returncode, ran.stdout), (0, printed), ran.stderr)

    def test_control_hook_compile_definitions_are_main_private(self):
        source = (ROOT / "main/CMakeLists.txt").read_text()
        start = source.index("# Apply only to main")
        end = source.index("# device.guide", start)
        for component in ("", "my_product_control"):
            with self.subTest(component=component), tempfile.TemporaryDirectory() as name:
                script = Path(name) / "check.cmake"
                script.write_text('''
set(COMPONENT_LIB fake_main)
set(control_header product.h)
set(control_impl product.inc)
set(definitions_seen FALSE)
macro(target_compile_definitions target visibility)
    if(NOT "${target}" STREQUAL "fake_main" OR NOT "${visibility}" STREQUAL "PRIVATE")
        message(FATAL_ERROR "extension defines must be private to main")
    endif()
    set(definitions_seen TRUE)
endmacro()
''' + f'set(control_component "{component}")\n' + source[start:end] + '''
if(control_component AND NOT definitions_seen)
    message(FATAL_ERROR "control extension not enabled")
elseif(NOT control_component AND definitions_seen)
    message(FATAL_ERROR "public main must not enable product extensions")
endif()
''')
                ran = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_public_and_product_registration_and_invoke(self):
        source = (ROOT / "main/noise_control.cpp").read_text()
        functions = "\n".join(function_source(source, signature) for signature in (
            "static void add_command(", "static void add_register_metadata_string(",
            "static void add_register_boot(", "static char *build_register_json(",
            "static void queue_result(",
        ))
        invoke = function_source(source, "static void handle_invoke_request(")
        def include_block(macro):
            start = source.index(f"#ifdef {macro}\n")
            return source[start:source.index("#endif", start) + len("#endif")]
        harness = (ROOT / "tests/product_hooks_harness.cpp").read_text()
        harness = harness.replace("@HEADER@", include_block("PRODUCT_CONTROL_EXTENSION_HEADER"))
        harness = harness.replace("@FUNCTIONS@", functions)
        harness = harness.replace("@IMPL@", include_block("PRODUCT_CONTROL_EXTENSION_IMPL"))
        harness = harness.replace("@INVOKE@", invoke)
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "harness.cpp").write_text(harness)
            (tmp / "product.h").write_text('''
static void register_product(cJSON *commands);
#define PRODUCT_CONTROL_REGISTER_COMMANDS register_product
''')
            (tmp / "product.inc").write_text('''
static void register_product(cJSON *commands) {
    add_command(commands, "product.ping", "Test-only product command", nullptr, nullptr);
}
static bool invoke_product(const char *command, cJSON *, noise_ctrl_session_generation_t g, const char *id) {
    if (strcmp(command, "product.ping")) return false;
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    queue_result(g, id, result);
    return true;
}
#define PRODUCT_CONTROL_INVOKE invoke_product
''')
            flags = ["-Wall", "-Wextra", "-Werror", "-g", "-I", str(ROOT / "tests/link_fakes"),
                     "-I", str(tmp), "-I", str(ROOT / "main")]
            flags += sanitizer_flags()
            compiled = subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", *flags,
                                       "-c", str(ROOT / "tests/link_fakes/cJSON.c"), "-o", str(tmp / "json.o")],
                                      capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            for product in (False, True):
                with self.subTest(product=product):
                    defines = ['-DPRODUCT_CONTROL_EXTENSION_HEADER="product.h"',
                               '-DPRODUCT_CONTROL_EXTENSION_IMPL="product.inc"'] if product else []
                    binary = tmp / "hooks"
                    compiled = subprocess.run([*shlex.split(os.environ.get("CXX", "c++")), "-std=c++17",
                                               *flags, *defines, str(tmp / "harness.cpp"), str(tmp / "json.o"),
                                               "-o", str(binary)], capture_output=True, text=True)
                    self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
                    ran = subprocess.run([str(binary)], capture_output=True, text=True)
                    self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


if __name__ == "__main__":
    unittest.main()
