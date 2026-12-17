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

"""stackchan.look, stackchan.gesture and stackchan.lights as main/app.c takes
them (stackchan_command), against a fake board: defaults, whole numbers in
range, missing and malformed parameters, the board's refusals and what each
reply carries."""

import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
import host_child  # noqa: E402  (a driver fed input through a file, not a pipe)
from host_cjson import HOST_CJSON, cjson_dir, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
APP = (ROOT / "main" / "app.c").read_text()
CJSON = cjson_dir()


def function_source(source: str, signature: str) -> str:
    start = source.index(signature)
    depth = 0
    for end in range(source.index("{", start), len(source)):
        depth += {"{": 1, "}": -1}.get(source[end], 0)
        if depth == 0:
            return source[start : end + 1]
    raise AssertionError(f"Unclosed function: {signature}")


HARNESS = r"""
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "stackchan_commands.h"

/* The board: what it was asked, and what it answers (board_err). */
static esp_err_t board_err;
static int calls;
static char asked[160];
esp_err_t stackchan_move(stackchan_move_kind_t kind, int yaw_deg, int pitch_deg, int move_ms, int hold_ms, int count,
                         stackchan_move_result_t *out, const char **why) {
    calls++;
    snprintf(asked, sizeof(asked), "move %d %d %d %d %d %d", (int)kind, yaw_deg, pitch_deg, move_ms, hold_ms, count);
    *why = board_err ? "the board says no" : NULL;
    if (board_err) return board_err;
    int yaw = yaw_deg < -80 ? -80 : yaw_deg > 80 ? 80 : yaw_deg;
    int pitch = pitch_deg < -15 ? -15 : pitch_deg > 55 ? 55 : pitch_deg;
    *out = (stackchan_move_result_t){ yaw, pitch, kind == STACKCHAN_LOOK && (yaw != yaw_deg || pitch != pitch_deg),
                                      1234, 700 };
    return ESP_OK;
}
esp_err_t stackchan_lights(int r, int g, int b, int hold_ms, const char **why) {
    calls++;
    snprintf(asked, sizeof(asked), "lights %d %d %d %d", r, g, b, hold_ms);
    *why = board_err ? "the board says no" : NULL;
    return board_err;
}

%FUNCTIONS%

/* Each line of stdin: command, params (JSON, or - for none), the board's answer; out: the reply, and what the board
 * was asked (- for nothing). */
int main(void) {
    char line[1024];
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = 0;
        char *command = strtok(line, "\t"), *params_text = strtok(NULL, "\t"), *err_text = strtok(NULL, "\t");
        if (!command || !params_text || !err_text) return 2;
        cJSON *params = strcmp(params_text, "-") ? cJSON_Parse(params_text) : NULL;
        if (strcmp(params_text, "-") && !params) return 3;
        board_err = (esp_err_t)strtol(err_text, NULL, 0);
        calls = 0;
        strcpy(asked, "-");
        cJSON *result = stackchan_command(command, params);
        char *text = result ? cJSON_PrintUnformatted(result) : NULL;
        printf("%s\t%s\n", text ? text : "null", calls ? asked : "-");
        free(text);
        cJSON_Delete(result);
        cJSON_Delete(params);
    }
    return 0;
}
"""

FUNCTIONS = ("static cJSON *command_error(", "static bool stackchan_int(", "static cJSON *stackchan_refused(",
             "static cJSON *stackchan_result(", "static cJSON *stackchan_command(")
ESP_ERR_NO_MEM, ESP_ERR_INVALID_STATE, ESP_FAIL = 0x101, 0x103, -1


class StackChanCommandsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        require_cjson(CJSON)
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            raise unittest.SkipTest("C compiler unavailable")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        out = Path(tmp.name)
        (out / "esp_err.h").write_text("typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n"
                                       "#define ESP_ERR_NO_MEM 0x101\n#define ESP_ERR_INVALID_ARG 0x102\n"
                                       "#define ESP_ERR_INVALID_STATE 0x103\n")
        functions = "\n\n".join(function_source(APP, signature) for signature in FUNCTIONS)
        (out / "harness.c").write_text(HARNESS.replace("%FUNCTIONS%", functions))
        cls.exe = out / "commands"
        subprocess.run([*cc, "-std=c11", "-D_DEFAULT_SOURCE", "-Wall", "-Wextra", "-Werror", "-g", *sanitizer_flags(),
                        "-DCJSON_NESTING_LIMIT=16", "-I", str(out), "-I", str(CJSON),
                        "-I", str(ROOT / "components/muse/boards"), str(out / "harness.c"), str(HOST_CJSON),
                        "-o", str(cls.exe), "-lm"], check=True)

    def ask(self, *cases):
        """Each case (command, params or None, the board's answer) → (reply, what the board was asked or None)."""
        stdin = "".join(f"{command}\t{'-' if params is None else json.dumps(params)}\t{err}\n"
                        for command, params, err in cases)
        result = host_child.run_child([str(self.exe)], input=stdin, capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        replies = []
        for line in result.stdout.splitlines():
            reply, asked = line.split("\t")
            replies.append((json.loads(reply), None if asked == "-" else asked))
        self.assertEqual(len(replies), len(cases))
        return replies

    def one(self, command, params, err=0):
        return self.ask((command, params, err))[0]

    def assertRefused(self, command, params, code, err=0):
        reply, asked = self.one(command, params, err)
        self.assertEqual((reply["ok"], reply["error"]["code"]), (False, code), reply)
        self.assertTrue(reply["error"]["message"])
        if not err:
            self.assertIsNone(asked, "a refused command asked the board")
        return reply

    def test_a_look_takes_its_defaults_and_answers_with_its_timing(self):
        reply, asked = self.one("stackchan.look", {})
        self.assertEqual(asked, "move 0 0 0 700 5000 1")
        self.assertEqual(reply, {"ok": True, "payload": {"yaw": 0, "pitch": 0, "clamped": False, "hold_s": 5,
                                                          "starts_in_ms": 1234, "duration_ms": 700}})
        reply, asked = self.one("stackchan.look", {"yaw": -30, "pitch": 20, "hold_s": 2, "move_ms": 400})
        self.assertEqual(asked, "move 0 -30 20 400 2000 1")
        self.assertEqual(reply["payload"]["yaw"], -30)
        reply, asked = self.one("stackchan.look", {"yaw": None, "pitch": 10.0})   # null: the default; 10.0 is whole
        self.assertEqual(asked, "move 0 0 10 700 5000 1")

    def test_a_look_past_the_range_is_clamped_and_says_so(self):
        reply, asked = self.one("stackchan.look", {"yaw": 100, "pitch": -90})
        self.assertEqual(asked, "move 0 100 -90 700 5000 1")
        self.assertEqual((reply["payload"]["yaw"], reply["payload"]["pitch"], reply["payload"]["clamped"]),
                         (80, -15, True))

    def test_a_look_refuses_what_isnt_a_whole_number_in_range_or_no_params(self):
        for params in ({"yaw": 30.5}, {"yaw": "30"}, {"yaw": True}, {"yaw": 181}, {"pitch": -91}, {"hold_s": 61},
                       {"hold_s": -1}, {"move_ms": 199}, {"move_ms": 3001}, {"move_ms": 500.5}):
            with self.subTest(params=params):
                self.assertRefused("stackchan.look", params, "invalid_params")
        self.assertRefused("stackchan.look", None, "invalid_params")   # no params, or params that aren't an object

    def test_a_gesture_takes_its_name_and_count(self):
        (nod, a), (around, b), (shake, c) = self.ask(("stackchan.gesture", {"name": "nod"}, 0),
                                                     ("stackchan.gesture", {"name": "look_around"}, 0),
                                                     ("stackchan.gesture", {"name": "shake", "count": 5}, 0))
        self.assertEqual((a, b, c), ("move 1 0 0 0 0 2", "move 3 0 0 0 0 1", "move 2 0 0 0 0 5"))
        self.assertEqual(nod, {"ok": True, "payload": {"gesture": "nod", "count": 2, "starts_in_ms": 1234,
                                                        "duration_ms": 700}})
        self.assertEqual(around["payload"]["count"], 1)
        self.assertRefused("stackchan.gesture", {}, "missing_param")
        self.assertRefused("stackchan.gesture", None, "missing_param")
        for params in ({"name": "wave"}, {"name": 3}, {"name": "NOD"}, {"name": "nod", "count": 0},
                       {"name": "nod", "count": 6}, {"name": "nod", "count": 1.5}):
            with self.subTest(params=params):
                self.assertRefused("stackchan.gesture", params, "invalid_params")

    def test_lights_take_a_whole_colour_and_a_hold(self):
        reply, asked = self.one("stackchan.lights", {"r": 255, "g": 0, "b": 64})
        self.assertEqual(asked, "lights 255 0 64 10000")
        self.assertEqual(reply, {"ok": True, "payload": {"r": 255, "g": 0, "b": 64, "hold_s": 10}})
        reply, asked = self.one("stackchan.lights", {"r": 0, "g": 0, "b": 0, "hold_s": 0})
        self.assertEqual(asked, "lights 0 0 0 0")
        self.assertRefused("stackchan.lights", {"r": 255, "g": 0}, "missing_param")
        self.assertRefused("stackchan.lights", None, "missing_param")
        for params in ({"r": 256, "g": 0, "b": 0}, {"r": -1, "g": 0, "b": 0}, {"r": 1.5, "g": 0, "b": 0},
                       {"r": "1", "g": 0, "b": 0}, {"r": None, "g": 0, "b": 0},
                       {"r": 1, "g": 0, "b": 0, "hold_s": 601}, {"r": 1, "g": 0, "b": 0, "hold_s": 0.4}):
            with self.subTest(params=params):
                self.assertRefused("stackchan.lights", params, "invalid_params")

    def test_the_boards_refusals_carry_its_reason(self):
        for err, code in ((ESP_ERR_INVALID_STATE, "unavailable"), (ESP_ERR_NO_MEM, "busy"), (ESP_FAIL, "failed")):
            for command, params in (("stackchan.look", {}), ("stackchan.gesture", {"name": "nod"}),
                                    ("stackchan.lights", {"r": 1, "g": 2, "b": 3})):
                with self.subTest(command=command, code=code):
                    reply = self.assertRefused(command, params, code, err)
                    self.assertEqual(reply["error"]["message"], "the board says no")

    def test_another_stackchan_command_isnt_one_of_them(self):
        self.assertEqual(self.one("stackchan.dance", {}), (None, None))


if __name__ == "__main__":
    unittest.main()
