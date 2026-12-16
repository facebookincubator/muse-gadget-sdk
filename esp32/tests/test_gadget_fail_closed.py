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

"""Gadget rules that fail closed, checked in the source:

- A gadget set up with no proof key fails closed. mg_proto's owner_ok refuses it (its run is in
  test_mg_session, "owner fails closed"); mg_ble counts Link setup's marker as set up, so Bluetooth updates stay
  gated; and the Wi-Fi gadget's boot neither promotes a pair without the marker (a setup cut short between its
  tokens and its key) nor keeps one set up with no key: both start over, as the BLE-only gadget's boot does.
- A build without the offline queue erases the mg_queue partition at a setup's forget, so an earlier image's
  clips don't stay for the next owner.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
APP = (ROOT / "main" / "app.c").read_text()
MG = ROOT / "components" / "muse_gadget_ble"


def fn(src: str, head: str) -> str:
    body = src[src.index(head):]
    return body[:body.index("\n}\n")]


class SetUpWithNoKeyFailsClosed(unittest.TestCase):
    def test_the_owner_check_and_set_up(self) -> None:
        proto = (MG / "mg_proto.c").read_text()
        own = fn(proto, "static bool owner_ok(const mg_proto_t *p)")
        self.assertIn("if (have_key(p)) {\n        return p->proof.state == MG_PROOF_MATCHED;", own)
        self.assertIn("return !(proof_supported(p) && p->ops.set_up && p->ops.set_up(p->ops.ctx));", own)
        ble = (MG / "mg_ble.c").read_text()
        changed = fn(ble, "void mg_ble_setup_changed(void)")
        self.assertIn("s_set_up = (s_platform.proof_key && s_platform.proof_key(k)) || (s_platform.set_up && "
                      "s_platform.set_up());", changed)
        self.assertIn("ops.set_up = op_set_up;", ble)
        # Bluetooth updates don't follow it: set up or not, one prompted press (test_mg_smp GlueMayChange).
        self.assertIn("mg_smp_gate(safe, s_platform.safe_updates_open, ok, SMP_RELEASE)", ble)
        glue = (ROOT / "main" / "mg_glue.c").read_text()
        self.assertEqual(glue.count(".set_up = set_up_or_unreadable,"), 2)   # SAFE and normal

    def test_the_boot_never_keeps_set_up_with_no_key(self) -> None:
        self.assertIn("#if CONFIG_MUSE_GADGET_BLE_AUDIO\n#define GADGET_PROOF 1\n#else\n#define GADGET_PROOF 0", APP)
        # The legacy pair (no marker) is promoted only where there's no proof key to have (setup_boot.h).
        decide = (ROOT / "main" / "setup_boot.h").read_text()
        self.assertIn("return have_wifi && !gadget_proof ? SETUP_BOOT_MARK_COMPLETE : SETUP_BOOT_CLEAR_PARTIAL;", decide)
        self.assertIn("atomic_load(&s_ota_pending_verify), wifi_skipped, GADGET_PROOF,", APP)
        boot = APP[APP.index("    xTaskCreate(ota_verify_task, \"ota_verify\", 4096, NULL, 4, NULL);\n\n"):]
        boot = boot[:boot.index("bool skip_boot_scan = false;")]
        boot.index('config_key_lookup_t proof_entry = GADGET_PROOF ? config_key_lookup("mg_proof_k") : CONFIG_KEY_FOUND;')
        boot.index("bool proof_key_gone = proof_entry == CONFIG_KEY_NOT_FOUND;")   # a read error never clears
        clear = boot.index("bool no_proof_key = setup_complete && proof_key_gone;")
        self.assertLess(clear, boot.index("// Restore endpoints only after saved setup has been validated or repaired."))
        # Never an owner reset: the device key stays for the next pairing (config_unpair()). How it goes (an update to
        # verify kept first, else left for the next boot): test_link_token_refusal.py's gadget profile.
        decide = fn(APP, "static unusable_setup_t unusable_setup_at_boot(")
        self.assertIn("boot_forget_owner(why)", decide)
        # The commit stores the key before the marker, which goes last (commit_setup).
        commit = fn(APP, "static bool commit_setup(void) {")
        self.assertLess(commit.index('config_set_str("mg_proof_k", hex)'), commit.index("config_mark_setup_complete()"))


class AnUnreadableKeyOrMarkerFailsClosed(unittest.TestCase):
    """An NVS read error (or a malformed key) is never "no key": no proof matches, and set_up() says
    set up, so the owner check fails closed. The marker's own row is link_config_store_harness's
    test_setup_marker_fails_closed."""

    def test_the_glue(self) -> None:
        glue = (ROOT / "main" / "mg_glue.c").read_text()
        key = glue[glue.index("static bool proof_key(uint8_t k[MG_TOKEN_PROOF_KEY_LEN]) {"):]
        key = key[:key.index("\n}\n")]
        self.assertIn('if (!ok && config_key_lookup(config_reprovision_open() ? "rp_k" : "mg_proof_k") != '
                      "CONFIG_KEY_NOT_FOUND\n        && !atomic_exchange(&s_key_unreadable, true)) {", key)
        self.assertIn("if (!ok) mg_token_proof_wipe(k, MG_TOKEN_PROOF_KEY_LEN);", glue)
        self.assertEqual(glue.count(".set_up = set_up_or_unreadable,"), 2)   # SAFE and normal
        su = glue[glue.index("static bool set_up_or_unreadable(void) {"):]
        su = su[:su.index("\n}\n")]
        self.assertLess(su.index("if (config_setup_complete_or_unreadable()) {"), su.index("bool have = proof_key(k);"))
        self.assertIn("return have || atomic_load(&s_key_unreadable);", su)
        self.assertIn("mg_token_proof_wipe(k, sizeof(k));", su)
        store = (ROOT / "main" / "config_store.c").read_text()
        f = store[store.index("config_setup_t config_setup_state(void) {"):]
        f = f[:f.index("\n}\n")]
        self.assertIn("case CONFIG_KEY_NOT_FOUND: return CONFIG_SETUP_UNSET;", f)
        self.assertIn("default: return CONFIG_SETUP_UNKNOWN;", f)


class SafeRefusesTheMuseGattOnThePublicAddress(unittest.TestCase):
    def test_both_platforms_take_the_refusal(self) -> None:
        # The public address refusal is SAFE's (ble_server_muse_gatt_refused is s_safe_identity && s_safe_public),
        # but only the normal platform wired it; SAFE's musegadgets service took writes on the public address.
        glue = (ROOT / "main" / "mg_glue.c").read_text()
        safe = glue[glue.index("static void start_safe(void) {"):]
        safe = safe[:safe.index("};")]
        self.assertIn(".muse_gatt_refused = ble_server_muse_gatt_refused,", safe)
        self.assertEqual(glue.count(".muse_gatt_refused = ble_server_muse_gatt_refused,"), 2)
        ble = (ROOT / "components" / "muse_gadget_ble" / "mg_ble.c").read_text()
        self.assertIn("if (s_platform.muse_gatt_refused && s_platform.muse_gatt_refused()) {", ble)


class ALateRevocationNeverUnpairsANewerPair(unittest.TestCase):
    def test_the_revocation_compares_the_pair(self) -> None:
        # A Wi-Fi refresh of the older pair revoked after the device session saved a newer one must not unpair the
        # newer one. The store's half is link_token_pair_lock_harness's "the newer pair stays".
        f = fn(APP, "static bool ensure_access_token_ready_with_gate_held(")
        rev = f[f.index("if (rc == VM_API_ERR_REVOKED) {"):]
        self.assertIn("bool same = refresh_token_unchanged_locked(refresh);", rev)
        self.assertIn('handle_device_token_revoked_unlocked("device token refresh");', rev)
        self.assertLess(rev.index("session_tokens_lock_take();"), rev.index("bool same = "))
        self.assertLess(rev.index("if (same) {"), rev.index("handle_device_token_revoked_unlocked("))
        self.assertLess(rev.index("handle_device_token_revoked_unlocked("), rev.index("session_tokens_lock_give();"))
        self.assertIn("access_expires_from(tokens.expires_in_s, tokens.server_date_s), refresh);", f)


class ThePairLocksCantFailToAllocate(unittest.TestCase):
    def test_static_mutexes(self) -> None:
        # A NULL lock (an allocation failure) made take/give no-ops, ending the pair's locking silently.
        run = APP[APP.index("void app_run(void) {"):]
        run = run[:run.index("if (!s_operation_gate ||")]
        for lock in ("s_auth_lock = xSemaphoreCreateMutexStatic(&auth_lock_buf);",
                     "s_setup_window_lock = xSemaphoreCreateMutexStatic(&setup_window_lock_buf);",
                     "s_session_tokens_lock = xSemaphoreCreateMutexStatic(&session_tokens_lock_buf);"):
            self.assertIn(lock, run)
        self.assertNotIn("xSemaphoreCreateMutex()", run)


class AnAccountTokenKeepsItsParts(unittest.TestCase):
    def test_the_parts_follow_on_one_connection(self) -> None:
        # On an unset gadget, a token's first part (hatch.token) made it set up, so the gate refused the
        # rest (hatch.token+): a 181-character token kept only 180 (a wireless line; the wired console skips the
        # window). The parts now stay in RAM until an empty hatch.token+ saves the whole token.
        src = (ROOT / "components" / "muse" / "muse_ble.c").read_text()
        run = src[src.index("static void run_command(char *cmd, muse_line_origin_t origin)"):]
        run = run[:run.index("\n}\n")]
        self.assertLess(run.index("bool was_set_up = set_up();"), run.index("muse_ble_gate_allows(cmd, was_set_up,"))
        self.assertIn('bool part = s_token_parts && s_token_buf && !strcmp(cmd, "hatch.token+");', run)
        self.assertLess(run.index("s_token_parts = false;"), run.index("muse_ble_gate_allows("))   # any command ends them
        self.assertIn("if (!add) {\n            res = token_save();", run)
        # Every wireless token is staged, set up (in the window) or not: never saved part by part over the air.
        self.assertIn('} else if (!strcmp(cmd, "hatch.token") && wireless && v[0]) {', run)


class ARelayedServerUnpairResetsTheGadget(unittest.TestCase):
    def test_the_ble_start_wires_the_status(self) -> None:
        # noise_ctrl_ble_start() never set the status callback, so a BLE-only gadget dropped ws_unpaired.
        app = (ROOT / "main" / "app.c").read_text()
        self.assertLess(app.index("noise_ctrl_set_status_cb(on_ble_session_status);"), app.index("if (!noise_ctrl_ble_start("))
        cb = app[app.index("static void on_ble_session_status(const char *status) {"):]
        cb = cb[:cb.index("\n}\n")]
        self.assertIn('if (strcmp(status, "ws_unpaired") != 0) return;', cb)
        self.assertIn('xTaskCreate(ws_unpaired_task, "ws_unpair", 4096, NULL, 4, NULL)', cb)
        self.assertIn("atomic_store_explicit(&s_unpair_pending, true, memory_order_release);", cb)
        ble_only = app[app.index("noise_ctrl_set_status_cb(on_ble_session_status);"):]
        self.assertIn("run_deferred_resets();", ble_only[:4000])   # the queued resets, as app_run runs them
        nc = (ROOT / "main" / "noise_control.cpp").read_text()
        self.assertIn('extern "C" void noise_ctrl_set_status_cb(noise_ctrl_status_cb on_status) {\n    s_status_cb = on_status;', nc)


class NoSecondProtoInit(unittest.TestCase):
    def test_the_player_fallback(self) -> None:
        # With no memory for the player, mg_ble_init() called mg_proto_init() again, wiping what the first
        # allocated (the credentials session) while the worker ran on it.
        ble = (MG / "mg_ble.c").read_text()
        self.assertEqual(ble.count("mg_proto_init(&s_proto, &cfg, &ops, &settings);"), 1)
        fb = ble[ble.index('ESP_LOGE(TAG, "no memory for the player");'):]
        fb = fb[:fb.index("\n    }\n")]
        self.assertIn("mg_lock();\n        mg_proto_drop_play(&s_proto);\n        mg_unlock();", fb)
        proto = (MG / "mg_proto.c").read_text()
        self.assertIn("void mg_proto_drop_play(mg_proto_t *p)\n{\n    p->cfg.play = NULL;", proto)


class NoQueueBuildsEraseOldClips(unittest.TestCase):
    def test_forget_erases_the_partition(self) -> None:
        ble = (MG / "mg_ble.c").read_text()
        forget = fn(ble, "bool mg_ble_queue_forget(const char *why)")
        alt = forget[forget.index("#else"):]
        self.assertIn('esp_partition_find_first(ESP_PARTITION_TYPE_DATA, QUEUE_PART_SUBTYPE, "mg_queue")', alt)
        self.assertIn("return stale_queue_wipe_start(part, why);", alt)
        # Durable: the mark before the wipe, cleared only once every sector erased, and a no-queue boot replays a
        # marked wipe (a queue image's mount_queue already does).
        start = fn(ble, "static bool stale_queue_wipe_start(const esp_partition_t *part, const char *why)")
        self.assertLess(start.index("bool marked = queue_wipe_mark((uint32_t)part->size);"),
                        start.index("xTaskCreate(stale_queue_wipe_task,"))
        self.assertEqual(ble.count("stale_queue_wipe_task"), 2)   # defined, started from stale_queue_wipe_start only
        self.assertEqual(ble.count("stale_queue_wipe_start("), 3)   # defined; the queue-less forget; the boot's replay
        task = fn(ble, "static void stale_queue_wipe_task(void *arg)")
        self.assertIn("} else {\n        queue_wipe_mark(0);", task)
        init = ble[ble.index("    mount_queue();\n#else"):]
        init = init[:init.index("#endif")]
        self.assertIn("if (queue_wipe_marked()) {", init)
        self.assertIn('stale_queue_wipe_start(part, "a wipe the last boot left unfinished");', init)
        self.assertLess(ble.index("static uint32_t queue_wipe_marked(void)"),
                        ble.index("#if CONFIG_MUSE_GADGET_BLE_QUEUE\n/*\n * The wipe at"))
        self.assertIn("for (size_t off = 0; off + sector <= part->size; off += sector) {", task)
        self.assertIn("esp_partition_erase_range(part, off, sector)", task)
        self.assertTrue(re.search(r"#if !CONFIG_MUSE_GADGET_BLE_QUEUE\nstatic void stale_queue_wipe_task", ble))


class AnOwnerChangesCleanupSurvivesACut(unittest.TestCase):
    def test_marked_in_the_journal_and_replayed(self) -> None:
        # A power cut between a re-setup's commit and its owner cleanup must not keep the old passcode and face.
        commit = fn(APP, "static bool commit_setup(void) {")
        self.assertLess(commit.index('if (resetup && !config_set_str(OWNER_WIPE_KEY, "1")) return false;'),
                        commit.index("if (resetup && !config_reprovision_commit()) return false;"))
        retire = "if (resetup && links && forgot && saved) (void)config_erase_key(OWNER_WIPE_KEY);"
        self.assertLess(commit.index('bool forgot = passcode_forget("Link setup");'), commit.index(retire))
        # A committed owner change also forgets the owner's settings, apps and bonds, before the late part with the
        # passcode; never on a rollback (after the commit point); a failed erase keeps the mark.
        links = 'bool links = !resetup || owner_change_forget("Link setup", true, true);'
        self.assertLess(commit.index("if (resetup && !config_reprovision_commit()) return false;"), commit.index(links))
        self.assertLess(commit.index(links), commit.index('bool forgot = passcode_forget("Link setup");'))
        self.assertLess(commit.index(links), commit.index(retire))
        forget = fn(APP, "static bool owner_change_forget(const char *why, bool keep_phone, bool owned) {")
        self.assertIn("    bool wiped = owned ? owner_data_forget(why, false)\n"
                      "                       : owner_data_forget_unowned(why) && owner_data_forget_late(false);\n"
                      "    bool bonds = forget_owner_live(keep_phone);\n", forget)
        # One place drops what lives beside the records, on every image and path (its behaviour:
        # test_link_reset_forgets_pairings.py); owner_change_forget() itself is under no build's #if.
        start = APP.index("static bool owner_change_forget(const char *why, bool keep_phone, bool owned) {")
        guards = [line for line in APP[:start].splitlines() if line.startswith(("#if", "#endif", "#else", "#elif"))]
        depth = 0
        for line in guards:
            depth += 1 if line.startswith("#if") else -1 if line.startswith("#endif") else 0
        self.assertEqual(depth, 0, "owner_change_forget() is inside an #if")
        # An owner change's restart erases what was written back since, before the RAM goes (owner_data.h), on the
        # full-UI Wi-Fi setup's restart too, which keeps the gate until then.
        self.assertIn("owner_data_sweep_at_restart();", fn(APP, "static void restart_after_setup_reset(void) {"))
        then = APP[APP.index('ESP_LOGI(TAG, "paired; restarting to connect without BLE");'):]
        self.assertTrue(then.startswith('ESP_LOGI(TAG, "paired; restarting to connect without BLE");\n'
                                        '    vTaskDelay(pdMS_TO_TICKS(2000));  // let auth_ok reach the phone\n'
                                        '    restart_after_setup_reset();'))
        self.assertLess(then.index("    return;"), then.index("done:"))
        # SAFE mode finishes an owner change's late part before a setup there can take the gadget.
        safe = fn(APP, "static void __attribute__((noreturn)) run_safe_bluetooth_only(void) {")
        self.assertLess(safe.index("boot_finish_late(setup_complete);"), safe.index("start_ble_setup_server_if_needed();"))
        # SAFE reads the setup marker as every boot does: one it can't read holds the setup (test_link_token_refusal.py).
        self.assertIn("bool setup_complete = boot_setup_reading() == CONFIG_SETUP_DONE;", safe)
        # A hold refreshes the musegadgets service's view, which mg_glue_start() read before the boot did (a Wi-Fi
        # gadget's app_run() has no other refresh on a held boot).
        reading = fn(APP, "static config_setup_t boot_setup_reading(void) {")
        self.assertLess(reading.index("config_hold_setup();"), reading.index("mg_glue_setup_changed();"))
        # A Wi-Fi gadget's re-setup restarts once auth_ok is out too, as a token-only one does (owner_data.h).
        provision = fn(APP, "static void on_provision(")
        wifi_commit = provision[provision.index('stop_setup_ble("provision");'):]
        self.assertLess(wifi_commit.index("if (owner_data_restart_owed()) {"),
                        wifi_commit.index("restart_after_setup_reset();"))
        # A re-setup's commit, its replay, a gadget first setup's; a Wi-Fi first setup's goes through its staged commit
        # (finish_staged_commit(), which a boot that finds the commit cut short runs too).
        self.assertEqual(APP.count("owner_change_forget(\""), 3)
        self.assertIn("if (!owner_change_forget(why, true, false)) return false;",
                      fn(APP, "static bool finish_staged_commit(const char *why) {"))
        # A first setup's runs on every image: neither call is under a Muse-only #if.
        first = commit[:commit.index("if (!config_mark_setup_complete()) return false;")]
        self.assertIn('if (!resetup && !owner_change_forget("Link setup", true, false)) return false;', first)
        self.assertNotIn("#if CONFIG_MUSE_ENABLED", first[first.rindex("bool resetup = config_reprovision_open();"):])
        # Retired only once verified: the bonds, owner data, passcode and face erased and the passcode store clean.
        self.assertEqual(commit.count("config_erase_key(OWNER_WIPE_KEY)"), 1)
        self.assertIn("if (resetup && links && forgot && saved) (void)config_erase_key(OWNER_WIPE_KEY);", commit)
        self.assertIn("    bool saved = muse_passcode_store_clean();\n", commit)
        # A boot replay's mark retires the same way; the tick loops retire one whose passcode save was still pending.
        ret = fn(APP, "static void owner_wipe_retire(void) {")
        self.assertLess(ret.index("if (!muse_passcode_store_clean()) return;"),
                        ret.index("if (config_erase_key(OWNER_WIPE_KEY)"))
        self.assertEqual(APP.count("owner_wipe_retire();   /* a cleanup whose passcode save was still pending */")
                         + APP.count("owner_wipe_retire();   // a cleanup whose passcode save was still pending"), 2)
        pc = (ROOT / "components" / "muse" / "muse_passcode.c").read_text()
        self.assertIn("bool clean = !s_p.dirty;   /* a failed store stays dirty (store()) */", pc)
        self.assertIn("if (!muse_passcode_platform_save(&s_p.rec)) {\n        if (s_store_failed_ms < 0)", pc)
        # (false too while an export of the erased picture may still print: the mark stays, the cleanup runs again)
        self.assertIn("return erased && quiet;", fn((ROOT / "main" / "mg_face.c").read_text(),
                                                    "bool mg_face_forget(const char *why)\n{"))
        run = APP[APP.index("void app_run(void) {"):]
        recover = '(void)recover_cut_resetup(&rolled_back);'
        # The marks are read after the recovery, and owed when that recovery says they count: it found no journal open
        # or put a token update back (which leaves an earlier owner change's), never after it put a re-setup back. Its
        # own answer, not the journal read again (their behaviour: test_owner_marks_at_boot.py).
        closed = "bool marks_count = config_reprovision_marks_count();"
        self.assertLess(run.index(recover), run.index(closed))
        self.assertLess(run.index(closed), run.index("config_key_lookup(OWNER_WIPE_KEY)"))
        boot_marks = run[run.index(recover):run.index('    muse_boot_mark("mg_glue");')]
        self.assertNotIn("config_reprovision_state()", boot_marks)
        # The journal read once (a failed read again), one it can't read counts as open.
        rc = fn(APP, "static bool recover_cut_resetup(bool *rolled_back) {")
        self.assertIn("*rolled_back = journal != CONFIG_JOURNAL_CLOSED;", rc)
        # The cut-short setup's Wi-Fi revert is owed before any recovery can close the journal: an unread one's
        # (owed, then recovered), and an open one's (put back or owed, then recovered).
        self.assertLess(rc.index("wifi_known_trial_owe_revert()"), rc.index("config_reprovision_recover()"))
        self.assertLess(rc.rindex("put_back_cut_resetup_wifi(journal == CONFIG_JOURNAL_OPEN)"),
                        rc.rindex("config_reprovision_recover()"))
        self.assertIn("config_key_lookup_t wipe_mark = marks_count ? config_key_lookup(OWNER_WIPE_KEY) : CONFIG_KEY_NOT_FOUND;", run)
        # The last owner's clips go at boot only once the setup is known committed (its journal closed): a mark
        # left by a setup that never committed, with recovery pending, never erases the current owner's.
        self.assertIn('config_key_lookup_t clips_mark = marks_count ? config_key_lookup("mg_q_forget") : CONFIG_KEY_NOT_FOUND;',
                      run)
        # Replayed at once, before Wi-Fi, BLE or SAFE mode let anyone use the gadget.
        due = run[run.index("if (wipe_mark != CONFIG_KEY_NOT_FOUND) {"):]
        self.assertLess(due.index("s_owner_wipe_due = true;"), due.index("owner_wipe_replay();"))
        # A mark read that failed is read again before it counts as owed.
        self.assertIn("if (wipe_mark == CONFIG_KEY_LOOKUP_ERROR) wipe_mark = config_key_lookup(OWNER_WIPE_KEY);", run)
        # A re-setup's rollback erases the marks its commit wrote, before its journal closes (its behaviour:
        # link_reprovision_journal_harness.c): the store's list names app.c's keys.
        store = (ROOT / "main" / "config_store.c").read_text()
        self.assertIn('static const char *const SETUP_COMMIT_MARKS[] = {"owner_wipe", "mg_q_forget"};', store)
        self.assertIn('#define OWNER_WIPE_KEY "owner_wipe"', APP)
        self.assertIn('config_set_str("mg_q_forget", "1")', commit)
        rp = fn(APP, "static void owner_wipe_replay(void) {")
        self.assertIn('bool links = owner_change_forget("an owner change cut short", false, true);   // no phone to keep at boot\n'
                      '    bool forgot = passcode_forget("an owner change cut short");\n'
                      '    s_owner_wipe_retire = forgot && links;', rp)
        self.assertLess(rp.index('passcode_forget("an owner change cut short");'), rp.index("owner_wipe_retire();"))
        self.assertNotIn("config_erase_key(OWNER_WIPE_KEY)", rp)
        self.assertEqual(APP.count("owner_wipe_replay();"), 1)   # at the boot's decision, before any path splits
        # Both gadget setups drop the old key's token proof before the last sweep, and answer only after it: nothing
        # the old proof writes outlives that sweep.
        token_only = fn(APP, "static bool provision_token_only_with_gate_held(")
        provision = fn(APP, "static void on_provision(")
        for body in (token_only, provision[provision.index("commit_setup_wifi(&wifi_before, vm_checked);"):]):
            self.assertLess(body.index("mg_glue_setup_changed();"), body.index("sweep_before_answer(session_generation)"))
            self.assertLess(body.index("sweep_before_answer(session_generation)"),
                            body.index('ble_server_send_pairing_status("auth_ok", session_generation);'))
        # A re-setup waits for an owed cleanup (config_reprovision_begin()); the owner's reset never does: it neither
        # reads the marks nor opens the journal, and its restart's boot does that cleanup (test_owner_marks_at_boot.py).
        for head in ("static bool reset_setup_with_gate_held(", "static bool reset_setup_checked("):
            reset = fn(APP, head)
            for key in ("OWNER_WIPE_KEY", '"mg_q_forget"', "config_reprovision_begin"):
                self.assertNotIn(key, reset, f"{head} {key}")


if __name__ == "__main__":
    unittest.main()
