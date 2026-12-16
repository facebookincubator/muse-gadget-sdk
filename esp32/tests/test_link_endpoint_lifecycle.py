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

import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_link_unpair_storage_contract import _function_body


ROOT = Path(__file__).resolve().parents[1]


class LinkEndpointLifecycleTest(unittest.TestCase):
    def test_endpoint_lifecycle(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        app = (ROOT / "main/app.c").read_text()
        api = (ROOT / "main/vm_api.c").read_text()
        noise = (ROOT / "main/noise_control.cpp").read_text()
        provision = _function_body(app, "static void on_provision(")
        # The credential and endpoint block: this setup's tokens, then its hosts.
        # (The OTA round, image commit and device-key binding before it run in
        # test_setup_ota_round's harness.)
        start = provision.index("    if (!accept_pairing_credentials(")
        provision = provision[start:provision.index("#if !PAIR_THEN_RESTART", start)]
        self.assertLess(provision.index("accept_pairing_credentials("),
                        provision.index("save_setup_endpoints("))
        boot = _function_body(app, "void app_run(")
        boot = boot.split('heap_snapshot("after noise_ctrl_init");', 1)[1]
        boot = boot.split("bool skip_boot_scan", 1)[0]

        # Execute the real setters and application blocks, with only storage,
        # transport and unrelated boot services replaced by host fakes.
        production = "\n".join(re.findall(
            r"^(?:static char s_(?:api_base|noise_host)\[.*|"
            r"#define NOISE_DEFAULT_HOST .*)$",
            api + noise, re.MULTILINE,
        ))
        for source, signature in (
            (api, "void vm_api_set_base_url(const char *url)"),
            (api, "static void make_api_url(char *out, size_t out_cap, const char *path)"),
            (noise, "void noise_ctrl_set_host(const char *host)"),
            (app, "static bool save_setup_endpoints(const char *api_url, const char *api_url_v2,\n"
                  "                                 const char *noise_host)"),
            (app, "static bool save_setup_vm(const char *preferred_vm_id)"),
            (app, "static void setup_disconnect_to_clean(void)"),
            (app, "static bool setup_wipe_to_clean(setup_reset_scope_t scope)"),
        ):
            production += "\n" + signature + " {" + _function_body(source, signature) + "}\n"

        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include "vm_api.h"
#include "diagnostic_log.h"
#include "muse_server_hosts.h"
#include "setup_boot.h"
#define CONFIG_MUSE_ENABLED 0
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define ESP_OK 0
#define ESP_OTA_IMG_PENDING_VERIFY 1
#define esp_ota_get_running_partition() NULL
#define esp_ota_get_state_partition(p, s) ((void)(p), (void)(s), -1)
#define esp_ota_mark_app_valid_cancel_rollback() ESP_OK
#define ota_installed_by_vibe_mode() false
#define ota_verify_forget() ((void)0)
#define ESP_LOGI(...) ((void)0)
#define xTaskCreate(...) ((void)0)
typedef int esp_partition_t;
typedef int esp_ota_img_states_t;
static atomic_bool s_ota_pending_verify;
static bool commit_pending_image_on_this_stack(const char *why) { (void)why; return true; }   /* test_setup_ota_round.py */
static char stored[5][256];
static bool complete, provisioned, booting, checked_setup;
static const char *fail_key;
static int failures, disconnects, log_clears, accepts;
static bool accept_ok = true;
#if CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS
// A development build takes any host setup sends.
static const char *custom_api = "https://custom-api.example";
static const char *custom_api_v2 = "https://custom-api-v2.example";
static const char *custom_noise = "custom-noise.example";
static const char *next_api_v2 = "https://next-api.example";
static const char *next_noise = "next-noise.example";
#else
// A release build takes only the Muse app's hosts.
static const char *custom_api = "https://hatch-api.meta.ai";
static const char *custom_api_v2 = "https://hatch-api.meta.ai";
static const char *custom_noise = "hatch.metaaivm.com";
static const char *next_api_v2 = "https://api.muse.ai";
static const char *next_noise = "hatch.metaaivm.com";
#endif
static const char *foreign_api = "https://api.muse.ai.example";
static const char *foreign_noise = "hatch.metaaivm.com.example";

static int key_index(const char *key) {
    if (!strcmp(key, "ssid")) return 0;
    if (!strcmp(key, "api_url")) return 1;
    if (!strcmp(key, "api_url_v2")) return 3;
    if (!strcmp(key, "setup_vm")) return 4;
    assert(!strcmp(key, "noise_host"));
    return 2;
}
static bool config_set_str(const char *key, const char *value) {
    if (fail_key && !strcmp(key, fail_key)) return false;
    snprintf(stored[key_index(key)], sizeof(stored[0]), "%s", value);
    return true;
}
static bool config_erase_key(const char *key) { return config_set_str(key, ""); }
static bool skipped;   /* a gadget's token-only setup: Wi-Fi skipped */
static bool config_get_str(const char *key, char *value, size_t cap) {
    if (!strcmp(key, "setup_wifi")) {   /* the Wi-Fi skip mark */
        snprintf(value, cap, "%s", skipped ? "skipped" : "");
        return skipped;
    }
    int index = key_index(key);
    if (booting && index != 0) assert(checked_setup && complete && provisioned);
    snprintf(value, cap, "%s", stored[index]);
    return stored[index][0] != '\0';
}
/* config_store.h's reading of the marker (config_setup_t): this harness's, or unknown while held or marker_unknown. */
typedef enum { CONFIG_SETUP_UNSET, CONFIG_SETUP_DONE, CONFIG_SETUP_UNKNOWN } config_setup_t;
static bool setup_held, marker_unknown;
__attribute__((unused)) static config_setup_t config_setup_state(void) {
    checked_setup = true;
    return setup_held || marker_unknown ? CONFIG_SETUP_UNKNOWN : (complete) ? CONFIG_SETUP_DONE : CONFIG_SETUP_UNSET;
}
__attribute__((unused)) static bool config_setup_complete(void) { return config_setup_state() == CONFIG_SETUP_DONE; }
__attribute__((unused)) static bool config_setup_unset(void) { return config_setup_state() == CONFIG_SETUP_UNSET; }
__attribute__((unused)) static bool config_setup_held(void) { return setup_held; }
__attribute__((unused)) static void config_hold_setup(void) { setup_held = true; }
/* Tokens a boot leaves the gadget unset with go unused until the next boot (config_store.h). */
static bool withheld;
static void config_withhold_credentials(void) { withheld = true; }
static bool config_credentials_withheld(void) { return withheld; }
static bool config_is_provisioned(void) { return provisioned && !withheld; }
static bool config_mark_setup_complete(void) { complete = true; return true; }

/* A community build (identity.h); config_key_lookup() finds node_id whenever provisioned. */
static bool identity_unstored_id_usable(void) { return false; }
static bool config_clear_setup(void) {
    memset(stored, 0, sizeof(stored));
    complete = provisioned = skipped = false;
    return true;
}
static bool config_clear_pairing(void) {
    for (int i = 1; i < 5; i++) stored[i][0] = '\0';
    provisioned = false;
    return true;
}
/* An unpair: config_clear_setup()'s keys, Wi-Fi included, but the device key, which this fixture doesn't model. */
static bool config_unpair(void) {
    if (!config_clear_pairing()) return false;
    stored[0][0] = '\0';
    complete = skipped = false;
    return true;
}
/* A failed setup's clean-up: the pairing, its network kept. */
static bool config_clear_failed_setup(void) {
    if (!config_clear_pairing()) return false;
    complete = skipped = false;
    return true;
}
static bool owner_data_forget(const char *why, bool forget_wifi) {   /* test_owner_data.py */
    (void)why; (void)forget_wifi;
    return true;
}
/* A boot finishing an owner change (app.c boot_forget_owner(), run by test_link_token_refusal.py). */
static bool boot_forget_owner(const char *why) {
    return owner_data_forget(why, true) && config_unpair();
}
/* A boot that left the last owner's unpair for later, which a setup finishes first (app.c, run by
 * test_link_token_refusal.py): none here. */
static __attribute__((unused)) bool s_owner_unpair_deferred, s_setup_unpaired_owner;
static __attribute__((unused)) bool setup_unpair_keeping_network(const char *ssid) { (void)ssid; return true; }
static __attribute__((unused)) void wifi_known_drop(void *list) { (void)list; }
static __attribute__((unused)) bool forget_owner_live(bool keep_phone) { (void)keep_phone; return true; }
/* A setup boot can't use as stored (app.c, behaviour run by test_link_token_refusal.py). */
@UNUSABLE@
/* A late part a power cut stopped (app.c boot_finish_late(), run by test_link_token_refusal.py). */
static void boot_finish_late(bool setup_complete) { (void)setup_complete; }
typedef enum {
    SETUP_RESET_UNPAIR, SETUP_RESET_KEEP_DEVICE_KEY, SETUP_RESET_FAILED_SETUP,
} setup_reset_scope_t;
static bool clear_setup_credentials(setup_reset_scope_t scope) {
    return scope == SETUP_RESET_UNPAIR ? config_clear_setup()
         : scope == SETUP_RESET_FAILED_SETUP ? config_clear_failed_setup() : config_unpair();
}
typedef int config_key_lookup_t;
#define CONFIG_KEY_NOT_FOUND 0
#define CONFIG_KEY_FOUND 1
#define CONFIG_KEY_LOOKUP_ERROR -1
#define SETUP_STAGED_KEY "setup_staged"
#define SETUP_STAGED_COMMITTING "commit"
/* A Wi-Fi setup's commit a boot finishes, and the restart its wipe can owe (app.c, run by test_link_token_refusal.py):
 * no staged mark here. */
static bool finish_staged_commit(const char *why) { (void)why; return false; }
static bool owner_data_restart_owed(void) { return false; }
static void restart_after_setup_reset(void) {}
#define GADGET_PROOF 0   /* app.c's: a Wi-Fi build here (no token proof key) */
static config_key_lookup_t config_key_lookup(const char *key) {
    if (!strcmp(key, SETUP_STAGED_KEY)) return CONFIG_KEY_NOT_FOUND;   /* a Wi-Fi setup's staged mark: none here */
    if (!strcmp(key, "ssid")) return stored[0][0] ? CONFIG_KEY_FOUND : CONFIG_KEY_NOT_FOUND;
    if (!strcmp(key, "setup_wifi")) return skipped ? CONFIG_KEY_FOUND : CONFIG_KEY_NOT_FOUND;
    return provisioned ? 1 : CONFIG_KEY_NOT_FOUND;
}
/* app.c's: a boot key read once. */
@GONE@
static void forget_vm_session(void) { disconnects++; }
void diagnostic_log_clear(void) {
    assert(disconnects > log_clears);
    log_clears++;
}
static void wifi_mgr_disconnect(void) {}
static void ui_set_vm(const char *value) { (void)value; }
static void ui_set_wifi(const char *value) { (void)value; }
@PRODUCTION@
static void setup_fail_for_session(const char *stage, const char *status, const char *reason,
                                   unsigned generation) {
    assert(!strcmp(reason, ""));   /* no Wi-Fi reason past the Wi-Fi */
    assert((!strcmp(stage, "storage") && !strcmp(status, "error_storage"))
           || (!strcmp(stage, "auth") && !strcmp(status, "auth_failed")));
    assert(generation == 1);
    failures++;
    assert(setup_wipe_to_clean(SETUP_RESET_FAILED_SETUP));
}
static bool require_provisioning_pairing_session(unsigned generation) {
    return generation == 1;
}
static char before_api[sizeof(s_api_base)], before_noise[sizeof(s_noise_host)];
static char before_stored[5][256];
// The setup's hosts aren't saved or used until its credentials are stored, so
// the device never sends one pairing's tokens to another pairing's hosts.
static bool accept_pairing_credentials(const char *access_token,
                                       const char *refresh_token,
                                       const char *username) {
    assert(!strcmp(access_token, "access") && !strcmp(refresh_token, "refresh"));
    assert(!strcmp(username, "user"));
    assert(!strcmp(s_api_base, before_api) && !strcmp(s_noise_host, before_noise));
    assert(!memcmp(stored, before_stored, sizeof(stored)));
    accepts++;
    if (accept_ok) provisioned = true;
    return accept_ok;
}
static const char *setup_vm_arg = "";   /* provision_v2's preferred_vm_id */
static bool apply_endpoints_v2(const char *api_url_v2, const char *api_url,
                               const char *noise_host) {
    unsigned session_generation = 1;
    const char *preferred_vm_id = setup_vm_arg;
    const char *access_token = "access", *refresh_token = "refresh", *username = "user";
    memcpy(before_api, s_api_base, sizeof(before_api));
    memcpy(before_noise, s_noise_host, sizeof(before_noise));
    memcpy(before_stored, stored, sizeof(stored));
    @PROVISION@
    return true;
done:
    return false;
}
static bool apply_endpoints(const char *api_url, const char *noise_host) {
    return apply_endpoints_v2(NULL, api_url, noise_host);
}
static void boot_endpoints(void) {
    withheld = false;   /* each boot decides for itself (config_resume_owner_reset()) */
    booting = true;
    @BOOT@
    booting = false;
}
static void expect_endpoints(const char *api_url, const char *noise_host) {
    assert(!strcmp(s_api_base, api_url));
    assert(!strcmp(s_noise_host, noise_host));
    char url[512], expected[512];
    make_api_url(url, sizeof(url), "/fetch_vms");
    snprintf(expected, sizeof(expected), "%s/fetch_vms", api_url);
    assert(!strcmp(url, expected));
}
static void reset_fixture(void) {
    fail_key = NULL;
    booting = checked_setup = false;
    failures = disconnects = log_clears = accepts = 0;
    accept_ok = true;
    config_clear_setup();
    vm_api_set_base_url(NULL);
    noise_ctrl_set_host(NULL);
}
static void check_boot_v2(bool setup, bool token, bool wifi, bool keep_endpoints,
                          bool with_v2) {
    reset_fixture();
    config_set_str("api_url", custom_api);
    if (with_v2) config_set_str("api_url_v2", custom_api_v2);
    config_set_str("noise_host", custom_noise);
    if (wifi) config_set_str("ssid", "saved-wifi");
    complete = setup;
    provisioned = token;
    boot_endpoints();
    const char *noise = keep_endpoints ? custom_noise : NOISE_DEFAULT_HOST;
    expect_endpoints(keep_endpoints && with_v2 ? custom_api_v2 : VM_API_DEFAULT_BASE_URL,
                     noise);
    assert((stored[1][0] != '\0') == keep_endpoints);
    assert((stored[2][0] != '\0') == keep_endpoints);
    assert((stored[3][0] != '\0') == (keep_endpoints && with_v2));
    // Saved Wi-Fi without a pairing (a network joined before pairing, a
    // setup's own) isn't a half-written pair: boot keeps it. Finishing an
    // unpair cut short (the marker without credentials) forgets it, as every
    // unpair does.
    bool finishes_unpair = setup && !token;
    assert((stored[0][0] != '\0') == (wifi && !finishes_unpair));
    // Tokens and Wi-Fi without the marker are a legacy pair: boot marks it.
    if (!setup && token && (wifi || CONFIG_HOMEHUB_WIFI_SSID[0])) assert(complete);
    // A marker without credentials is an unpair cut short: boot finishes it,
    // whatever supplies Wi-Fi.
    if (setup && !token) assert(!complete);
}
static void check_boot(bool setup, bool token, bool wifi, bool keep_endpoints) {
    check_boot_v2(setup, token, wifi, keep_endpoints, false);
    check_boot_v2(setup, token, wifi, keep_endpoints, true);
}
/* A gadget's token-only setup (protocols/README.md, Gadget setup over Muse Link). */
static void check_token_only_boot(void) {
    /* Complete without Wi-Fi: kept, even where Muse forgets Wi-Fi. */
    reset_fixture();
    config_set_str("api_url_v2", custom_api_v2);
    config_set_str("noise_host", custom_noise);
    complete = provisioned = skipped = true;
    boot_endpoints();
    assert(complete && provisioned && skipped);
    expect_endpoints(custom_api_v2, custom_noise);
    /* Cut off before its marker: wiped, even with Wi-Fi saved since, and
     * never migrated as a legacy Wi-Fi pair. */
    reset_fixture();
    config_set_str("ssid", "saved-wifi");
    provisioned = skipped = true;
    boot_endpoints();
    assert(!complete && !provisioned && !skipped && !stored[0][0]);
    /* Only the marker survived: wiped too. */
    reset_fixture();
    skipped = true;
    boot_endpoints();
    assert(!complete && !skipped);
}
int main(void) {
    reset_fixture();
    assert(apply_endpoints(custom_api, custom_noise));
    assert(setup_wipe_to_clean(SETUP_RESET_UNPAIR));
    assert(disconnects == 1 && log_clears == CONFIG_HOMEHUB_SUPPORT_BUG_REPORT);
    expect_endpoints(VM_API_DEFAULT_BASE_URL, NOISE_DEFAULT_HOST);
    assert(apply_endpoints(NULL, NULL));
    expect_endpoints(VM_API_DEFAULT_BASE_URL, NOISE_DEFAULT_HOST);

    assert(apply_endpoints(custom_api, custom_noise));
    assert(apply_endpoints(NULL, custom_noise));
    expect_endpoints(VM_API_DEFAULT_BASE_URL, custom_noise);
    assert(!stored[1][0] && stored[2][0]);
    // api_url is saved for older firmware but never routes this one.
    assert(apply_endpoints(custom_api, ""));
    expect_endpoints(VM_API_DEFAULT_BASE_URL, NOISE_DEFAULT_HOST);
    assert(stored[1][0] && !stored[2][0]);
    noise_ctrl_set_host(custom_noise);
    noise_ctrl_set_host("");
    assert(!strcmp(s_noise_host, NOISE_DEFAULT_HOST));

    // api_url_v2 sets the base; api_url is still saved for older firmware.
    reset_fixture();
    assert(apply_endpoints_v2(custom_api_v2, custom_api, custom_noise));
    expect_endpoints(custom_api_v2, custom_noise);
    assert(stored[1][0] && stored[3][0]);
    // A later pairing without it drops the saved value and uses the default.
    assert(apply_endpoints(custom_api, custom_noise));
    expect_endpoints(VM_API_DEFAULT_BASE_URL, custom_noise);
    assert(stored[1][0] && !stored[3][0]);
    assert(apply_endpoints_v2(custom_api_v2, NULL, NULL));
    assert(setup_wipe_to_clean(SETUP_RESET_UNPAIR));
    expect_endpoints(VM_API_DEFAULT_BASE_URL, NOISE_DEFAULT_HOST);

    // The VM setup named is saved with the endpoints; a later setup without
    // one erases it, and so does a reset.
    reset_fixture();
    setup_vm_arg = "4e024627-69ec-4c83-a7fa-9ff8b8d73c61";
    assert(apply_endpoints(custom_api, custom_noise));
    assert(!strcmp(stored[4], "4e024627-69ec-4c83-a7fa-9ff8b8d73c61"));
    setup_vm_arg = "";
    assert(apply_endpoints(custom_api, custom_noise));
    assert(!stored[4][0]);
    setup_vm_arg = "4e024627-69ec-4c83-a7fa-9ff8b8d73c61";
    assert(apply_endpoints(custom_api, custom_noise));
    assert(setup_wipe_to_clean(SETUP_RESET_UNPAIR));
    assert(!stored[4][0]);
    setup_vm_arg = "";

    const char *failed_keys[] = {"api_url", "api_url_v2", "noise_host", "setup_vm"};
    for (size_t i = 0; i < 4; i++) {
        reset_fixture();
        assert(apply_endpoints(custom_api, custom_noise));
        fail_key = failed_keys[i];
        assert(!apply_endpoints(custom_api, NULL));
        assert(failures == 1 && log_clears == CONFIG_HOMEHUB_SUPPORT_BUG_REPORT);
        expect_endpoints(VM_API_DEFAULT_BASE_URL, NOISE_DEFAULT_HOST);
    }
    check_boot(false, false, false, false);  // Orphan endpoint keys.
    check_boot(false, false, true, false);   // Unpaired with a network (joined before pairing): kept.
    check_boot(true, false, true, false);    // Marker without credentials: unpaired.
    check_boot(true, true, true, true);     // Complete custom setup.
    check_boot(false, true, true, true);    // Legacy marker migration.
    check_boot(false, true, false, CONFIG_HOMEHUB_WIFI_SSID[0] != '\0');

    // Credentials the device refuses leave the earlier hosts in place until
    // the wipe, which then resets both: the new hosts are never used.
    reset_fixture();
    assert(apply_endpoints_v2(custom_api_v2, custom_api, custom_noise));
    accept_ok = false;
    assert(!apply_endpoints_v2(next_api_v2, custom_api, next_noise));
    assert(accepts == 2 && failures == 1 && !provisioned);
    expect_endpoints(VM_API_DEFAULT_BASE_URL, NOISE_DEFAULT_HOST);
    assert(!stored[1][0] && !stored[2][0] && !stored[3][0]);
    // Once they're stored, the hosts go in with them.
    accept_ok = true;
    assert(apply_endpoints_v2(next_api_v2, custom_api, next_noise));
    assert(accepts == 3 && failures == 1 && provisioned);
    expect_endpoints(next_api_v2, next_noise);
    assert(!strcmp(stored[3], next_api_v2) && !strcmp(stored[2], next_noise));

    // A host this build doesn't allow is never used, whether set or saved by
    // earlier firmware: the device goes to the default instead.
    const char *api_used = CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS ? foreign_api
                                                              : VM_API_DEFAULT_BASE_URL;
    const char *noise_used = CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS ? foreign_noise
                                                                : NOISE_DEFAULT_HOST;
    reset_fixture();
    vm_api_set_base_url(foreign_api);
    noise_ctrl_set_host(foreign_noise);
    expect_endpoints(api_used, noise_used);
    reset_fixture();
    config_set_str("ssid", "saved-wifi");
    config_set_str("api_url_v2", foreign_api);
    config_set_str("noise_host", foreign_noise);
    complete = provisioned = true;
    boot_endpoints();
    expect_endpoints(api_used, noise_used);
    if (!CONFIG_HOMEHUB_WIFI_SSID[0]) check_token_only_boot();
    return 0;
}
"""
        unusable = re.search(r"^typedef enum \{[^}]*\} unusable_setup_t;$", app, re.MULTILINE).group(0)
        signature = "static unusable_setup_t unusable_setup_at_boot(const char *why)"
        harness = harness.replace("@UNUSABLE@", unusable + "\n" + signature + " {" + _function_body(app, signature) + "}\n")
        boot_key = "static config_key_lookup_t boot_key(const char *key, char *value, size_t cap)"
        reading = "static config_setup_t boot_setup_reading(void)"
        harness = harness.replace("@GONE@", boot_key + " {" + _function_body(app, boot_key) + "}\n"
                                  + reading + " {" + _function_body(app, reading) + "}\n")
        harness = harness.replace("@PRODUCTION@", production)
        harness = harness.replace("@PROVISION@", provision).replace("@BOOT@", boot)
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "endpoint_lifecycle.c"
            source.write_text(harness)
            # The diagnostic log only exists, and is only cleared, with bug reports on.
            for name, wifi, unpaired_wifi, bug_report, custom_hosts in (
                    ("devkit", "", 0, 1, 0), ("muse", "", 1, 1, 0), ("dev_wifi", "dev", 0, 1, 0),
                    ("no_bug_report", "", 0, 0, 0), ("custom_hosts", "", 0, 1, 1),
                    ("dev_wifi_custom_hosts", "dev", 0, 1, 1)):
                with self.subTest(profile=name):
                    binary = Path(directory) / name
                    compiled = subprocess.run(
                        [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                         f'-DCONFIG_HOMEHUB_WIFI_SSID="{wifi}"',
                         f"-DWIFI_WITHOUT_PAIRING={unpaired_wifi}",
                         f"-DCONFIG_HOMEHUB_SUPPORT_BUG_REPORT={bug_report}",
                         f"-DCONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS={custom_hosts}",
                         "-I", str(ROOT / "main"), "-I", str(ROOT / "components/muse"),
                         str(source), "-o", str(binary)],
                        capture_output=True, text=True,
                    )
                    self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
                    ran = subprocess.run([str(binary)], capture_output=True, text=True)
                    self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


if __name__ == "__main__":
    unittest.main()
