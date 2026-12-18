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

/*
 * The Muse Gadget layer's board interface on the BK7258 (AIT1): what the
 * eyes UI, the keys and the audio path call, and the hooks they provide.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MG_BK_MODEL "AIT1"
#define MG_BK_FW_VERSION "0.1.0"

/* A release build keeps every security check on; a bench build (CONFIG_MG_AUTOMATION: tools/build.sh --bench)
 * opens output and takes the automation words, for bench units only. */
#if CONFIG_MG_AUTOMATION
#define MG_BK_RELEASE 0
#else
#define MG_BK_RELEASE 1
#endif

/* ---- Identity (mg_bk_ble.c) ---- */

/* The identity address, most significant byte first (as printed). */
const uint8_t *mg_bk_bd_addr(void);
/* "MuseGadget-AIT1-XXXXXX" and the short form "AIT1-XXXXXX". */
const char *mg_bk_name(void);
const char *mg_bk_short_name(void);

/* ---- The BLE central (components/mg_linkcmds, docs/linkcmds.md) ----
 * gap gets every GAP event first (bk_ble_gap_cb_event_t, bk_ble_gap_cb_param_t *; the host's task: copy only); a
 * link the gadget made as a central (master role) stays out of the phone's link. */
void mg_bk_ble_set_central(void (*gap)(int event, void *param));
/* The gadget's own advertising: on now, and its interval (ms); ble.advertise sets the interval (20-10240). */
void mg_bk_ble_adv_state(bool *on, uint16_t *interval_ms);
void mg_bk_ble_set_adv_interval(uint16_t interval_ms);

/* ---- Link state for the UI ---- */
bool mg_bk_connected(void);
/* The link the protocol speaks on, under mg_lock: a number that changes with every new connection (a gesture's
 * button_up goes only on the link its button_down went on). */
uint32_t mg_bk_link_gen(void);
/* The protocol's clock (its ops' now_ms) latched for one mg_lock hold: mg_bk_clock_hold reads the clock once and the
 * protocol sees that reading until mg_bk_clock_release, so a check made in the hold and the protocol's own reads in it
 * see one instant. Both under mg_lock, in one hold that waits on nothing; released on every path. */
uint32_t mg_bk_clock_hold(void);
void mg_bk_clock_release(void);
/* The Muse app is subscribed and asked for status: the gadget is usable. */
bool mg_bk_ready(void);
/* The gadget holds a Link setup set (tokens + K). */
bool mg_bk_set_up(void);
/* An unpair finished without the flash it couldn't rewrite (mg_bk_setup.c): the gadget can't be set up this boot
 * (the eyes and `mg` say so; docs/storage.md has the cable recovery). */
bool mg_bk_setup_storage_fault(void);
/* A number that changes with every setup commit and every clear or unpair, never with a token refresh (any task):
 * work started for one owner checks it before it acts for the next. */
uint32_t mg_bk_setup_owner_gen(void);
/* The lock every owner change holds: a check of a saved generation and the step it admits, in one hold, so an owner
 * change that completed first always stops the step. Recursive; never held across blocking work. */
void mg_bk_setup_owner_lock(void);
void mg_bk_setup_owner_unlock(void);
/* Whose files the card holds against the set that stands (mg_bk_setup.c's owner record), for the storage component:
 * 1 another owner's, a reset's, or no one's known (a blank or torn record): format it before anyone uses it; 0 this
 * owner's; -1 the set or the record can't be read, or an unpair is under way (or whether one is can't be read):
 * nobody uses the card yet, nothing formatted (the unpair, once done, tells the storage again). Once formatted,
 * card_formatted records the set that stands as the card's owner (0, or < 0: not recorded, still due, as while an
 * unpair is under way). Any task. */
int mg_bk_setup_card_due(void);
int mg_bk_setup_card_formatted(void);

/* ---- Keys (the board's key driver calls these; mg_bk_setup.c) ----
 * A key went down: the talk key, the key the re-setup prompt names, or another. up_seq: the board's shown at the
 * key's last up evidence before the press (aitoy_key_info_t.up_seq: Link setup's showing while its prompt was on the
 * lit eyes, else 0; xplat/mg_link_setup/INTEGRATION.md section 5).
 * Returns true when the press belongs to Link setup (a pairing prompt): the caller must not use it for talk, volume
 * or menus. It confirms only a prompt on the lit eyes (mg_bk_ui_prompt_shown), and only if its key was seen up while
 * this showing was there (up_seq is the current mgls_prompt_seq()), so a key held or pressed before the prompt got
 * there never confirms it (release it and press again): on a first setup any key, on a re-setup the confirm key; the
 * talk key dismisses a re-setup's prompt as Link setup says (its key seen up since), the other key dismisses it, and
 * a press while the prompt is hidden dismisses it. */
enum { MG_BK_KEY_TALK, MG_BK_KEY_CONFIRM, MG_BK_KEY_OTHER };
bool mg_bk_setup_press(int key, uint32_t up_seq);
/* The Link setup prompt is up ("Press to pair"). */
bool mg_bk_setup_prompt(void);

/* ---- Hooks the board's components provide ---- */
/* mg_command_assistant_state from the app (mgcommands.h mg_assistant_state_*). */
void mg_bk_ui_assistant_state(uint8_t state);
/* Link/setup state changed (connected, ready, set up): redraw. */
void mg_bk_ui_link_changed(void);
/* The pairing prompt is up or over (Link setup, under mg_lock): the eyes show it over everything. Its showing
 * (mgls_prompt_seq(), under mg_lock after each change): the keys take it as the board's shown while the prompt is on
 * the lit eyes. And whether it is on them: 1, 0 not yet, -1 it was and then left them. */
void mg_bk_ui_prompt(bool on);
void mg_bk_ui_prompt_seq(uint32_t seq);
int mg_bk_ui_prompt_shown(void);
/* A Link setup event (enum mgls_event: confirmed, provisioned...). */
void mg_bk_ui_setup_event(int ev);
/* The audio path: a capture for the app started or ended (the eyes listen, the mic dot shows),
 * and the live mic or speaker level 0-100. */
void mg_bk_ui_listening(bool on);
void mg_bk_ui_level(int level);
/* The talk key (S2) went down or up at t_ms (mg_now_ms clock); the audio path runs the turn. */
void mg_bk_audio_talk(bool down, uint32_t t_ms);
/* It is still down at a hold mark (held_ms, at t_ms): past the threshold, the press becomes a turn. */
void mg_bk_audio_talk_held(uint32_t t_ms, uint32_t held_ms);
/* A reply stream started or stopped: wake the playback task. */
void mg_bk_audio_play_kick(void);
/* start_mic/stop_mic from the client (an app-started capture). */
void mg_bk_audio_capture_request(bool start);
/* The speaker level 0-100 (0 = off) the app or the keys set; the board applies it. */
void mg_bk_audio_set_volume(uint8_t volume);
/* set_mic_gain (1-100) for this connection, or 0 for the device's own. */
void mg_bk_audio_mic_gain(uint8_t gain);
/* Every assistant_state the board takes (the app's, and the audio path's own idle or done): the turn's
 * face timer (mgcommands.h, Assistant state: 120 s without one, an older client's playback end). */
void mg_bk_audio_assistant_state(uint8_t state);
/* The phone reported its device-session state (mg_session_state_t) on this link (components/mg_cmd); the
 * audio path ends a turn through the phone on no_network. And the last one the phone reported on this link and
 * its age in ms: false if none since the link came up. */
void mg_bk_audio_phone_state(uint8_t state);
bool mg_bk_phone_session_state(uint8_t *state, uint32_t *age_ms);
/* Push-to-talk switched off, told where the core changes it (set_settings, a new token proof; mg_proto_ops_t.ptt_off),
 * under mg_lock, any task: the press's turn is cut there. True: a press's capture is open or held, and the core drops
 * its output still queued (a held turn whole, with a client's capture begun inside it). */
bool mg_bk_audio_ptt_off(void);

/* A firmware update over Bluetooth, from the update service (mg_bk_smp.c), at most every second or so:
 * receiving (pct 0-100), installing (verify through the restart), restarting, or stopped (ended without an
 * install). The board shows it on the eyes. */
enum { MG_BK_UPDATE_RECEIVING = 1, MG_BK_UPDATE_INSTALLING, MG_BK_UPDATE_RESTARTING, MG_BK_UPDATE_STOPPED };
void mg_bk_ui_update(uint8_t phase, uint8_t pct);

/* ---- Speaker level, persisted (mg_bk_store.c) ---- */
uint8_t mg_bk_speaker_volume(void);
/* Applied at once; with save (and a change), stored from the mg worker's round a few seconds later (mg_bk_store_poll),
 * a burst as one store. Without save (a central on an unset gadget) the live level only: no store, a pending or later
 * one included, writes it. */
void mg_bk_set_speaker_volume(uint8_t volume, bool save);
/* The owner's settings changed since the last store: stored now (a planned restart or power-off, which can't wait for
 * the worker's round). */
void mg_bk_store_flush(void);
/* A change the keys or Muse made (voice.configure): stored, reported to the app, shown (mg_bk_board.c). */
void mg_bk_volume_changed(uint8_t volume);

/* ---- The motion component's entry points the glue calls (components/aitoy_motion, aitoy_motion.h) ---- */
void aitoy_motion_start(void);
void aitoy_leds_mic(bool on);           /* the mic dot's twin: the red LED */
void aitoy_haptics_setup_cue(void);     /* the setup confirm's tap */
bool aitoy_haptics_key(void);           /* a key stops a vibration test (true: the key is spent) */
void aitoy_power_off(uint32_t wake_s);

/* ---- The motion component's settings, persisted (mg_bk_store.c, settings record v2) ---- */
typedef struct {
	bool haptics_on;        /* the gadget's own vibration switch (its cues; the app's haptics_enabled gates the rest) */
	uint16_t power_wake_s;  /* bench builds: the RTC wake after a power-off; 0 = the build's default */
	uint16_t motion_map;    /* accelerometer axes -> board axes (aitoy_motion_core.h am_map); 0 = the default */
} mg_bk_motion_settings_t;
void mg_bk_motion_settings(mg_bk_motion_settings_t *out);
void mg_bk_set_motion_settings(const mg_bk_motion_settings_t *s);   /* writes flash only on a change */
/* The settings were read again (mg_bk_store_reload: a copy that couldn't be read at boot reads now): the motion
 * component takes the axis map again. */
void mg_bk_motion_reloaded(void);

/* ---- Console (mg_bk_console.c) ---- */
/* One line from a wired console (the UART shell); replies go to out. */
void mg_bk_console_line(const char *line, void (*out)(const char *s, void *ctx), void *ctx);
/* A line from the Nordic UART: owner false (a release build's central that hasn't passed this connection's token
 * proof, the gadget set up or not) takes only the status words, wifi? as the state alone. sdktoken <token> is the
 * wired console's only. gen: mg_bk_setup_owner_gen() when owner was read (mg_bk_console_owner_ok). */
void mg_bk_console_nus_line(const char *line, bool owner, uint32_t gen, void (*out)(const char *s, void *ctx), void *ctx);
/* Another component's words on the same line path (the Nordic UART's lines reach the UART shell's only
 * through it): tried before "@? ..."; true if taken. It answers through the logger. Up to eight, each
 * component its own, tried in the order added. */
void mg_bk_console_set_ext(bool (*line)(const char *line));
/* The line this task is handling came over the Nordic UART (a BLE central), not the UART: the words that read the
 * owner's data or act as the owner (storage, cmd) take it there only from a proven central. */
bool mg_bk_console_from_nus(void);
/* Under mg_lock, at the change a word makes: false when its line came over the Nordic UART and the gadget's owner
 * changed since the line was admitted (a Forget, unpair, revocation or re-setup), so a former owner's line changes
 * nothing after that. True on the wired consoles. */
bool mg_bk_console_owner_ok(void);

/* Every AP log line at INFO and above ("tag:text"), from any context, as the Nordic UART mirror sees
 * them (mg_bk_ble.c): one tap, for the USB console. NULL removes it. */
void mg_bk_log_set_tap(void (*tap)(const char *line, size_t n));

#ifdef __cplusplus
}
#endif
