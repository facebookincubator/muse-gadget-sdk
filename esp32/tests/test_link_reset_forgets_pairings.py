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
"""Every unpair and reset also forgets the bonded phones and puts the Muse
server, VM and token back to their defaults (main/app.c's
forget_owner_live()): the user's Reset pairing and the button hold, the
phone's unpair, the server's node.unpaired and device.unpair, and the token
service's refusal."""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_link_unpair_storage_contract import _function_body
from test_muse_ptt_ui import FAKE_HEADERS, LINK_GC
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


class ResetsForgetPairings(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.app = (ROOT / "main" / "app.c").read_text()

    def test_the_chat_sessions_forget_drops_a_reply_the_old_session_stored(self) -> None:
        # A reply the old session held back and let through after the account changed, but before the chat task took
        # its forget, is stored under a fresh turn: that forget clears it, after dropping the old session's rows.
        chat = (ROOT / "components" / "muse" / "muse_chat_session.cpp").read_text()
        case = chat[chat.index("    case CMD_FORGET:"):chat.index("    case CMD_BEGIN:")]
        self.assertLess(case.index("pending_clear();"), case.index("muse_review_forget();"))

    def test_the_shared_reset_calls_it_after_the_verified_erase(self) -> None:
        reset = _function_body(self.app, "static bool reset_setup_with_gate_held(")
        self.assertLess(reset.index("if (!setup_wipe_to_clean(scope))"), reset.index("forget_owner_live(false);"))
        self.assertLess(reset.index("return false;"), reset.index("forget_owner_live(false);"))
        self.assertLess(reset.index("forget_owner_live(false);"), reset.index("finish_setup_reset_with_gate_held();"))

    def test_every_unpair_and_reset_path_reaches_it(self) -> None:
        # The token proof clear runs the shared reset too.
        self.assertIn('reset_setup_checked("token proof clear"', self.app)
        # device.unpair clears the setup itself before answering: it calls the helper there.
        queue = _function_body(self.app, "static cJSON *queue_ws_control(")
        unpair = queue[queue.index("if (action == WS_CONTROL_UNPAIR) {"):]
        self.assertLess(unpair.index("if (!clear_setup_credentials(SETUP_RESET_KEEP_WIFI)) {"),
                        unpair.index("if (!forget_owner_live(false))"))
        self.assertLess(unpair.index("args->setup_credentials_cleared = true;"), unpair.index("if (!forget_owner_live(false))"))

    def test_after_an_owner_change_the_muse_settings_boot_at_their_defaults(self) -> None:
        muse = ROOT / "components" / "muse"
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            for source in muse.glob("*.h"):
                shutil.copyfile(source, stage / source.name)
            shutil.copyfile(muse / "muse_settings.c", stage / "muse_settings.c")
            shutil.copyfile(ROOT / "tests/muse_ptt_ui_fakes.h", stage / "muse_ptt_ui_fakes.h")
            for name in FAKE_HEADERS:
                p = stage / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text('#include "muse_ptt_ui_fakes.h"\n')
            (stage / "sdkconfig.h").write_text("#define CONFIG_MUSE_DEFAULT_VOLUME 20\n#define CONFIG_MUSE_WAKEWORD_ENABLE 1\n"
                                               "#define CONFIG_MUSE_PHOTO_NOTES 1\n")
            exe = str(stage / "reset")
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-Wno-unused-function", "-DESP_ERR_INVALID_ARG=0x102", "-DCONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS=1",
                            "-ffunction-sections", "-fdata-sections", *LINK_GC, *sanitizer_flags(),
                            "-include", str(ROOT / "tests/host_compat.h"), "-I", tmp,
                            str(ROOT / "tests/muse_settings_reset_harness.c"), "-o", exe], check=True)
            out = subprocess.run([exe], check=True, capture_output=True, text=True,
                                 env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1"}).stdout
            self.assertIn("back to their defaults", out)

    def test_forget_bonds(self) -> None:
        # Every bond NimBLE's NVS namespace holds goes, whichever image wrote it: BLE on or off, and on an image that
        # keeps its own bonds in RAM only (a later image that reads the namespace would bring them back).
        ble = (ROOT / "main" / "ble_server.c").read_text()
        fn = "".join(h + _function_body(ble, h) + "}\n"
                     for h in ("static bool forget_stored_bonds(void) {", "bool ble_server_forget_bonds(void) {"))
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef int esp_err_t;
typedef unsigned nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define ESP_LOGI(tag, ...) ((void)(tag), printf(__VA_ARGS__))
#define ESP_LOGE(tag, ...) ((void)(tag), printf(__VA_ARGS__))
static const char *TAG = "t";
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }
static bool started, ns_there, store_clear_ran;
static int bonds_in_nvs;
static bool ble_server_is_started(void) { return started; }
static int ble_store_clear(void) {
    store_clear_ran = true;
#if CONFIG_BT_NIMBLE_NVS_PERSIST
    bonds_in_nvs = 0;   /* the store is the namespace */
#endif
    return 0;
}
static esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) {
    assert(!strcmp(ns, "nimble_bond"));
    if (!ns_there && mode == NVS_READONLY) return ESP_ERR_NVS_NOT_FOUND;
    ns_there = true;
    *h = 1;
    return ESP_OK;
}
static esp_err_t nvs_erase_all(nvs_handle_t h) { (void)h; bonds_in_nvs = 0; return ESP_OK; }
static esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static void nvs_close(nvs_handle_t h) { (void)h; }
@FN@
int main(void) {
    for (int on = 0; on < 2; on++) {
        started = on;
        ns_there = true;
        bonds_in_nvs = 2;   /* this image's or an earlier one's */
        assert(ble_server_forget_bonds());
        assert(bonds_in_nvs == 0 && store_clear_ran == (bool)on);
        ns_there = false;   /* never written: left that way, no entry taken */
        bonds_in_nvs = 0;
        assert(ble_server_forget_bonds());
        assert(!ns_there);
    }
    puts("PASS bonds forgotten");
    return 0;
}
'''.replace("@FN@", fn)
        for persist in (0, 1):
            with self.subTest(nvs_persist=persist), tempfile.TemporaryDirectory() as tmp:
                src, exe = Path(tmp) / "forget.c", str(Path(tmp) / "forget")
                src.write_text(harness)
                subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                                f"-DCONFIG_BT_NIMBLE_NVS_PERSIST={persist}", *sanitizer_flags(), str(src),
                                "-o", exe], check=True)
                out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            self.assertIn("PASS bonds forgotten", out)

    def test_an_owner_change_keeps_the_new_phones_bond(self) -> None:
        # A committed re-setup forgets every bonded phone but the connected one (the new owner's, by identity
        # address); with no connected phone, or a bond it couldn't erase, the caller forgets them all. The owner
        # change (app.c's owner_change_forget()) is clean only once the earlier phones' bonds are verified gone and
        # the owner data wipe (the hand-set Muse server/token's records with it) is recorded. An image that keeps its
        # bonds in RAM also erases an earlier image's from NimBLE's NVS namespace.
        ble = (ROOT / "main" / "ble_server.c").read_text()
        fn = ""
        for head in ("static bool forget_stored_bonds(void) {",
                     "static bool forget_addr_records_but(const ble_addr_t *keep) {",
                     "bool ble_server_forget_bonds(void) {", "bool ble_server_forget_bonds_but_connected(void) {"):
            fn += head + _function_body(ble, head) + "}\n"
        for head in ("static bool forget_owner_live(bool keep_phone) {",
                     "static bool owner_change_forget(const char *why, bool keep_phone, bool owned) {"):
            fn += head + _function_body(self.app, head) + "}\n"
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define MYNEWT_VAL(x) 4
#define BLE_HS_CONN_HANDLE_NONE 0xffff
#define BLE_HS_ENOENT 5
#define ESP_LOGI(tag, ...) ((void)(tag), printf(__VA_ARGS__))
#define ESP_LOGE(tag, ...) ((void)(tag), printf(__VA_ARGS__))
#define CONFIG_MUSE_ENABLED 1
#define CONFIG_MUSE_GADGET_BLE_AUDIO 1
#define CONFIG_MUSE_WASM_APPS 0
#define BLE_STORE_OBJ_TYPE_PEER_ADDR 7
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 0x1102
typedef int esp_err_t;
typedef int nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
static const char *TAG = "t";
typedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;
struct ble_gap_conn_desc { ble_addr_t peer_id_addr; };
struct ble_store_value_rpa_rec { ble_addr_t peer_rpa_addr; ble_addr_t peer_addr; };
union ble_store_key { struct { ble_addr_t peer_rpa_addr; uint8_t idx; } rpa_rec; };
/* NimBLE's address records in NVS (rpa_rec_<i>): a phone's random address and its identity. */
static struct ble_store_value_rpa_rec addr_rec[5];
static bool addr_used[5];
static bool started = true, store_fails, unpair_fails, clear_fails, nvs_fails;
static int nvs_bonds = 2;   /* bonds in NimBLE's NVS namespace: this image's (RAM's copy: bonds[]) or an earlier one's */
static uint16_t s_conn_handle = 1;
static ble_addr_t bonds[4];
static int nbonds;
static bool ble_server_is_started(void) { return started; }
static int ble_addr_cmp(const ble_addr_t *a, const ble_addr_t *b) { return memcmp(a, b, sizeof(*a)); }
static int ble_gap_conn_find(uint16_t h, struct ble_gap_conn_desc *d) {
    if (h != 1) return 2;
    memset(d, 0, sizeof(*d));
    d->peer_id_addr.val[0] = 0xB;   /* the new owner's phone */
    return 0;
}
static int ble_store_util_bonded_peers(ble_addr_t *out, int *n, int max) {
    if (store_fails) return 1;
    for (int i = 0; i < nbonds && i < max; i++) out[i] = bonds[i];
    *n = nbonds;
    return 0;
}
static int ble_gap_unpair(const ble_addr_t *a) {
    if (unpair_fails) return 3;
    for (int i = 0; i < nbonds; i++) {
        if (!ble_addr_cmp(&bonds[i], a)) { bonds[i] = bonds[--nbonds]; return 0; }
    }
    return BLE_HS_ENOENT;
}
static int ble_store_clear(void) {
    if (clear_fails) return 3;
#if CONFIG_BT_NIMBLE_NVS_PERSIST
    nvs_bonds -= nbonds < nvs_bonds ? nbonds : nvs_bonds;   /* one NVS delete per bond still in RAM */
#endif
    nbonds = 0;
    return 0;
}
static esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) { (void)ns; (void)mode; *h = 1; return ESP_OK; }
static esp_err_t nvs_erase_all(nvs_handle_t h) {
    (void)h;
    if (nvs_fails) return 0x1105;
    nvs_bonds = 0;
    return ESP_OK;
}
static esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static void nvs_close(nvs_handle_t h) { (void)h; }
static bool addr_read_fails;
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len) {
    (void)h;
    if (addr_read_fails) return 0x1105;
    int i = -1;
    if (sscanf(key, "rpa_rec_%d", &i) != 1 || i < 0 || i > 4 || !addr_used[i]) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(out, &addr_rec[i], sizeof(addr_rec[i]));
    *len = sizeof(addr_rec[i]);
    return ESP_OK;
}
static bool addr_delete_fails;
static int ble_store_delete(int type, const union ble_store_key *k) {
    assert(type == BLE_STORE_OBJ_TYPE_PEER_ADDR);
    if (addr_delete_fails) return 3;
    for (int i = 0; i < 5; i++) {
        if (addr_used[i] && !ble_addr_cmp(&addr_rec[i].peer_rpa_addr, &k->rpa_rec.peer_rpa_addr)) {
            addr_used[i] = false;
            return 0;
        }
    }
    return BLE_HS_ENOENT;
}
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }
static int owner_forgets;   /* muse_settings.c: the live copies of the hand-set server/token and Developer mode */
static void muse_settings_forget_owner(void) { owner_forgets++; }
static int account_forgets;   /* muse_app.c: the voice notes saved to send later, the latest reply */
static void muse_account_forget(void) { account_forgets++; }
static int clock_forgets;   /* muse_clock.c: the clock's offset */
static void muse_clock_forget_owner(void) { clock_forgets++; }
static int hid_forgets;   /* mg_ble.c: the live HID keymap */
static void mg_glue_owner_forget(void) { hid_forgets++; }
static bool wipe_unrecorded;
static int wipes, unowned_wipes;
static bool owner_data_forget(const char *why, bool forget_wifi) {
    (void)why; assert(!forget_wifi); wipes++; return !wipe_unrecorded;
}
static bool owner_data_forget_unowned(const char *why) { (void)why; unowned_wipes++; return !wipe_unrecorded; }
static int late_parts;   /* main/owner_data.c: the lock and face, and with no phone to keep the bonds */
static bool owner_data_forget_late(bool bonds) { assert(!bonds); late_parts++; return true; }
static void set_addr_records(void) {
    memset(addr_rec, 0, sizeof(addr_rec));
    memset(addr_used, 0, sizeof(addr_used));
    for (int i = 0; i < 3; i++) {
        addr_used[i + 1] = true;
        addr_rec[i + 1].peer_rpa_addr.val[0] = 0x40 + i;
        addr_rec[i + 1].peer_addr.val[0] = 0xA + i;   /* the phones of bonds[] */
    }
}
static int addr_records(void) { int n = 0; for (int i = 0; i < 5; i++) n += addr_used[i]; return n; }
static void set_bonds(void) {
    memset(bonds, 0, sizeof(bonds));
    bonds[0].val[0] = 0xA;   /* an earlier owner's phone */
    bonds[1].val[0] = 0xB;   /* the new owner's */
    bonds[2].val[0] = 0xC;
    nbonds = 3;
}
@FN@
int main(void) {
    set_bonds();
    set_addr_records();
    assert(ble_server_forget_bonds_but_connected());
    assert(nbonds == 1 && bonds[0].val[0] == 0xB);   /* the new owner's phone keeps its bond; the others go */
#if CONFIG_BT_NIMBLE_NVS_PERSIST
    /* And their address records with them: only the new owner's phone's stays. */
    assert(addr_records() == 1 && addr_used[2] && addr_rec[2].peer_addr.val[0] == 0xB);
    set_bonds();
    set_addr_records();
    addr_delete_fails = true;   /* one that couldn't go: false, and the caller forgets them all */
    assert(!ble_server_forget_bonds_but_connected());
    addr_delete_fails = false;
    set_bonds();
    set_addr_records();
    addr_read_fails = true;   /* one it couldn't read may be an earlier phone's: false too */
    assert(!ble_server_forget_bonds_but_connected());
    addr_read_fails = false;
#endif
    /* An image keeping its bonds in RAM leaves no earlier image's in NVS either; one keeping them there just did. */
    assert(nvs_bonds == (CONFIG_BT_NIMBLE_NVS_PERSIST ? 2 : 0));
#if !CONFIG_BT_NIMBLE_NVS_PERSIST
    set_bonds();
    nvs_bonds = 2;
    nvs_fails = true;   /* the earlier image's bonds couldn't go: false, and the caller forgets them all */
    assert(!ble_server_forget_bonds_but_connected() && nvs_bonds == 2);
    nvs_fails = false;
#endif
    set_bonds();
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;   /* no phone connected: nothing done, the caller forgets them all */
    assert(!ble_server_forget_bonds_but_connected() && nbonds == 3);
    s_conn_handle = 1;
    started = false;
    assert(!ble_server_forget_bonds_but_connected() && nbonds == 3);
    started = true;
    store_fails = true;
    assert(!ble_server_forget_bonds_but_connected() && nbonds == 3);
    store_fails = false;
    unpair_fails = true;   /* a bond it couldn't erase: false, and the caller forgets them all */
    assert(!ble_server_forget_bonds_but_connected());
    unpair_fails = false;

    /* The owner change: clean only once the earlier phones' bonds are gone and the wipe is recorded. Every one drops
     * what lives in RAM too: Muse's hand-set account and session, its saved voice notes and latest reply, the HID
     * keymap. A re-setup's wipe owes a restart; a first setup's (no owner before it) doesn't. */
    set_bonds();
    set_addr_records();
    assert(owner_change_forget("t", true, true) && nbonds == 1 && bonds[0].val[0] == 0xB);
    assert(owner_forgets == 1 && account_forgets == 1 && hid_forgets == 1 && clock_forgets == 1);
    assert(wipes == 1 && unowned_wipes == 0);
    assert(late_parts == 0);   /* a re-setup's late part waits for its commit (passcode_forget()) */
    set_bonds();
    assert(owner_change_forget("first setup", true, false) && nbonds == 1 && bonds[0].val[0] == 0xB);
    assert(owner_forgets == 2 && account_forgets == 2 && hid_forgets == 2 && wipes == 1 && unowned_wipes == 1);
    /* No pairing to erase first: its late part (a hand-set lock, the face) goes at once, the phone's bond kept, so
     * no cut before its commit leaves it owed. */
    assert(late_parts == 1);
    set_bonds();
    unpair_fails = true;   /* the selective erase failed: every bond goes instead */
    assert(owner_change_forget("t", true, true) && nbonds == 0);
    set_bonds();
    clear_fails = true;   /* and that failed too: not clean (a first setup fails, a re-setup keeps its mark) */
    assert(!owner_change_forget("t", true, true));
    unpair_fails = false;
    set_bonds();
    assert(!owner_change_forget("t", false, true) && nbonds == 3);   /* a replay at boot keeps no phone */
    clear_fails = false;
    set_bonds();
    assert(owner_change_forget("t", false, true) && nbonds == 0);
    set_bonds();
    wipes = 0;
    wipe_unrecorded = true;   /* the owner data wipe's mark wasn't recorded: not clean, the bonds still go */
    assert(!owner_change_forget("t", true, true) && wipes == 1 && nbonds == 1);
    wipe_unrecorded = false;
    /* The stack off: the bonds go from NVS, checked. */
    started = false;
    nvs_bonds = 2;
    assert(owner_change_forget("t", true, true) && nvs_bonds == 0);
    nvs_bonds = 2;
    nvs_fails = true;
    assert(!owner_change_forget("t", true, true) && nvs_bonds == 2);
    nvs_fails = false;
    /* The stack up: a bond an earlier failed delete dropped from RAM but left in NVS goes with the namespace. */
    started = true;
    nbonds = 0;
    nvs_bonds = 1;
    assert(ble_server_forget_bonds() && nvs_bonds == 0);
    nvs_bonds = 1;
    nvs_fails = true;   /* that erase failed: not forgotten */
    assert(!ble_server_forget_bonds() && nvs_bonds == 1);
    nvs_fails = false;
    /* Unpair and reset: the bonds and what lives in RAM both go, a bond that stayed reported. */
    set_bonds();
    int forgets = owner_forgets, accounts = account_forgets, hids = hid_forgets;
    assert(forget_owner_live(false) && nbonds == 0 && owner_forgets == forgets + 1);
    assert(account_forgets == accounts + 1 && hid_forgets == hids + 1);
    set_bonds();
    clear_fails = true;
    assert(!forget_owner_live(false) && owner_forgets == forgets + 2);   /* what lives in RAM still went */
    clear_fails = false;
    puts("PASS keep the new phone");
    return 0;
}
'''.replace("@FN@", fn)
        for persist in (0, 1):
            with self.subTest(nvs_persist=persist), tempfile.TemporaryDirectory() as tmp:
                src, exe = Path(tmp) / "bonds.c", str(Path(tmp) / "bonds")
                src.write_text(harness)
                subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                                "-Wno-unused-function", f"-DCONFIG_BT_NIMBLE_NVS_PERSIST={persist}",
                                *sanitizer_flags(), str(src), "-o", exe], check=True)
                out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            self.assertIn("PASS keep the new phone", out)


if __name__ == "__main__":
    unittest.main()
