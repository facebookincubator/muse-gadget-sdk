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

"""Exercise the actual firmware handshake with real host crypto.

Run after ESP-IDF and managed components are installed:
  IDF_PATH=/path/to/esp-idf python3 -m unittest tests.test_link_pairing_handshake
Optional overrides: MBEDTLS_SOURCE_DIR (Mbed TLS project root containing
 tf-psa-crypto/) and CJSON_SOURCE_DIR (directory containing cJSON.c and cJSON.h).
The eFuse hardware handle maps to a throwaway test scalar; no physical device or
production key is accessed. This does not validate ESP32 hardware signing.
"""
from __future__ import annotations

import hashlib
import os
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

# Also run as tests.test_link_pairing_handshake (see above).
sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_cjson import cjson_dir, cjson_source, require_cjson  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


def _function(source: str, signature: str) -> str:
    """A whole top-level function of source, from its signature to its closing brace."""
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def app_confirm_source() -> str:
    """app.c's setup confirmation timers as written there (start_confirm_timeout() through confirm_timer_fire(),
    setup_fail_for_session()'s failed Wi-Fi join, and on_provision()'s start: its refusals, up to its Wi-Fi or
    token-only work), between fakes:
    the test fires the timer, its task runs at once, and the status and disconnect go through the real session
    (link_pairing.c) the harness set up."""
    app = (ROOT / "main/app.c").read_text()
    kinds = re.search(r"^typedef enum \{ CONFIRM_TO_NONE[^}]*\} confirm_to_t;$", app, re.M).group(0)
    limits = "".join(re.search(rf"^#define {name} .*$", app, re.M).group(0) + "\n"
                     for name in ("PAIRING_CONFIRM_WINDOW_MS", "PAIRING_CONFIRMED_IDLE_TIMEOUT_MS"))
    tasks = app[app.index("static void confirm_timeout_task(void *arg) {"):]
    tasks = tasks[:tasks.index("\n}\n", tasks.index("static void confirm_timer_fire(void *arg) {")) + 3]
    fail = _function(app, "static void setup_fail_for_session(")
    joined = fail[fail.index("    if (wifi_only) {\n") + len("    if (wifi_only) {\n"):
                  fail.index("\n    } else if (session_generation != 0) {")]
    provision = _function(app, "static void on_provision(")
    start = provision.index("    if (!provision_gate_take()) {\n")
    starts = provision[start:provision.index("#if CONFIG_MUSE_GADGET_BLE_STANDALONE", start)]
    starts = starts.replace("        return;\n", "        return false;\n").replace("goto done;", "return false;")
    return r"""
#undef ESP_LOGW
#undef ESP_LOGE
static const char *test_warned;   // the last warning's format
#define ESP_LOGW(tag, fmt, ...) ((void)sizeof(tag), test_warned = (fmt))
#define ESP_LOGE(tag, fmt, ...) ((void)sizeof(tag))
#ifndef ESP_OK
#define ESP_OK 0
#endif
typedef int BaseType_t;
#define pdPASS 1
#define pdFAIL 0
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(int ticks) { (void)ticks; }
typedef struct { void (*callback)(void *); const char *name; } esp_timer_create_args_t;
typedef int *esp_timer_handle_t;
static int test_timer;
static bool test_timer_armed;
static int64_t test_timer_due;   // test_now when it fires
static void (*test_timer_cb)(void *);
static int esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    test_timer_cb = args->callback;
    *out = &test_timer;
    return ESP_OK;
}
static int esp_timer_start_once(esp_timer_handle_t timer, uint64_t us) {
    (void)timer;
    test_timer_armed = true;
    test_timer_due = test_now + (int64_t)us;
    return ESP_OK;
}
static int esp_timer_stop(esp_timer_handle_t timer) { (void)timer; test_timer_armed = false; return ESP_OK; }
static bool esp_timer_is_active(esp_timer_handle_t timer) { (void)timer; return false; }   // in its own callback
static BaseType_t helper_task_create(void (*fn)(void *), const char *name, int stack, void *arg, int prio,
                                     void *out) {
    (void)name; (void)stack; (void)prio; (void)out;
    fn(arg);   // the task runs at once
    return pdPASS;
}
static void helper_task_delete(void *task) { (void)task; }
static void stack_monitor_record(void *task) { (void)task; }
static void setup_window_lock_take(void) {}
static void setup_window_lock_give(void) {}
static void ui_set_status(const char *status) { (void)status; }
static const char *test_sent;   // the last status sent to the phone
static bool test_sealed;         // ...sealed for it in the session
static int test_disconnects;
static bool ble_server_send_pairing_status(const char *status, uint32_t generation) {
    char *sealed = link_pairing_encrypt_status(status, NULL, generation, NULL);
    test_sent = status;
    test_sealed = sealed != NULL;
    free(sealed);
    return test_sealed;
}
static void ble_server_disconnect_pairing_session(uint32_t generation) {
    test_disconnects++;
    (void)link_pairing_reset_session(generation);
}
static uint32_t s_confirm_generation, s_confirm_session_generation, s_retry_session;
""" + kinds + """
static esp_timer_handle_t s_confirm_timer;
static confirm_to_t s_confirm_to = CONFIRM_TO_NONE;
static uint32_t s_confirm_to_generation;
""" + limits + _function(app, "static uint32_t advance_confirm_generation_locked(void) {") + """
static void confirm_timer_fire(void *arg);
""" + _function(app, "static BaseType_t start_confirm_timeout(") + tasks + """
static void test_failed_join(uint32_t session_generation) {
""" + joined + """
}
#include "device_key.h"
#undef ESP_LOGI
#define ESP_LOGI(tag, fmt, ...) ((void)sizeof(tag))
static bool s_setup_wifi_out, s_setup_wifi_owed_now;
static bool test_gate_busy;   // another operation holds the gate
static bool provision_gate_take(void) { return !test_gate_busy; }
static bool test_attestation;   // this build checks a VM's attestation
static bool noise_ctrl_attestation_supported(void) { return test_attestation; }
static uint32_t s_consumed_session;   // a gadget session whose setup committed
static bool test_set_up;              // a set-up gadget set up again (its journal opens)
static int64_t test_journal_us;       // how long opening that journal takes (a flash copy)
typedef enum { CONFIG_SETUP_UNSET, CONFIG_SETUP_DONE, CONFIG_SETUP_UNKNOWN } config_setup_t;   /* config_store.h's */
static config_setup_t config_setup_state(void) { return test_set_up ? CONFIG_SETUP_DONE : CONFIG_SETUP_UNSET; }
static bool reprovision_begin_holding_session_tokens(void) { test_now += test_journal_us; return true; }
// True: the attempt goes on past its start (on_provision()'s refusals); device_key as the request carried it.
static bool test_provision_starts(uint32_t session_generation, const device_key_binding_t *device_key) {
""" + starts + """    (void)s_setup_wifi_out; (void)s_setup_wifi_owed_now; (void)s_consumed_session;
    (void)reprovision_begin_holding_session_tokens;
    return true;
}
"""


class LinkPairingHandshakeTest(unittest.TestCase):
    _temp: tempfile.TemporaryDirectory | None = None
    _harnesses: dict[tuple[bool, bool], Path] = {}

    @classmethod
    def tearDownClass(cls) -> None:
        if cls._temp:
            cls._temp.cleanup()

    def run_checked(self, command: list[str], cwd: Path) -> str:
        result = subprocess.run(command, cwd=cwd, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout[-12000:] + result.stderr[-12000:])
        return result.stdout

    def harnesses(self) -> dict[tuple[bool, bool], Path]:
        """The harness for each (manufacturer_attestation, gadget) build, built once per run."""
        cls = type(self)
        if cls._harnesses:
            return cls._harnesses
        idf_path = os.environ.get("IDF_PATH")
        crypto_path = os.environ.get("MBEDTLS_SOURCE_DIR")
        if crypto_path:
            mbedtls = Path(crypto_path).resolve()
        elif idf_path:
            mbedtls = Path(idf_path).resolve() / "components/mbedtls/mbedtls"
        else:
            self.skipTest("Set IDF_PATH or MBEDTLS_SOURCE_DIR for real-crypto pairing tests")
        crypto = mbedtls / "tf-psa-crypto"
        self.assertTrue(
            (crypto / "CMakeLists.txt").is_file(),
            "The selected ESP-IDF/Mbed TLS source has no tf-psa-crypto project",
        )
        cjson = require_cjson(cjson_dir()).resolve()
        cc = shlex.split(os.environ.get("CC", "cc"))
        cmake = shutil.which("cmake")
        self.assertTrue(cmake and cc and shutil.which(cc[0]), "Host C compiler and CMake are required")
        run = self.run_checked

        if cls._temp:   # an earlier build that failed
            cls._temp.cleanup()
        cls._temp = tempfile.TemporaryDirectory(prefix="link-pairing-test-")
        temp = Path(cls._temp.name).resolve()
        compat = temp / "compat"
        (compat / "mbedtls").mkdir(parents=True)
        # IDF relocated these public wrappers while retaining upstream APIs.
        # Map directly to the software headers; do not enable ESP hardware.
        for name in ("bignum", "ecp"):
            (compat / "mbedtls" / f"{name}.h").write_text(
                '#pragma once\n#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS\n'
                f'#include "mbedtls/private/{name}.h"\n'
            )
        (compat / "sdkconfig.h").write_text("")
        build = temp / "crypto-build"
        run([
            cmake, "-S", str(mbedtls), "-B", str(build),
            "-DENABLE_TESTING=OFF", "-DENABLE_PROGRAMS=OFF", "-DGEN_FILES=OFF",
            "-DMBEDTLS_FATAL_WARNINGS=OFF", "-DDISABLE_PACKAGE_CONFIG_AND_INSTALL=ON",
            "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_C_COMPILER={cc[0]}",
            "-DCMAKE_C_FLAGS=-I" + shlex.quote(str(compat)),
        ], temp)
        run([cmake, "--build", str(build), "--target", "tfpsacrypto", "-j", "4"], temp)
        built_crypto = build / "tf-psa-crypto"
        includes = [
            ROOT / "tests/pairing_fakes", ROOT / "tests/secure_random_fakes",
            ROOT / "components/secure_random/include", compat, ROOT / "main", cjson,
            crypto / "include", crypto / "drivers/builtin/include", crypto / "core",
            crypto / "drivers/builtin/src", built_crypto / "core",
        ]
        # Every archive the tfpsacrypto target built: the set and the names
        # differ between TF-PSA-Crypto releases (ESP-IDF v6.0.1 has 1.0,
        # v6.0.3 has 1.1).
        core = built_crypto / "core/libtfpsacrypto.a"
        libraries = [core, *sorted(set(built_crypto.rglob("*.a")) - {core})]
        confirm = temp / "app_confirm.c"
        confirm.write_text(app_confirm_source())
        # A Muse Gadget build too (CONFIG_MUSE_GADGET_BLE_AUDIO): its prompt has no timer and one press
        # confirms it, whenever it began.
        harnesses = {}
        for enabled, gadget in ((False, False), (True, False), (False, True)):
            executable = temp / f"pairing-{int(enabled)}-{int(gadget)}"
            command = [
                *cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-Wno-unused-variable",
                f"-DTEST_PAIRING_EFUSE_AUTH={int(enabled)}",
                f"-DCONFIG_MUSE_GADGET_BLE_AUDIO={int(gadget)}",
                # secure_random.c with the BT controller's status faked
                # (the harness turns the radio off and on).
                "-DCONFIG_BT_CONTROLLER_ENABLED=1", "-DTEST_COUNT_RNG_DRAWS=1",
                f'-DTEST_APP_CONFIRM_SOURCE="{confirm}"',
            ]
            for include in includes:
                command.extend(["-I", str(include)])
            library_args = [str(path) for path in libraries]
            if sys.platform.startswith("linux"):
                library_args = ["-Wl,--start-group", *library_args, "-Wl,--end-group"]
            command.extend([
                str(ROOT / "tests/link_pairing_handshake_harness.c"),
                str(ROOT / "main/pairing_transcript.c"),
                str(ROOT / "main/pairing_signer_policy.c"), str(ROOT / "main/token_fp.c"),
                str(ROOT / "components/secure_random/secure_random.c"),
                *cjson_source(cjson),
                *library_args, "-o", str(executable),
            ])
            run(command, temp)
            harnesses[(enabled, gadget)] = executable
        cls._harnesses = harnesses
        return harnesses

    def test_actual_pairing_modes_and_session_transitions(self) -> None:
        for (enabled, gadget), executable in self.harnesses().items():
            with self.subTest(manufacturer_attestation=enabled, gadget=gadget):
                out = self.run_checked([str(executable)], executable.parent)
                self.assertIn("PASS actual pairing:", out)
                # Each of the hello's security draws refused without a radio (secure_random).
                self.assertRegex(out, r"no radio: hello refused at each of its \d+ security draws")
                # token_fp_text(): the length and a SHA-256 prefix (what tools/redact.py's
                # fingerprint() prints too), none of the token's characters.
                fake = "mgst_FAKEfakeFAKEfake0123456789abcdefghijklmnopq"
                want = f"48 chars, sha256 {hashlib.sha256(fake.encode()).hexdigest()[:8]}"
                self.assertIn(f"FP {want}\n", out)
                self.assertNotIn(fake[5:], out)

    def scenario(self, name: str) -> None:
        executable = self.harnesses()[(False, False)]
        self.assertIn(f"ok {name}\n", self.run_checked([str(executable), name], executable.parent))

    def setup_scenario(self, name: str) -> None:
        """A setup-timer scenario on a Link build and a Muse Gadget build (BLE gadget audio: the bench's)."""
        for gadget in (False, True):
            with self.subTest(gadget=gadget):
                executable = self.harnesses()[(False, gadget)]
                self.assertIn(f"ok {name}\n", self.run_checked([str(executable), name], executable.parent))

    # A record's counter goes through link_pairing_decrypt_command() as the phone sends it. Each refused record is
    # one the gadget accepts under its own label (sealed at the counter it expects), so only the label is wrong.
    def test_record_counter_must_be_a_decimal_string(self) -> None:
        # A JSON number, an empty string, a sign, whitespace, a fraction, an exponent or hex: refused.
        self.scenario("counter-not-decimal")

    def test_record_counter_past_uint64_is_refused_not_wrapped(self) -> None:
        # 2^64 + n, 2^65 + n or 10 * 2^64 + n: refused, never read as n.
        self.scenario("counter-past-uint64")

    def test_record_counter_must_be_the_next_one(self) -> None:
        # An earlier counter, one ahead, or the largest: refused, though the record itself is the expected one.
        self.scenario("counter-not-next")

    def test_a_setup_retry_gets_its_own_window(self) -> None:
        # After a failed Wi-Fi join, a retry accepted near the end of the 2 minutes isn't ended by the idle limit
        # and has 2 minutes of its own.
        self.setup_scenario("setup-retry-before-timeout")

    def test_a_setup_retry_refused_at_the_gate_renews_nothing(self) -> None:
        # A retry the worker refuses (error_operation_in_progress, or a VM key this build can't check) starts nothing:
        # the 2 minutes still end the session.
        self.setup_scenario("setup-retry-refused-at-gate")

    def test_a_retry_that_outlasts_its_window_still_ends_the_session(self) -> None:
        # Its failure past its own window: the sealed pairing_confirm_timeout and a disconnect, not an open session.
        self.setup_scenario("setup-retry-outlasts-its-window")

    def test_a_request_after_the_commit_is_no_retry(self) -> None:
        # A persistent Link's setup session after its commit: another provision_v2 keeps what's left of the window,
        # and so does one after such a request's failed join.
        self.scenario("setup-duplicate-after-commit")

    def test_no_setup_retry_ends_the_session_saying_so(self) -> None:
        # No retry within the 2 minutes: pairing_confirm_timeout and a disconnect, the log naming the missing retry.
        self.setup_scenario("setup-timeout-without-retry")

    def test_a_refused_record_ends_the_session(self) -> None:
        # After a refused record the next counter's record is refused too, and a session whose first record was
        # refused can't count as having its finished one.
        self.scenario("refused-ends-session")


    def test_a_dismiss_after_the_links_end_takes_nothing(self) -> None:
        # A press seen up under the prompt while a takeover's hello holds it dismisses that session while its link
        # is up, also once the session has run out; once the link has ended (reset at the disconnect), it resolves
        # to no session, so the next phone's link is never dropped by it.
        self.scenario("dismiss-after-link-end")

    def test_a_takeover_that_runs_out_is_named_until_its_link_ends(self) -> None:
        # A takeover's hello whose client_finished never comes: once its 60 s pass, link_pairing_ran_out_session()
        # names that session (its prompt is gone, the press that finds it drops its link), also while the lock is
        # held elsewhere, until the link's end or the next hello (over at once); never a live one.
        self.scenario("takeover-runs-out")


if __name__ == "__main__":
    unittest.main()
