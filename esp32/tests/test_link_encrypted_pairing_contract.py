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

from __future__ import annotations

import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
APP_C = ROOT / "main" / "app.c"
BLE_SERVER_C = ROOT / "main" / "ble_server.c"
LINK_PAIRING_C = ROOT / "main" / "link_pairing.c"


def _function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[brace + 1 : i]
    raise AssertionError(f"could not find end of {signature}")


class LinkEncryptedPairingContractTest(unittest.TestCase):
    def test_plaintext_setup_is_hard_rejected(self) -> None:
        source = BLE_SERVER_C.read_text()
        sensitive = _function_body(source, "static bool is_sensitive_setup_action(")
        dispatch = _function_body(source, "static void dispatch_command_ex(")

        self.assertIn('strcmp(act, "wifi_scan") == 0', sensitive)
        self.assertIn('strcmp(act, "ota") == 0', sensitive)
        self.assertIn('strcmp(act, "device.ota") == 0', sensitive)
        self.assertIn('strcmp(act, "unpair") == 0', sensitive)
        self.assertIn('strcmp(act, "set_wifi") == 0', sensitive)
        self.assertIn('strcmp(act, "set_auth") == 0', sensitive)
        self.assertIn('decrypted && strcmp(act, "wifi_scan") == 0', dispatch)
        self.assertIn("link_pairing_plaintext_setup_blocked()", dispatch)
        self.assertIn('ble_server_send_status("error_encryption_required")', dispatch)
        self.assertLess(
            dispatch.index("link_pairing_plaintext_setup_blocked()"),
            dispatch.index('decrypted && strcmp(act, "wifi_scan") == 0'),
        )
        scan = _function_body(dispatch, 'decrypted && strcmp(act, "wifi_scan") == 0')
        self.assertIn('helper_task_create(scan_task, "scan", 4096, NULL, 5, NULL)', scan)
        # Setup helpers start through helper_task_create, so boards with
        # CONFIG_HOMEHUB_SETUP_TASKS_IN_PSRAM put their stacks in PSRAM.
        self.assertIn('helper_task_create(ble_ota_task, "ble_ota"', dispatch)
        self.assertIn('helper_task_create(unpair_task, "unpair"', dispatch)
        for action in ("wifi_scan", "set_wifi", "set_auth"):
            self.assertNotIn(
                f'}} else if (strcmp(act, "{action}") == 0)', dispatch
            )

        pairing = LINK_PAIRING_C.read_text()
        blocker = _function_body(pairing, "bool link_pairing_plaintext_setup_blocked(")
        self.assertIn("return true", blocker)

    def test_plaintext_status_allowlist_is_minimal(self) -> None:
        source = BLE_SERVER_C.read_text()
        allowlist = _function_body(source, "static bool plaintext_status_allowed(")
        send_status = _function_body(source, "static bool send_status(")

        self.assertEqual(
            set(re.findall(r'strcmp\(status, "([^"]+)"\)', allowlist)),
            {
                "error_encryption_required",
                "error_pairing_invalid_hello",
                "error_pairing_unavailable",
                "error_pairing_decrypt",
            },
        )
        self.assertIn("link_pairing_encrypt_status(status, reason, generation, &record_generation)", send_status)
        self.assertLess(
            send_status.index("link_pairing_encrypt_status(status, reason, generation, &record_generation)"),
            send_status.index("!plaintext_status_allowed(status)"),
        )
        self.assertIn("s_plaintext_status_blocked || !plaintext_status_allowed(status)", send_status)

    def test_plaintext_statuses_close_after_pairing_ready_until_disconnect(self) -> None:
        source = BLE_SERVER_C.read_text()
        dispatch = _function_body(source, "static void dispatch_command_ex(")
        status = _function_body(source, "static bool send_status(")
        gap = _function_body(source, "static int gap_event_cb(")
        reset = _function_body(source, "static void on_reset(")

        self.assertIn("static bool s_plaintext_status_blocked = false;", source)
        self.assertIn("s_plaintext_status_blocked = true;", dispatch)
        self.assertLess(
            dispatch.index("s_plaintext_status_blocked = true;"),
            dispatch.index("ble_server_send_chunked(reply)"),
        )
        self.assertIn("s_plaintext_status_blocked || !plaintext_status_allowed(status)", status)
        self.assertLess(
            status.index("s_plaintext_status_blocked || !plaintext_status_allowed(status)"),
            status.index("notify_payload((const uint8_t *)s_last_status"),
        )
        self.assertIn('!decrypted && s_plaintext_status_blocked', dispatch)
        self.assertLess(
            dispatch.index('strcmp(act, "pairing_encrypted") == 0'),
            dispatch.index("!decrypted && s_plaintext_status_blocked"),
        )
        self.assertLess(
            dispatch.index("!decrypted && s_plaintext_status_blocked"),
            dispatch.index("link_pairing_plaintext_setup_blocked()"),
        )
        self.assertGreaterEqual(gap.count("s_plaintext_status_blocked = false;"), 2)
        self.assertIn("s_plaintext_status_blocked = false;", reset)

    def test_encrypted_provision_v2_requires_device_token_pair(self) -> None:
        source = BLE_SERVER_C.read_text()
        dispatch = _function_body(source, "static void dispatch_command_ex(")

        self.assertIn('decrypted && strcmp(act, "provision_v2") == 0', dispatch)
        self.assertIn('cJSON_GetObjectItem(root, "token_type")', dispatch)
        self.assertIn("link_pairing_mark_provisioning_active()", dispatch)
        self.assertIn('strcmp(tt->valuestring, "device") == 0', dispatch)
        self.assertIn('cJSON_IsString(rt) && rt->valuestring && *rt->valuestring', dispatch)

        provision_v2_block = _function_body(
            dispatch, 'decrypted && strcmp(act, "provision_v2") == 0'
        )
        # The confirmed session replaces the removed shared client proof.
        self.assertNotIn("client_proof", provision_v2_block)
        self.assertNotIn("verify_client_proof_or_reset", provision_v2_block)
        self.assertNotIn('cJSON_GetObjectItem(root, "token")', provision_v2_block)
        self.assertLess(
            provision_v2_block.index("link_pairing_mark_provisioning_active()"),
            provision_v2_block.index("helper_task_create(provision_task"),
        )
        self.assertIn('!= pdPASS', provision_v2_block)
        self.assertIn("secure_free_str(a->password)", provision_v2_block)
        self.assertIn("secure_free_str(a->access_token)", provision_v2_block)
        self.assertIn("secure_free_str(a->refresh_token)", provision_v2_block)
        self.assertIn("secure_free_str(a->api_url)", provision_v2_block)
        self.assertIn("secure_free_str(a->api_url_v2)", provision_v2_block)
        self.assertIn("secure_free_str(a->noise_host)", provision_v2_block)

    def test_decrypted_setup_actions_require_confirmed_session(self) -> None:
        source = BLE_SERVER_C.read_text()
        confirm_gate = _function_body(source, "static bool is_sensitive_setup_action(")
        dispatch = _function_body(source, "static void dispatch_command_ex(")

        for action in [
            "provision",
            "provision_v2",
            "wifi_scan",
            "ota",
            "device.ota",
            "unpair",
            "set_wifi",
            "set_auth",
        ]:
            self.assertIn(f'strcmp(act, "{action}") == 0', confirm_gate + source)

        self.assertIn("decrypted && is_sensitive_setup_action(act)", dispatch)
        self.assertIn("!link_pairing_session_confirmed()", dispatch)
        self.assertIn('ble_server_send_status("error_pairing_confirm_required")', dispatch)
        self.assertLess(
            dispatch.index("} else if (decrypted && is_sensitive_setup_action(act)"),
            dispatch.index('decrypted && strcmp(act, "wifi_scan") == 0'),
        )
        self.assertLess(
            dispatch.index("} else if (decrypted && is_sensitive_setup_action(act)"),
            dispatch.index('decrypted && strcmp(act, "provision_v2") == 0'),
        )


    def test_factory_signature_uses_strict_pairing_signer_policy(self) -> None:
        pairing = LINK_PAIRING_C.read_text()
        factory = _function_body(
            pairing, "const char *link_pairing_sign_factory_test("
        )

        self.assertIn("pairing_signer_t signer = pairing_signer()", factory)
        self.assertIn("signer == PAIRING_SIGNER_COMMUNITY", factory)
        self.assertIn("signer != PAIRING_SIGNER_EFUSE", factory)
        self.assertNotIn("esp_efuse_key_block_unused", factory)
        self.assertNotIn("psa_import_key", factory)
        self.assertNotIn("psa_sign_hash", factory)
        self.assertIn("hardware_sign_hash(hash, sig)", factory)
        self.assertLess(
            factory.index("signer != PAIRING_SIGNER_EFUSE"),
            factory.index("hardware_sign_hash(hash, sig)"),
        )

    def test_decrypted_json_and_task_secrets_are_zeroized(self) -> None:
        ble = BLE_SERVER_C.read_text()
        delete_json = _function_body(ble, "static void delete_command_json(")
        wipe = _function_body(ble, "static void wipe_json_strings(")
        provision_task = _function_body(ble, "static void provision_task(")
        dispatch = _function_body(ble, "static void dispatch_command_ex(")

        self.assertIn("wipe_json_strings(root)", delete_json)
        self.assertIn("mbedtls_platform_zeroize(cur->valuestring", wipe)
        self.assertIn("secure_free_str(a->password)", provision_task)
        self.assertIn("secure_free_str(a->access_token)", provision_task)
        self.assertIn("mbedtls_platform_zeroize(plain", dispatch)

    def test_wifi_scan_results_require_encrypted_pairing(self) -> None:
        app = APP_C.read_text()
        scan = _function_body(app, "static bool send_cached_scan_to_client(")

        self.assertIn("link_pairing_session_confirmed()", scan)
        self.assertIn("ble_server_send_encrypted_json(json, session_generation)", scan)
        self.assertLess(scan.index("link_pairing_session_generation()"),
                        scan.index("link_pairing_session_confirmed()"))
        self.assertNotIn("ble_server_send_chunked(json)", scan)
    def test_provision_v2_device_key_is_validated_before_setup_starts(self) -> None:
        ble = BLE_SERVER_C.read_text()
        dispatch = _function_body(ble, "static void dispatch_command_ex(")
        worker = _function_body(ble, "static void provision_task(")
        block = dispatch[
            dispatch.index('decrypted && strcmp(act, "provision_v2") == 0') :
            dispatch.index('} else if (strcmp(act, "get_device_info") == 0)')
        ]

        # device_key, device_key_id, vm_id and vm_kind are all-or-none; the
        # parser and its malformed cases run in device_key_harness.c.
        self.assertIn("device_key_parse_provision(root, &a->device_key)", block)
        invalid = _function_body(block, "if (device_key_fields == DEVICE_KEY_FIELDS_INVALID)")
        self.assertIn('ble_server_send_status("error_invalid_device_key")', invalid)
        self.assertIn("return;", invalid)
        self.assertLess(block.index("device_key_fields == DEVICE_KEY_FIELDS_INVALID"),
                        block.index("link_pairing_mark_provisioning_active()"))
        self.assertLess(block.index("device_key_fields == DEVICE_KEY_FIELDS_INVALID"),
                        block.index("helper_task_create(provision_task"))
        self.assertIn("a->has_device_key = device_key_fields == DEVICE_KEY_FIELDS_VALID",
                      block)
        # No copy of the key on the BLE host stack; the worker's copy is wiped
        # on every exit, like the token strings.
        self.assertNotIn("device_key_binding_t device_key;", block)
        # The OTA URL copy failing, a token copy failing, and the task not starting.
        self.assertEqual(
            block.count("mbedtls_platform_zeroize(&a->device_key, sizeof(a->device_key))"), 3)
        self.assertIn("a->has_device_key ? &a->device_key : NULL", worker)
        self.assertIn("mbedtls_platform_zeroize(&a->device_key, sizeof(a->device_key))",
                      worker)
        self.assertNotIn("error_invalid_device_key",
                         _function_body(ble, "static bool plaintext_status_allowed("))

    def test_device_key_material_is_never_logged(self) -> None:
        for path in (APP_C, BLE_SERVER_C, ROOT / "main" / "config_store.c",
                     ROOT / "main" / "device_key.c"):
            for call in re.findall(r"ESP_LOG[EWIDV]\((.*?)\);", path.read_text(), re.S):
                self.assertIsNone(
                    re.search(r"->key(_id)?\b|key(_id)?_b64|valuestring", call),
                    msg=f"{path.name} logs key material: {call}",
                )



if __name__ == "__main__":
    unittest.main()
