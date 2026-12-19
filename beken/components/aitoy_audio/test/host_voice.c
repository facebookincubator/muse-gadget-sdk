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
 * The board's audio glue (aitoy_mg.c, included whole) on the real BLE core: the voice path (mg_voice.c) and the
 * protocol (mg_proto.c, with the board's ptt_off hook). A held press cut by push-to-talk (set_settings, or a new
 * challenge) goes unsent, and its end, through the real voice-end cleanup, leaves an earlier app capture still waiting
 * in front of it for the token proof: that capture goes out once the proof matches. The board's eyes, chat note and
 * key task are stand-ins below.
 *   components/aitoy_audio/test/run_host.sh (builds and runs it)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../aitoy_mg.c"
#include "mg_token_proof.h"

static int fails, checks;
#define CHECK(c, what)                                                  \
    do {                                                                \
        checks++;                                                       \
        if (!(c)) {                                                     \
            fails++;                                                    \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, what);      \
        }                                                               \
    } while (0)

/* ---- the BLE core's board side: the lock, the clock, the link ---- */
static mg_proto_t P;
static int lock_depth;
static int64_t now_us = 1000000;
void mg_lock(void) { lock_depth++; }
void mg_unlock(void) { lock_depth--; }
mg_proto_t *mg_proto_get(void) { return &P; }
bool mg_active(void) { return true; }
static bool tick;   /* each read of the clock moves it 1 ms on (time passing inside a call) */
uint32_t mg_now_ms(void)
{
    uint32_t v = (uint32_t)(now_us / 1000);
    now_us += tick ? 1000 : 0;
    return v;
}
int64_t esp_timer_get_time(void) { return now_us; }
int64_t mg_unix_ms_now(void) { return 0; }
static mg_capture_req_t s_req;
mg_capture_req_t *mg_capture_req(void) { return &s_req; }
bool mg_ble_can_hold(size_t bytes) { (void)bytes; return true; }
void mg_ble_kick(void) {}
void mg_ble_link_action(const char *why) { (void)why; }
void mg_ble_link_activity(void) {}
void mg_ble_link_turn(void) {}
void mg_capture_note(void) {}
void mg_haptic_interrupt(uint8_t reason) { (void)reason; }
void mg_play_kick(void) {}
bool mg_vibrate(uint16_t freq_hz, uint16_t ms, uint8_t volume_pct)
{
    (void)freq_hz, (void)ms, (void)volume_pct;
    return true;
}
mg_queue_t *mg_queue_get(void) { return NULL; }
bool mg_queue_submit(uint8_t codec, uint32_t start_ms, uint64_t start_unix_ms, uint8_t *data, uint32_t bytes)
{
    (void)codec, (void)start_ms, (void)start_unix_ms, (void)bytes;
    free(data);
    return false;
}

/* What reached the client: Data bytes, and the Control messages in order. */
static size_t rx_data;
static uint8_t rx_ctl[64][8];
static int rx_nctl;
static bool op_notify(void *ctx, mg_ch_t ch, const uint8_t *d, size_t n)
{
    (void)ctx;
    if (ch == MG_CH_DATA) {
        rx_data += n;
    } else if (rx_nctl < 64) {
        memset(rx_ctl[rx_nctl], 0, sizeof(rx_ctl[0]));
        memcpy(rx_ctl[rx_nctl], d, n < 8 ? n : 8);
        rx_nctl++;
    }
    return true;
}
static int rx_count(uint8_t cmd, int sub)
{
    int n = 0;
    for (int i = 0; i < rx_nctl; i++) {
        n += rx_ctl[i][0] == cmd && (sub < 0 || rx_ctl[i][1] == sub);
    }
    return n;
}
static void op_disconnect(void *ctx) { (void)ctx; }
static void op_capture(void *ctx, bool start, const mg_audio_format_t *fmt) { (void)ctx, (void)start, (void)fmt; }
/* The board's latch of the protocol's clock (mg_bk_ble.c), as the board has it. */
static bool clock_held;
static uint32_t clock_ms;
uint32_t mg_bk_clock_hold(void)
{
    clock_ms = mg_now_ms();
    clock_held = true;
    return clock_ms;
}
void mg_bk_clock_release(void) { clock_held = false; }
static uint32_t op_now(void *ctx) { (void)ctx; return clock_held ? clock_ms : mg_now_ms(); }
static const uint8_t K[MG_TOKEN_PROOF_KEY_LEN] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                                                   17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};
static const uint8_t DN[MG_TOKEN_PROOF_NONCE_LEN] = {0xd0, 0xd1, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
                                                      0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf};
static const uint8_t CN[MG_TOKEN_PROOF_NONCE_LEN] = {0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
                                                      0xc8, 0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf};
static bool op_proof_key(void *ctx, uint8_t k[MG_TOKEN_PROOF_KEY_LEN])
{
    (void)ctx;
    memcpy(k, K, sizeof(K));
    return true;
}
static void op_proof_clear(void *ctx) { (void)ctx; }
static bool op_random(void *ctx, uint8_t *out, size_t n)
{
    (void)ctx;
    for (size_t i = 0; i < n; i++) {
        out[i] = DN[i % sizeof(DN)];
    }
    return true;
}
static void *op_capq_alloc(void *ctx, size_t want, size_t *got)
{
    (void)ctx;
    void *b = malloc(want);
    *got = b ? want : 0;
    return b;
}
static void op_capq_free(void *ctx, void *b)
{
    (void)ctx;
    free(b);
}
static bool op_ptt_off(void *ctx)
{
    (void)ctx;
    return mg_bk_audio_ptt_off();
}

/* ---- the rest the glue calls ---- */
bool mg_chat_ready(void) { return false; }
bool mg_chat_note_begin(void) { return true; }
bool mg_chat_note_audio(const int16_t *pcm, size_t n) { (void)pcm, (void)n; return true; }
void mg_chat_note_end(bool keep) { (void)keep; }
bool mg_bk_set_up(void) { return true; }
bool mg_bk_connected(void) { return true; }
static uint32_t links;   /* the board's link number: one more at every connect below */
uint32_t mg_bk_link_gen(void) { return links; }
bool mg_bk_phone_session_state(uint8_t *state, uint32_t *age_ms) { (void)state, (void)age_ms; return false; }
void mg_bk_ui_listening(bool on) { (void)on; }
void mg_bk_ui_level(int level) { (void)level; }
void mg_bk_ui_assistant_state(uint8_t state) { (void)state; }
uint8_t mg_bk_speaker_volume(void) { return 60; }
uint64_t aitoy_audio_now_us(void) { return (uint64_t)now_us; }
void aitoy_audio_set_volume(uint8_t volume) { (void)volume; }
bool aitoy_restart_hold(void) { return true; }
void aitoy_restart_release(void) {}
void aitoy_voice_kick(void) {}
void aitoy_voice_talk_key(bool down, uint64_t at_us) { (void)down, (void)at_us; }
void aitoy_voice_talk_held(uint64_t at_us) { (void)at_us; }
aitoy_voice_state_t aitoy_voice_state(void) { return AITOY_VOICE_IDLE; }
int aitoy_voice_start(const aitoy_voice_ops_t *ops, const aitoy_voice_ui_t *ui) { (void)ops, (void)ui; return 0; }
bool aitoy_ui_wait_mic_dot(uint32_t ms) { (void)ms; return true; }
void aitoy_ui_set_mic(bool on) { (void)on; }
bool aitoy_ui_screen_is_on(void) { return true; }
void aitoy_ui_screen(bool on) { (void)on; }
void aitoy_ui_caption(const char *text, uint32_t ms) { (void)text, (void)ms; }
int aitoy_player_start(void) { return 0; }
int aitoy_audio_path_start(void) { return 0; }
void aitoy_audio_set_mic_level(uint8_t level) { (void)level; }
void aitoy_player_kick(void) {}

/* ---- the client ---- */
static void write_ctl(const uint8_t *m, size_t n)
{
    mg_proto_write(&P, MG_CH_CONTROL, m, n);
}
static void challenge(void)
{
    uint8_t m[2 + MG_TOKEN_PROOF_NONCE_LEN] = {mg_command_token_proof, mg_token_proof_challenge};
    memcpy(m + 2, CN, sizeof(CN));
    write_ctl(m, sizeof(m));
}
static void confirm_as(bool good)
{
    uint8_t m[2 + MG_TOKEN_PROOF_MAC_LEN] = {mg_command_token_proof, mg_token_proof_confirm};
    CHECK(mg_token_proof_mac(K, false, CN, DN, m + 2), "the client's proof");
    m[2] ^= good ? 0 : 1;
    write_ctl(m, sizeof(m));
}
static void confirm(void)
{
    confirm_as(true);
}

/* A set-up gadget, the app connected and subscribed, push-to-talk on, its token proof not yet matched. */
static mg_play_t PL;   /* the player a reply plays on */

static void setup_ptt(bool ptt)
{
    static mg_proto_config_t cfg = {.output_proof = true, .play = &PL};
    static bool played;
    if (!played) {
        mg_play_init(&PL, 4096);
        played = true;
    }
    static const mg_proto_ops_t ops = {
        .notify = op_notify, .disconnect = op_disconnect, .capture = op_capture, .now_ms = op_now,
        .random = op_random, .proof_key = op_proof_key, .proof_clear = op_proof_clear, .ptt_off = op_ptt_off,
        .capq_alloc = op_capq_alloc, .capq_free = op_capq_free,
    };
    mg_settings_t set;
    mg_settings_defaults(&set);
    mg_proto_init(&P, &cfg, &ops, &set);
    mg_proto_connect(&P);
    links++;
    mg_proto_set_mtu(&P, 247);
    mg_proto_subscribe(&P, MG_CH_CONTROL, true);
    mg_proto_subscribe(&P, MG_CH_DATA, true);
    static const uint8_t ptt_on[] = {mg_command_set_settings, mg_setting_parameter_push_to_talk_enabled, 1};
    if (ptt) {
        write_ctl(ptt_on, sizeof(ptt_on));
    }
    rx_data = 0, rx_nctl = 0;
}
static void setup(void)
{
    setup_ptt(true);
}

static void frames(int n)
{
    int16_t pcm[160];
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < 160; k++) {
            pcm[k] = (int16_t)((i * 160 + k) * 37);
        }
        CHECK(audio(pcm, 160), "a frame handed over");
        now_us += 10000;
    }
}

/* An app capture ended while the proof is still to match: its audio and stop_mic wait. Then a press, held for the
 * client (its button_down and audio inside the held turn), cut: by set_settings push-to-talk off, or by a new
 * challenge. The press's release and its end (the real voice-end cleanup) send nothing of it and leave the app's
 * capture waiting; the proof matches within that capture's bound, and it goes out, its stop_mic after it, nothing of
 * the press. */
static void test_cut_keeps_earlier(int how)
{
    const char *const what = how ? "cut by a challenge" : "cut by set_settings";
    setup();
    s_req.requested = true;
    mg_codec_format(mg_data_type_audio_sbc, &s_req.fmt);
    CHECK(begin(AITOY_ROUTE_BLE, true), "the app's capture begins");
    frames(5);
    CHECK(end(true), "the app's capture ends, kept");
    uint32_t earlier = mg_proto_capture_held(&P);
    CHECK(earlier > 0 && rx_data == 0 && mg_proto_capture_pending(&P), "it waits for the proof");

    CHECK(route(false) == AITOY_ROUTE_HELD, "a press: held for the client");
    CHECK(mg_voice_held_begin() && gesture(true) && begin(AITOY_ROUTE_HELD, false), "its held turn, its down");
    frames(5);
    CHECK(mg_proto_held_turn(&P) && mg_proto_capture_held(&P) > earlier, "held behind the app's capture");
    if (how) {
        challenge();
    } else {
        static const uint8_t off[] = {mg_command_set_settings, mg_setting_parameter_push_to_talk_enabled, 0};
        write_ctl(off, sizeof(off));
    }
    CHECK(!mg_proto_held_turn(&P) && mg_proto_capture_held(&P) == earlier, what);
    CHECK(!gesture(false), "its release: nothing");
    CHECK(!end(true), "its end: not kept");
    CHECK(mg_proto_capture_pending(&P) && mg_proto_capture_held(&P) == earlier && P.capq.proof_discards == 0,
          "the app's capture still waits, whole");

    now_us += 1000000;   /* within the app capture's 3 s */
    if (!how) {
        challenge();
    }
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(rx_data == earlier && rx_count(mg_command_stop_mic, -1) == 1 && rx_count(mg_command_gesture, -1) == 0,
          "the proof matched: the app's capture goes out, its stop_mic after it; nothing of the press");
    mg_proto_disconnect(&P);
}

/* The core drops a held press's turn without push-to-talk's cut: a failed proof (push-to-talk off, so the challenge
 * cuts nothing), or an earlier capture's staleness bound expiring while the press is held. Its button_down went with
 * the turn, so its release sends nothing: once a later proof matches, nothing of the press reaches the client, no lone
 * button_up. */
static void test_held_dropped(int how)
{
    const char *const what = how ? "the staleness bound dropped it" : "a failed proof dropped it";
    setup_ptt(how);
    if (how) {
        s_req.requested = true;
        mg_codec_format(mg_data_type_audio_sbc, &s_req.fmt);
        CHECK(begin(AITOY_ROUTE_BLE, true), "an app capture");
        frames(3);
        CHECK(end(true), "ended, waiting for the proof (its bound armed)");
    }
    CHECK(route(false) == AITOY_ROUTE_HELD, "a press: held for the client");
    CHECK(mg_voice_held_begin() && gesture(true) && begin(AITOY_ROUTE_HELD, false), "its held turn, its down");
    frames(3);
    CHECK(mg_proto_held_turn(&P), "held");
    if (how) {
        now_us += 3000000;   /* past the app capture's bound */
        mg_proto_capture_pump(&P);
    } else {
        challenge();
        confirm_as(false);
    }
    CHECK(!mg_proto_held_turn(&P) && !mg_proto_live(&P), what);
    CHECK(!gesture(false), "its release: nothing");
    end(true);
    challenge();
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(rx_count(mg_command_gesture, -1) == 0 && rx_data == 0,
          "a later proof: nothing of the press, no lone button_up");
    mg_proto_disconnect(&P);
}

/* An app capture waiting for the proof (its audio and stop_mic held, its staleness bound armed). */
static uint32_t earlier_capture(void)
{
    s_req.requested = true;
    mg_codec_format(mg_data_type_audio_sbc, &s_req.fmt);
    CHECK(begin(AITOY_ROUTE_BLE, true), "the app's capture begins");
    frames(5);
    CHECK(end(true), "the app's capture ends, kept");
    CHECK(mg_proto_capture_pending(&P) && P.capq.stale_armed && rx_data == 0, "it waits for the proof");
    return mg_proto_capture_held(&P);
}

static void set_ptt(bool on)
{
    const uint8_t m[] = {mg_command_set_settings, mg_setting_parameter_push_to_talk_enabled, on};
    write_ctl(m, sizeof(m));
}

/* A press cut before its capture opens (between held_begin and begin, as the push-to-talk core calls them): its
 * admission refuses it, so no capture opens, and its end discards nothing. The cut by set_settings, by a challenge,
 * and before held_begin (its held turn made after the cut, retired empty with the bound in front kept); each with an
 * app capture waiting in front, which goes out whole once the proof matches, nothing of the press. */
static void test_cut_before_begin(int how)
{
    static const char *const what[] = {"set_settings between the down and begin",
                                       "a challenge between the down and begin",
                                       "set_settings off and on before held_begin"};
    setup();
    uint32_t earlier = earlier_capture();
    uint32_t bound = P.capq.stale_at;
    CHECK(route(false) == AITOY_ROUTE_HELD, "a press: held for the client");
    if (how == 2) {
        set_ptt(false);
        set_ptt(true);
    }
    CHECK(mg_voice_held_begin(), "its held turn");
    bool down = gesture(true);
    CHECK(down == (how != 2), "its down: inside the held turn, unless already cut");
    if (how == 0) {
        set_ptt(false);
    } else if (how == 1) {
        challenge();
    }
    CHECK(!begin(AITOY_ROUTE_HELD, false), what[how]);
    CHECK(!mg_proto_live(&P) && !mg_proto_held_turn(&P), "refused: no capture opened, no turn left");
    CHECK(!gesture(false), "its release: nothing");
    CHECK(!end(false), "its end: nothing kept");
    CHECK(mg_proto_capture_held(&P) == earlier && P.capq.proof_discards == 0 && P.capq.stale_armed &&
              P.capq.stale_at == bound,
          "the app's capture still waits, whole, its bound unchanged");
    now_us += 1000000;
    if (how != 1) {
        challenge();
    }
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(rx_data == earlier && rx_count(mg_command_stop_mic, -1) == 1 && rx_count(mg_command_gesture, -1) == 0,
          "the proof matched: the app's capture goes out, nothing of the press");
    mg_proto_disconnect(&P);
}

/* A failed proof between the press's down and its begin (push-to-talk off, so nothing is cut): the held turn its down
 * went into is gone unreleased, so the admission refuses the press: no capture opens, and no lone release goes, then
 * or after a later proof. */
static void test_failed_proof_before_begin(void)
{
    setup_ptt(false);
    CHECK(route(false) == AITOY_ROUTE_HELD, "a press: held for the client");
    CHECK(mg_voice_held_begin() && gesture(true), "its held turn, its down");
    challenge();
    confirm_as(false);
    CHECK(!mg_proto_held_turn(&P), "the failed proof dropped the turn");
    CHECK(!begin(AITOY_ROUTE_HELD, false) && !mg_proto_live(&P), "refused: no capture opened");
    CHECK(!gesture(false), "its release: nothing");
    end(false);
    challenge();
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(rx_count(mg_command_gesture, -1) == 0 && rx_data == 0, "a later proof: nothing of the press");
    mg_proto_disconnect(&P);
}

/* A held press released (proven and ready: its button_down out), then a failed re-proof closes it: its down went, so
 * its release goes too, at once, to the same phone (gestures don't wait for the proof). */
static void test_released_then_closed(void)
{
    setup_ptt(false);
    challenge();      /* the app proving itself: push-to-talk waits for the proof */
    CHECK(route(false) == AITOY_ROUTE_HELD, "a press: held for the client");
    CHECK(mg_voice_held_begin() && gesture(true) && begin(AITOY_ROUTE_HELD, false), "its held turn, its down");
    frames(3);
    set_ptt(true);    /* on once the proof matches */
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(!mg_proto_held_turn(&P) && P.capq.ht_live == 1 &&
              rx_count(mg_command_gesture, mg_gesture_button_down) == 1,
          "released: its button_down out");
    challenge();
    confirm_as(false);
    CHECK(!mg_proto_live(&P), "a failed re-proof closed it");
    CHECK(gesture(false) && rx_count(mg_command_gesture, mg_gesture_button_up) == 1,
          "its release: it goes (its down went), at once");
    end(false);
    challenge();
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(rx_count(mg_command_gesture, mg_gesture_button_up) == 1, "and only once");
    mg_proto_disconnect(&P);
}

/* The held turn expires inside the press's own down: an earlier app capture's staleness bound comes due as the down
 * is queued, and the pump that queuing runs drops everything, the turn and the down with it. The press is then refused
 * at its admission (no capture opens) and its release goes nowhere: no lone button_up, then or after a proof. */
static void test_expiry_inside_down(void)
{
    setup();
    (void)earlier_capture();
    CHECK(route(false) == AITOY_ROUTE_HELD && mg_voice_held_begin(), "a press: its held turn");
    now_us += 3100000;   /* the app capture's bound is past: the next pump drops it all */
    CHECK(gesture(true), "its down, taken");
    CHECK(!mg_proto_held_turn(&P) && !mg_proto_capture_pending(&P) && P.capq.proof_stale == 1,
          "the down's own pump expired the turn, the down with it");
    CHECK(!begin(AITOY_ROUTE_HELD, false) && !mg_proto_live(&P), "refused: no capture opened");
    CHECK(!gesture(false), "its release: nothing");
    end(false);
    challenge();
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(rx_count(mg_command_gesture, -1) == 0 && rx_data == 0, "a later proof: nothing of the press");
    mg_proto_disconnect(&P);
}

/* A held press released on one connection (its button_down out there), then that link goes and a new one comes,
 * subscribed and proven: the release goes nowhere, since the new phone never got the down. */
static void test_new_link(void)
{
    setup_ptt(false);
    challenge();
    CHECK(route(false) == AITOY_ROUTE_HELD, "a press: held for the client");
    CHECK(mg_voice_held_begin() && gesture(true) && begin(AITOY_ROUTE_HELD, false), "its held turn, its down");
    frames(3);
    set_ptt(true);
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(P.capq.ht_live == 1 && rx_count(mg_command_gesture, mg_gesture_button_down) == 1, "released: its down out");
    mg_proto_disconnect(&P);
    mg_proto_connect(&P);
    links++;
    mg_proto_set_mtu(&P, 247);
    mg_proto_subscribe(&P, MG_CH_CONTROL, true);
    mg_proto_subscribe(&P, MG_CH_DATA, true);
    challenge();
    confirm();
    set_ptt(true);
    rx_data = 0, rx_nctl = 0;
    CHECK(!gesture(false) && rx_count(mg_command_gesture, -1) == 0, "its release: not on the new link");
    end(false);
    mg_proto_disconnect(&P);
}

static void new_link(void)
{
    mg_proto_disconnect(&P);
    mg_proto_connect(&P);
    links++;
    mg_proto_set_mtu(&P, 247);
    mg_proto_subscribe(&P, MG_CH_CONTROL, true);
    mg_proto_subscribe(&P, MG_CH_DATA, true);
    challenge();
    confirm();
    set_ptt(true);
    rx_data = 0, rx_nctl = 0;
}

/* A press whose down went on one link (its held turn released there), then that link goes and a new phone connects,
 * subscribes and proves before the press's capture opens (between its down and begin), or after it opened: the
 * press belongs to its first link, so it opens nothing on the new one, hands it no frame, and its end sends nothing
 * there (no audio, no stop_mic, no gesture). */
static void test_new_link_mid_press(bool opened)
{
    setup_ptt(false);
    challenge();
    CHECK(route(false) == AITOY_ROUTE_HELD, "a press: held for the client");
    CHECK(mg_voice_held_begin() && gesture(true), "its held turn, its down");
    if (opened) {
        CHECK(begin(AITOY_ROUTE_HELD, false), "its capture opens");
        frames(3);
    }
    set_ptt(true);
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(P.capq.ht_live == 1 && rx_count(mg_command_gesture, mg_gesture_button_down) == 1, "released: its down out");
    new_link();
    if (!opened) {
        CHECK(!begin(AITOY_ROUTE_HELD, false) && !mg_proto_live(&P), "a new link before begin: no capture opens");
    } else {
        int16_t pcm[160] = {0};
        CHECK(!audio(pcm, 160), "a new link: no frame handed over");
    }
    CHECK(!gesture(false), "its release: not on the new link");
    CHECK(!end(true), "its end: nothing kept");
    mg_proto_capture_pump(&P);
    CHECK(rx_data == 0 && rx_count(mg_command_stop_mic, -1) == 0 && rx_count(mg_command_gesture, -1) == 0 &&
              !mg_proto_capture_pending(&P),
          "nothing of the press reaches the new phone");
    mg_proto_disconnect(&P);
}

/* Twelve controls waiting (the queue full) as a held press's down comes, with an earlier capture's staleness bound due:
 * the core pumps before it queues the down, that pump expires the turn, and the down then goes live (queued after
 * the reset). The press counts its down live: its capture opens, its release goes, and once the proof matches the
 * client gets both, no lone button_down. */
static void test_full_queue_down(void)
{
    setup();
    (void)earlier_capture();
    CHECK(route(false) == AITOY_ROUTE_HELD && mg_voice_held_begin(), "a press: its held turn");
    while (P.capq.nctl < MG_CAPQ_CTL_MAX) {
        if (!mg_proto_gesture(&P, mg_gesture_button_up)) {   /* fillers: held, they go with the turn */
            break;
        }
    }
    CHECK(P.capq.nctl == MG_CAPQ_CTL_MAX, "twelve controls waiting");
    now_us += 3100000;   /* the earlier capture's bound is past */
    CHECK(gesture(true), "its down, taken");
    CHECK(!mg_proto_held_turn(&P) && P.capq.nctl == 1 && P.capq.proof_stale == 1,
          "the pump before it expired the turn; the down waits live");
    CHECK(begin(AITOY_ROUTE_HELD, false), "the press: admitted, its down live");
    frames(3);
    CHECK(gesture(false), "its release goes");
    CHECK(end(true), "kept");
    challenge();
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(rx_count(mg_command_gesture, mg_gesture_button_down) == 1 &&
              rx_count(mg_command_gesture, mg_gesture_button_up) == 1 && rx_count(mg_command_gesture, -1) == 2,
          "the proof matched: the client gets the down and the up, nothing else of the held turn");
    mg_proto_disconnect(&P);
}

/* The bound comes due right at the press's down with twelve controls waiting: a second press joining a held turn whose
 * end passed, the client proven, push-to-talk off; time passes inside the call (every clock read 1 ms on). The
 * protocol's clock is latched for the down's check and call, so both see one instant: with the bound one past it,
 * nothing expires and the down, behind twelve held controls, isn't taken (no button_down, no button_up); with the bound
 * at it, the turn expires before the down is queued, the down goes out at once and its button_up follows. Either way a
 * pair, and the latch is released after the call. */
static void test_full_queue_down_latched(bool at)
{
    setup_ptt(false);
    challenge();
    confirm();
    CHECK(route(false) == AITOY_ROUTE_HELD && mg_voice_held_begin(), "a press: held (push-to-talk off)");
    CHECK(gesture(true) && begin(AITOY_ROUTE_HELD, false), "its down, its capture");
    CHECK(gesture(false) && end(true) && mg_proto_held_turn(&P) && P.capq.stale_armed, "its end: held, bounded");
    CHECK(route(false) == AITOY_ROUTE_HELD && !mg_voice_held_begin(), "a second press joins the held turn");
    while (P.capq.nctl < MG_CAPQ_CTL_MAX) {
        if (!mg_proto_gesture(&P, mg_gesture_button_up)) {   /* fillers: held, they go with the turn */
            break;
        }
    }
    CHECK(P.capq.nctl == MG_CAPQ_CTL_MAX, "twelve controls waiting");
    /* the down's clock reading: at the bound, or 1 ms before it */
    now_us = (int64_t)(P.capq.stale_at - (at ? 0 : 1)) * 1000;
    rx_data = 0, rx_nctl = 0;
    tick = true;
    bool down = gesture(true);
    tick = false;
    CHECK(!clock_held, "the latch released after the call");
    CHECK(op_now(NULL) == mg_now_ms(), "the protocol's clock follows the clock again");
    if (at) {
        CHECK(down && !mg_proto_held_turn(&P) && rx_count(mg_command_gesture, mg_gesture_button_down) == 1,
              "the bound at the latched instant: the turn expired first, the down went out");
    } else {
        CHECK(!down && mg_proto_held_turn(&P) && rx_count(mg_command_gesture, -1) == 0,
              "the bound 1 ms after it: nothing expired, the down not taken");
    }
    begin(AITOY_ROUTE_HELD, false);
    gesture(false);
    end(false);
    CHECK(rx_count(mg_command_gesture, mg_gesture_button_down) == rx_count(mg_command_gesture, mg_gesture_button_up),
          "the press's gestures: a pair (no lone button_down)");
    mg_proto_disconnect(&P);
}

/* A press whose down went on one link (released there), then a new phone connected, subscribed and proven starts a
 * reply, and the press's claim comes (the push-to-talk core claims between the down and begin): the stale press claims
 * nothing, so the new phone's reply plays on and no stop_streaming goes to it; its end's release of the claim leaves
 * the new phone alone too. A press cut on its own link (push-to-talk off) claims nothing either, but its release goes
 * (the touch-down's barge pause ends). */
static void test_claim_stale(void)
{
    static const uint8_t start[] = {mg_command_stream_audio, mg_stream_audio_start_streaming, 3, 1, 1, 2,
                                    0x80, 0x3e, 0, 0, 4, 1};
    setup_ptt(false);
    challenge();
    CHECK(route(false) == AITOY_ROUTE_HELD && mg_voice_held_begin() && gesture(true),
          "a press: its held turn, its down");
    set_ptt(true);
    confirm();
    mg_proto_capture_pump(&P);
    CHECK(P.capq.ht_live == 1 && rx_count(mg_command_gesture, mg_gesture_button_down) == 1, "released: its down out");
    new_link();
    write_ctl(start, sizeof(start));
    CHECK(mg_play_active(&PL), "the new phone's reply plays");
    rx_nctl = 0;
    claim_turn(true);
    CHECK(mg_play_active(&PL) && !P.turn && rx_count(mg_command_stream_audio, mg_stream_audio_stop_streaming) == 0,
          "the stale press's claim: refused, the reply plays on, no stop_streaming");
    CHECK(!begin(AITOY_ROUTE_HELD, false) && !gesture(false), "refused at begin, no release");
    end(false);
    claim_turn(false);
    CHECK(mg_play_active(&PL) && rx_count(mg_command_stream_audio, -1) == 0, "its release of the claim: nothing there");
    /* a press cut on its own link */
    CHECK(route(false) == AITOY_ROUTE_BLE, "a press on the new link");
    mg_voice_barge_pause(true);   /* the touch-down's pause */
    set_ptt(false);
    rx_nctl = 0;
    claim_turn(true);
    CHECK(mg_play_active(&PL) && !P.turn && rx_count(mg_command_stream_audio, mg_stream_audio_stop_streaming) == 0,
          "cut before its claim: refused, the reply plays on");
    CHECK(!begin(AITOY_ROUTE_BLE, false), "refused at begin");
    end(false);
    claim_turn(false);
    CHECK(!P.barge_paused, "its release goes (same link): the touch-down's pause ends");
    mg_play_stop(&PL, false);
    mg_proto_disconnect(&P);
}

/* A press that claimed the speaker on its own link, then a reconnect, a new phone starting a reply (held by the claim),
 * then the press's end: its claim went, so its release goes on the new link too. The claim ends, the new phone's reply
 * plays, and the release sends nothing to the new phone. */
static void test_claim_released_after_new_link(void)
{
    static const uint8_t start[] = {mg_command_stream_audio, mg_stream_audio_start_streaming, 3, 1, 1, 2,
                                    0x80, 0x3e, 0, 0, 4, 1};
    setup();
    challenge();
    confirm();
    set_ptt(true);
    CHECK(route(false) == AITOY_ROUTE_BLE && gesture(true), "a press on link 1: its down");
    claim_turn(true);
    CHECK(P.turn && begin(AITOY_ROUTE_BLE, false), "its claim on the speaker; its capture");
    frames(2);
    new_link();
    write_ctl(start, sizeof(start));
    CHECK(mg_play_active(&PL) && mg_proto_play_held(&P), "the new phone's reply: held by the claim");
    rx_data = 0, rx_nctl = 0;
    CHECK(!gesture(false) && !end(true), "its release and end: nothing on the new link");
    claim_turn(false);
    CHECK(!P.turn && !mg_proto_play_held(&P) && mg_play_active(&PL), "its claim released: the new phone's reply plays");
    CHECK(rx_nctl == 0 && rx_data == 0, "the release sent nothing to the new phone");
    mg_play_stop(&PL, false);
    mg_proto_disconnect(&P);
}

int main(void)
{
    test_cut_keeps_earlier(0);
    test_cut_keeps_earlier(1);
    test_held_dropped(0);
    test_held_dropped(1);
    test_cut_before_begin(0);
    test_cut_before_begin(1);
    test_cut_before_begin(2);
    test_failed_proof_before_begin();
    test_released_then_closed();
    test_expiry_inside_down();
    test_new_link();
    test_new_link_mid_press(false);
    test_new_link_mid_press(true);
    test_full_queue_down();
    test_full_queue_down_latched(false);
    test_full_queue_down_latched(true);
    test_claim_stale();
    test_claim_released_after_new_link();
    if (fails) {
        printf("FAIL the board's audio on the BLE core: %d of %d checks\n", fails, checks);
        return 1;
    }
    printf("PASS the board's audio on the BLE core: %d checks\n", checks);
    return 0;
}
