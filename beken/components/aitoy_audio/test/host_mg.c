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
 * The board's audio glue (aitoy_mg.c, included whole) against push-to-talk: the press's own origin before its first
 * check (not the last capture's), the switch to off told in the protocol lock's hold, and the end's outcome as it
 * went (kept or not). The BLE core, the voice path, the eyes and the chat note are stand-ins below.
 *   components/aitoy_audio/test/run_host.sh (builds and runs it)
 */
#include <stdio.h>
#include <string.h>

#include "../aitoy_mg.c"

static int fails, checks;
#define CHECK(c, what)                                                  \
    do {                                                                \
        checks++;                                                       \
        if (!(c)) {                                                     \
            fails++;                                                    \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, what);      \
        }                                                               \
    } while (0)

/* ---- the BLE core: the protocol lock and what the glue reads under it ---- */
static mg_proto_t P;
static int lock_depth;
void mg_lock(void) { lock_depth++; }
void mg_unlock(void) { lock_depth--; }
mg_proto_t *mg_proto_get(void) { return &P; }
bool mg_proto_ptt_enabled(const mg_proto_t *p) { return p->ptt_enabled; }
bool mg_proto_held_turn(const mg_proto_t *p) { return p->held_turn; }
bool mg_proto_live(const mg_proto_t *p) { return p->live; }
static int turns_retired;
bool mg_proto_turn_drop(mg_proto_t *p, bool nothing_heard)
{
    (void)nothing_heard;
    bool had = p->capq.gate;
    p->capq.gate = false;
    return had;
}
size_t mg_proto_held_turn_take(mg_proto_t *p, uint8_t *out, size_t cap)
{
    (void)out, (void)cap;
    turns_retired += p->held_turn;
    p->held_turn = false;
    p->capq.stale_armed = false;   /* as the core's take does */
    return 0;
}
bool mg_proto_capture_pending(const mg_proto_t *p) { (void)p; return true; }
bool mg_proto_held_turn_queueable(const mg_proto_t *p) { (void)p; return false; }
static int levels_cleared;
void mg_proto_capture_level(mg_proto_t *p, const mg_capture_level_t *lv)
{
    (void)p;
    levels_cleared += lv->ms == 0;
}
bool mg_active(void) { return true; }
uint32_t mg_now_ms(void) { return 1000; }

/* ---- the voice path: the route a press gets, the capture's state and what was handed over ---- */
static mg_route_t v_route = MG_ROUTE_BLE;
static bool v_capturing, v_queued;
static int v_frames, v_ends, v_kept;
static int v_end_depth;
static void (*v_route_hook)(void);   /* runs while the route samples the protocol (the worker in between) */
mg_route_t mg_voice_route(bool wifi_ready)
{
    (void)wifi_ready;
    if (v_route_hook) {
        v_route_hook();
    }
    return v_route;
}
static int v_downs, v_ups, v_up_depth;
bool mg_voice_gesture(bool down)
{
    if (down) {
        v_downs++;
    } else {
        v_ups++;
        v_up_depth = lock_depth;
    }
    return true;
}
bool mg_voice_held_begin(void) { return true; }
bool mg_voice_turn_queued(void) { return v_queued; }
bool mg_voice_hold(void) { return true; }
static bool v_end_kept_arg;   /* what the glue last asked mg_voice_end for */
bool mg_voice_begin(mg_route_t route, bool from_client)
{
    (void)route, (void)from_client;
    v_capturing = true;
    P.live = true;
    return true;
}
bool mg_voice_audio(const int16_t *pcm, size_t frames) { (void)pcm, (void)frames; v_frames++; return true; }
void mg_voice_end(bool keep)
{
    v_ends++;
    v_kept += keep;
    v_end_kept_arg = keep;
    v_end_depth = lock_depth;
    v_capturing = false;
    P.live = false;
}
bool mg_voice_capture_requested(void) { return false; }
bool mg_voice_capturing(void) { return v_capturing; }
void mg_voice_claim_turn(bool on) { (void)on; }
void mg_voice_barge_pause(bool on) { (void)on; }
bool mg_voice_audible(void) { return false; }

/* ---- the rest the glue calls ---- */
bool mg_chat_ready(void) { return false; }
bool mg_chat_note_begin(void) { return true; }
bool mg_chat_note_audio(const int16_t *pcm, size_t n) { (void)pcm, (void)n; return true; }
void mg_chat_note_end(bool keep) { (void)keep; }
bool mg_bk_set_up(void) { return true; }
bool mg_bk_connected(void) { return true; }
uint32_t mg_bk_link_gen(void) { return 1; }
uint32_t mg_bk_clock_hold(void) { return 1000; }
void mg_bk_clock_release(void) {}
bool mg_bk_phone_session_state(uint8_t *state, uint32_t *age_ms) { (void)state, (void)age_ms; return false; }
void mg_bk_ui_listening(bool on) { (void)on; }
void mg_bk_ui_level(int level) { (void)level; }
static int face_done, face_idle;
void mg_bk_ui_assistant_state(uint8_t state)
{
    face_done += state == mg_assistant_state_done;
    face_idle += state == mg_assistant_state_idle;
}
uint8_t mg_bk_speaker_volume(void) { return 60; }
uint64_t aitoy_audio_now_us(void) { return 5000000; }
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

/* A press of the phone's (BLE, push-to-talk as given): route, as the voice task's core calls it at touch-down. */
static void press(bool ptt)
{
    P.ptt_enabled = ptt;
    P.held_turn = false;
    v_queued = false;
    CHECK(route(false) == AITOY_ROUTE_BLE, "a press to the phone");
}

/* A press after a client's capture is checked as itself: with push-to-talk off it opens nothing (the last capture's
 * exemption is gone). */
static void test_press_origin(void)
{
    /* the app's start_mic: a client's capture, not push-to-talk's */
    P.ptt_enabled = false;
    CHECK(begin(AITOY_ROUTE_BLE, true) && talk_on(), "a client's capture: not push-to-talk's");
    end(true);
    CHECK(v_kept == 1 && v_end_depth == 1, "its end kept (outside the talk hold; the glue's own end takes the lock)");
    press(false);
    CHECK(!talk_on(), "the next press with push-to-talk off: off before it opens");
}

/* Push-to-talk switched off, told where the core changes it: the press cut, even if it comes back on, and the core
 * told to drop the press's output still queued (a press's capture open, or a turn still held for the client, a
 * client's capture begun inside it going with it; a client's capture on its own never); a new press starts uncut. */
static void test_cut(void)
{
    press(true);
    CHECK(begin(AITOY_ROUTE_BLE, false) && talk_on(), "on");
    CHECK(mg_bk_audio_ptt_off(), "switched off during a press's capture: its output still queued dropped");
    P.ptt_enabled = true;   /* and on again before the next frame */
    int16_t f[160] = {0};
    int frames = v_frames;
    CHECK(!audio(f, 160) && v_frames == frames, "cut: no frame handed over");
    int kept = v_kept;
    CHECK(!end(true) && v_kept == kept && v_end_depth >= 1, "its end: not kept, in the hold, and said so");
    press(true);
    CHECK(talk_on(), "a new press: not cut");
    end(false);
    CHECK(begin(AITOY_ROUTE_BLE, true) && !mg_bk_audio_ptt_off(), "a client's capture: nothing of it dropped");
    end(true);
    s_phone_press = false;   /* the press's turn over (ui_turn) */
    P.held_turn = true;      /* ...but still held for the client */
    CHECK(mg_bk_audio_ptt_off(), "a turn still held for the client: dropped");
    P.held_turn = false;
}

/* A button_down and its button_up go as a pair, in the order the push-to-talk core calls them (route, held_begin,
 * gesture(true), begin; the release; end), each decided in the hold that hands it over. */
static void test_gesture_pairs(void)
{
    int downs = v_downs, ups = v_ups;
    /* a held press cut: its down went inside the held turn and was dropped with it, so its release goes nowhere */
    press(true);
    P.held_turn = true;   /* held_begin */
    CHECK(gesture(true) && v_downs == downs + 1, "a held press: its down, inside the held turn");
    CHECK(begin(AITOY_ROUTE_HELD, false) && mg_bk_audio_ptt_off(), "cut: its held turn dropped");
    P.held_turn = P.live = false;   /* the core took it */
    CHECK(!gesture(false) && v_ups == ups, "its release: nothing to the client");
    int cleared = levels_cleared;
    CHECK(!end(true) && v_end_kept_arg && levels_cleared == cleared + 1,
          "its end: not kept; the voice path retired by its kept path (nothing left to discard), its level cleared");
    /* then an app capture: a key during it is only a gesture, its own pair (the earlier press's drop is over) */
    CHECK(begin(AITOY_ROUTE_BLE, true), "the app's capture");
    CHECK(gesture(true) && gesture(false) && v_downs == downs + 2 && v_ups == ups + 1,
          "a key during it: its down and its release both go");
    end(true);
    /* the cut lands between the press's held turn and its down: the down never goes, nor its release */
    press(true);
    P.held_turn = true;   /* held_begin, the lock let go */
    CHECK(mg_bk_audio_ptt_off(), "cut before the down: the held turn dropped");
    P.held_turn = false;
    CHECK(!gesture(true) && v_downs == downs + 2, "the press's down: not queued");
    CHECK(!gesture(false) && v_ups == ups + 1, "nor its release");
    end(false);
    /* a live press cut: its down went (no held turn took it), so its release goes, in the hold */
    press(true);
    CHECK(gesture(true) && begin(AITOY_ROUTE_BLE, false) && mg_bk_audio_ptt_off(), "a live press cut");
    CHECK(gesture(false) && v_ups == ups + 2 && v_up_depth == 1, "its release goes (in the hold that decides)");
    end(true);
    /* a new press after all that: both halves */
    press(true);
    CHECK(gesture(true) && gesture(false) && v_downs == downs + 4 && v_ups == ups + 3, "a new press: both go");
    end(false);
    /* an app capture begun while a press's turn is still held: a key's down queued inside it, then the cut drops the
     * turn, the down with it: its release goes nowhere (fail-closed) */
    P.held_turn = true;
    CHECK(begin(AITOY_ROUTE_BLE, true) && gesture(true), "a key during an app capture, inside a held turn");
    CHECK(mg_bk_audio_ptt_off(), "cut: the held turn dropped");
    P.held_turn = P.live = false;
    CHECK(!gesture(false) && v_ups == ups + 3, "dropped with the turn: no release");
    end(true);
}

/* Push-to-talk switched off and on again while the press's route samples the protocol (41 02 00 02 01 between its
 * start and its route): the press is cut all the same. Its down never goes, no frame, its end keeps nothing. */
static void off_on(void)
{
    mg_bk_audio_ptt_off();
    P.ptt_enabled = true;
}

static void test_route_cut(void)
{
    int downs = v_downs, frames = v_frames;
    v_route_hook = off_on;
    press(true);
    v_route_hook = NULL;
    CHECK(P.ptt_enabled && !gesture(true) && v_downs == downs, "cut during its route: its down not queued");
    CHECK(!begin(AITOY_ROUTE_BLE, false) && !v_capturing && !talk_on(), "its turn: refused at admission, off");
    int16_t f[160] = {0};
    CHECK(!audio(f, 160) && v_frames == frames, "no frame handed over");
    CHECK(!end(false), "its end keeps nothing (the real voice path has nothing open to end: host_voice)");
    press(true);
    CHECK(talk_on() && gesture(true) && gesture(false), "the next press: not cut");
    end(false);
}

int main(void)
{
    test_press_origin();
    test_cut();
    test_gesture_pairs();
    test_route_cut();
    if (fails) {
        printf("FAIL the board's audio glue: %d of %d checks\n", fails, checks);
        return 1;
    }
    printf("PASS the board's audio glue: %d checks\n", checks);
    return 0;
}
