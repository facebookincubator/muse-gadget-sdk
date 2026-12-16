#!/usr/bin/env python3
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

"""A Wi-Fi join over Muse's phone setup service (components/muse/muse_ble.c's run_command, with the real setup
gate, muse_ble_gate.c): wifi.ssid, an optional wifi.pass, then wifi.connect. An open network sends no wifi.pass
(tools/muse/ble_setup.html leaves it out for an empty password) and joins with none; a password sent for an earlier
network never carries over to the next wifi.ssid."""

from __future__ import annotations

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"

FAKES = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_ble_gate.h"
#include "muse_line_origin.h"
#define CONFIG_MUSE_BOARD_WXM_WG1200 0
#define CONFIG_MUSE_MOTION_GESTURES 0
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_SIZE 0x104
#define MUSE_SSID_MAX 32
#define MUSE_PASS_MAX 64
#define MUSE_TOKEN_MAX 1023
#define MUSE_MIC_GAIN_MAX 36
#define MUSE_VOL_BY_PHONE 1
#define MUSE_BIG_CAPS 0
#define ESP_LOGI(tag, fmt, ...) ((void)(tag), (void)snprintf(NULL, 0, fmt, __VA_ARGS__))
static const char *TAG = "muse_ble";
static void *heap_caps_calloc(size_t n, size_t size, int caps) { (void)caps; return calloc(n, size); }
static void heap_caps_free(void *p) { free(p); }
static void mbedtls_platform_zeroize(void *p, size_t n) { memset(p, 0, n); }
static void muse_state_poke(void) {}
#define BLE_HS_CONN_HANDLE_NONE 0xffff
struct os_mbuf;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE, s_status_handle;
static struct os_mbuf *ble_hs_mbuf_from_flat(const void *d, uint16_t n) { (void)d; (void)n; return NULL; }
static int ble_gatts_notify_custom(uint16_t c, uint16_t h, struct os_mbuf *om) { (void)c; (void)h; (void)om; return 0; }
static char s_last[64];
static bool set_up(void) { return false; }   /* a gadget not set up: the gate takes the writes */
static volatile int64_t s_window_until_us;
static int64_t esp_timer_get_time(void) { return 5000000; }
static bool muse_ble_setup_window_open(void) { return false; }
static bool parse_int(const char *v, int lo, int hi, int *out) { (void)v; (void)lo; (void)hi; (void)out; return false; }
static char saved_ssid[MUSE_SSID_MAX + 1], saved_pass[MUSE_PASS_MAX + 1];
static int wifi_sets;
static void muse_settings_set_wifi_on(bool on) { (void)on; }
static void muse_settings_set_wifi(const char *ssid, const char *pass)
{
    snprintf(saved_ssid, sizeof(saved_ssid), "%s", ssid);
    snprintf(saved_pass, sizeof(saved_pass), "%s", pass);
    wifi_sets++;
}
static void muse_wifi_forget(const char *ssid) { (void)ssid; }
static bool muse_settings_set_hatch_host(const char *h) { (void)h; return true; }
static void muse_settings_set_hatch_vm(const char *v) { (void)v; }
static esp_err_t muse_settings_set_hatch_token(const char *t, bool append) { (void)t; (void)append; return ESP_OK; }
static void muse_hatch_test(void) {}
static void muse_voice_request_loopback(void) {}
static void muse_settings_set_volume_by(int v, int by) { (void)v; (void)by; }
static void muse_settings_set_speaker_on_by(int v, int by) { (void)v; (void)by; }
static void muse_settings_set_mic_gain(int v) { (void)v; }
static void muse_settings_set_brightness(int v) { (void)v; }
static int muse_settings_brightness_min(void) { return 10; }
static void muse_settings_set_sleep_s(int v) { (void)v; }
"""

DRIVER = r"""
/* Each argument is one line from the phone; prints every result, then what was saved. */
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        char line[128];
        snprintf(line, sizeof(line), "%s", argv[i]);
        run_command(line, MUSE_LINE_WIRELESS);
        printf("%s\n", s_last);
    }
    printf("saved %d [%s] [%s]\n", wifi_sets, saved_ssid, saved_pass);
    return 0;
}
"""


def block(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


class PhoneSetupWifiJoin(unittest.TestCase):
    def test_an_open_network_joins_with_no_password(self) -> None:
        ble = (MUSE / "muse_ble.c").read_text()
        code = FAKES + block(ble, "static bool s_token_parts;", "\n/* Lines run one at a time") + DRIVER
        with tempfile.TemporaryDirectory(prefix="muse-ble-join-") as tmp:
            src, exe = Path(tmp) / "join.c", Path(tmp) / "join"
            src.write_text(code)
            cc = shlex.split(os.environ.get("CC", "cc"))
            subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                            "-include", str(ROOT / "tests" / "host_compat.h"),   # strlcpy before glibc 2.38
                            "-I", str(MUSE), str(src), str(MUSE / "muse_ble_gate.c"), "-o", str(exe)], check=True)

            def run(*lines: str) -> list[str]:
                return subprocess.run([str(exe), *lines], capture_output=True, text=True,
                                      check=True).stdout.splitlines()

            # ble_setup.html's join for an open network: no wifi.pass.
            self.assertEqual(run("wifi.ssid=Cafe", "wifi.connect"),
                             ["wifi.ssid: ok", "wifi.connect: ok", "saved 1 [Cafe] []"])
            # A secured one, then an open one: the earlier password goes with its wifi.ssid.
            self.assertEqual(run("wifi.ssid=Home", "wifi.pass=secret", "wifi.connect")[-1], "saved 1 [Home] [secret]")
            self.assertEqual(run("wifi.ssid=Home", "wifi.pass=secret", "wifi.ssid=Cafe", "wifi.connect")[-1],
                             "saved 1 [Cafe] []")
            # An empty wifi.pass is an open network too.
            self.assertEqual(run("wifi.ssid=Cafe", "wifi.pass=", "wifi.connect")[-1], "saved 1 [Cafe] []")
            # No network name: nothing saved.
            self.assertEqual(run("wifi.pass=secret", "wifi.connect"),
                             ["wifi.pass: ok", "wifi.connect: error: send wifi.ssid first", "saved 0 [] []"])


if __name__ == "__main__":
    unittest.main()
