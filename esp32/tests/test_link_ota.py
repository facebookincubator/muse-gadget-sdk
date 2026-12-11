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

import hashlib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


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
                return source[start : end + 1]
    raise AssertionError(f"Unclosed function: {signature}")


def model_hash(model: str) -> str:
    """components/muse_image_id/CMakeLists.txt's MUSE_DEVICE_MODEL_HASH for a CONFIG_MUSE_DEVICE_MODEL_ID."""
    return ",".join(f"0x{b:02x}" for b in hashlib.sha256(model.encode()).digest()[:8])


class LinkOtaTest(unittest.TestCase):
    def compile_and_run(self, sources: list[Path], include: Path) -> str:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        binary = include / "ota-test"
        compiled = subprocess.run(
            [*compiler, "-std=c11", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror",
             "-DLINK_FAKE_CUSTOM_TASKS=1", "-DLINK_FAKE_CUSTOM_TIMER=1",
             "-DLINK_FAKE_CUSTOM_CURRENT_TASK=1",
             "-I", str(include), "-I", str(ROOT / "tests/link_fakes"),
             "-I", str(ROOT / "main"), "-I", str(ROOT / "components/muse_image_id/include"),
             *map(str, sources), "-o", str(binary)],
            capture_output=True, text=True,
        )
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        ran = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        return ran.stdout

    def harness(self, enabled: bool, dev: bool = True, mosaico: str = "", gadget: str = "",
                model: str = "", boot: bool = False) -> str:
        """Runs link_ota_harness.c in one configuration; returns its output
        (log lines included). mosaico: "" (another board), "board" (the
        ESP-Mosaico without its Vibe Mode overlay), "vibe" (its Vibe Mode
        build) or "vibe2" (for Vibe Mode 0.2, Recovery ABI 2). gadget: ""
        (a plain Home Link build), "refuse" (a Muse Gadget, musegadgets BLE
        audio: Wi-Fi OTA refused) or "same-board" (a Muse Gadget with
        CONFIG_MUSE_GADGET_WIFI_OTA_SAME_BOARD). model: a Home Link build's
        CONFIG_MUSE_DEVICE_MODEL_ID, sent real image heads (LINK_MODEL_TEST).
        boot: CONFIG_HOMEHUB_OTA_BOOT, the remote update's boot of its own."""
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "sdkconfig.h").write_text(
                ("#define CONFIG_HOMEHUB_OTA_ENABLED 1\n" if enabled else "")
                + ("#define CONFIG_HOMEHUB_OTA_BOOT 1\n" if boot else "")
                + f"#define CONFIG_HOMEHUB_DEV_BUILD {int(dev)}\n"
                + ("#define CONFIG_MUSE_BOARD_ESP_MOSAICO 1\n" if mosaico else "")
                + ("#define CONFIG_ESP_IRIS_OTA_DEFAULT_VIA_RECOVERY 1\n"
                   if mosaico.startswith("vibe") else "")
                + ("#define CONFIG_ESP_IRIS_RECOVERY_ABI 2\n"
                   "#define VIBE_SUBTYPE 0x20\n"  # app/test
                   if mosaico == "vibe2" else "")
                + ("#define CONFIG_MUSE_GADGET_BLE_AUDIO 1\n#define CONFIG_MUSE_GADGET_BLE_SMP 1\n"
                   "#define CONFIG_IDF_FIRMWARE_CHIP_ID 9\n"
                   "#define CONFIG_HOMEHUB_BLE_PRODUCT_CODE \"W175\"\n"
                   "#define CONFIG_MUSE_BOARD_ID \"waveshare_s3_175c\"\n" if gadget else "")
                + ("#define CONFIG_MUSE_GADGET_WIFI_OTA_SAME_BOARD 1\n" if gadget == "same-board" else "")
                + ("" if gadget else "#define CONFIG_IDF_FIRMWARE_CHIP_ID 9\n")
                + (f"#define LINK_MODEL_TEST 1\n#define MUSE_DEVICE_MODEL_HASH {model_hash(model)}\n"
                   if model else "")
            )
            # Print log lines (the refusals are checked), type-checking their arguments.
            (tmp / "esp_log.h").write_text(
                "#include <stdio.h>\n"
                "#define ESP_LOGI(tag, ...) (printf(\"%s: \", (tag)), printf(__VA_ARGS__), putchar('\\n'))\n"
                "#define ESP_LOGW ESP_LOGI\n#define ESP_LOGE ESP_LOGI\n"
            )
            sources = [ROOT / "main/ota.c", ROOT / "tests/link_ota_harness.c"]
            if enabled:   # its downloads; a build without OTA links no HTTP client
                sources.append(ROOT / "main/https_redirect.c")
            if gadget == "same-board" or (enabled and not gadget):   # a Home Link build checks the model
                sources.append(ROOT / "components/muse_image_id/muse_image_id.c")
            return self.compile_and_run(sources, tmp)

    def test_ota_disabled_and_enabled(self) -> None:
        for enabled, dev, mosaico in (
            (False, True, ""), (True, True, ""), (True, False, ""),
            (True, True, "board"), (False, True, "vibe"), (True, True, "vibe"),
            (True, True, "vibe2"),
        ):
            with self.subTest(enabled=enabled, dev=dev, mosaico=mosaico):
                self.assertIn("OTA harness passed", self.harness(enabled, dev, mosaico))

    def test_ota_boot(self) -> None:
        # CONFIG_HOMEHUB_OTA_BOOT: a remote update replies RESTARTING, restarts
        # and runs first in the next boot; a reset there never repeats it; an
        # update that does not install is reported by the next request for the
        # same URL (another URL runs); and a download that outlasts the boot's
        # timeout installs nothing.
        for dev in (True, False):
            with self.subTest(dev=dev):
                self.assertIn("OTA harness passed", self.harness(True, dev, boot=True))
        # A Muse Gadget refuses Wi-Fi OTA before any restart.
        self.assertIn("OTA harness passed", self.harness(True, gadget="refuse", boot=True))

    def test_ota_boot_runs_before_anything_else_takes_memory(self) -> None:
        # The boot from app_main() to the OTA boot's dispatch, run against
        # stubs (ota_boot_order_harness.c): an OTA boot watches the SAFE key
        # from its start, recovers storage and starts Wi-Fi, but no UI task,
        # audio or BLE, before the update; a normal boot starts them.
        main = (ROOT / "main/main.c").read_text()
        app = (ROOT / "main/app.c").read_text()
        run = function_source(app, "void app_run(void)")
        dispatch = run.index("ota_boot_run(join_wifi_for_ota_boot);")
        prefix = run[: run.index("#endif", dispatch) + len("#endif")]
        boot = (function_source(app, "bool app_ota_boot(void)") + "\n" + function_source(main, "void app_main(void)") + "\n"
                + prefix + '\n    step("session");\n}\n')
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        for gadget in (False, True):
            with self.subTest(gadget=gadget), tempfile.TemporaryDirectory() as name:
                tmp = Path(name)
                (tmp / "boot_under_test.inc").write_text(boot)
                (tmp / "sdkconfig.h").write_text(
                    "#define CONFIG_MUSE_ENABLED 1\n#define CONFIG_HOMEHUB_OTA_ENABLED 1\n"
                    "#define CONFIG_HOMEHUB_OTA_BOOT 1\n#define CONFIG_GADGET_PRODUCT_NAME \"Muse Gadget\"\n"
                    + ("#define CONFIG_MUSE_GADGET_BLE_AUDIO 1\n#define CONFIG_MUSE_GADGET_WIFI_OTA_SAME_BOARD 1\n"
                       if gadget else ""))
                binary = tmp / "boot-order"
                compiled = subprocess.run(
                    [*compiler, "-std=c11", "-Wall", "-Wno-unused-function", "-Wno-unused-variable",
                     "-I", str(tmp), str(ROOT / "tests/ota_boot_order_harness.c"), "-o", str(binary)],
                    capture_output=True, text=True)
                self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
                ran = subprocess.run([str(binary)], capture_output=True, text=True)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        # Only a product's remote update restarts for it, holding the operation
        # gate through the restart; BLE setup and BLE updates keep ota_start.
        remote = function_source(app, "bool app_start_remote_ota(")
        self.assertIn("ota_start_or_restart(url, force, remote_ota_status, NULL);", remote)
        self.assertEqual(app.count("ota_start_or_restart("), 1)
        bridge = function_source(app, "static void remote_ota_status(")
        self.assertIn("ev->result == OTA_RESULT_RESTARTING", bridge)

    def test_a_muse_gadget_refuses_wifi_ota(self) -> None:
        # An image built for the same chip with the dev key passes ESP-IDF's
        # chip id and signature checks. A Muse Gadget build updates over
        # Bluetooth only: ota_start refuses at once (UNSUPPORTED), downloads
        # nothing, and logs the URL's host and path, never its userinfo or
        # query.
        for enabled in (False, True):
            with self.subTest(enabled=enabled):
                out = self.harness(enabled, gadget="refuse")
                self.assertIn("OTA harness passed", out)
                line = next(l for l in out.splitlines() if "refused" in l)
                self.assertIn("link.ota: OTA refused: this Muse Gadget updates over Bluetooth", line)
                self.assertIn("offered version unknown (nothing downloaded)", line)
                self.assertIn("from ota.example.com:8443/fw/esp32c5/homelink-1.3.0.bin (query dropped)", line)
                for secret in ("secret-token-value", "X-Amz", "user:pw", "frag"):
                    self.assertNotIn(secret, out)

    def test_same_board_opt_in_checks_the_image_before_writing(self) -> None:
        # CONFIG_MUSE_GADGET_WIFI_OTA_SAME_BOARD: the download's first bytes
        # must name this board before esp_ota_begin and the first write: the
        # C5 image, a Home Link image for the S3, other products and older
        # images are refused with nothing written; this board's installs.
        out = self.harness(True, gadget="same-board")
        self.assertIn("OTA harness passed", out)
        refusals = [l for l in out.splitlines() if "Wi-Fi OTA refused before writing" in l]
        self.assertEqual(len(refusals), 7, out)
        self.assertIn("built for another chip (offered chip 23, (no product code) none, version 1000.0.0; "
                      "this is chip 9, W175 waveshare_s3_175c), from example.com/update.bin", refusals[0])
        self.assertIn("built for another board (offered chip 9, (no product code) none", refusals[1])
        self.assertIn("built for another board (offered chip 9, SCW1 sensecap_watcher", refusals[2])
        self.assertIn("no board description", refusals[4])
        self.assertEqual(out.count("image is this board's (W175)"), 3)

    def test_a_home_link_build_refuses_another_models_image(self) -> None:
        # The S3 Home Link boards share a chip, no product code and board
        # "none"; their device models tell them apart. The model is checked on
        # the download's first bytes before esp_ota_begin: another
        # model's image is refused with nothing written; this model's, an
        # image without a model (built before it) and one without a board
        # description install as before.
        out = self.harness(True, model="muse-gadget-seeed-respeaker-lite")
        self.assertIn("OTA harness passed", out)
        refusals = [l for l in out.splitlines() if "Wi-Fi OTA refused before writing" in l]
        self.assertEqual(len(refusals), 3, out)
        self.assertIn("built for another device model (offered chip 9, (no product code) none, version 1000.0.0; "
                      "this is chip 9,  none), from example.com/update.bin", refusals[0])
        self.assertIn("built for another chip", refusals[1])
        self.assertIn("built for another device model", refusals[2])
        self.assertEqual(out.count("image check: this board's"), 2, out)

    def test_wifi_ota_downloads_only_over_https(self) -> None:
        # A plain http:// image can be read or swapped on the way. ota_start
        # refuses a URL that isn't https:// at once (REFUSED, no task), and a
        # redirect whose Location doesn't resolve to an https URL before any
        # of its image is read or written, and before the HTTP client sees it
        # (ESP-IDF's own refusal logs the whole Location). A relative Location
        # resolves against the URL that answered and installs. Each refusal
        # logs the URL's host and path only.
        out = self.harness(True)
        self.assertIn("OTA harness passed", out)
        plain = [l for l in out.splitlines() if "OTA refused: the URL isn't https://" in l]
        self.assertEqual(len(plain), 6, out)
        self.assertIn("from ota.example.com:8080/fw/update.bin (query dropped)", plain[0])
        redirects = [l for l in out.splitlines() if "Wi-Fi OTA refused: a redirect left https" in l]
        self.assertEqual(len(redirects), 6, out)   # five that don't resolve to https, and two Locations
        self.assertIn("from example.com/update.bin", redirects[0])
        for secret in ("secret-token-value", "sig=", "user:pw", "frag"):
            self.assertNotIn(secret, out)

    def test_wifi_ota_gives_up_on_a_server_that_stalls(self) -> None:
        # A server that answers 200 and then sends nothing, stops partway, or
        # trickles a byte at a time: the download is given up (FAILED, with
        # the reason), nothing it sent is installed, and the update slot is
        # free again, so setup and the next update aren't held.
        out = self.harness(True)
        self.assertIn("OTA harness passed", out)
        # After 200 with nothing, partway through, and two pauses in the body.
        self.assertEqual(out.count("download stalled: no data for 30 s, from example.com/update.bin"), 4, out)
        self.assertEqual(out.count("download took longer than 10 min, from example.com/update.bin"), 1, out)

    def test_wifi_ota_keeps_what_esp_https_ota_checked(self) -> None:
        # The download replaced ESP-IDF's esp_https_ota: a redirect's body
        # never becomes the image's start, headers get the 30 s they had, a
        # page that isn't an app image (even forced) and another chip
        # revision's image are refused before anything is erased or written,
        # and a redirect off https is refused before ESP-IDF sees it.
        out = self.harness(True)
        self.assertIn("OTA harness passed", out)
        self.assertIn("Wi-Fi OTA refused before writing: not an app image", out)
        self.assertIn("Wi-Fi OTA refused before writing: built for another chip revision", out)
        self.assertNotIn("sig=1", out)

    def test_url_for_log(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "sdkconfig.h").write_text("")
            (tmp / "esp_log.h").write_text(
                "#include <stdio.h>\n"
                "#define ESP_LOGI(tag, ...) ((void)(tag), (void)sizeof(printf(__VA_ARGS__)))\n"
                "#define ESP_LOGW ESP_LOGI\n#define ESP_LOGE ESP_LOGI\n")
            source = tmp / "url.c"
            source.write_text(r'''
#include <stdio.h>
#include "ota.h"
#include "esp_app_desc.h"
static esp_app_desc_t app;
const esp_app_desc_t *esp_app_get_description(void) { return &app; }
int main(void) {
    static const char *urls[] = {
        "https://cdn.example.com/fw/esp32c5/muse-gadget-1.3.0.bin",
        "https://u:p@cdn.example.com/a?token=abc#x",
        "https://cdn.example.com/dl/AbCdEfGhIjKlMnOpQrStUvWxYz0123456789_-/fw.bin",
        "cdn.example.com/plain.bin",
        "",
        "https://cdn.example.com/" "0123456789012345678901234567890123456789012345678901234567890123456789"
        "/0123456789.0123456789.0123456789.0123456789.0123456789.0123456789.0123456789.bin",
        "//user:password@cdn.example.com/fw.bin",
        "///user:password@cdn.example.com/fw.bin",
        "http:/user:password@cdn.example.com/fw.bin",
        "//user:password@cdn.example.com/fw.bin?next=https://other.example/x",
    };
    for (unsigned i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
        char out[96];
        ota_url_for_log(urls[i], out, sizeof(out));
        puts(out);
    }
    char tiny[8];
    ota_url_for_log("https://cdn.example.com/x.bin", tiny, sizeof(tiny));
    puts(tiny);
    return 0;
}
''')
            out = self.compile_and_run([source, ROOT / "main/ota.c"], tmp).splitlines()
        self.assertEqual(out[0], "cdn.example.com/fw/esp32c5/muse-gadget-1.3.0.bin")
        self.assertEqual(out[1], "cdn.example.com/a (query dropped)")
        self.assertEqual(out[2], "cdn.example.com/dl/<38 chars>/fw.bin")
        self.assertEqual(out[3], "cdn.example.com/plain.bin")
        self.assertEqual(out[4], "(no URL)")
        self.assertEqual(out[5], "cdn.example.com/<70 chars>/0123456789.0123456789.0123456789.0123456789.0123456789"
                                 ".0123456789...")
        self.assertEqual(len(out[5]), 95)
        # Userinfo stays out wherever it sits: a scheme-relative authority, or a path segment.
        self.assertEqual(out[6], "cdn.example.com/fw.bin")
        self.assertEqual(out[7], "/<29 chars>/fw.bin")
        self.assertEqual(out[8], "http:/<29 chars>/fw.bin")
        # A "://" in the query isn't the scheme's.
        self.assertEqual(out[9], "cdn.example.com/fw.bin (query dropped)")
        self.assertEqual(out[10], "cdn....")

    def test_start_owns_url_and_reports_synchronous_failures_once(self) -> None:
        # Shared BLE transfers its operation gate to this callback, including
        # inline allocation/task-creation failures. Run the actual entry point.
        engine = (ROOT / "main/ota.c").read_text()
        app_source = (ROOT / "main/app.c").read_text()
        bridge_start = app_source.index("static ota_status_cb s_remote_ota_cb;")
        bridge_end = app_source.index("static bool restore_wifi_channel_hint", bridge_start)
        bridge = app_source[bridge_start:bridge_end]
        start = engine.index("typedef struct {")
        end = engine.index("} ota_ctx_t;", start) + len("} ota_ctx_t;")
        source = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "ota.h"
#include "app.h"
#include "https_redirect.h"
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define pdPASS 1
/* No refusal by policy here (not a Muse Gadget), and one update at a time:
 * the slot is claimed by a started update and given back on a failure. */
static bool refuse_by_policy(const char *url, ota_status_cb cb, void *user) {
    (void)url; (void)cb; (void)user; return false;
}
static bool refuse_unless_https(const char *url, ota_status_cb cb, void *user) {
    (void)url; (void)cb; (void)user; return false;
}
static ota_owner_t slot_owner;
bool ota_claim(ota_owner_t who) { if (slot_owner) return false; slot_owner = who; return true; }
void ota_release(ota_owner_t who) { assert(slot_owner == who); slot_owner = OTA_OWNER_NONE; }
ota_owner_t ota_owner(void) { return slot_owner; }
/* A build without CONFIG_HOMEHUB_OTA_BOOT: the bridge's start is ota_start(). */
void ota_start_or_restart(const char *url, bool force, ota_status_cb cb, void *user) {
    ota_start(url, force, cb, user);
}
static bool gate;
static unsigned gate_releases;
static bool operation_gate_take(int wait, const char *operation) {
    (void)wait; (void)operation;
    if (gate) return false;
    gate = true; return true;
}
static void operation_gate_give(void) { assert(gate); gate = false; gate_releases++; }
static unsigned allocation, fail_allocation, live, callbacks, tasks;
static bool fail_task;
static void *queued;
static void *allocate(size_t n, size_t size) {
    if (++allocation == fail_allocation) return NULL;
    void *p = calloc(n, size); assert(p); live++; return p;
}
static char *copy(const char *s) {
    if (++allocation == fail_allocation) return NULL;
    char *p = strdup(s); assert(p); live++; return p;
}
static char *open_url(const char *url) { return copy(url); }   /* ota.c's: the URL as opened */
static void release(void *p) { if (p) { assert(live); live--; free(p); } }
static void status(const ota_event_t *event, void *user) {
    assert(user == &callbacks && event->result == OTA_RESULT_FAILED); callbacks++;
}
static void remote_failure_status(const ota_event_t *event, void *user) {
    assert(gate);
    status(event, user);
    assert(!app_start_remote_ota("https://example/again.bin", false, NULL, NULL));
}
static void ota_task(void *arg) { (void)arg; }
static int xTaskCreate(void (*task)(void *), const char *name, unsigned depth,
                       void *arg, unsigned priority, void *out) {
    (void)name; (void)depth; (void)priority; (void)out;
    assert(task == ota_task); tasks++;
    if (fail_task) return 0;
    queued = arg; return pdPASS;
}
#define calloc allocate
#define strdup copy
#define free release
''' + engine[start:end] + '\n' + function_source(engine, "void ota_start(") + '\n' + bridge + r'''
int main(void) {
    for (int failure = 0; failure < 5; failure++) {
        allocation = live = callbacks = tasks = 0; queued = NULL;
        fail_allocation = failure == 2 ? 1 : failure == 3 ? 2 : 0;
        fail_task = failure == 4;
        ota_start(failure == 0 ? NULL : failure == 1 ? "" : "https://example/fw.bin",
                  true, status, &callbacks);
        assert(callbacks == 1 && live == 0 && queued == NULL);
        assert(tasks == (failure == 4));
    }
    for (int failure = 0; failure < 5; failure++) {
        allocation = live = callbacks = tasks = gate_releases = 0; queued = NULL;
        fail_allocation = failure == 2 ? 1 : failure == 3 ? 2 : 0;
        fail_task = failure == 4;
        assert(app_start_remote_ota(failure == 0 ? NULL : failure == 1 ? "" : "https://example/fw.bin",
                                   true, remote_failure_status, &callbacks));
        assert(callbacks == 1 && live == 0 && queued == NULL);
        assert(tasks == (failure == 4) && !gate && gate_releases == 1);
    }
    allocation = callbacks = tasks = fail_allocation = 0; fail_task = false;
    char url[] = "https://example/fw.bin";
    ota_start(url, true, status, &callbacks);
    assert(callbacks == 0 && tasks == 1 && live == 2);
    memset(url, 'x', sizeof(url) - 1);
    ota_ctx_t *ctx = queued;
    assert(strcmp(ctx->url, "https://example/fw.bin") == 0);
    assert(ctx->force && ctx->cb == status && ctx->user == &callbacks);
    free(ctx->url); free(ctx);
    assert(live == 0);
    ota_start(NULL, false, NULL, NULL); // optional callback remains optional
}
'''
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            harness = tmp / "start.c"
            (tmp / "sdkconfig.h").write_text("")
            harness.write_text(source)
            self.compile_and_run([harness], tmp)

    def test_disabled_ota_does_not_interrupt_setup(self) -> None:
        # Exercise the actual entry-point functions with fake connectivity/UI,
        # without linking the rest of app.c's hardware orchestration.
        app = (ROOT / "main/app.c").read_text()
        bridge_start = app.index("static ota_status_cb s_remote_ota_cb;")
        bridge_end = app.index("static bool restore_wifi_channel_hint", bridge_start)
        functions = app[bridge_start:bridge_end] + "\n" + "\n".join(function_source(app, signature) for signature in (
            "static bool start_wifi_join_ota_if_requested(",
            "static void on_ble_ota(",
        ))
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "sdkconfig.h").write_text("")
            source = tmp / "setup.c"
            source.write_text('''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "ota.h"
#include "esp_app_desc.h"
#define ESP_LOGI(...) ((void)0)
static esp_app_desc_t app = { .version = "1.0.0+g1234abcd" };
const esp_app_desc_t *esp_app_get_description(void) { return &app; }
typedef struct wifi_known_list wifi_known_list_t;   /* a setup's copy of its saved networks: none here */
static void put_back_setup_wifi(wifi_known_list_t **before) { assert(!*before); }
static __attribute__((unused)) void wifi_known_drop(wifi_known_list_t *list) { assert(!list); }
static __attribute__((unused)) wifi_known_list_t *s_ota_wifi_before;   /* never set: no setup here */
static int wifi_checks, statuses, callbacks;
static bool wifi_mgr_is_connected(void) { wifi_checks++; return false; }
static bool ble_server_send_pairing_status(const char *s, uint32_t generation) {
    assert(generation == 42);
    assert(strcmp(s, "ota_skipped") == 0);
    statuses++;
    return true;
}
static bool link_pairing_provisioning_session_valid(uint32_t generation) { return generation == 42; }
static bool link_pairing_session_is_current(uint32_t generation) { return generation == 42; }
static bool gate;
static bool operation_gate_take(int wait, const char *operation) {
    (void)wait; (void)operation;
    if (gate) return false;
    gate = true; return true;
}
static void operation_gate_give(void) { assert(gate); gate = false; }
static void setup_window_lock_take(void) {}
static void setup_window_lock_give(void) {}
static void ui_set_status(const char *s) {
    assert(strcmp(s, "ota_skipped") == 0);
    statuses++;
}
static void ble_ota_status(const ota_event_t *ev, void *user) {
    (void)user;
    assert(ev->result == OTA_RESULT_SKIPPED);
    callbacks++;
}
''' + functions + '''
int main(void) {
    for (int force = 0; force <= 1; force++) {
        // False means provision continues normal setup.
        assert(!start_wifi_join_ota_if_requested("https://example.com/fw.bin", force, 0, NULL));
        assert(!start_wifi_join_ota_if_requested("https://example.com/fw.bin", force, 42, NULL));
        assert(statuses == force * 2);
        on_ble_ota("https://example.com/fw.bin", force, 42);
        assert(statuses == (force + 1) * 2);
    }
    assert(wifi_checks == 0);
    assert(callbacks == 0); // Reports skipped directly, without calling ota_start.
    // The real disabled engine calls the remote bridge inline. Its optional
    // caller callback cannot be required to release the gate.
    assert(app_start_remote_ota("https://example.com/fw.bin", true, ble_ota_status, NULL));
    assert(callbacks == 1 && !gate);
    assert(app_start_remote_ota("https://example.com/fw.bin", true, NULL, NULL));
    assert(callbacks == 1 && !gate);
    return 0;
}
''')
            self.compile_and_run([source, ROOT / "main/ota.c"], tmp)

    def test_a_muse_gadget_ignores_setup_ota(self) -> None:
        # Link setup's ota_url and Link's BLE device.ota action on a Muse
        # Gadget: refused and logged, setup goes on, nothing is downloaded.
        app = (ROOT / "main/app.c").read_text()
        functions = "\n".join(function_source(app, signature) for signature in (
            "static bool start_wifi_join_ota_if_requested(",
            "static void on_ble_ota(",
        ))
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            # OTA's own code stays out (it's off here): the refusal comes first either way.
            (tmp / "sdkconfig.h").write_text("#define CONFIG_MUSE_GADGET_BLE_AUDIO 1\n")
            (tmp / "esp_log.h").write_text(
                "#include <stdio.h>\n"
                "#define ESP_LOGI(tag, ...) (printf(\"%s: \", (tag)), printf(__VA_ARGS__), putchar('\\n'))\n"
                "#define ESP_LOGW ESP_LOGI\n#define ESP_LOGE ESP_LOGI\n")
            source = tmp / "setup.c"
            source.write_text('''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "ota.h"
#include "esp_app_desc.h"
#include "esp_log.h"
static const char *TAG = "link.app";
static esp_app_desc_t app = { .version = "1.0.0+g1234abcd" };
const esp_app_desc_t *esp_app_get_description(void) { return &app; }
typedef struct wifi_known_list wifi_known_list_t;   /* a setup's copy of its saved networks: none here */
static void put_back_setup_wifi(wifi_known_list_t **before) { assert(!*before); }
static __attribute__((unused)) void wifi_known_drop(wifi_known_list_t *list) { assert(!list); }
static __attribute__((unused)) wifi_known_list_t *s_ota_wifi_before;   /* never set: no setup here */
static int statuses;
static bool wifi_mgr_is_connected(void) { assert(!"a refused OTA never asks for Wi-Fi"); return true; }
static bool ble_server_send_pairing_status(const char *s, uint32_t g) {
    assert(g == 42 && strcmp(s, "ota_skipped") == 0); statuses++; return true;
}
static bool gate;
static bool operation_gate_take(int wait, const char *what) { (void)wait; (void)what; assert(!gate); gate = true; return true; }
static void operation_gate_give(void) { assert(gate); gate = false; }
static bool link_pairing_provisioning_session_valid(uint32_t g) { return g == 42; }
static bool link_pairing_session_is_current(uint32_t g) { return g == 42; }
static void setup_window_lock_take(void) {}
static void setup_window_lock_give(void) {}
static void ui_set_status(const char *s) { assert(strcmp(s, "ota_skipped") == 0); statuses++; }
static void ble_ota_status(const ota_event_t *ev, void *user) { (void)ev; (void)user; assert(!"no ota_start"); }
''' + functions + '''
int main(void) {
    (void)TAG;
    assert(!start_wifi_join_ota_if_requested("https://example.com/fw.bin?sig=hidden", true, 42, NULL));
    assert(!start_wifi_join_ota_if_requested("https://example.com/fw.bin", false, 0, NULL));
    assert(!start_wifi_join_ota_if_requested("", false, 0, NULL));   /* nothing asked: nothing logged */
    on_ble_ota("https://example.com/fw.bin", true, 42);
    assert(statuses == 2 && !gate);   /* the pairing status and the UI's; the gate back */
    return 0;
}
''')
            out = self.compile_and_run([source, ROOT / "main/ota.c"], tmp)
        lines = [l for l in out.splitlines() if "refused" in l]
        self.assertEqual(len(lines), 3, out)
        self.assertIn("Link setup's ota_url refused: this Muse Gadget updates over Bluetooth", lines[0])
        self.assertIn("from example.com/fw.bin (query dropped)", lines[0])
        self.assertIn("Link's device.ota refused", lines[2])
        self.assertNotIn("hidden", out)

    def test_boot_checks_only_recorded_updates(self) -> None:
        # app_run's arming block: every PENDING_VERIFY image gets the health
        # check (and its rollback) except the ESP-Mosaico's Vibe Mode install,
        # which is marked valid at once.
        app = (ROOT / "main/app.c").read_text()
        start = app.index("    // Arm OTA rollback verification.")
        block = app[start : app.index("    xTaskCreate(ota_verify_task", start)]
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "sdkconfig.h").write_text("")
            source = tmp / "arm.c"
            source.write_text("""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include "esp_ota_ops.h"
#define TAG "test"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
static const esp_partition_t part = { .address = 0x20000 };
static esp_ota_img_states_t state;
static bool vibe_mode;
static atomic_bool s_ota_pending_verify;
static int marked, forgotten;
const esp_partition_t *esp_ota_get_running_partition(void) { return &part; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t *p, esp_ota_img_states_t *s) {
    assert(p == &part);
    *s = state;
    return ESP_OK;
}
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void) { marked++; return ESP_OK; }
static bool ota_installed_by_vibe_mode(void) { return vibe_mode; }
static void ota_verify_forget(void) { forgotten++; }
static void arm(esp_ota_img_states_t st, bool vibe) {
    state = st; vibe_mode = vibe;
    s_ota_pending_verify = false; marked = forgotten = 0;
""" + block + """
}
int main(void) {
    arm(ESP_OTA_IMG_PENDING_VERIFY, false);   /* any other install: checked */
    assert(s_ota_pending_verify && !marked && !forgotten);
    arm(ESP_OTA_IMG_PENDING_VERIFY, true);    /* Vibe Mode's install: valid now */
    assert(!s_ota_pending_verify && marked == 1 && forgotten == 1);
    arm(ESP_OTA_IMG_VALID, false);            /* an update that never booted */
    assert(!s_ota_pending_verify && !marked && forgotten == 1);
    arm(ESP_OTA_IMG_VALID, true);
    assert(!s_ota_pending_verify && !marked);
    return 0;
}
""")
            self.compile_and_run([source], tmp)

    def test_boot_leaves_a_bluetooth_update_to_smp(self) -> None:
        # With MCUmgr SMP in the build, a PENDING_VERIFY image a Wi-Fi OTA
        # didn't record is a Bluetooth update's: SMP keeps it at its own mark
        # and the health check never rolls it back; a Wi-Fi OTA's own still is.
        app = (ROOT / "main/app.c").read_text()
        start = app.index("    // Arm OTA rollback verification.")
        block = app[start : app.index("    xTaskCreate(ota_verify_task", start)]
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "sdkconfig.h").write_text("#define CONFIG_MUSE_GADGET_BLE_SMP 1\n")
            source = tmp / "arm.c"
            source.write_text("""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include "sdkconfig.h"
#include "esp_ota_ops.h"
#define TAG "test"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
static const esp_partition_t part = { .address = 0x20000 };
static esp_ota_img_states_t state;
static bool vibe_mode, recorded;
static atomic_bool s_ota_pending_verify;
static int marked, forgotten;
const esp_partition_t *esp_ota_get_running_partition(void) { return &part; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t *p, esp_ota_img_states_t *s) {
    assert(p == &part);
    *s = state;
    return ESP_OK;
}
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void) { marked++; return ESP_OK; }
static bool ota_installed_by_vibe_mode(void) { return vibe_mode; }
static bool ota_verify_recorded_for_running(void) { return recorded; }
static void ota_verify_forget(void) { forgotten++; }
static void arm(esp_ota_img_states_t st, bool rec) {
    state = st; recorded = rec; vibe_mode = false;
    s_ota_pending_verify = false; marked = forgotten = 0;
""" + block + """
}
int main(void) {
    arm(ESP_OTA_IMG_PENDING_VERIFY, true);    /* a Wi-Fi OTA's: checked, rolled back if it fails */
    assert(s_ota_pending_verify && !marked && !forgotten);
    arm(ESP_OTA_IMG_PENDING_VERIFY, false);   /* a Bluetooth update's: SMP's, never rolled back here */
    assert(!s_ota_pending_verify && !marked && forgotten == 1);
    arm(ESP_OTA_IMG_VALID, false);
    assert(!s_ota_pending_verify && !marked);
    return 0;
}
""")
            self.compile_and_run([source], tmp)

    def test_a_bluetooth_update_on_a_wifi_gadget_is_kept_at_either_mark(self) -> None:
        # mg_glue.c's keep mark for an SMP image on a Wi-Fi + BLE build: the
        # control session up, or the boot guard's healthy mark (BLE reachable +
        # 30 s), whichever comes first, saved network or not (mg_ble adds the
        # 30 s floor). BLE-only builds keep the boot guard's mark (no hook).
        glue = (ROOT / "main/mg_glue.c").read_text()
        start = glue.index("static bool smp_keep_mark(void) {")
        fn = glue[start : glue.index("\n}\n", start) + 3]
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "sdkconfig.h").write_text("")
            source = tmp / "keep.c"
            source.write_text("""
#include <assert.h>
#include <stdbool.h>
static bool session_up, healthy, reachable, ota_recorded;
static bool noise_ctrl_is_connected(void) { return session_up; }
static bool ota_verify_recorded_for_running(void) { return ota_recorded; }
static bool muse_bootguard_is_healthy(void) { return healthy; }
static bool ble_server_ever_reachable(void) { return reachable; }
""" + fn + """
int main(void) {
    session_up = healthy = reachable = false; assert(!smp_keep_mark());
    session_up = true;                         assert(smp_keep_mark());   /* the control session first */
    session_up = false; healthy = reachable = true; assert(smp_keep_mark());   /* or BLE healthy, away from Wi-Fi */
    reachable = false;                         assert(!smp_keep_mark());
    healthy = false; reachable = true;         assert(!smp_keep_mark());   /* not before 30 s */
    /* An image device.ota installed has one verifier, its control session: never Bluetooth's mark first. */
    ota_recorded = true; healthy = reachable = true; session_up = false; assert(!smp_keep_mark());
    session_up = true;                         assert(smp_keep_mark());
    return 0;
}
""")
            self.compile_and_run([source], tmp)


if __name__ == "__main__":
    unittest.main()
