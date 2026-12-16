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

"""A boot does an owner change's owed cleanup whichever journal its recovery closed.

Runs app.c's real boot steps (the re-provisioning recovery, then the owner change's replay and the clips' forget)
against the real config_store.c on the journal harness's fake NVS (link_reprovision_journal_harness.c). A token update
cut at any write beside an earlier owner change's marks is put back and that cleanup still runs at once; a re-setup
cut at any write before its commit is put back with no cleanup at all; a journal that can't be read, or a token
update whose kind can't be read, decides nothing that boot and keeps the marks for one that can. A re-setup refused
beside an owed cleanup goes once a boot has done it, and a factory reset's restart clears an owed or unreadable mark
the same way, so nothing waits on one past a restart.
"""

from __future__ import annotations

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def _function(source: str, prefix: str) -> str:
    start = source.index(prefix)
    end = source.index("\n}\n", start)
    return source[start:end + 3]


HARNESS = r'''
#define main journal_harness_main
#include "link_reprovision_journal_harness.c"
#undef main

#define OWNER_WIPE_KEY "owner_wipe"
#define WIFI_KNOWN_SSID_MAX 32
#define TAG "app"
#define ESP_LOGE(tag, ...) ((void)(tag))
#define CONFIG_MUSE_ENABLED 1
static bool s_trial_undecided, s_trial_revert_due, s_owner_wipe_due;
static int replays, clip_forgets, restarts;
static bool cleanup_fails;   /* the owner change's cleanup at boot doesn't finish (a record not erased) */
static bool mg_glue_queue_forget(const char *why) { (void)why; clip_forgets++; return true; }
/* The cleanup's own parts (app.c's, with their own tests): what they report. */
static bool owner_change_forget(const char *why, bool keep_phone, bool owned) {
    (void)why; (void)keep_phone; (void)owned;
    replays++;
    return !cleanup_fails;
}
static bool passcode_forget(const char *why) {
    if (mg_glue_queue_forget(why)) (void)config_erase_key("mg_q_forget");   /* as app.c's: the clips and their mark */
    return !cleanup_fails;
}
static bool muse_passcode_store_clean(void) { return true; }
static bool owner_data_restart_owed(void) { return false; }
static void restart_after_setup_reset(void) { restarts++; }
static bool s_owner_wipe_retire, s_owner_wipe_replayed;
@RETIRE@
@REPLAY@
static void mg_glue_start(void) {}
static void muse_boot_mark(const char *what) { (void)what; }
static bool wifi_known_trial_revert_owed(void) { return false; }
static bool wifi_known_trial_owe_revert(void) { return true; }
static bool wifi_known_trial_ssid(char *s, size_t n) { (void)s; (void)n; return false; }
static bool wifi_known_trial_owe_clear(void) { return true; }
static bool put_back_cut_resetup_wifi(bool rolled) { (void)rolled; return true; }

@RECOVER@

/* app_run()'s steps, as app.c has them: the recovery and the owner change's replay, then the clips' forget. */
static void boot(void) {
    replays = clip_forgets = 0;
    (void)config_reprovision_recover;   /* reached through recover_cut_resetup() */
@BOOT@
    mg_glue_start();
@CLIPS@
}

static bool marked(void) { return get("owner_wipe") || get("mg_q_forget"); }

int main(void) {
    /* A committed owner change whose cleanup a cut stopped: done at the next boot. */
    owed_marks();
    boot();
    CHECK(replays == 1 && clip_forgets == 1, "committed: replays=%d clips=%d", replays, clip_forgets);
    /* ...also when the journal's marker read closed once and then fails: nothing opened one in between. */
    owed_marks();
    s_fail_get = "rp_open";
    s_fail_get_skip = 1;
    s_fail_get_times = 1000;
    boot();
    s_fail_get = NULL;
    CHECK(replays == 1 && clip_forgets == 1, "read closed, then unreadable: replays=%d clips=%d", replays, clip_forgets);

    /* A token update cut at each of its writes beside that owed cleanup: put back, and the cleanup done that boot
     * (its marks stay until it's verified: owner_wipe_retire()). */
    owed_marks();
    int before = s_writes;
    CHECK(config_set_token_pair("new-access", "new-refresh", 1793860000), "the update");
    int total = s_writes - before;
    for (int cut = 1; cut <= total; cut++) {
        owed_marks();
        s_cut_at = s_writes + cut;
        if (setjmp(s_cut) == 0) {
            (void)config_set_token_pair("new-access", "new-refresh", 1793860000);
            CHECK(false, "token update cut at %d: no power cut", cut);
        }
        s_cut_at = 0;
        boot();
        CHECK(!config_reprovision_open(), "token update cut at %d: the journal stayed open", cut);
        CHECK(replays == 1 && clip_forgets == 1, "token update cut at write %d of %d: replays=%d clips=%d",
              cut, total, replays, clip_forgets);
    }

    /* A token update cut with no cleanup owed, a mark's read failing once at boot: read again, nothing wiped (the clips
     * and passcode are the owner's still). */
    static const char *const once[] = {"owner_wipe", "mg_q_forget"};
    for (size_t i = 0; i < 2; i++) {
        old_setup();
        s_cut_at = s_writes + 2;
        if (setjmp(s_cut) == 0) {
            (void)config_set_token_pair("new-access", "new-refresh", 1793860000);
            CHECK(false, "token update: no power cut");
        }
        s_cut_at = 0;
        s_fail_get = once[i];
        s_fail_get_times = 1;
        boot();
        s_fail_get = NULL;
        CHECK(replays == 0 && clip_forgets == 0, "no marks, %s read failing once: replays=%d clips=%d", once[i],
              replays, clip_forgets);
    }

    /* A re-setup cut at each write before its commit (its marks are written there): put back, nobody's cleanup. */
    old_setup();
    before = s_writes;
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_set_str("mg_q_forget", "1"), "the clips' mark");
    overwrite();
    CHECK(config_set_str("owner_wipe", "1"), "the owner change's mark");
    int resetup = s_writes - before;
    for (int cut = 1; cut <= resetup + 1; cut++) {
        old_setup();
        s_cut_at = s_writes + cut;
        if (setjmp(s_cut) == 0) {
            CHECK(config_reprovision_begin(), "begin");
            CHECK(config_set_str("mg_q_forget", "1"), "the clips' mark");
            overwrite();
            CHECK(config_set_str("owner_wipe", "1"), "the owner change's mark");
        }   /* (cut past its last write: cut before the commit) */
        s_cut_at = 0;
        boot();
        CHECK(!config_reprovision_open() && !marked(), "re-setup cut at %d: not put back whole", cut);
        CHECK(replays == 0 && clip_forgets == 0, "re-setup cut at write %d of %d: replays=%d clips=%d",
              cut, resetup, replays, clip_forgets);
        check_old("re-setup cut");
    }
    /* Put back, a read of its erased marks that fails never wipes the owner kept: the recovery's own answer says they
     * don't count. */
    static const char *const unread[] = {"owner_wipe", "mg_q_forget"};
    for (size_t i = 0; i < 2; i++) {
        old_setup();
        CHECK(config_reprovision_begin() && config_set_str("mg_q_forget", "1") && config_set_str("owner_wipe", "1"),
              "a re-setup's marks");
        s_fail_get = unread[i];
        s_fail_get_times = 1000;
        boot();
        s_fail_get = NULL;
        CHECK(!config_reprovision_open() && replays == 0 && clip_forgets == 0,
              "re-setup put back, %s unread: replays=%d clips=%d", unread[i], replays, clip_forgets);
    }

    /* The journal's marker can't be read: nothing decided, the marks kept for a boot that can tell. */
    owed_marks();
    CHECK(config_set_str("rp_open", "1"), "an open journal");
    s_fail_get = "rp_open";
    s_fail_get_times = 1000;
    boot();
    s_fail_get = NULL;
    CHECK(replays == 0 && clip_forgets == 0 && get("owner_wipe") && get("mg_q_forget"),
          "unread journal: replays=%d clips=%d", replays, clip_forgets);

    /* A token update whose kind (rp_token) can't be read: the journal stays open, the marks too, and the next boot,
     * reading it, puts it back and does the cleanup. */
    owed_marks();
    s_fail_erase = "rp_open";
    CHECK(!config_set_token_pair("new-access", "new-refresh", 1793860000), "the update's commit failed");
    s_fail_erase = NULL;
    s_fail_get = "rp_token";
    s_fail_get_times = 2;
    boot();
    s_fail_get = NULL;
    CHECK(config_reprovision_open() && get("owner_wipe") && get("mg_q_forget"), "unread kind: the marks went");
    CHECK(replays == 0 && clip_forgets == 0, "unread kind: replays=%d clips=%d", replays, clip_forgets);
    boot();
    CHECK(!config_reprovision_open() && replays == 1 && clip_forgets == 1 && !marked(),
          "unread kind, next boot: replays=%d clips=%d", replays, clip_forgets);

    /* A re-setup refused beside an owed cleanup goes once a boot has done it (a retry after one restart): the
     * cleanup retires both marks. One whose cleanup fails at that boot keeps them, and the next boot tries again. */
    owed_marks();
    CHECK(!config_reprovision_begin() && marked(), "a re-setup began beside owed marks");
    boot();
    CHECK(replays == 1 && !marked() && config_reprovision_begin() && config_reprovision_rollback(),
          "after the boot's cleanup: no re-setup");
    owed_marks();
    cleanup_fails = true;
    boot();
    cleanup_fails = false;
    CHECK(get("owner_wipe") && !config_reprovision_begin(), "a cleanup that failed retired its mark");
    boot();
    CHECK(!marked() && config_reprovision_begin() && config_reprovision_rollback(), "the next boot's cleanup");

    /* A factory reset leaves the gadget unpaired and restarts (the reset itself never reads the marks): that boot
     * does an owed cleanup, and one whose mark can't be read (every read fails while it's there) too, its erase
     * needing no read, so no setup waits on it after one restart. */
    for (int unreadable = 0; unreadable <= 1; unreadable++) {
        reset();
        put("owner_wipe", "1");
        if (unreadable) {
            s_fail_get = "owner_wipe";
            s_fail_get_times = 1000;
            s_fail_get_present = true;
        }
        boot();
        CHECK(replays == 1 && config_key_lookup("owner_wipe") == CONFIG_KEY_NOT_FOUND,
              "factory reset (mark %s): replays=%d, mark left", unreadable ? "unreadable" : "owed", replays);
        s_fail_get = NULL;
        s_fail_get_present = false;
    }

    printf("PASS owner marks at boot (%d token-update cuts, %d re-setup cuts)\n", total, resetup + 1);
    return 0;
}
'''


class OwnerMarksAtBootTest(unittest.TestCase):
    def test_boot_does_the_owed_cleanup_whichever_journal_it_closed(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        app = (ROOT / "main/app.c").read_text()
        run = app[app.index("void app_run(void) {"):]
        boot = run[run.index("    // A re-provisioning cut short by a power loss left the old setup aside:"):
                   run.index('    muse_boot_mark("reprovision");')]
        clips = run[run.index("    // A setup committed but cut short before the last owner's clips went:"):]
        clips = clips[:clips.index("\n#endif")]
        source = (HARNESS.replace("@RECOVER@", _function(app, "static bool recover_cut_resetup(bool *rolled_back) {"))
                  .replace("@RETIRE@", _function(app, "static void owner_wipe_retire(void) {"))
                  .replace("@REPLAY@", _function(app, "static void owner_wipe_replay(void) {"))
                  .replace("@BOOT@", boot).replace("@CLIPS@", clips))
        with tempfile.TemporaryDirectory(prefix="owner-marks-boot-") as directory:
            harness = Path(directory) / "harness.c"
            harness.write_text(source)
            binary = Path(directory) / "harness"
            built = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable", "-Wno-unused-function",
                 "-I", str(ROOT / "tests"), "-I", str(ROOT / "tests/link_fakes"), "-I", str(ROOT / "main"),
                 str(harness), str(ROOT / "main/config_store.c"), str(ROOT / "main/device_key.c"),
                 str(ROOT / "tests/link_fakes/cJSON.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("PASS owner marks at boot", ran.stdout)
            print(ran.stdout.strip().splitlines()[-1])


if __name__ == "__main__":
    unittest.main()
