/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 * http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Compile the real implementation. Including it also lets reboot() reconstruct
// its BSS, rather than retaining RAM progress across a simulated power cut.
// config_store_init() is wrapped (below) so its own best-effort recovery of an
// interrupted token pair update stays out of the fault matrix.
#define config_store_init config_store_init_inner
#include "../main/config_store.c"
#undef config_store_init
#include "../main/setup_boot.h"

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s (event=%d fail=%d cut=%d)\n", \
            __LINE__, #c, events, fail_at, cut_at); exit(1); } } while (0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
typedef struct { char key[32], value[256]; } entry_t;
static entry_t disk[32];
static char pending_key[32], pending_value[256];
static bool pending_erase, namespace_exists, write_through, full_scope;
static int events, fail_at, commits, cut_at, wifi_started, identity_started;
static bool recover_on_delay;
static int boot_delays;
static int failures_checked, cuts_checked;
static char event_ops[512];
static void (*before_open)(void);
static jmp_buf cut, stalled;
static const char *const credentials[] = {
    "api_url", "api_url_v2", "noise_host", "access_token", "refresh_token",
    "auth_token", "vm_url", "setup_vm", "username", "pair_sdk_hint", "node_id", "setup_complete",
    // A gadget's: its token proof key and the pair's expiry, and copies a
    // re-provisioning journal left without its marker (the binding's too).
    "mg_proof_k", "tok_exp", "rp_at", "rp_svm", "rp_dk", "rp_bvk",
    // A gadget's token-only setup's mark that it skipped Wi-Fi: the setup's, so it goes in both scopes.
    "setup_wifi",
};
static const char *const wifi_keys[] = {
    "ssid", "password", "wifi_channel", "wifi_others", "wifi_hidden", "wifi_proxy",
};
static const char *const binding_keys[] = {
    "dev_key", "dev_key_id", "bound_vm_id", "bound_vm_kind",
};
static int capacity;          /* entries the NVS holds; 0: no limit */
static bool face_written;     /* the avatar face's own namespace holds its record */
static entry_t *lookup(const char *key) {
    for (size_t i = 0; i < COUNT(disk); ++i)
        if (strcmp(disk[i].key, key) == 0) return &disk[i];
    return NULL;
}
static void put(const char *key, const char *value) {
    entry_t *e = lookup(key);
    if (!e) for (size_t i = 0; i < COUNT(disk); ++i)
        if (!disk[i].key[0]) { e = &disk[i]; break; }
    CHECK(e);
    snprintf(e->key, sizeof(e->key), "%s", key);
    snprintf(e->value, sizeof(e->value), "%s", value);
    namespace_exists = true;
}
// Outside the owner reset, and best effort by design, so never injected:
// config_store_init()'s finish of an interrupted token pair update, and the
// avatar face's own namespace (config_erase_face(), whose failure
// config_clear_pairing() ignores: the face is not a credential).
static bool unfaulted;
void config_store_init(void) {
    unfaulted = true;
    config_store_init_inner();
    unfaulted = false;
}
static bool fault(char op) {
    if (unfaulted) return false;
    CHECK(events < (int)sizeof(event_ops));
    event_ops[events++] = op;
    return events == fail_at;
}
static bool all_absent(const char *const *keys, size_t n) {
    for (size_t i = 0; i < n; ++i) if (lookup(keys[i])) return false;
    return true;
}
static void invariant(void) {
    // Stronger than just no keyless token: NONE of the four binding entries
    // can be removed while any credential state remains.
    if (!all_absent(credentials, COUNT(credentials))) {
        for (size_t i = 0; i < COUNT(binding_keys); ++i) CHECK(lookup(binding_keys[i]));
    }
    if (full_scope && !all_absent(wifi_keys, COUNT(wifi_keys))) {
        for (size_t i = 0; i < COUNT(binding_keys); ++i) CHECK(lookup(binding_keys[i]));
    }
    CHECK(lookup("device_state"));
    CHECK(lookup("other_device_state"));
}
static void apply(void) {
    if (!pending_key[0]) return;
    if (pending_erase) {
        entry_t *e = lookup(pending_key);
        if (e) memset(e, 0, sizeof(*e));
    } else put(pending_key, pending_value);
    invariant();
}
esp_err_t nvs_flash_init(void) { return ESP_OK; }
esp_err_t nvs_flash_init_partition(const char *part) { (void)part; return ESP_OK; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) {
    if (strcmp(ns, CONFIG_STORE_FACE_NS) == 0 && !face_written) return ESP_ERR_NVS_NOT_FOUND;   // never written
    if (before_open) {
        void (*hook)(void) = before_open;
        before_open = NULL;
        hook();
    }
    if (fault('o')) return ESP_FAIL;
    if (!namespace_exists && mode == NVS_READONLY) return ESP_ERR_NVS_NOT_FOUND;
    namespace_exists = true;
    *h = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) {
    (void)h;
    pending_key[0] = pending_value[0] = 0;
}
static const char *read_fail_key;   /* a read of this key fails read_fail times, after read_skip reads */
static int read_skip, read_fail;
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) {
    (void)h;
    if (fault('r')) return ESP_FAIL;
    if (read_fail_key && !strcmp(key, read_fail_key)) {
        if (read_skip > 0) --read_skip;
        else if (read_fail > 0) { --read_fail; return ESP_FAIL; }
    }
    entry_t *e = lookup(key);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    size_t n = strlen(e->value) + 1;
    if (out && *len < n) return ESP_ERR_NVS_INVALID_LENGTH;
    if (out) memcpy(out, e->value, n);
    *len = n;
    return ESP_OK;
}
static int used(void) {
    int n = 0;
    for (size_t i = 0; i < COUNT(disk); ++i) n += disk[i].key[0] != 0;
    return n;
}
static char last_owner_reset_written[16];   // the reset record's value as last written
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value) {
    (void)h;
    if (fault('s')) return ESP_FAIL;
    if (!strcmp(key, "owner_reset")) snprintf(last_owner_reset_written, sizeof(last_owner_reset_written), "%s", value);
    if (capacity && used() >= capacity) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;   // a write needs an entry first
    snprintf(pending_key, sizeof(pending_key), "%s", key);
    snprintf(pending_value, sizeof(pending_value), "%s", value);
    pending_erase = false;
    if (write_through) apply();
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    (void)h;
    if (fault('e')) return ESP_FAIL;
    if (!lookup(key)) return ESP_ERR_NVS_NOT_FOUND;
    snprintf(pending_key, sizeof(pending_key), "%s", key);
    pending_erase = true;
    if (write_through) apply();
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) {
    (void)h;
    if (fault('c')) return ESP_FAIL;
    apply();
    pending_key[0] = 0;
    if (++commits == cut_at) longjmp(cut, 1);
    return ESP_OK;
}
const char *esp_err_to_name(esp_err_t e) { (void)e; return "injected NVS error"; }

// These are the only fake consumers; the boot/resume loop is extracted from
// app_run verbatim by the Python runner. A wait yields without starting either.
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(int ms) {
    CHECK(ms > 0);
    CHECK(!wifi_started && !identity_started);
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE);
    ++boot_delays;
    if (recover_on_delay) {
        CHECK(boot_delays == 1);
        fail_at = 0;
        return;
    }
    longjmp(stalled, 1);
}
static void wifi_known_init(void) { ++wifi_started; }
static void identity_init(void) { ++identity_started; }
static void muse_boot_mark(const char *what) { (void)what; }   // boot timing marks only
static void link_events_restore(void) {}   // reads the saved connectivity history only (test_link_events.py)
static bool link_events_make_room(void) { return false; }   // gives a setting the history's room (test_link_events.py)
// The owner data wipe (test_owner_data.py runs it): resumed before networking.
static void owner_data_resume(void) { CHECK(!wifi_started && !identity_started); }
/* The Wi-Fi driver's and Muse's copies: not modelled here (test_link_token_refusal.py checks boot forgets them). */
static int wifi_copy_forgets;
static bool owner_data_forget_wifi_copies(void) {
    CHECK(lookup("owner_reset"));   // while the record still says so: a cut meanwhile leaves it for the next boot
    ++wifi_copy_forgets;
    return true;
}
#include "owner_reset_boot.inc"

static void reboot_ram(void) {
    pending_key[0] = pending_value[0] = 0; // uncommitted handle state is lost
    atomic_store(&s_owner_reset_blocked, false);
    atomic_store(&s_owner_reset_reboot_required, false);
    s_written_scope = OWNER_RESET_NONE;
    atomic_store(&s_config_writers, 0);
    atomic_store(&s_journal_seq, 0);   // a journal change a cut stopped: RAM is gone
    atomic_store(&s_journal_changing, false);
    s_nvs_encrypted = false;
    wifi_started = identity_started = boot_delays = 0;
    recover_on_delay = false;
    events = commits = 0;
    fail_at = cut_at = 0;
}
static bool s_resumed_record;   // a boot found a record to finish: every record finishes as an unpair, Wi-Fi too
static bool boot(void) {
    if (lookup("owner_reset")) s_resumed_record = true;
    if (setjmp(stalled)) {
        CHECK(!wifi_started && !identity_started);
        CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE);
        return false;
    }
    boot_storage();
    CHECK(wifi_started == 1 && identity_started == 1);
    return true;
}
static void fixture(bool full, bool immediate) {
    memset(disk, 0, sizeof(disk));
    namespace_exists = false;
    capacity = 0;
    face_written = false;
    full_scope = full;
    s_resumed_record = false;
    write_through = immediate;
    reboot_ram();
    for (size_t i = 0; i < COUNT(credentials); ++i) put(credentials[i], "credential");
    put("setup_complete", "1");
    for (size_t i = 0; i < COUNT(wifi_keys); ++i) put(wifi_keys[i], "network");
    put("dev_key", "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=");
    put("dev_key_id", "oKGio6SlpqeoqaqrrK2urw==");
    put("bound_vm_id", "4e024627-69ec-4c83-a7fa-9ff8b8d73c61");
    put("bound_vm_kind", "attested");
    put("device_state", "identity");
    put("other_device_state", "123456");
}
static bool reset_owner(void) {
    return full_scope ? config_clear_setup() : config_clear_failed_setup();
}
static void complete(void) {
    invariant();
    CHECK(all_absent(credentials, COUNT(credentials)));
    CHECK(all_absent(binding_keys, COUNT(binding_keys)));
    CHECK(!lookup("owner_reset"));
    // A failed setup's clean-up keeps its network; finished at boot (a cut, a failure), it's an unpair: Wi-Fi too.
    bool wifi_gone = full_scope || s_resumed_record;
    for (size_t i = 0; i < COUNT(wifi_keys); ++i) {
        CHECK((lookup(wifi_keys[i]) == NULL) == wifi_gone);
        if (!wifi_gone) CHECK(strcmp(lookup(wifi_keys[i])->value, "network") == 0);
    }
    CHECK(!atomic_load(&s_owner_reset_blocked));
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT);
}
static void refuses_replacement(void) {
    CHECK(atomic_load(&s_owner_reset_blocked));
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE);
    CHECK(!config_is_provisioned());
    CHECK(!config_set_str("access_token", "replacement"));
    CHECK(!config_mark_setup_complete());
    CHECK(!config_clear_device_key());
    device_key_binding_t b = {.vm_kind = DEVICE_VM_KIND_ATTESTED, .vm_kind_name = "attested"};
    snprintf(b.vm_id, sizeof(b.vm_id), "%s", "replacement-vm");
    memset(b.key, 0xa5, sizeof(b.key));
    memset(b.key_id, 0x5a, sizeof(b.key_id));
    CHECK(!config_set_device_key(&b));
    invariant();
}
static void cut_matrix(bool full, bool immediate) {
    fixture(full, immediate);
    CHECK(reset_owner());
    int total = commits;
    complete();
    for (int n = 1; n <= total; ++n) {
        fixture(full, immediate);
        cut_at = n;
        if (!setjmp(cut)) { reset_owner(); CHECK(false); }
        invariant();
        reboot_ram();
        CHECK(boot());
        complete();
        ++cuts_checked;
    }
    // Also cut every commit in the reconstructed resume, with scope only on disk.
    for (int n = 1; n < total; ++n) {
        fixture(full, immediate);
        put("owner_reset", full ? "forget_wifi" : "keep_wifi");
        reboot_ram();
        cut_at = n;
        if (!setjmp(cut)) { CHECK(boot()); CHECK(false); }
        invariant();
        reboot_ram();
        CHECK(boot());
        complete();
        ++cuts_checked;
    }
}
static void failure_matrix(bool full, bool immediate, bool resume) {
    fixture(full, immediate);
    if (resume) put("owner_reset", full ? "forget_wifi" : "keep_wifi");
    CHECK(resume ? config_resume_owner_reset() : reset_owner());
    int total = events;
    char ops[512];
    memcpy(ops, event_ops, sizeof(ops));
    for (int n = 1; n <= total; ++n) {
        fixture(full, immediate);
        if (resume) put("owner_reset", full ? "forget_wifi" : "keep_wifi");
        fail_at = n;
        CHECK(!(resume ? boot() : reset_owner()));
        invariant();
        refuses_replacement();
        // With no durable intent (a failed initial write, or a final erase that
        // took effect despite commit failure), boot need not invent a reset.
        bool intent = lookup("owner_reset") != NULL;
        bool gone = all_absent(credentials, COUNT(credentials));
        reboot_ram();
        CHECK(boot());
        if (intent || gone) complete();
        else {
            CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT);
            CHECK(lookup("access_token") && lookup("setup_complete"));
            CHECK(reset_owner());
            complete();
        }
        CHECK(ops[n - 1] == 'o' || ops[n - 1] == 'r' || ops[n - 1] == 'e'
              || ops[n - 1] == 's' || ops[n - 1] == 'c');
        ++failures_checked;
    }
}
static void live_boot_retry(void) {
    for (int full = 0; full < 2; ++full) {
        fixture(full, false);
        put("owner_reset", full ? "forget_wifi" : "keep_wifi");
        CHECK(config_resume_owner_reset());
        int total = events;
        char ops[512];
        memcpy(ops, event_ops, sizeof(ops));
        // Recover from every boot operation failure in the SAME app_run loop,
        // not only by reconstructing another boot. Consumers stay stopped at
        // the delay and start once, only after recovery completes.
        for (int n = 1; n <= total; ++n) {
            fixture(full, false);
            put("owner_reset", full ? "forget_wifi" : "keep_wifi");
            fail_at = n;
            recover_on_delay = true;
            CHECK(boot());
            CHECK(boot_delays == 1);
            complete();
            CHECK(ops[n - 1] != 's'); // resume never rewrites the scope
            ++failures_checked;
        }
    }
}

static void boot_edge_cases(void) {
    fixture(false, false);
    memset(disk, 0, sizeof(disk));
    namespace_exists = false;
    CHECK(boot()); // no namespace is normal; no NVS write/commit required
    CHECK(commits == 0 && !namespace_exists);
    reboot_ram();
    namespace_exists = true;
    CHECK(boot()); // namespace present, intent absent
    CHECK(commits == 0);
    fixture(false, false);
    CHECK(boot()); // old keyed firmware, no intent: no housekeeping key deletion
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT && commits == 0);
    fixture(false, false);
    put("owner_reset", "unknown-future-scope");
    CHECK(!boot());
    invariant();
    CHECK(commits == 0);
    fixture(false, false);
    fail_at = 1; // fresh open I/O error is NOT namespace NOT_FOUND
    CHECK(!boot());
    CHECK(commits == 0);
    fail_at = 0;
    CHECK(config_resume_owner_reset());
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT);
}
static void reset_during_config_write(void) {
    CHECK(atomic_load(&s_config_writers) == 1);
    CHECK(!reset_owner()); // intent durable, but cleanup must wait for this writer
    CHECK(lookup("owner_reset"));
    CHECK(lookup("access_token") && lookup("setup_complete"));
    invariant();
}

/* A revoked token's unpair while a Wi-Fi writer is already inside NVS: nothing is erased under it (its write could
 * land after), writes are held from here, and the deferred unpair erases it all once the writer is done. */
static void revoked_unpair_during_config_write(void) {
    CHECK(atomic_load(&s_config_writers) == 1);
    CHECK(!config_unpair_until_restart());
    CHECK(lookup("access_token") && lookup("setup_complete"));
}
static void a_revoked_unpair_never_races_a_wifi_writer(void) {
    for (int immediate = 0; immediate < 2; ++immediate) {
        fixture(false, immediate);
        before_open = revoked_unpair_during_config_write;
        CHECK(config_set_str("password", "written-under-the-unpair"));   // in before the latch: it lands
        CHECK(!config_set_str("ssid", "saved-after"));                   // held from the unpair on
        CHECK(config_unpair_until_restart());                            // the deferred unpair: all of it goes
        CHECK(all_absent(credentials, COUNT(credentials)) && all_absent(wifi_keys, COUNT(wifi_keys)));
        CHECK(!lookup("setup_complete") && config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT);
        reboot_ram();
        CHECK(boot());
        CHECK(config_set_str("ssid", "new-network"));                    // the restart admits a new setup
    }
}

static void overlapping_wifi_writers(void) {
    for (int immediate = 0; immediate < 2; ++immediate) {
        fixture(true, immediate);
        // The writer has passed its latch check but has not yet opened NVS.
        // This deterministic interleaving models the formerly unsafe window.
        before_open = reset_during_config_write;
        CHECK(config_set_str("password", "old-writer-finishes-late"));
        CHECK(atomic_load(&s_config_writers) == 0);
        CHECK(lookup("owner_reset"));
        refuses_replacement();
        CHECK(config_clear_setup());
        complete();
        // Work already queued by the keeper/console cannot resurrect Wi-Fi in
        // the interval between successful full reset and the delayed reboot.
        for (size_t i = 0; i < COUNT(wifi_keys); ++i)
            CHECK(!config_set_str(wifi_keys[i], "queued-stale-network"));
        complete();
        reboot_ram();
        CHECK(boot());
        complete();
        // Only the new boot (no stale workers) admits a new setup.
        full_scope = false;
        CHECK(config_set_str("ssid", "new-network"));
    }
}

static void unauthenticated_failure_matrix(bool immediate) {
    fixture(false, immediate);
    CHECK(config_unpair());
    CHECK(all_absent(wifi_keys, COUNT(wifi_keys)));   // every unpair forgets the saved Wi-Fi
    int total = events;
    for (int n = 1; n <= total; ++n) {
        fixture(false, immediate);
        fail_at = n;
        CHECK(!config_unpair());
        invariant();
        // The marker goes last: a gadget it no longer calls set up keeps neither the pairing nor a network.
        CHECK(!lookup("owner_reset"));
        if (!lookup("setup_complete")) CHECK(all_absent(credentials, COUNT(credentials)) && all_absent(wifi_keys, COUNT(wifi_keys)));
        for (size_t i = 0; i < COUNT(binding_keys); ++i) CHECK(lookup(binding_keys[i]));
        reboot_ram();
        CHECK(boot());
        CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT);
        CHECK(!lookup("owner_reset"));
        ++failures_checked;
    }
}

static void scope_and_unauthenticated_cleanup(void) {
    fixture(true, false);
    put("owner_reset", "forget_wifi");
    CHECK(config_clear_failed_setup()); // retry cannot narrow original owner's scope
    complete();
    fixture(true, false);
    put("owner_reset", "keep_wifi");
    CHECK(config_clear_setup()); // an explicit broader reset upgrades the scope
    complete();
    // An unpair from firmware before every unpair forgot Wi-Fi, cut short ("keep_wifi", also what a failed setup's
    // clean-up writes, so an image an update rolls back to reads it): boot finishes it with the networks too, never
    // leaving an unpaired device with the last owner's.
    fixture(false, false);
    put("owner_reset", "keep_wifi");
    reboot_ram();
    wifi_copy_forgets = 0;
    CHECK(boot());
    CHECK(all_absent(wifi_keys, COUNT(wifi_keys)) && wifi_copy_forgets == 1);
    complete();
    reboot_ram();
    wifi_copy_forgets = 0;
    CHECK(boot() && wifi_copy_forgets == 0);   // nothing to finish: the copies left alone
    // What a failed setup's clean-up writes is what that older firmware reads, at every step (a rollback).
    fixture(false, false);
    CHECK(config_clear_failed_setup());
    complete();
    CHECK(strcmp(last_owner_reset_written, "keep_wifi") == 0);
    // A failed setup's clean-up that a writer held off, tried again this boot: still a failed setup's, its network
    // kept and writes open, never an unpair's.
    fixture(false, false);
    atomic_store(&s_config_writers, 1);
    CHECK(!config_clear_failed_setup());
    atomic_store(&s_config_writers, 0);
    CHECK(config_clear_failed_setup());
    complete();
    CHECK(!atomic_load(&s_owner_reset_reboot_required));
    // A failed setup's record written but not read back that once: tried again, still a failed setup's.
    fixture(false, false);
    read_fail_key = "owner_reset";
    read_skip = 1;   /* the read before the write */
    read_fail = 1;   /* the read-back */
    CHECK(!config_clear_failed_setup());
    read_fail_key = NULL;
    CHECK(config_clear_failed_setup());
    complete();
    CHECK(!atomic_load(&s_owner_reset_reboot_required));
    // An unpair's record, tried again as a failed setup's: still an unpair's.
    fixture(false, false);
    atomic_store(&s_config_writers, 1);
    CHECK(!config_clear_setup());
    atomic_store(&s_config_writers, 0);
    CHECK(config_clear_failed_setup());
    CHECK(all_absent(wifi_keys, COUNT(wifi_keys)));
    fixture(false, false);
    CHECK(config_unpair()); // unauthenticated rejection/housekeeping
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT);
    CHECK(!lookup("owner_reset") && all_absent(wifi_keys, COUNT(wifi_keys)));
    reboot_ram();
    CHECK(boot());
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT);
    // Authorized keyless provisioning still works when there is no owner reset.
    CHECK(config_clear_device_key());
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT);
}
/* An NVS with no room for one more entry, holding the last owner's avatar face too (FACE), or none of the entries a
 * set-up gadget can do without (BARE: no face, account name, SDK hint or refresh token). */
enum { FACE, PLAIN, BARE };
static void full_nvs_fixture(bool full, bool immediate, int kind) {
    fixture(full, immediate);
    entry_t *e;
    if (kind == FACE) {
        face_written = true;
        put("rec", "the last owner's face");   // the avatar face's record (CONFIG_STORE_FACE_NS)
    }
    if (kind == BARE) {
        static const char *const spare[] = {"username", "pair_sdk_hint", "refresh_token"};
        for (size_t i = 0; i < COUNT(spare); ++i) if ((e = lookup(spare[i]))) memset(e, 0, sizeof(*e));
    }
    capacity = used();
}
/* What boot's own setup check (setup_boot.h) makes of what's on disk, on a Muse build (Wi-Fi without pairing). */
static setup_boot_action_t boot_action(void) {
    bool provisioned = config_is_provisioned();
    bool absent = !provisioned && !lookup("access_token") && !lookup("auth_token");
    return setup_boot_action(lookup("setup_complete") != NULL, provisioned, lookup("ssid") != NULL, absent, false,
                             true, false, config_wifi_skipped(), false, config_setup_staged_or_unreadable());
}
/* Every reset on it finishes, but one with nothing to spare (a keep-Wi-Fi reset on BARE), which is refused with
 * nothing gone. A power cut anywhere leaves either the reset done (boot finishes it from its record) or the old
 * owner's gadget still set up as boot sees it, never one it unpairs on its own with their data left. */
static void full_nvs(bool full, bool immediate, int kind) {
    full_nvs_fixture(full, immediate, kind);
    bool refused = !full && kind == BARE;
    CHECK(reset_owner() == !refused);
    int total = commits;
    if (refused) {
        CHECK(lookup("access_token") && lookup("setup_complete") && lookup("password") && !lookup("owner_reset"));
        invariant();
        reboot_ram();
        CHECK(boot());
        CHECK(boot_action() == SETUP_BOOT_KEEP);   // still the owner's, set up: they reset again
        capacity++;                                // once anything else frees an entry
        CHECK(reset_owner());
        complete();
        return;
    }
    complete();
    CHECK(!lookup("rec") && !lookup("username"));
    for (int n = 1; n <= total; ++n) {
        full_nvs_fixture(full, immediate, kind);
        cut_at = n;
        if (!setjmp(cut)) { reset_owner(); CHECK(false); }
        invariant();
        reboot_ram();
        CHECK(boot());
        if (all_absent(credentials, COUNT(credentials)) && all_absent(binding_keys, COUNT(binding_keys))) {
            complete();                                   // the record made it: boot finished the reset
        } else {
            CHECK(boot_action() == SETUP_BOOT_KEEP);      // still set up: the owner resets again
            CHECK(reset_owner());
            complete();
        }
        ++cuts_checked;
    }
}

/* A Wi-Fi writer already inside NVS when a reset on a full NVS needs room: nothing is erased under it (it could put
 * an entry back), the reset waits for the next try, and the gadget stays set up. */
static void full_reset_during_config_write(void) {
    CHECK(atomic_load(&s_config_writers) == 1);
    CHECK(!reset_owner());
    CHECK(lookup("password") && lookup("refresh_token") && lookup("access_token") && lookup("setup_complete"));
    invariant();
}
static void full_nvs_with_a_writer_inside(void) {
    for (int immediate = 0; immediate < 2; ++immediate) {
        full_nvs_fixture(true, immediate, PLAIN);
        before_open = full_reset_during_config_write;
        CHECK(!config_set_str("password", "old-writer-finishes-late"));   // no room for it either
        CHECK(atomic_load(&s_config_writers) == 0);
        CHECK(reset_owner());
        complete();
    }
}

int main(void) {
    for (int full = 0; full < 2; ++full) for (int immediate = 0; immediate < 2; ++immediate) {
        cut_matrix(full, immediate);
        failure_matrix(full, immediate, false);
        failure_matrix(full, immediate, true);
    }
    for (int full = 0; full < 2; ++full) for (int immediate = 0; immediate < 2; ++immediate) {
        full_nvs(full, immediate, FACE);
        full_nvs(full, immediate, PLAIN);
        full_nvs(full, immediate, BARE);
    }
    full_nvs_with_a_writer_inside();
    overlapping_wifi_writers();
    a_revoked_unpair_never_races_a_wifi_writer();
    unauthenticated_failure_matrix(false);
    unauthenticated_failure_matrix(true);
    live_boot_retry();
    boot_edge_cases();
    scope_and_unauthenticated_cleanup();
    printf("owner reset: PASS (%d power cuts, %d operation failures; both scopes, deferred/write-through NVS)\n",
           cuts_checked, failures_checked);
    return 0;
}
