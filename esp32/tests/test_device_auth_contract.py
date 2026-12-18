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

"""Wiring of the device-key handshake that needs FreeRTOS/TLS to run end to end.

The handshake itself runs on the host in test_noise_device_key_handshake.py. These
checks pin how the control session (noise_control.cpp), app.c and Muse chat
use it: a keyed device never takes the keyless handshake, attestation (for a
VM that must attest) and trusted time are required, a build without a verifier
refuses such bindings, and no device-auth failure erases the device key or its
binding.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
NOISE = ROOT / "main" / "noise_control.cpp"
APP = ROOT / "main" / "app.c"
LED_C = ROOT / "main" / "led_status.c"
LED_H = ROOT / "main" / "led_status.h"
MUSE_GLUE = ROOT / "main" / "muse_glue.c"
MUSE_CHAT = ROOT / "components" / "muse" / "muse_chat_session.cpp"
KCONFIG = ROOT / "main" / "Kconfig.projbuild"
# Calls that erase or replace setup state; none may follow a device-auth failure.
CLEARS = ("config_clear", "config_set_device_key", "nvs_erase", "clear_setup_credentials",
          "reset_setup", "config_erase_key")


def body(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[brace + 1:i]
    raise AssertionError(f"no end for {signature}")


class DeviceKeyAuthIsOptInTest(unittest.TestCase):
    """CONFIG_HOMEHUB_DEVICE_KEY_AUTH, off by default: a build without it advertises nothing, ignores
    device-key fields in setup, never authenticates with a key, starts no SNTP and reports no
    device_auth health, as before device keys."""

    def test_off_by_default_and_no_sdk_profile_turns_it_on(self) -> None:
        kconfig = KCONFIG.read_text()
        block = kconfig[kconfig.index("config HOMEHUB_DEVICE_KEY_AUTH\n"):]
        block = block[:block.index("\n    config ", 1)]
        self.assertIn("default n", block)
        self.assertIn("depends on HOMEHUB_DEV_BUILD && HOMEHUB_DEVICE_KEY_AUTH", kconfig)
        profiles = [ROOT / "sdkconfig.defaults", *sorted((ROOT / "devices").glob("sdkconfig*"))]
        self.assertFalse([p.name for p in profiles if "CONFIG_HOMEHUB_DEVICE_KEY_AUTH=y" in p.read_text()])

    def test_keyed_paths_are_constant_false_without_it(self) -> None:
        noise = NOISE.read_text()
        keyed = noise[noise.index("    bool keyed() const {"):]
        keyed = keyed[:keyed.index("\n    }\n")]
        self.assertIn("#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH", keyed)
        self.assertIn("#else\n        return false;", keyed)
        chat = body(MUSE_CHAT.read_text(), "static bool vm_keyed(void)")
        self.assertIn("#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH", chat)
        self.assertIn("#else\n    return false;", chat)

    def test_each_entry_point_is_gated(self) -> None:
        app = APP.read_text()
        ble = (ROOT / "main" / "ble_server.c").read_text()
        noise = NOISE.read_text()
        gated = "#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH"
        # device_info's capability, the setup fields, the SNTP start and the health section.
        for source, needle in ((app, 'cJSON_AddNumberToObject(root, "device_key_auth"'),
                               (app, 'cJSON_AddBoolToObject(root, "secure_storage"'),
                               (app, "noise_device_key_time_init();"),
                               (ble, "device_key_parse_provision(root, &a->device_key)"),
                               (noise, "add_device_auth_health(health, warnings);")):
            before = source[:source.index(needle)]
            region = before[before.rindex(gated):]   # still open at the needle (nested #if/#endif balance)
            self.assertGreater(len(re.findall(r"(?m)^#if", region)), len(re.findall(r"(?m)^#endif", region)), needle)
        # Every reader of the stored binding sees none in a build without it.
        self.assertEqual(len(re.findall(r"config_device_key_state\(\)", app)), 1)
        helper = app[app.index("static config_device_key_state_t device_key_state(void) {"):]
        helper = helper[:helper.index("\n}\n")]
        self.assertRegex(helper, r"#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH\s+return config_device_key_state\(\);"
                                 r"\s+#else\s+return CONFIG_DEVICE_KEY_ABSENT;")
        self.assertRegex(noise, r"#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH\s+auth->state = config_device_key_state\(\);"
                                r"\s+#else\s+auth->state = CONFIG_DEVICE_KEY_ABSENT;")
        session = app[app.index("bool app_gadget_read_session_setup("):]
        self.assertRegex(session, r"#if !CONFIG_HOMEHUB_DEVICE_KEY_AUTH\s+mbedtls_platform_zeroize\(binding, sizeof\(\*binding\)\);")
        # A keyed setup whose binding can't be read whole hands over no
        # credential at all, never a keyless one.
        session = session[:session.index("\n}\n")]
        unusable = session[session.index("== CONFIG_DEVICE_KEY_UNUSABLE)"):]
        self.assertIn("mbedtls_platform_zeroize(access_token, access_size);", unusable)
        self.assertIn("ok = false;", unusable)

    def test_a_verifier_needs_it(self) -> None:
        validate = (ROOT / "cmake" / "validate_config.cmake").read_text()
        self.assertIn("if(DEVICE_KEY_ATTESTATION_COMPONENT AND NOT CONFIG_HOMEHUB_DEVICE_KEY_AUTH)", validate)


class ControlSessionTest(unittest.TestCase):
    def setUp(self) -> None:
        self.noise = NOISE.read_text()
        self.session = body(self.noise, "static session_result_t run_session(")

    def test_keyed_devices_take_only_the_device_handshake(self) -> None:
        handshake = self.session[self.session.index("// 3. Noise handshake"):]
        keyed = handshake.index("if (auth.keyed()) {")
        device = handshake.index("device_handshake(", keyed)
        keyless = handshake.index("} else if (!noise_handshake(tls, session, ws_buf, ws_buf_size)) {")
        self.assertLess(keyed, device)
        self.assertLess(device, keyless)
        self.assertEqual(self.noise.count("noise_handshake(tls, session"), 1)
        # A failed device handshake ends the attempt with its own result.
        failed = handshake[device:keyless]
        self.assertIn("result = session_result_for(handshake);", failed)
        self.assertIn("goto cleanup;", failed)

    def test_binding_is_checked_before_the_network(self) -> None:
        load = self.session.index("load_session_auth(&auth, &auth_detail)")
        clock = self.session.index("noise_device_key_time_trusted_now(nullptr)")
        tls = self.session.index("network_proxy_tls_connect(")
        self.assertLess(load, tls)
        self.assertLess(clock, tls)
        self.assertIn("auth_check = NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED;", self.session)
        self.assertIn("return session_result_for(auth_check);", self.session)

        loader = body(self.noise, "static noise_device_key_auth_result_t load_session_auth(")
        self.assertIn("config_device_key_state()", loader)
        self.assertIn("strcmp(bound_vm_id, s_vm_id) != 0", loader)
        self.assertIn("return NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE;", loader)
        self.assertIn(
            "auth->require_attestation = auth->vm_kind == DEVICE_VM_KIND_ATTESTED && !SKIP_ATTESTATION;",
            loader)

    def test_attested_binding_on_a_build_that_cannot_attest_dials_nowhere(self) -> None:
        # The sizing itself is compiled per board in test_noise_device_key_handshake.
        loader = body(self.noise, "static noise_device_key_auth_result_t load_session_auth(")
        refuse = loader.index(
            "if (usable && auth->vm_kind == DEVICE_VM_KIND_ATTESTED && !ATTESTATION_SUPPORTED) {")
        self.assertLess(refuse, loader.index("if (!usable) {"))
        self.assertIn('*detail = "attestation_unsupported";',
                      loader[refuse:loader.index("if (!usable) {")])
        # No verifier means no support, whatever the buffer size.
        self.assertRegex(self.noise, r"static constexpr bool ATTESTATION_SUPPORTED =\s+"
                                     r"NOISE_DEVICE_KEY_ATTESTATION && WS_BUF_SIZE >= ATTESTED_MSG2_WIRE_MAX;")
        # Unusable is retried slowly and shows "relink needed", before any TLS.
        self.assertIn("note_device_auth_result(auth_check, 0, auth_detail);", self.session)
        self.assertLess(self.session.index("load_session_auth(&auth, &auth_detail)"),
                        self.session.index("esp_tls_init()"))
        recv = body(self.noise, "static int ws_handshake_recv(")
        self.assertIn("NOISE_DEVICE_KEY_WS_RECV_TOO_LARGE", recv)
        frame = body(self.noise, "static ssize_t ws_recv_frame(")
        too_large = frame[frame.index("if (payload_len > buf_cap) {"):]
        self.assertIn("return NOISE_DEVICE_KEY_WS_RECV_TOO_LARGE;", too_large[:too_large.index("}")])

    def test_device_handshake_uses_the_shared_driver_with_attestation(self) -> None:
        glue = body(self.noise, "static noise_device_key_auth_result_t device_handshake(")
        self.assertIn("noise_device_key_handshake(crypto, session, io, params, outcome)", glue)
        self.assertIn("params.require_attestation = auth.require_attestation;", glue)
        self.assertIn("#if NOISE_DEVICE_KEY_ATTESTATION\n"
                      "    params.verify_attestation = noise_device_key_attestation_verify_on_worker;", glue)
        # The server's handshake deadline, and a stopping session cancels the wait.
        self.assertIn("params.monotonic_us = esp_timer_get_time;", glue)
        self.assertIn("params.attestation_ctx = &s_attestation_worker;", glue)
        self.assertIn(
            "static noise_device_key_attestation_worker_ctx_t s_attestation_worker = {session_stopping, nullptr};",
            self.noise)
        self.assertIn("return !s_running;", body(self.noise, "static bool session_stopping("))
        self.assertIn("params.trusted_now = trusted_wall_clock;", glue)
        self.assertIn("params.alloc = handshake_alloc;", glue)
        self.assertIn("noise_device_key_time_note_authenticated(", glue)
        alloc = body(self.noise, "static void *handshake_alloc(")
        self.assertIn("MALLOC_CAP_SPIRAM", alloc)
        self.assertIn("#if CONFIG_HOMEHUB_DEV_SKIP_ATTESTATION", self.noise)

    def test_verifier_is_an_optional_product_component(self) -> None:
        component = ROOT / "components" / "noise_device_key_auth"
        cmake = (component / "CMakeLists.txt").read_text()
        self.assertIn("idf_build_get_property(attestation_component DEVICE_KEY_ATTESTATION_COMPONENT)", cmake)
        self.assertIn('list(APPEND srcs "noise_device_key_attestation_worker.cpp")', cmake)
        self.assertIn("target_compile_definitions(${COMPONENT_LIB} PUBLIC NOISE_DEVICE_KEY_ATTESTATION=1)",
                      cmake)
        # The only verifier is the one the product names.
        self.assertIn("set(priv_requires esp_netif esp_timer nvs_flash)", cmake)
        self.assertIn("DEVICE_KEY_ATTESTATION_COMPONENT",
                      (ROOT / "cmake" / "project.cmake").read_text())
        header = (component / "include" / "noise_device_key_attestation.h").read_text()
        self.assertIn("#ifndef NOISE_DEVICE_KEY_ATTESTATION\n#define NOISE_DEVICE_KEY_ATTESTATION 0", header)
        guarded = header[header.index("#if NOISE_DEVICE_KEY_ATTESTATION\n"):]
        for symbol in ("noise_device_key_attestation_verify_until(",
                       "noise_device_key_attestation_capability(",
                       "noise_device_key_attestation_verify_on_worker("):
            self.assertIn(symbol, guarded)
        # The capability the phone reads comes from the verifier, only with one.
        info = body(APP.read_text(), "static void on_get_device_info(")
        cap = info.index("noise_device_key_attestation_capability()")
        self.assertIn("#if NOISE_DEVICE_KEY_ATTESTATION", info[:cap])

    def test_close_codes_reach_distinct_session_results(self) -> None:
        loop = self.session[self.session.index("while (!error && s_running) {"):]
        close = loop[loop.index("} else if (n == NOISE_DEVICE_KEY_WS_RECV_CLOSED) {"):]
        close = close[:close.index("} else if (n == -1) {")]
        self.assertIn("auth.keyed()", close)
        self.assertIn("noise_device_key_auth_result_for_close_code(s_last_close_code)", close)
        self.assertIn("closed_result = session_result_for(closed);", close)
        self.assertIn("result = error ? closed_result : SESSION_OK;", self.session)
        for name in ("SESSION_DEVICE_KEY_UNKNOWN", "SESSION_DEVICE_KEY_REVOKED",
                     "SESSION_DEVICE_STORE_LOCKED", "SESSION_DEVICE_REJECTED",
                     "SESSION_DEVICE_AUTH_UNAVAILABLE", "SESSION_VM_PROOF_MISMATCH",
                     "SESSION_ATTESTATION_FAILED", "SESSION_TIME_UNTRUSTED"):
            self.assertIn(f"    {name},", self.noise)
        task = body(self.noise, "static void noise_ctrl_task(")
        self.assertIn("notify_status(noise_device_key_auth_ws_status(device));", task)

    def test_keyed_session_is_up_only_after_the_vm_answers(self) -> None:
        self.assertIn("if (!auth.keyed()) announce_session_up();", self.session)
        rx = self.session[self.session.index("auto inbound = session.ProcessInboundWebSocketPayload("):]
        self.assertLess(rx.index("if (!inbound.ok()) {"), rx.index("if (!announced) announce_session_up();"))

    def test_no_device_auth_path_erases_credentials(self) -> None:
        # The session task wipes only its RAM copy of the key.
        for name in CLEARS:
            self.assertFalse(name in self.noise, name)

    def test_health_reports_device_auth(self) -> None:
        health = body(self.noise, "static void add_device_auth_health(")
        for field in ('"mode"', '"key_id_hint"', '"vm_kind"', '"attested"', '"time"',
                      '"last_failure"', '"last_close_code"', '"attestation_skipped"'):
            self.assertIn(field, health)
        self.assertIn('"attestation_skipped"', health)
        self.assertIn("add_device_auth_health(health, warnings);", self.noise)
        self.assertNotIn("auth.key,", health)


class AppTest(unittest.TestCase):
    def setUp(self) -> None:
        self.app = APP.read_text()

    def test_failures_change_led_and_status_but_never_erase(self) -> None:
        failure = body(self.app, "static void on_device_auth_failure(")
        for name in CLEARS:
            self.assertFalse(name in failure, name)
        self.assertIn("led_status_set_state(led_state_for_device_auth(result));", failure)
        self.assertIn("if (result == NOISE_DEVICE_KEY_AUTH_REJECTED) refresh_after_device_rejection();",
                      failure)
        self.assertNotIn("schedule_vm_auth_refresh()", failure)
        status = body(self.app, "static void on_ws_control_status(")
        self.assertIn("noise_device_key_auth_from_ws_status(status)", status)
        self.assertIn("on_device_auth_failure(device)", status)

    def test_4403_refresh_is_paced_independently(self) -> None:
        # A refresh restarts the session task (skipping its 4403 backoff) and a
        # successful fetch_vms clears schedule_vm_auth_refresh()'s own floor, so
        # 4403 refreshes need their own doubling gap, reset only by a session
        # that actually comes up.
        refresh = body(self.app, "static void refresh_after_device_rejection(")
        due = refresh.index("now < s_device_rejected_refresh_at_us")
        early_return = refresh.index("return;", due)
        schedule = refresh.index("schedule_vm_auth_refresh();")
        self.assertLess(early_return, schedule)
        self.assertIn("s_device_rejected_refresh_gap_us * 2", refresh)
        self.assertIn("VM_AUTH_REFRESH_MAX_INTERVAL_US", refresh)
        accepted = body(self.app, "static void note_vm_credentials_accepted(")
        self.assertNotIn("s_device_rejected_refresh", accepted)
        status = body(self.app, "static void on_ws_control_status(")
        connected = status[status.index('strcmp(status, "ws_connected") == 0'):]
        connected = connected[:connected.index("} else if")]
        self.assertIn("reset_device_rejected_refresh();", connected)
        self.assertEqual(self.app.count("reset_device_rejected_refresh();"), 1)

    def test_distinct_led_states(self) -> None:
        mapping = body(self.app, "static led_state_t led_state_for_device_auth(")
        groups = {
            "LED_STATE_DEVICE_RELINK_NEEDED": ("KEY_UNKNOWN", "KEY_REVOKED"),
            "LED_STATE_DEVICE_WAITING_UNLOCK": ("STORE_LOCKED",),
            "LED_STATE_DEVICE_REJECTED": ("REJECTED",),
            "LED_STATE_DEVICE_AUTH_UNAVAILABLE": ("UNAVAILABLE",),
            "LED_STATE_VM_PROOF_MISMATCH": ("VM_PROOF_MISMATCH",),
            "LED_STATE_ATTESTATION_FAILED": ("ATTESTATION_FAILED",),
        }
        header = LED_H.read_text()
        led = LED_C.read_text()
        patterns = set()
        for state, results in groups.items():
            self.assertIn(f"    {state},", header)
            case = led[led.index(f"case {state}:"):]
            case = case[:case.index("break;")]
            patterns.add(re.sub(r"\s+", " ", case.split(":", 1)[1]))
            for result in results:
                block = mapping[mapping.index(f"case NOISE_DEVICE_KEY_AUTH_{result}:"):]
                self.assertTrue(block.split("return", 1)[1].strip().startswith(state), result)
        self.assertEqual(len(patterns), len(groups), "each device-auth LED state looks different")
        glue = MUSE_GLUE.read_text()
        for state in groups:
            self.assertIn(f"case {state}:", glue)

    def test_time_starts_after_the_network_stack(self) -> None:
        run = body(self.app, "void app_run(void)")
        self.assertLess(run.index("wifi_mgr_init();"), run.index("noise_device_key_time_init();"))

    def test_muse_gets_the_same_credentials(self) -> None:
        task = body(self.app, "static void vm_credentials_task(")
        self.assertIn("load_muse_device_auth(binding, req->auth);", task)
        loader = body(self.app, "static void load_muse_device_auth(")
        self.assertIn("MUSE_DEVICE_AUTH_UNUSABLE", loader)
        self.assertIn("auth->attested = kind == DEVICE_VM_KIND_ATTESTED;", loader)
        self.assertIn("(kind == DEVICE_VM_KIND_ATTESTED && noise_ctrl_attestation_supported())", loader)


class MuseChatTest(unittest.TestCase):
    def setUp(self) -> None:
        self.chat = MUSE_CHAT.read_text()

    def test_keyed_link_uses_the_shared_device_handshake(self) -> None:
        connect = body(self.chat, "static bool connect_once(")
        keyed = connect.index("if (vm_keyed()) {")
        refuse = connect.index("} else if (s_vm_auth.mode != MUSE_DEVICE_AUTH_KEYLESS) {")
        keyless = connect.index("} else if (!noise_handshake(&c)) {")
        self.assertLess(keyed, refuse)
        self.assertLess(refuse, keyless)
        self.assertEqual(self.chat.count("noise_handshake(&c)"), 1)
        handshake = body(self.chat, "static noise_device_key_auth_result_t device_handshake(")
        self.assertIn("noise_device_key_handshake(*c->crypto, *c->session, io, params, outcome)", handshake)
        self.assertIn("#if NOISE_DEVICE_KEY_ATTESTATION\n"
                      "    params.verify_attestation = noise_device_key_attestation_verify_on_worker;", handshake)
        self.assertIn("params.monotonic_us = now_us;", handshake)
        self.assertIn("params.require_attestation = s_vm_auth.attested;", handshake)
        self.assertIn("#if CONFIG_HOMEHUB_DEV_SKIP_ATTESTATION", handshake)

    def test_attested_vm_needs_trusted_time_before_the_network(self) -> None:
        connect = body(self.chat, "static bool connect_once(")
        clock = connect.index("noise_device_key_time_trusted_now(nullptr) != NOISE_DEVICE_KEY_TIME_TRUSTED")
        self.assertLess(clock, connect.index("esp_tls_init()"))
        self.assertIn("device_auth_error(NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED)", connect)

    def test_unusable_key_connects_nowhere(self) -> None:
        resolve = body(self.chat, "static bool resolve_vm(")
        self.assertIn("s_vm_auth.mode != MUSE_DEVICE_AUTH_UNUSABLE", resolve)
        self.assertIn("forget_vm();", resolve)

    def test_close_codes_are_reported_not_acted_on(self) -> None:
        poll = body(self.chat, "static bool poll_socket(")
        self.assertIn("noise_device_key_auth_result_for_close_code(s_close_code)", poll)
        drop = body(self.chat, "static void drop_connection(")
        self.assertIn("device_auth_error(device)", drop)
        for name in ("muse_link_reset_setup", "config_clear", "reset_setup"):
            self.assertNotIn(name, drop)
        forget = body(self.chat, "static void forget_vm(")
        self.assertIn("memset(&s_vm_auth, 0, sizeof(s_vm_auth));", forget)


class AttestationWorkerTest(unittest.TestCase):
    """test_noise_device_key_attestation_worker runs the worker on host threads; these
    pin what the fakes cannot show."""

    def setUp(self) -> None:
        self.worker = (ROOT / "components" / "noise_device_key_auth"
                       / "noise_device_key_attestation_worker.cpp").read_text()

    def test_a_worker_that_cannot_start_is_a_local_failure(self) -> None:
        start = body(self.worker, "extern \"C\" void noise_device_key_attestation_verify_on_worker(")
        self.assertIn('*result = {false, "worker_unavailable", 0, true};', start)
        self.assertLess(start.index('"worker_unavailable"'), start.index("xTaskCreateWithCaps("))

    def test_no_wait_is_unbounded(self) -> None:
        self.assertNotIn("portMAX_DELAY", self.worker)
        self.assertIn("noise_device_key_attestation_verify_until(job_expired, job,", self.worker)

    def test_the_caller_deletes_a_worker_only_after_it_has_logged(self) -> None:
        # Deleting a task inside the logger would leave its lock held.
        task = body(self.worker, "void attestation_task(void *arg) {")
        self.assertLess(task.index("ESP_LOGI("),
                        task.index("compare_exchange_strong(running, JOB_DONE)"))

    def test_an_abandoned_worker_is_touched_only_while_it_cannot_be_reaped(self) -> None:
        # Once the job is JOB_ABANDONED the worker may end and the timer task
        # delete it, so the caller lowers it first. The worker in turn logs and
        # frees before it hands itself to the timer task, which may delete it
        # mid-call. The host fakes only delete a parked task, so neither
        # ordering shows up there.
        wait = body(self.worker, "extern \"C\" void noise_device_key_attestation_verify_on_worker(")
        self.assertLess(wait.index("vTaskPrioritySet(worker,"),
                        wait.index("compare_exchange_strong(running, JOB_ABANDONED)"))
        task = body(self.worker, "void attestation_task(void *arg) {")
        handoff = task.index("xTimerPendFunctionCall(reap_abandoned")
        self.assertLess(task.index("ESP_LOGW("), handoff)
        self.assertLess(task.index("heap_caps_free(job->bundle);"), handoff)


class TrustedTimeTest(unittest.TestCase):
    """noise_device_key_time.c wires the floor policy in noise_device_key_time.h (host-tested in
    test_noise_device_key_handshake) to the monotonic clock, SNTP and NVS."""

    def setUp(self) -> None:
        self.time = (ROOT / "components" / "noise_device_key_auth" / "noise_device_key_time.c").read_text()

    def test_the_floor_advances_with_the_monotonic_clock(self) -> None:
        read = body(self.time, "static uint64_t read_floor(void)")
        self.assertIn("esp_timer_get_time()", read)
        self.assertIn("noise_device_key_time_state_floor(&s_state, mono)", read)
        trusted = body(self.time, "noise_device_key_time_status_t noise_device_key_time_trusted_now(")
        self.assertIn("uint64_t floor = read_floor();", trusted)
        self.assertIn("noise_device_key_time_evaluate(atomic_load(&s_synced), now, floor)", trusted)
        note = body(self.time, "void noise_device_key_time_note_authenticated(")
        self.assertIn("noise_device_key_time_state_note(&s_state, evidence_unix_s, mono);", note)
        init = body(self.time, "void noise_device_key_time_init(void)")
        self.assertIn("noise_device_key_time_state_boot(build, stored, retained, esp_timer_get_time())", init)
        # Only authenticated evidence and elapsed time move it; SNTP never does.
        sync = body(self.time, "static void on_sntp_sync(")
        self.assertNotIn("s_state", sync.replace("read_floor()", ""))

    def test_the_advance_is_saved_without_new_evidence(self) -> None:
        init = body(self.time, "void noise_device_key_time_init(void)")
        self.assertIn("esp_timer_start_periodic(s_persist_timer, PERSIST_CHECK_US)", init)
        self.assertIn("persist_floor_if_due();", body(self.time, "static void persist_timer_cb("))
        self.assertIn("persist_floor_if_due();",
                      body(self.time, "void noise_device_key_time_note_authenticated("))
        due = body(self.time, "static void persist_floor_if_due(void)")
        self.assertIn("noise_device_key_time_state_persist_due(&s_state, mono, &floor)", due)
        self.assertIn("xTaskCreate(persist_floor_task", due)

    def test_a_software_reset_keeps_the_floor(self) -> None:
        # A VM can restart the device (device.ota) more often than the hourly
        # NVS save; RTC memory carries the floor across that.
        self.assertIn("static RTC_NOINIT_ATTR noise_device_key_time_retained_t s_retained;", self.time)
        read = body(self.time, "static uint64_t read_floor(void)")
        self.assertIn("if (s_retaining) noise_device_key_time_retained_store(&s_retained, floor);", read)
        self.assertIn("(void)read_floor();", body(self.time, "static void persist_timer_cb("))
        self.assertIn("(void)read_floor();",
                      body(self.time, "static void retain_floor_on_shutdown(void)"))
        note = body(self.time, "void noise_device_key_time_note_authenticated(")
        self.assertIn("noise_device_key_time_retained_store(&s_retained", note)
        init = body(self.time, "void noise_device_key_time_init(void)")
        load = init.index("uint64_t retained = noise_device_key_time_retained_load(&s_retained);")
        self.assertLess(load, init.index("s_retaining = true;"))
        self.assertIn("esp_register_shutdown_handler(retain_floor_on_shutdown)", init)
        self.assertRegex(self.time, r"#define PERSIST_CHECK_US \(60LL \* 1000000\)")


class BuildTimeFloorTest(unittest.TestCase):
    """The component's CMake turns the build time (SOURCE_DATE_EPOCH when set) into the
    unsigned floor noise_device_key_time.c compiles in."""

    def floor(self, epoch: str) -> str:
        if not shutil.which("cmake"):
            self.skipTest("cmake required to evaluate the component's CMake")
        component = ROOT / "components" / "noise_device_key_auth" / "CMakeLists.txt"
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            # The production CMakeLists with ESP-IDF's registration and target
            # settings stubbed: only its source properties matter here.
            (stage / "CMakeLists.txt").write_text('''cmake_minimum_required(VERSION 3.16)
project(build_time_floor NONE)
function(idf_build_get_property var)
    set(${var} "" PARENT_SCOPE)
endfunction()
function(idf_component_register)
    set(COMPONENT_LIB stub PARENT_SCOPE)
endfunction()
function(target_compile_features)
endfunction()
function(target_compile_options)
endfunction()
function(target_compile_definitions)
endfunction()
include("%s")
get_source_file_property(defs noise_device_key_time.c COMPILE_DEFINITIONS)
file(WRITE "${CMAKE_BINARY_DIR}/floor.txt" "${defs}")
''' % component.as_posix())
            subprocess.run(["cmake", "-S", str(stage), "-B", str(stage / "build")], check=True,
                           capture_output=True, timeout=60, env={**os.environ, "SOURCE_DATE_EPOCH": epoch})
            return (stage / "build" / "floor.txt").read_text()

    def test_an_early_epoch_keeps_the_source_minimum(self) -> None:
        # SOURCE_DATE_EPOCH=0 once wrapped to about 2^64 and refused every clock.
        self.assertEqual(self.floor("0"), "NOISE_DEVICE_KEY_BUILD_TIME_FLOOR=1796083200ULL")
        self.assertEqual(self.floor("1800000000"), "NOISE_DEVICE_KEY_BUILD_TIME_FLOOR=1799913600ULL")


class KconfigTest(unittest.TestCase):
    def test_skip_attestation_is_dev_only_and_off(self) -> None:
        kconfig = KCONFIG.read_text()
        block = kconfig[kconfig.index("config HOMEHUB_DEV_SKIP_ATTESTATION"):]
        block = block[:block.index("\n    config ", 10)]
        self.assertIn("depends on HOMEHUB_DEV_BUILD", block)
        self.assertIn("default n", block)
        for path in ROOT.glob("sdkconfig*"):
            self.assertNotIn("HOMEHUB_DEV_SKIP_ATTESTATION=y", path.read_text(), path)
        cmake = (ROOT / "cmake" / "validate_config.cmake").read_text()
        self.assertIn("if(CONFIG_HOMEHUB_DEV_SKIP_ATTESTATION AND NOT CONFIG_HOMEHUB_DEV_BUILD)",
                      cmake)


if __name__ == "__main__":
    unittest.main()
