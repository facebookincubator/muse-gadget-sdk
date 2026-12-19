/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Shared between the muse_gadget glue files. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mg_ble_priv.h"
#include "mg_proto.h"

/* ---- flash records (mg_bk_store.c), in the usr_config partition ---- */
int mg_bk_store_init(void);
/* The mg worker's round: the owner's settings changed (the level, the protocol's settings, the clock) stored at most
 * one store a round, a few seconds after the change, a burst as one. */
void mg_bk_store_poll(uint32_t now_ms);
int mg_bk_flash_erase(uint32_t addr, uint32_t len);
int mg_bk_flash_write(uint32_t addr, const void *data, uint32_t len);
int mg_bk_flash_read(uint32_t addr, void *data, uint32_t len);
uint32_t mg_bk_store_setup_slot(int i);   /* usr_config's 4 KiB sector i (0-1: the Link setup store's slots) */
/* The Wi-Fi record's two copies (mg_bk_wifi.c): usr_config sectors 7 and 8. */
#define MG_BK_WIFI_SECTOR 7
/* The protocol settings (mg_proto_init) and the board's own, loaded at boot. */
void mg_bk_store_settings(mg_settings_t *out);
void mg_bk_store_save_settings(const mg_settings_t *s);
void mg_bk_store_clock(int16_t *offset_min, uint8_t *flags);
void mg_bk_store_save_clock(int16_t offset_min, uint8_t flags);
/* Whose a record is (mg_bk_setup.c's owner rule): a set (the first bytes of SHA-256 of its K), no one, or a reset
 * (the S1 reset's and the app's clear's mark: no set's and no one's); unknown (a record from before owners were kept,
 * a blank or a torn one) is no one's known. Unreadable (a settings copy's read failed): nothing is decided on it. */
enum { MG_OWNER_UNKNOWN = 0, MG_OWNER_NONE = 1, MG_OWNER_SET = 2, MG_OWNER_RESET = 3, MG_OWNER_UNREADABLE = 4 };
typedef struct {
	uint8_t kind;
	uint8_t khash[8];
} mg_owner_t;
/* The settings record carries whose it is, written with it: one write stores a change and its owner together, so a
 * new owner's write after an owner change always counts as the new owner's. The owner as it stands in RAM. */
void mg_bk_store_owner(mg_owner_t *out);
/* An owner change: the owner's settings back to what a unit with no record has (the protocol settings, the speaker
 * level, the clock, the vibration switch), recorded as owner's, the speaker at once; the unit's own (the motion axis
 * map, the bench wake time) stay. 0 once it reads back from flash as written, or < 0 (a boot would load the former
 * owner's copy: the RAM is owner's, so the next write of theirs stores it with them; refused with the RAM as it was
 * while a copy can't be read). And the live copies on the BLE side follow the store's (mg_bk_ble.c, under mg_lock):
 * after a reset, and after a reload. */
int mg_bk_store_forget_owner(const mg_owner_t *owner);
void mg_bk_ble_forget_owner(void);
/* The settings as they are, recorded as owner's (the S1 reset's mark before the set goes). 0, or < 0. */
int mg_bk_store_mark_owner(const mg_owner_t *owner);
/* While a settings copy couldn't be read (owner MG_OWNER_UNREADABLE: the defaults at boot, then what was set
 * meanwhile, applied live and kept through failed retries; nothing written, no owner change resets them): both copies
 * read again. A reload that reads both replaces the RAM with the newer stored copy and re-takes the motion axis map
 * (mg_bk_motion_reloaded). 0 once known (as at a boot that read both), or < 0 with the RAM as it was. */
int mg_bk_store_reload(void);
/* The Muse Gadgets SDK token (never logged; length and a short hash only). */
const char *mg_bk_store_sdk_token(size_t *len);
int mg_bk_store_set_sdk_token(const char *tok, size_t len);
uint32_t mg_bk_crc32(const void *data, size_t len);
int mg_bk_store_boot_mark(void);
int mg_bk_store_boot_count(void);
void mg_bk_store_boot_ok(void);
/* The worker's last round, for the progress watchdog; and what the start (mg_app.c) has for each round. */
uint32_t mg_bk_worker_beat_ms(void);
void mg_bk_app_worker(void);

/* ---- Link setup (mg_bk_setup.c), serialized under mg_lock: from the mg worker, the key task, the console and the
 * Muse request's task ---- */
void mg_bk_setup_init(const uint8_t bd_addr_msb[6]);
void mg_bk_setup_connected(uint32_t now_ms);
void mg_bk_setup_disconnected(void);
void mg_bk_setup_mtu(uint16_t mtu);
void mg_bk_setup_rx(const uint8_t *data, size_t len);
void mg_bk_setup_poll(uint32_t now_ms);
bool mg_bk_setup_idle(void);
size_t mg_bk_setup_read_status(char *out, size_t cap);
size_t mg_bk_setup_adv(uint8_t *out, size_t cap);
bool mg_bk_setup_proof_key(uint8_t k[32]);
/* Every unpair and reset (mg_bk_setup.c before_erase, unpair_wipe): its record stored (an unpair's mark, usr_config
 * sectors 11-12; durable once its first copy reads back), then every saved network and a trial's records, then the
 * set, then the endpoints and the node id, whatever the mark's second copy did; then, once that copy has taken, a
 * reset's owners and the mark cleared, the owner's files and settings following the set. 0 once done. -1 recorded and
 * not done yet, or an unpair already under way (nothing written for this one; a reset over a plain one makes it a
 * reset's): it finishes on its own; meanwhile the set proves nothing, the live station joins nothing (mg_wifi_hold),
 * no setup commits and the card is held, and it's tried again after a wait that doubles from a second up to a minute
 * (a boot that finds the mark finishes it first; one that can't keeps Wi-Fi off for that boot). -2 refused, everything
 * as it was: an earlier commit's journal didn't close, the record didn't take, or whether an unpair is under way can't
 * be read. The app's clear (the protocol core's, which ends the proof and its session itself, the sealed clear's after
 * its answer; no retry resets them): a reset's mark, and its owners recorded as a reset before the mark is cleared,
 * the card's and the settings' (they go whether or not a set stands). */
int mg_bk_setup_clear(void);
/* The same as an unpair, the connected central's proof and device session ending whatever it returns: Muse's unpair, a
 * revoked refresh, mg.clear. */
int mg_bk_setup_forget(void);
int mg_bk_setup_reset(void);    /* the S1 hold: as the app's clear, the proof and session ending too */
/* An unpair is under way, or whether one is can't be read: Wi-Fi stays off when a boot finds one (for that boot). */
bool mg_bk_setup_unpair_pending(void);
/* The setup store or the unpair mark couldn't be read (unknown: neither set up nor unset): no Link setup advertised,
 * no BLE hello admitted, no setup committed, no pairing press confirms, no Wi-Fi trial decided and no server unpair
 * runs until it reads. */
bool mg_bk_setup_unknown(void);
/* A Link setup session is open: a press on the gadget confirmed it, and it hasn't committed, ended or timed out.
 * Meanwhile nothing acts on the stored pair: the Wi-Fi VM session doesn't ask Muse with it, nor does the token
 * refresh, the phone's refreshed pair isn't stored, and the two unpairs below wait (2). */
bool mg_bk_setup_open(void);
/* The refresh endpoint refused the pair whose refresh token is refresh for good (the Wi-Fi token refresh): the Forget,
 * only while the store still holds that pair, compared and erased in one mg_lock hold. 0 unpaired (or recorded: it
 * finishes on its own), 1 the store holds another pair or none, or the set names no node id, 2 a Link setup session
 * is open (nothing erased: a commit replaces the pair, and without one the next refused refresh unpairs), < 0 not read
 * or not erased. */
int mg_bk_setup_revoke(const char *refresh);
/* Muse's unpair (the VM's node.unpaired), which came while the setup's owner generation was gen: the Forget, unless
 * the owner changed since or no set is left (1), or a Link setup session is open (2: ask again once it ends; a commit
 * changes the owner). 0 unpaired, -1 recorded and finishing on its own, -2 refused (nothing changed). */
int mg_bk_setup_unpaired(uint32_t gen);
/* A setup commit's journal isn't settled (the boot couldn't, or a commit left it): no setup commits until a boot
 * settles it; one the boot couldn't keeps Wi-Fi off. */
bool mg_bk_setup_journal_open(void);
/* Link setup's Wi-Fi step results, from the Wi-Fi task (mg_bk_wifi.c): a join's MG_WIFI_SETUP_*, a scan's
 * list (mg_wifi.h). */
void mg_bk_setup_wifi_result(uint8_t token, int result);
struct mgw_ap;
void mg_bk_setup_wifi_scan_result(uint8_t token, const struct mgw_ap *aps, int n);
#if CONFIG_MG_AUTOMATION
bool mg_bk_setup_simulated_press(void);   /* the console's pair.confirm */
#endif
/* The device session's credential (components/mg_cmd): a stored token (0, or < 0), the store's sequence, and a
 * refreshed pair stored in one commit with K and the flags kept, only while the set's sequence is still expect_seq
 * (0 stored; 1 the set changed, nothing stored; < 0 failed: the old pair stays). */
int mg_bk_setup_read_token(bool refresh, char *out, size_t cap, size_t *len);
uint32_t mg_bk_setup_seq(void);
int mg_bk_setup_store_pair(const char *access, const char *refresh, uint32_t expect_seq);
/* Both tokens, NUL-terminated (-1: none, or the set names no node id, mg_bk_setup_stored_node_id). */
int mg_bk_setup_read_pair(char *access, size_t acap, char *refresh, size_t rcap);

/* ---- the command path (components/mg_cmd: link.register / link.invoke over the device session) ---- */
void mg_cmd_proto_setup(mg_proto_config_t *cfg, mg_proto_ops_t *ops);   /* before mg_proto_init */
void mg_cmd_worker(void);       /* each worker round, mg_lock not held */
bool mg_cmd_busy(void);         /* more to move: come round in a few ms */
void mg_cmd_link(bool up);      /* the BLE link came up or went */
void mg_cmd_user_action(void);  /* a key press: the device session for a while */
void mg_cmd_before_write(void); /* before each Control write (mg_lock held): what the device session holds then */
/* A pair the gadget refreshed over Wi-Fi: in place of the pair whose refresh token is replaces, its expiry kept
 * (sectors 9-10), under mg_lock: 0 stored, 1 the store holds another pair now, < 0 failed. */
int mg_cmd_store_pair(const char *access, const char *refresh, uint64_t expires_at, const char *replaces);

/* ---- Wi-Fi (mg_bk_wifi.c on components/mg_wifi, docs/wifi.md) ---- */
bool mg_bk_safe_mode(void);
/* The Wi-Fi record without the radio, at every boot once the setup's journal settled (mg_bk_setup_init); whether it
 * loaded (the setup's commit and a clear write it then). */
void mg_bk_wifi_load(void);
bool mg_bk_wifi_record(void);
void mg_bk_wifi_start(void);
/* The wifi console words; true if the line was one. */
bool mg_bk_wifi_console(const char *line, void (*out)(const char *s, void *ctx), void *ctx);
/* wifi? as the state alone (a central that hasn't passed its token proof). */
void mg_bk_wifi_brief(void (*out)(const char *s, void *ctx), void *ctx);
/* A Wi-Fi network is saved, or the record isn't loaded (the Nordic UART log mirror's gate; under mg_lock or not). */
bool mg_bk_wifi_saved(void);
int mg_bk_setup_access_token(char *out, size_t cap);
/* The node id the stored set names (mgls_stored_node_id with its flags), the one its tokens are for: link.register,
 * the device session's credentials and the token refresh name the gadget by it. Its length; -2 for a set that was
 * read, stands and names none; -1 for no set, one that couldn't be read or proves nothing. Nothing goes out under a
 * guessed id. */
int mg_bk_setup_stored_node_id(char *out, size_t cap);
/* The eyes' link slot (mg_bk_board.c): wifi 0 off, idle or waiting, 1 joining, 2 up; rssi in dBm. */
void mg_bk_ui_wifi(int wifi, int rssi);
bool mg_bk_turn_streaming(void);
/* The proof a client's responding came under has ended (a new challenge, a failed re-proof, the token cleared): that
 * responding no longer counts as a voice turn streaming (mg_bk_ble.c's worker, every round). */
void mg_bk_ui_assistant_unproven(void);

/* The AP shell's argv as one line for the consoles' words (mg_bk_line.c): single spaces, a word with a space or an
 * empty one in double quotes. Its length, or 0 when it doesn't fit cap (out then holds an empty line, cap > 0). */
size_t mg_bk_line_join(char *out, size_t cap, int argc, char *const argv[]);

/* ---- battery (mg_bk_battery.c) ---- */
void mg_bk_battery_init(void);
bool mg_bk_battery_poll(void);
uint8_t mg_bk_battery_level(void);
#include "mg_battery.h"
bool mg_bk_battery_status(mg_battery_status_t *out);

/* ---- firmware updates (mg_bk_smp.c over mg_bk_ota.c): the engine's holder alone drives it, the SMP core on the mg
 * worker or ota.url (bench builds) on its own task (mg_bk_ota_claim_wifi) ---- */
/* The update engine's flash: erase one sector (data NULL, len 4 KiB) or program, inside the ota partition or
 * usr_config's sector 6 (the update record) only (the engine guards its own ranges too). */
int mg_bk_flash_ota(uint32_t addr, const void *data, uint32_t len);
void mg_bk_smp_rx(const uint8_t *data, uint16_t len);
void mg_bk_smp_disconnected(void);
void mg_bk_smp_service(void);
uint32_t mg_bk_smp_wait_ms(void);   /* how soon the worker should come round again */
int mg_bk_smp_status(char *out, size_t cap);
/* ota.url over Wi-Fi (bench builds, components/mg_ota_wifi): take the update engine (false: the SMP core or a package
 * waiting for its restart holds it, or a host's 1200-baud restart is decided; media stops on success) or give it back;
 * once the gadget's owner changes the claim writes nothing more to flash. The restart after a commit (the BLE link
 * closed first, the "Restarting" warning). */
bool mg_bk_ota_claim_wifi(bool claim);
void mg_bk_smp_restart(void);
int mg_bk_smp_check(void);

/* ---- BLE glue (mg_bk_ble.c) ---- */
int mg_bk_lock_init(void);   /* mg_lock's mutex, before anything can take it */
int mg_bk_ble_start(void);
/* One notification on the Link setup TX characteristic: 0 queued, 1 no buffer, < 0 failed. */
int mg_bk_ble_setup_notify(const uint8_t *data, size_t len);
void mg_bk_ble_disconnect(void);
void mg_bk_ble_pause(uint32_t secs);
/* A pause given before any phone connected waits for the first one that proves. */
bool mg_bk_ble_pause_waiting(void);
/* A short connection interval while an update runs (on at the first SMP write, off when the update is over). */
void mg_bk_ble_fast_link(bool on);
/* One notification on the SMP characteristic: 0 queued, 1 no room now, < 0 no link or not subscribed. */
int mg_bk_ble_smp_notify(const uint8_t *data, uint16_t len);
uint16_t mg_bk_ble_mtu(void);
/* The advertising set changed (set up, cleared): rebuild it at the next round. */
void mg_bk_ble_adv_refresh(void);
/* A line for the status word. */
int mg_bk_ble_status(char *out, size_t cap);
bool mg_bk_random(uint8_t *out, size_t n);
