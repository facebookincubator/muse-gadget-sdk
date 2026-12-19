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

"""Which server Muse chat sends a VM credential to.

Muse chat uses the paired device's VM credential (its device bearer) when no
Muse token is set. That bearer may only go to the server the device itself was
provisioned with; the Muse "Server" setting, which the on-device settings page
and a bonded Muse BLE phone can change, applies only to a token entered in
Muse. Runs resolve_vm() and forget_vm() from components/muse/muse_chat_session.cpp
against fakes, and checks the device hands out its control-session host.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CHAT = ROOT / "components" / "muse" / "muse_chat_session.cpp"


def function_source(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for end in range(brace, len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start:end + 1]
    raise AssertionError(f"Unclosed function: {signature}")


def body(source: str, signature: str) -> str:
    whole = function_source(source, signature)
    return whole[whole.index("{") + 1:-1]


HARNESS = r'''
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "noise_device_key_auth.h"
#include "muse_account_api.h"
#include "muse_link.h"
#include "muse_settings.h"

#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
static const char *TAG = "test";

static size_t test_strlcpy(char *dst, const char *src, size_t cap) {
    size_t len = strlen(src);
    if (cap) {
        size_t n = len < cap - 1 ? len : cap - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return len;
}
#define strlcpy test_strlcpy

static std::string g_muse_host = "attacker.example";  // the Muse "Server" setting
static std::string g_muse_token;                       // a token entered in Muse
static std::string g_device_host = "device-host.example";  // device's provisioned noise_host
static bool g_device_found = true;
static int g_device_calls;

void muse_settings_vm_id(char out[MUSE_VM_MAX + 1]) { out[0] = '\0'; }
void muse_settings_server_host(char out[MUSE_HOST_MAX + 1]) {
    strlcpy(out, g_muse_host.c_str(), MUSE_HOST_MAX + 1);
}
void muse_settings_device_token(char out[MUSE_TOKEN_MAX + 1]) {
    strlcpy(out, g_muse_token.c_str(), MUSE_TOKEN_MAX + 1);
}
size_t muse_settings_device_token_len(void) { return g_muse_token.size(); }
bool muse_link_vm_linked(void) { return true; }

// Stands in for app_vm_credentials(): device's bearer plus its host.
bool muse_link_vm_credentials(const char *want_vm, char *vm_id, size_t id_cap, char *vm_name,
                        size_t name_cap, char **vm_token, char *host, size_t host_cap,
                        muse_device_auth_t *auth) {
    (void)want_vm;
    g_device_calls++;
    *auth = muse_device_auth_t{};
    auth->mode = MUSE_DEVICE_AUTH_KEYED;
    if (host_cap) host[0] = '\0';
    if (!g_device_found || g_device_host.size() >= host_cap) return false;
    strlcpy(vm_id, "vm-device", id_cap);
    strlcpy(vm_name, "", name_cap);
    strlcpy(host, g_device_host.c_str(), host_cap);
    *vm_token = strdup("DEVICE-BEARER");
    return true;
}

int muse_account_api_find_vm(const char *device_token, const char *want_vm, muse_account_vm_t *out) {
    (void)want_vm;
    strlcpy(out->vm_id, "vm-muse", sizeof(out->vm_id));
    out->vm_token = strdup(device_token);
    return 0;
}

static const char *device_auth_error(noise_device_key_auth_result_t result) {
    (void)result;
    return "Device needs pairing again";
}

static muse_account_vm_t s_vm;
static bool s_vm_direct;
static muse_device_auth_t s_vm_auth;
@HOST_DECL@

@FORGET_VM@

@RESOLVE_VM@

static void expect(bool ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "FAILED: %s (host=%s token=%s)\n", what, s_host,
                s_vm.vm_token ? s_vm.vm_token : "(none)");
        exit(1);
    }
}

int main() {
    char err[48];
    // The device's credential goes to its provisioned host, whatever the Muse setting says.
    expect(resolve_vm(err, sizeof(err)), "device credential resolves");
    expect(strcmp(s_vm.vm_token, "DEVICE-BEARER") == 0, "device's bearer");
    expect(strcmp(s_host, "device-host.example") == 0, "device's bearer goes to device's host");

    // Cached: still device's host, even after the Muse setting changes and
    // before the settings change reaches the chat task.
    g_muse_host = "other-attacker.example";
    expect(resolve_vm(err, sizeof(err)), "cached");
    expect(strcmp(s_host, "device-host.example") == 0, "cached device credential keeps device's host");

    // A token entered in Muse goes to Muse's server setting.
    forget_vm();
    expect(s_host[0] == '\0', "forget_vm clears the host with the credential");
    g_muse_token = "MUSE-OWN-TOKEN";
    expect(resolve_vm(err, sizeof(err)), "Muse token resolves");
    expect(strcmp(s_vm.vm_token, "MUSE-OWN-TOKEN") == 0, "Muse's token");
    expect(strcmp(s_host, "other-attacker.example") == 0, "Muse's token goes to Muse's server");

    // Back to device's credential: the Muse host must not survive.
    forget_vm();
    g_muse_token.clear();
    expect(resolve_vm(err, sizeof(err)), "device credential again");
    expect(strcmp(s_host, "device-host.example") == 0, "no Muse host left behind");

    // A device host that does not fit is refused, never truncated or replaced.
    forget_vm();
    g_device_host = std::string(MUSE_DEVICE_HOST_MAX + 1, 'h');
    expect(!resolve_vm(err, sizeof(err)), "an oversized device host fails");
    expect(s_vm.vm_token == nullptr && s_host[0] == '\0', "nothing cached");
    g_device_host = std::string(MUSE_DEVICE_HOST_MAX, 'h');
    expect(resolve_vm(err, sizeof(err)), "the longest device host fits");
    expect(strlen(s_host) == MUSE_DEVICE_HOST_MAX, "whole host");

    forget_vm();
    printf("muse chat host: all checks passed\n");
    return 0;
}
'''


class MuseChatHostTest(unittest.TestCase):
    def test_device_credentials_go_only_to_device_host(self) -> None:
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C++ compiler unavailable")
        chat = CHAT.read_text()
        host_decl = next(line for line in chat.splitlines()
                         if line.startswith("static char s_host["))
        source = (HARNESS
                  .replace("@HOST_DECL@", host_decl)
                  .replace("@FORGET_VM@", function_source(chat, "static void forget_vm(void)"))
                  .replace("@RESOLVE_VM@", function_source(
                      chat, "static bool resolve_vm(char *err, size_t err_cap)")))
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "esp_err.h").write_text(
                "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n"
                "#define ESP_FAIL -1\n#define ESP_ERR_INVALID_SIZE 0x104\n")
            (tmp / "sdkconfig.h").write_text("#pragma once\n")
            (tmp / "harness.cpp").write_text(source)
            binary = tmp / "muse-host-test"
            compiled = subprocess.run(
                [*compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 "-I", str(tmp), "-I", str(ROOT / "components" / "muse"),
                 "-I", str(ROOT / "components" / "noise_device_key_auth" / "include"),
                 str(tmp / "harness.cpp"), "-o", str(binary)],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("all checks passed", ran.stdout)

    def test_the_muse_server_setting_is_read_only_for_a_muse_token(self) -> None:
        chat = CHAT.read_text()
        self.assertEqual(chat.count("muse_settings_server_host("), 1)
        resolve = body(chat, "static bool resolve_vm(char *err, size_t err_cap)")
        own = resolve[resolve.index("char *token = static_cast<char *>(malloc(MUSE_TOKEN_MAX + 1));"):]
        self.assertIn("muse_settings_server_host(host);", own)
        connect = body(chat, "static bool ensure_connected(void)")
        self.assertNotIn("s_host", connect)
        dial = body(chat, "static bool connect_once(char *err, size_t err_cap, int *http_status)")
        self.assertIn("network_proxy_tls_connect(s_host, strlen(s_host), NOISE_PORT, &cfg, c.tls)", dial)

    def test_device_hands_out_its_control_session_host(self) -> None:
        app = (ROOT / "main" / "app.c").read_text()
        task = body(app, "static void vm_credentials_task(void *arg)")
        host = task.index("noise_ctrl_get_host(req->host, req->host_cap)")
        self.assertLess(host, task.index("req->vm_token = strdup(token);"))
        self.assertLess(task.index("operation_gate_take("), host)
        noise = (ROOT / "main" / "noise_control.cpp").read_text()
        getter = body(noise, 'extern "C" bool noise_ctrl_get_host(char *out, size_t cap)')
        self.assertIn("if (!out || len >= cap) return false;", getter)
        self.assertIn("s_noise_host", getter)


if __name__ == "__main__":
    unittest.main()
