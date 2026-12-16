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

/* Host tests for the portable audio core: test/run_host.sh */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aitoy_aec_gate.h"
#include "aitoy_clip.h"
#include "aitoy_face.h"
#include "aitoy_ptt.h"
#include "aitoy_talk.h"
#include "aitoy_reach.h"

static int failures;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
            failures++;                                                  \
        }                                                                \
    } while (0)

/* ---- a fake mg_voice that logs every call ---- */

static char g_log[65536];
static int g_route = AITOY_ROUTE_BLE;
static int g_audio_frames, g_audio_fail_at = -1;
static bool g_capture_req;
static int16_t g_first_sample[512];   /* first sample of each audio() call, in order */
static int g_mic_on, g_mic_off;
static aitoy_voice_turn_t g_turn;
static int g_turns;

static void logf_(const char *fmt, ...)
{
    char b[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    strcat(g_log, b);
    strcat(g_log, " ");
}

static bool g_talk_off;          /* push-to-talk switched off (the client's set_settings) */
static int g_talk_off_in = -1;   /* ...while the audio() call of this number runs (mg_voice's own cut: false) */
static bool f_talk_on(void) { return !g_talk_off; }

static int f_route(bool w) { (void)w; logf_("route"); return g_route; }
static bool f_gesture(bool d) { logf_(d ? "down" : "up"); return true; }
static bool f_begin(int r, bool c) { logf_("begin(%d,%d)", r, c); return true; }
static bool f_audio(const int16_t *pcm, size_t n)
{
    assert(n == 160);
    if (g_audio_frames < 512) {
        g_first_sample[g_audio_frames] = pcm[0];
    }
    g_audio_frames++;
    if (g_talk_off_in >= 0 && g_audio_frames == g_talk_off_in) {
        g_talk_off = true;
    }
    if (g_talk_off && g_talk_off_in >= 0) {
        return false;
    }
    if (g_audio_fail_at >= 0 && g_audio_frames >= g_audio_fail_at) {
        return false;
    }
    return true;
}
static bool g_end_cancels;   /* the board's end finds the turn cut (its own check, in the handoff) */
static bool f_end(bool k)
{
    logf_("end(%d)", k);
    g_capture_req = false;
    return k && !g_end_cancels;
}
static bool f_capreq(void) { return g_capture_req; }
static void f_claim(bool on) { logf_(on ? "claim" : "unclaim"); }
static void f_barge(bool on) { logf_(on ? "barge" : "resume"); }
static bool f_held(void) { logf_("held"); return true; }
static bool f_hold(void) { logf_("hold"); return false; }
static bool g_seen = true;
static int64_t g_now;          /* frame clock: end of the last frame */
static int64_t g_seen_delay;   /* the dot reaches the panel this long after the frame that asked for it */
static bool f_seen(int64_t *at) { logf_("seen"); *at = g_now + g_seen_delay; return g_seen; }
static int g_holds;        /* restart holds out */
static bool g_restarting;  /* a host's 1200-baud restart is decided */
static bool f_mic_hold(bool on)
{
    if (!on) {
        g_holds--;
        return true;
    }
    if (g_restarting) {
        return false;
    }
    g_holds++;
    return true;
}

static aitoy_voice_ops_t ops = {
    .route = f_route, .gesture = f_gesture, .begin = f_begin, .audio = f_audio, .end = f_end,
    .capture_requested = f_capreq, .claim_turn = f_claim, .barge_pause = f_barge, .held_begin = f_held,
    .hold = f_hold,
};

static void ui_mic(bool on, void *a) { (void)a; on ? g_mic_on++ : g_mic_off++; }
static int g_listen_on, g_listen_off;
static void ui_listen(bool on, void *a) { (void)a; on ? g_listen_on++ : g_listen_off++; }
static void ui_turn(const aitoy_voice_turn_t *t, void *a) { (void)a; g_turn = *t; g_turns++; }
static const aitoy_voice_ui_t ui = { .mic = ui_mic, .listening = ui_listen, .turn = ui_turn };

static int16_t ring[AITOY_PTT_RING][AITOY_PTT_FRAME];
static aitoy_ptt_t P;
static bool g_marks;   /* the key reports its 250 ms mark as the threshold's frame comes (aitoy_ptt_held) */

static void reset(void)
{
    g_log[0] = 0;
    g_route = AITOY_ROUTE_BLE;
    g_audio_frames = 0;
    g_audio_fail_at = -1;
    g_capture_req = false;
    g_mic_on = g_mic_off = 0;
    g_listen_on = g_listen_off = 0;
    g_seen = true;
    g_seen_delay = 0;
    ops.mic_seen = NULL;
    ops.mic_hold = NULL;
    ops.talk_on = NULL;
    g_talk_off = false;
    g_end_cancels = false;
    g_talk_off_in = -1;
    g_holds = 0;
    g_restarting = false;
    g_turns = 0;
    g_marks = true;
    memset(&g_turn, 0, sizeof(g_turn));
    aitoy_ptt_init(&P, &ops, &ui, ring);
    g_now = 1000000;
}

/* Frames whose first sample is their index (ms of the frame's end / 10), until t_us. */
static void frames_until(int64_t t_us)
{
    int16_t f[160];
    while (g_now + 10000 <= t_us) {
        g_now += 10000;
        for (int i = 0; i < 160; i++) {
            f[i] = (int16_t)((g_now / 10000) & 0x7fff);
        }
        if (g_marks && P.state == AITOY_VOICE_PREROLL && g_now - P.down_us >= (int64_t)AITOY_HOLD_MS * 1000) {
            aitoy_ptt_held(&P);
        }
        aitoy_ptt_frame(&P, f, g_now);
    }
}

static void test_tap(void)
{
    reset();
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now + 3000);
    frames_until(g_now + 100000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 500000);
    CHECK(strcmp(g_log, "barge route resume ") == 0);
    CHECK(g_audio_frames == 0);
    CHECK(g_mic_on == 1 && g_mic_off == 1);
    CHECK(g_listen_on == 0 && g_listen_off == 0);   /* a tap never listens for the app */
    CHECK(P.state == AITOY_VOICE_IDLE && P.taps == 1);
}

static void test_hold(void)
{
    reset();
    frames_until(2000000);
    int64_t down = g_now + 3000;   /* inside the next frame */
    aitoy_ptt_key(&P, true, down);
    frames_until(down + 1000000);
    int64_t up = g_now;
    aitoy_ptt_key(&P, false, up);
    CHECK(strstr(g_log, "down claim begin(1,0)") != NULL);
    char *u = strstr(g_log, "up");
    CHECK(u && !strstr(u, "end"));   /* button_up at the lift, before the post-roll */
    frames_until(up + 400000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0);
    /* The backlog starts at the frame holding the touch-down (its end is after it). */
    CHECK(g_first_sample[0] == (int16_t)((down / 10000) + 1));
    /* Audio: touch-down to lift, plus the 200 ms post-roll, in 10 ms frames, every frame once and in order. */
    int expect = (int)((up - down) / 10000) + 1 + AITOY_POSTROLL_MS / 10;
    CHECK(g_audio_frames >= expect - 1 && g_audio_frames <= expect + 1);
    for (int i = 1; i < g_audio_frames && i < 512; i++) {
        CHECK(g_first_sample[i] == g_first_sample[i - 1] + 1);
    }
    CHECK(g_turns == 1 && g_turn.kept && !g_turn.device_ended);
    CHECK(g_turn.preroll_ms >= AITOY_HOLD_MS && g_turn.preroll_ms <= AITOY_HOLD_MS + 20);
    CHECK(P.state == AITOY_VOICE_IDLE && g_mic_off == 1);
    CHECK(g_listen_on == 1 && g_listen_off == 1);
    printf("hold 1 s: %d frames sent, backlog %u ms, held %u ms\n", g_audio_frames, g_turn.preroll_ms, g_turn.held_ms);
}

static void test_debounced_edge(void)
{
    reset();
    frames_until(2000000);
    int64_t edge = g_now - 45000;   /* the key reports 45 ms late */
    aitoy_ptt_key(&P, true, edge);
    frames_until(edge + 600000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(g_first_sample[0] == (int16_t)((edge / 10000) + 1));   /* reaches back to the real edge */
    CHECK(g_turn.preroll_ms >= AITOY_HOLD_MS);
}

static void test_short_hold_not_kept(void)
{
    reset();
    frames_until(2000000);
    int64_t down = g_now;
    aitoy_ptt_key(&P, true, down);
    frames_until(down + 270000);
    aitoy_ptt_key(&P, false, down + 270000);
    frames_until(g_now + 400000);
    CHECK(strstr(g_log, "begin(1,0) up end(0) unclaim") != NULL);
    CHECK(!g_turn.kept);
}

static void test_lift_seen_before_threshold_frame(void)
{
    reset();
    frames_until(2000000);
    int64_t down = g_now;
    aitoy_ptt_key(&P, true, down);
    frames_until(down + 240000);              /* the threshold frame hasn't come */
    aitoy_ptt_key(&P, false, down + 400000);  /* but the lift is past it */
    CHECK(strstr(g_log, "down claim begin(1,0) up") != NULL);
    frames_until(g_now + 800000);
    CHECK(strstr(g_log, "end(1) unclaim") != NULL);
}

/* The key layer hasn't said yet whether the press outlasted the threshold (its mark or its lift still on the way):
 * frames past it open no turn. A lift from before the threshold then makes it a tap; the mark opens the turn with
 * everything kept since the touch-down. */
static void test_threshold_waits_for_the_key(void)
{
    reset();
    g_marks = false;
    frames_until(2000000);
    int64_t down = g_now;
    aitoy_ptt_key(&P, true, down);
    frames_until(down + 300000);
    aitoy_ptt_tick(&P, g_now + 400000);
    CHECK(P.state == AITOY_VOICE_PREROLL && g_audio_frames == 0 && !strstr(g_log, "begin"));
    aitoy_ptt_key(&P, false, down + 240000);   /* a 240 ms tap, reported after the 250 ms frame */
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route resume ") == 0 && g_audio_frames == 0 && P.taps == 1 &&
          P.state == AITOY_VOICE_IDLE);
    reset();
    g_marks = false;
    frames_until(2000000);
    down = g_now;
    aitoy_ptt_key(&P, true, down);
    frames_until(down + 300000);
    aitoy_ptt_held(&P);
    CHECK(P.state == AITOY_VOICE_TALKING && g_audio_frames == 30);   /* touch-down to now, at once */
    frames_until(g_now + 300000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0 && g_turn.kept &&
          g_turn.preroll_ms == 300);
}

/* Key edges lost when the caller's queue overflowed: a press whose release never came would wait for a mark that
 * never comes (pre-roll kept, mic and restart hold on, the reply paused). The loss cancels it, nothing sent; a turn
 * under way ends as the device ends one; the next press runs as usual. */
static void test_keys_lost(void)
{
    reset();
    ops.mic_hold = f_mic_hold;
    g_marks = false;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);          /* accepted; its release is lost */
    frames_until(g_now + 2000000);
    aitoy_ptt_tick(&P, g_now + 2000000);
    CHECK(P.state == AITOY_VOICE_PREROLL && g_mic_on == 1 && g_mic_off == 0 && g_holds == 1);   /* waiting for it */
    aitoy_ptt_keys_lost(&P, g_now);
    frames_until(g_now + 1000000);
    aitoy_ptt_tick(&P, g_now + 1000000);
    CHECK(strcmp(g_log, "barge route resume ") == 0 && g_audio_frames == 0 && g_listen_on == 0);
    CHECK(P.state == AITOY_VOICE_IDLE && g_mic_off == 1 && g_holds == 0 && P.count <= AITOY_PTT_LOOKBACK);
    aitoy_ptt_held(&P);                      /* the lost press's late mark: nothing */
    aitoy_ptt_key(&P, false, g_now);         /* or its late release: nothing */
    CHECK(P.state == AITOY_VOICE_IDLE && g_audio_frames == 0);
    g_marks = true;
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 500000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route resume barge route hold down claim begin(1,0) up end(1) unclaim ") == 0 &&
          g_turns == 1 && g_turn.kept && g_holds == 0);
    /* a turn under way: it ends at once (button_up, its end), nothing more sent, latched until a lift */
    reset();
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    int sent = g_audio_frames;
    aitoy_ptt_keys_lost(&P, g_now);
    frames_until(g_now + 500000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0 &&
          g_audio_frames == sent && P.state == AITOY_VOICE_LATCHED && g_turn.device_ended && g_mic_off == 1);
    /* a refused press: its gesture comes up */
    reset();
    g_route = AITOY_ROUTE_NONE;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    aitoy_ptt_keys_lost(&P, g_now);
    CHECK(strcmp(g_log, "barge route resume down up ") == 0 && P.state == AITOY_VOICE_IDLE);
}

/* Push-to-talk switched off mid-hold (the client's 41 02 00): the turn ends at once, no frame handed over after it,
 * and its end keeps nothing (end(0): the encoder's last partial frame never sent); latched until the lift. Off while a
 * frame is in mg_voice_audio (its own cut, false): end(0) too. Off in the post-roll: end(0). Still on: kept. */
static void test_ptt_off_mid_hold(void)
{
    reset();
    ops.talk_on = f_talk_on;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    int sent = g_audio_frames;
    CHECK(P.state == AITOY_VOICE_TALKING && sent > 0);
    g_talk_off = true;
    frames_until(g_now + 500000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(0) unclaim ") == 0 && g_audio_frames == sent &&
          P.state == AITOY_VOICE_LATCHED && !g_turn.kept && g_turn.device_ended && g_mic_off == 1);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(0) unclaim ") == 0 && g_audio_frames == sent &&
          P.state == AITOY_VOICE_IDLE);
    /* off as frame 40 goes in: that call answers false, and nothing of the turn is kept */
    reset();
    ops.talk_on = f_talk_on;
    g_talk_off_in = 40;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 1000000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(0) unclaim ") == 0 && g_audio_frames == 40 &&
          !g_turn.kept && P.state == AITOY_VOICE_LATCHED);
    /* off in the post-roll: its end keeps none */
    reset();
    ops.talk_on = f_talk_on;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 60000);
    sent = g_audio_frames;
    CHECK(P.state == AITOY_VOICE_POSTROLL);
    g_talk_off = true;
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(0) unclaim ") == 0 && g_audio_frames == sent &&
          !g_turn.kept && P.state == AITOY_VOICE_IDLE);
    /* every other way a press's turn ends keeps nothing once push-to-talk is off:
     * the backlog drained late (the key's mark came after its frames), off before the drain, and off during it */
    for (int during = 0; during < 2; during++) {
        reset();
        ops.talk_on = f_talk_on;
        g_marks = false;
        frames_until(2000000);
        aitoy_ptt_key(&P, true, g_now);
        frames_until(g_now + 400000);
        if (during) {
            g_talk_off_in = 5;   /* off as the 5th backlog frame goes in */
        } else {
            g_talk_off = true;
        }
        aitoy_ptt_held(&P);
        /* off before the turn opens: nothing opens on the phone (no button_down, start, buzz or stop); off during
         * the drain: the turn ends there, nothing kept */
        const char *want = during ? "barge route hold down claim begin(1,0) up end(0) unclaim " : "barge route resume ";
        CHECK(strcmp(g_log, want) == 0 && g_audio_frames == (during ? 5 : 0) && !g_turn.kept &&
              P.state == AITOY_VOICE_LATCHED);
    }
    /* the key events lost mid-turn */
    reset();
    ops.talk_on = f_talk_on;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    g_talk_off = true;
    aitoy_ptt_keys_lost(&P, g_now);
    CHECK(strstr(g_log, "end(0)") && !strstr(g_log, "end(1)") && !g_turn.kept && P.state == AITOY_VOICE_LATCHED);
    /* a new press cutting the post-roll */
    reset();
    ops.talk_on = f_talk_on;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 50000);
    sent = g_audio_frames;
    g_talk_off = true;
    aitoy_ptt_key(&P, true, g_now);
    CHECK(strstr(g_log, "up end(0)") && !strstr(g_log, "end(1)") && !g_turn.kept && g_audio_frames == sent &&
          P.state == AITOY_VOICE_PREROLL);
    /* the mic stalled mid-turn, and in the post-roll */
    for (int post = 0; post < 2; post++) {
        reset();
        ops.talk_on = f_talk_on;
        frames_until(2000000);
        aitoy_ptt_key(&P, true, g_now);
        frames_until(g_now + 600000);
        if (post) {
            aitoy_ptt_key(&P, false, g_now);
        }
        sent = g_audio_frames;
        g_talk_off = true;
        aitoy_ptt_tick(&P, g_now + 1000000);   /* no frames since */
        CHECK(strstr(g_log, "end(0)") && !strstr(g_log, "end(1)") && !g_turn.kept && g_audio_frames == sent);
    }
    /* on throughout: kept, as before */
    reset();
    ops.talk_on = f_talk_on;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0 && g_turn.kept);
}

/* ---- the board's handoff (aitoy_talk.c): push-to-talk checked in the protocol-lock hold that hands the audio and the
 * end over. The worker's changes take the same lock: here they wait for the hold to be let go, each in a hold of its
 * own, and a switch to off marks the press cut in that hold (as the core's ptt_off hook tells it where push-to-talk
 * changes). ---- */
enum { W_PROOF = 1, W_RELEASE, W_PTT_OFF };
static int t_held;              /* the protocol lock's depth */
static aitoy_talk_in_t t_in;    /* what the board reads under the lock */
static int t_work[4], t_nwork;  /* the worker's changes, waiting for the lock */
static char t_log[256];

static void t_unlock(void);
static void t_lock(void) { t_held++; }
static void t_apply(int w)
{
    bool was = t_in.ptt;
    if (w == W_PROOF) {
        t_in.ptt = true;          /* the new proof matched: push-to-talk on as asked */
    } else if (w == W_RELEASE) {
        t_in.held = false;        /* proven and ready: the held turn goes live */
    } else {
        t_in.ptt = false;         /* set_settings push_to_talk_enabled 0 */
    }
    if (was && !t_in.ptt) {
        t_in.cut = true;          /* told in this hold */
    }
}
static void t_unlock(void)
{
    if (--t_held == 0) {
        for (int i = 0; i < t_nwork; i++) {
            t_held++;
            t_apply(t_work[i]);   /* the worker's own hold */
            t_held--;
        }
        t_nwork = 0;
    }
}
static int t_state(void)
{
    CHECK(t_held > 0);
    return aitoy_talk_state_of(&t_in);
}
static bool t_audio(const int16_t *pcm, size_t n)
{
    (void)pcm, (void)n;
    strcat(t_log, t_held ? "frame(locked) " : "frame ");
    CHECK(t_in.exempt || aitoy_talk_state_of(&t_in) == AITOY_TALK_ON);   /* never a frame encoded once off */
    return true;
}
static void t_end(bool keep)
{
    strcat(t_log, keep ? (t_held ? "end(1,locked) " : "end(1) ") : "end(0) ");
    /* a kept end flushes only while on, in the hold that checked it */
    CHECK(!keep || t_in.exempt || (t_held && aitoy_talk_state_of(&t_in) == AITOY_TALK_ON));
}
static const aitoy_talk_t T_TALK = {
    .lock = t_lock, .unlock = t_unlock, .state = t_state, .audio = t_audio, .end = t_end,
};
static void t_press(bool ptt, bool held)
{
    memset(&t_in, 0, sizeof(t_in));   /* a new press: not cut */
    t_in.ptt = ptt;
    t_in.held = held;
    t_log[0] = 0;
}
static void t_worker(int w)
{
    t_work[t_nwork++] = w;
    t_lock();
    t_unlock();   /* it gets the lock between two of the turn's handoffs */
}

static void test_talk_handoff(void)
{
    int16_t f[160] = {0};
    /* on: the frame and the end go in the hold that checked it */
    t_press(true, false);
    CHECK(aitoy_talk_audio(&T_TALK, f, 160) && aitoy_talk_on(&T_TALK));
    CHECK(aitoy_talk_end(&T_TALK, true) && strcmp(t_log, "frame(locked) end(1,locked) ") == 0 && t_held == 0);
    /* switched off between the turn's snapshot (talk_on: on) and the end: the end keeps nothing (no flush) */
    t_press(true, false);
    CHECK(aitoy_talk_on(&T_TALK));
    t_worker(W_PTT_OFF);
    CHECK(!aitoy_talk_end(&T_TALK, true) && t_in.cut && strcmp(t_log, "end(0) ") == 0);
    /* the switch asked while a kept end holds the lock: it lands after the end went out whole */
    t_press(true, false);
    t_lock();
    t_work[t_nwork++] = W_PTT_OFF;
    aitoy_talk_end(&T_TALK, true);
    CHECK(strcmp(t_log, "end(1,locked) ") == 0 && t_in.ptt);
    t_unlock();
    CHECK(!t_in.ptt && t_in.cut);
    /* off: a frame refused, nothing encoded */
    t_log[0] = 0;
    CHECK(!aitoy_talk_audio(&T_TALK, f, 160) && !aitoy_talk_on(&T_TALK) && t_log[0] == 0);
    /* held for the proof (push-to-talk not on yet): handed over in the hold; the proof, the release, then the
     * switch to off: the end keeps nothing */
    t_press(false, true);
    CHECK(aitoy_talk_audio(&T_TALK, f, 160));
    t_worker(W_PROOF);
    t_worker(W_RELEASE);
    CHECK(aitoy_talk_audio(&T_TALK, f, 160));
    t_worker(W_PTT_OFF);
    aitoy_talk_end(&T_TALK, true);
    CHECK(strcmp(t_log, "frame(locked) frame(locked) end(0) ") == 0);
    /* switched off and on again between two handoffs: the press stays cut */
    t_press(true, false);
    t_worker(W_PTT_OFF);
    t_worker(W_PROOF);
    CHECK(t_in.ptt && !aitoy_talk_audio(&T_TALK, f, 160));
    aitoy_talk_end(&T_TALK, true);
    CHECK(strcmp(t_log, "end(0) ") == 0);
    /* a client's capture: not push-to-talk's, handed over outside the lock */
    t_press(false, false);
    t_in.exempt = true;
    CHECK(aitoy_talk_audio(&T_TALK, f, 160) && aitoy_talk_on(&T_TALK));
    aitoy_talk_end(&T_TALK, true);
    CHECK(strcmp(t_log, "frame end(1) ") == 0);
    memset(&t_in, 0, sizeof(t_in));
}

/* An end the board's own check cancels (push-to-talk off in the end's handoff, after the turn's snapshot): the turn
 * reports it not kept, counts no kept turn, and the face doesn't wait for an answer. A client's capture the same. */
static void test_end_cancelled(void)
{
    reset();
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 1000000);
    aitoy_ptt_key(&P, false, g_now);
    g_end_cancels = true;
    frames_until(g_now + 400000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0);
    CHECK(g_turns == 1 && !g_turn.kept && P.kept == 0 && P.state == AITOY_VOICE_IDLE);
    reset();
    g_end_cancels = true;
    frames_until(2000000);
    g_capture_req = true;
    g_audio_fail_at = 10;   /* the capture ends there */
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "begin(1,1) end(1) ") == 0 && g_turn.from_client && !g_turn.kept);
}

static void test_device_end_latches(void)
{
    reset();
    g_audio_fail_at = 60;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 2000000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0);
    CHECK(P.state == AITOY_VOICE_LATCHED && g_turn.device_ended);
    aitoy_ptt_key(&P, false, g_now);   /* the lift sends nothing */
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0);
    CHECK(P.state == AITOY_VOICE_IDLE);
}

static void test_refused(void)
{
    reset();
    g_route = AITOY_ROUTE_NONE;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    aitoy_ptt_key(&P, false, g_now);
    CHECK(strcmp(g_log, "barge route resume down up ") == 0);
    CHECK(g_audio_frames == 0 && g_mic_on == 0);
}

/* A restart a host decided (1200 baud): no press or capture of the app starts; otherwise each one holds the restart
 * off exactly while the mic is on. */
static void test_restart_hold(void)
{
    reset();
    ops.mic_hold = f_mic_hold;
    g_restarting = true;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    aitoy_ptt_key(&P, false, g_now);
    g_capture_req = true;
    frames_until(g_now + 100000);
    CHECK(strcmp(g_log, "barge route resume ") == 0);   /* no gesture, no begin, the reply resumes */
    CHECK(g_audio_frames == 0 && g_mic_on == 0 && g_holds == 0 && P.state == AITOY_VOICE_IDLE);
    /* not restarting: a turn, a tap and the app's capture each hold it while the mic is on, then give it back */
    reset();
    ops.mic_hold = f_mic_hold;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 500000);
    CHECK(P.state == AITOY_VOICE_TALKING && g_holds == 1);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 100000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 100000);
    CHECK(g_turns == 1 && P.taps == 1 && g_mic_on == 2 && g_mic_off == 2 && g_holds == 0);
    g_capture_req = true;
    g_audio_fail_at = g_audio_frames + 20;   /* the client stops it */
    frames_until(g_now + 100000);
    CHECK(P.state == AITOY_VOICE_CLIENT && g_holds == 1);
    frames_until(g_now + 200000);
    CHECK(P.state == AITOY_VOICE_IDLE && g_turn.from_client && g_holds == 0);
}

static void test_held_route(void)
{
    reset();
    g_route = AITOY_ROUTE_HELD;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 500000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route held down claim begin(4,0) up end(1) unclaim ") == 0);
}

/* The Wi-Fi route (a voice note over the VM session, components/mg_chat): taken only when the board says Wi-Fi can
 * take a turn; otherwise refused as before. */
static bool g_wifi;
static bool f_wifi(void) { logf_("wifi?"); return g_wifi; }
static void test_wifi_route(void)
{
    reset();
    ops.wifi_ready = f_wifi;
    g_wifi = true;
    g_route = AITOY_ROUTE_WIFI;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 500000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge wifi? route down claim begin(0,0) up end(1) unclaim ") == 0);
    CHECK(g_audio_frames > 40 && g_turn.route == AITOY_ROUTE_WIFI && g_turn.kept);
    reset();
    ops.wifi_ready = f_wifi;
    g_wifi = false;
    g_route = AITOY_ROUTE_WIFI;   /* mg_voice's answer when nothing can take it */
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 500000);
    aitoy_ptt_key(&P, false, g_now);
    CHECK(strcmp(g_log, "barge wifi? route resume down up ") == 0 && g_audio_frames == 0);
    ops.wifi_ready = NULL;
}

static void test_press_cuts_postroll(void)
{
    reset();
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 500000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 50000);
    aitoy_ptt_key(&P, true, g_now);   /* a new press 50 ms into the post-roll */
    frames_until(g_now + 400000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim barge route hold down claim "
                        "begin(1,0) up end(1) unclaim ") == 0);
    CHECK(P.turns == 2);
}

static void test_mic_unseen_fails_closed(void)
{
    reset();
    ops.mic_seen = f_seen;
    g_seen = false;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route seen resume ") == 0);   /* no gesture, no audio, the reply resumes */
    CHECK(g_audio_frames == 0 && g_listen_on == 0 && g_mic_on == 1 && g_mic_off == 1);
    CHECK(P.state == AITOY_VOICE_IDLE && P.unseen == 1);
    /* seen: the usual turn, checked once at the threshold */
    reset();
    ops.mic_seen = f_seen;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 500000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route seen hold down claim begin(1,0) up end(1) unclaim ") == 0);
}

/* mg_voice's: a request not begun within the press's window (5 s) is dropped, and its audio() answers whether the
 * client still wants the capture. */
static int64_t g_req_armed;
static bool f_capreq_expiring(void)
{
    if (g_capture_req && g_now - g_req_armed > 5000000) {
        g_capture_req = false;
    }
    return g_capture_req;
}
static bool f_audio_while_requested(const int16_t *pcm, size_t n)
{
    f_audio(pcm, n);
    return g_capture_req;
}

static void test_client_capture(void)
{
    reset();
    frames_until(2000000);
    g_capture_req = true;
    g_audio_fail_at = 30;
    frames_until(g_now + 1000000);
    CHECK(strcmp(g_log, "begin(1,1) end(1) ") == 0);
    CHECK(g_audio_frames == 30 && g_turn.from_client && P.state == AITOY_VOICE_IDLE);
    CHECK(g_listen_on == 1 && g_listen_off == 1);
    /* the client's capture waits for the mic dot too: unseen, nothing sent and the capture ends */
    reset();
    ops.mic_seen = f_seen;
    g_seen = false;
    frames_until(2000000);
    g_capture_req = true;
    frames_until(g_now + 100000);
    CHECK(strcmp(g_log, "begin(1,1) seen end(0) ") == 0);
    CHECK(g_audio_frames == 0 && g_listen_on == 0 && g_mic_on == 1 && g_mic_off == 1 && P.unseen == 1);
    CHECK(P.state == AITOY_VOICE_IDLE);
    /* seen 150 ms after the request: nothing begun before that leaves, the frame that saw the request included */
    reset();
    ops.mic_seen = f_seen;
    g_seen_delay = 150000;
    frames_until(2000000);
    g_capture_req = true;
    int64_t asked = g_now + 10000;   /* the next frame sees the request */
    frames_until(g_now + 500000);
    CHECK(g_audio_frames > 0 && g_first_sample[0] == (int16_t)((asked + g_seen_delay + 10000) / 10000));
    /* a capture running past the 5 s a request has to begin in goes on (that expiry is admission only) until the
     * app stops it */
    reset();
    ops.capture_requested = f_capreq_expiring;
    ops.audio = f_audio_while_requested;
    frames_until(2000000);
    g_capture_req = true;
    g_req_armed = g_now;
    for (int i = 0; i < 800; i++) {
        frames_until(g_now + 10000);
        aitoy_ptt_tick(&P, g_now + 2000);
    }
    CHECK(P.state == AITOY_VOICE_CLIENT && g_audio_frames >= 790 && strcmp(g_log, "begin(1,1) ") == 0);
    g_capture_req = false;   /* stop_mic */
    frames_until(g_now + 20000);
    CHECK(P.state == AITOY_VOICE_IDLE && strcmp(g_log, "begin(1,1) end(1) ") == 0);
    ops.capture_requested = f_capreq;
    ops.audio = f_audio;
    ops.mic_seen = NULL;
}

#if AITOY_CLIP
/* ---- the stored clip (bench builds) ---- */

static char g_reply[256];
static void reply_cb(void *ctx, const char *line)
{
    (void)ctx;
    snprintf(g_reply, sizeof(g_reply), "%s", line);
}

static int clip_cmd(aitoy_clip_t *c, const char *line)
{
    char buf[256], *argv[8];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *s = strtok(buf, " "); s && argc < 8; s = strtok(NULL, " ")) {
        argv[argc++] = s;
    }
    g_reply[0] = 0;
    return aitoy_clip_word(c, argc, argv, reply_cb, NULL);
}

static void b64(const uint8_t *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t w = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[w >> 18 & 63];
        out[o++] = t[w >> 12 & 63];
        out[o++] = i + 1 < n ? t[w >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? t[w & 63] : '=';
    }
    out[o] = 0;
}

static aitoy_clip_t g_clip;
#define CLIP_SAMPLES 16000   /* 1 s */
static int16_t g_clip_pcm[CLIP_SAMPLES];

/* Loads g_clip_pcm into c through the words, 64 bytes a line, one gap and one repeat on the way. */
static void load_clip(aitoy_clip_t *c)
{
    for (int i = 0; i < CLIP_SAMPLES; i++) {
        g_clip_pcm[i] = (int16_t)(1000 + i);   /* frame k starts at 1000 + 160 k: recognizable */
    }
    const uint8_t *bytes = (const uint8_t *)g_clip_pcm;
    uint32_t total = sizeof(g_clip_pcm), crc = aitoy_crc32(bytes, total);
    char line[200], enc[100];
    snprintf(line, sizeof(line), "clip load %u %08x", (unsigned)total, (unsigned)crc);
    clip_cmd(c, line);
    CHECK(!strcmp(g_reply, "@clip ready 32000"));
    for (uint32_t off = 0; off < total; off += 64) {
        uint32_t n = total - off < 64 ? total - off : 64;
        b64(bytes + off, n, enc);
        if (off == 640) {
            snprintf(line, sizeof(line), "clip d %u %s", (unsigned)(off + 64), enc);   /* a gap */
            clip_cmd(c, line);
            CHECK(!strcmp(g_reply, "@clip resend 640"));
        }
        snprintf(line, sizeof(line), "clip d %u %s", (unsigned)off, enc);
        clip_cmd(c, line);
        char want[40];
        snprintf(want, sizeof(want), "@clip ok %u", (unsigned)(off + n));
        CHECK(!strcmp(g_reply, want));
        if (off == 1280) {
            clip_cmd(c, line);   /* a repeat: already taken */
            CHECK(!strcmp(g_reply, want));
        }
    }
    clip_cmd(c, "clip end");
    CHECK(!strncmp(g_reply, "@clip stored 32000 bytes (1000 ms)", 34));
}

static void test_clip_words(void)
{
    CHECK(aitoy_crc32("123456789", 9) == 0xCBF43926u);
    uint8_t out[8];
    CHECK(aitoy_base64_decode("TWFu", out, sizeof(out)) == 3 && !memcmp(out, "Man", 3));
    CHECK(aitoy_base64_decode("TWE=", out, sizeof(out)) == 2 && !memcmp(out, "Ma", 2));
    CHECK(aitoy_base64_decode("TQ==", out, sizeof(out)) == 1 && out[0] == 'M');
    CHECK(aitoy_base64_decode("TW=u", out, sizeof(out)) == -1 && aitoy_base64_decode("TWF", out, sizeof(out)) == -1);

    aitoy_clip_t c;
    aitoy_clip_init(&c, malloc, free);
    clip_cmd(&c, "clip load 100 0");
    CHECK(!strncmp(g_reply, "@clip error size", 16));
    load_clip(&c);
    CHECK(c.stored);
    /* a bad CRC stores nothing */
    aitoy_clip_t d;
    aitoy_clip_init(&d, malloc, free);
    clip_cmd(&d, "clip load 16000 deadbeef");
    static char big[200];
    static uint8_t zero[16000];
    for (uint32_t off = 0; off < 16000; off += 96) {
        char enc[160];
        b64(zero + off, 16000 - off < 96 ? 16000 - off : 96, enc);
        snprintf(big, sizeof(big), "clip d %u %s", (unsigned)off, enc);
        clip_cmd(&d, big);
    }
    clip_cmd(&d, "clip end");
    CHECK(!strncmp(g_reply, "@clip error crc", 15) && !d.stored);
    clip_cmd(&d, "clip arm 1");
    CHECK(strstr(g_reply, "armed presses are refused") != NULL);
    clip_cmd(&d, "clip?");
    CHECK(!strncmp(g_reply, "@clip armed 1, stored none", 26));
    clip_cmd(&d, "clip clear");
    free(c.pcm);
}

static void test_clip_turns(void)
{
    /* armed with no clip: refused, nothing at all, the lift sends nothing */
    reset();
    aitoy_clip_init(&g_clip, malloc, free);
    P.clip = &g_clip;
    clip_cmd(&g_clip, "clip arm 1");
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route resume ") == 0);
    CHECK(g_audio_frames == 0 && g_mic_on == 0 && g_turn.clip_refused && P.clip_refusals == 1);

    /* stored, armed 1: the clip's end is the release; the key's later lift sends nothing */
    reset();
    P.clip = &g_clip;
    load_clip(&g_clip);
    clip_cmd(&g_clip, "clip arm 1");
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now + 2000);
    frames_until(g_now + 1600000);   /* the key stays down past the clip's 1 s */
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0);
    CHECK(P.state == AITOY_VOICE_IDLE);
    aitoy_ptt_key(&P, false, g_now);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0);
    CHECK(g_first_sample[0] == 1000);   /* the clip from its first sample */
    for (int i = 1; i < 100; i++) {
        CHECK(g_first_sample[i] == (int16_t)(1000 + 160 * i));   /* every clip frame once, in order */
    }
    CHECK(g_first_sample[100] == 0);   /* then the post-roll's silence */
    CHECK(g_audio_frames == 100 + AITOY_POSTROLL_MS / 10);
    CHECK(g_turn.clip && g_turn.kept && g_clip.armed == 0 && g_clip.last_clip && g_clip.last_end == AITOY_CLIP_END_CLIP);
    clip_cmd(&g_clip, "clip?");
    printf("clip status: %s\n", g_reply);
    CHECK(strstr(g_reply, "src=clip fed 120 frames") != NULL);

    /* the arm used up: the next press is the mic's */
    g_log[0] = 0;
    g_audio_frames = 0;
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 500000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(g_audio_frames > 0 && g_first_sample[0] != 1000 && !g_turn.clip);
    clip_cmd(&g_clip, "clip?");
    CHECK(strstr(g_reply, "src=mic") != NULL);

    /* a tap takes no arm */
    reset();
    P.clip = &g_clip;
    clip_cmd(&g_clip, "clip arm 2");
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 100000);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(g_audio_frames == 0 && g_clip.armed == 2 && !g_clip.in_use);

    /* hold: silence after the clip until the release */
    reset();
    P.clip = &g_clip;
    clip_cmd(&g_clip, "clip arm 1 hold");
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 1500000);
    CHECK(P.state == AITOY_VOICE_TALKING && strstr(g_log, "up") == NULL);
    aitoy_ptt_key(&P, false, g_now);
    frames_until(g_now + 300000);
    CHECK(strcmp(g_log, "barge route hold down claim begin(1,0) up end(1) unclaim ") == 0);
    CHECK(g_first_sample[110] == 0 && g_clip.last_end == AITOY_CLIP_END_RELEASE);

    /* a load is refused while a press feeds the clip */
    reset();
    P.clip = &g_clip;
    clip_cmd(&g_clip, "clip arm 1");
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 300000);
    clip_cmd(&g_clip, "clip load 32000 0");
    CHECK(!strncmp(g_reply, "@clip busy", 10));
    frames_until(g_now + 1500000);
    free(g_clip.pcm);
}
#endif

/* The AEC's gate against a reply's playback: two replies on one stream, the player's
 * writes stamped on the other core after the capture round read its clock. */
static void test_aec_gate(void)
{
    aitoy_aec_gate_t g = { 0 };
    aitoy_aec_in_t in = { .mode = 2, .volume = true };
    uint32_t t = 100000, audible = 0, changes0 = 0;
    CHECK(aitoy_recent_ms(1000, 1003, 50) && aitoy_recent_ms(1000, 960, 50) && !aitoy_recent_ms(1000, 949, 50));
    CHECK(aitoy_recent_ms(5, 0xFFFFFFF0u, 50));   /* across the 32-bit wrap */
    /* idle: off */
    for (int i = 0; i < 100; i++, t += 10) {
        CHECK(!aitoy_aec_gate_step(&g, &in, t));
    }
    /* the stream opens: on at once */
    in.reply_open = true;
    CHECK(aitoy_aec_gate_step(&g, &in, t) && g.on && g.why == AITOY_AEC_WHY_REPLY);
    changes0 = g.changes;
    /* 2.7 s of reply, 1.2 s between its parts (silence on the open stream), 5.5 s more: the writes come 1-3 ms
     * after each round's clock (the other core) */
    for (int i = 0; i < 940; i++, t += 10) {
        bool part = i < 270 || i >= 390;
        if (part) {
            audible = t + 1 + (uint32_t)(i % 3);
        }
        in.sound = aitoy_recent_ms(t, audible, AITOY_SOUND_HOLD_MS);
        aitoy_aec_gate_step(&g, &in, t);
        CHECK(g.on);
    }
    CHECK(g.changes == changes0);
    /* the stream ends: on for the tail, off once, 500 ms after */
    in.reply_open = false;
    uint32_t end = t, off_at = 0;
    for (int i = 0; i < 200; i++, t += 10) {
        in.sound = aitoy_recent_ms(t, audible, AITOY_SOUND_HOLD_MS);
        if (aitoy_aec_gate_step(&g, &in, t)) {
            off_at = t;
        }
    }
    CHECK(!g.on && g.changes == changes0 + 1 && g.why == AITOY_AEC_WHY_QUIET);
    printf("aec gate: one reply stream (two parts), %u switches; off %u ms after the stream's end\n",
           (unsigned)(g.changes - changes0 + 1), (unsigned)(off_at - end));
    CHECK(off_at - end >= AITOY_AEC_TAIL_MS && off_at - end <= AITOY_AEC_TAIL_MS + AITOY_SOUND_HOLD_MS + 20);

    /* a press during a reply: the capture holds it on past the stream's drop, off after the capture */
    in.reply_open = true;
    CHECK(aitoy_aec_gate_step(&g, &in, t) && g.on);
    t += 1000;
    in.reply_open = false;
    in.capture = true;
    for (int i = 0; i < 300; i++, t += 10) {
        aitoy_aec_gate_step(&g, &in, t);
        CHECK(g.on);
    }
    in.capture = false;
    CHECK(aitoy_aec_gate_step(&g, &in, t) && !g.on);   /* its quiet ran during the capture */
    /* a capture that starts with it off may turn it on (a client's start_mic beside a reply) */
    in.capture = true;
    in.reply_open = true;
    CHECK(aitoy_aec_gate_step(&g, &in, t) && g.on);
    in.capture = in.reply_open = false;
    t += 600;
    aitoy_aec_gate_step(&g, &in, t);
    t += 600;
    aitoy_aec_gate_step(&g, &in, t);
    CHECK(!g.on);
    /* volume 0: nothing to cancel */
    in.volume = false;
    in.reply_open = true;
    CHECK(!aitoy_aec_gate_step(&g, &in, t) && !g.on);
    /* the modes */
    in.mode = 1;
    CHECK(aitoy_aec_gate_step(&g, &in, t) && g.on && g.why == AITOY_AEC_WHY_FORCED);
    in.mode = 0;
    in.volume = true;
    CHECK(aitoy_aec_gate_step(&g, &in, t) && !g.on);
}

/* aitoy_reach.h: why a press that needs Muse can't go, and the press it refuses. */
static bool g_begin_ok = true;
static bool f_begin_maybe(int r, bool c) { logf_("begin(%d,%d)", r, c); return g_begin_ok; }
static void test_reach(void)
{
    const aitoy_reach_in_t none = {.set_up = true};                       /* no phone link, no Wi-Fi session */
    const aitoy_reach_in_t wifi = {.set_up = true, .wifi_session = true};  /* Wi-Fi session, no phone link */
    const aitoy_reach_in_t phone = {.set_up = true, .phone_link = true};
    /* no route at the press: a hold (turn or voice note) says "Phone not connected" */
    CHECK(aitoy_reach_press(&none, AITOY_ROUTE_WIFI) == AITOY_REACH_NO_PHONE);
    CHECK(aitoy_reach_press(&none, AITOY_ROUTE_NONE) == AITOY_REACH_NO_PHONE);
    /* the Wi-Fi session up with no phone link: it goes */
    CHECK(aitoy_reach_press(&wifi, AITOY_ROUTE_WIFI) == AITOY_REACH_GO);
    /* not set up: nothing new (the not-set-up screen) */
    aitoy_reach_in_t unset = none;
    unset.set_up = false;
    CHECK(aitoy_reach_press(&unset, AITOY_ROUTE_WIFI) == AITOY_REACH_NOT_SET_UP);
    CHECK(aitoy_reach_text(AITOY_REACH_NOT_SET_UP) == NULL);
    /* with the clip queue on (and room), mg_voice_route gives a press with no link the queue route: saved for
     * the phone, success; queue off or full gives no queue route, so "Phone not connected" */
    CHECK(aitoy_reach_press(&none, AITOY_ROUTE_QUEUE) == AITOY_REACH_GO);
    CHECK(aitoy_reach_press(&none, AITOY_ROUTE_WIFI) == AITOY_REACH_NO_PHONE);
    /* phone linked, no state yet: it goes */
    CHECK(aitoy_reach_press(&phone, AITOY_ROUTE_BLE) == AITOY_REACH_GO);
    /* no_network fresh at the press: "Phone has no internet", for a BLE and a held turn */
    aitoy_reach_in_t off = phone;
    off.have_state = true;
    off.state = AITOY_REACH_SESSION_NO_NETWORK;
    off.state_age_ms = 1000;
    CHECK(aitoy_reach_press(&off, AITOY_ROUTE_BLE) == AITOY_REACH_NO_INTERNET);
    CHECK(aitoy_reach_press(&off, AITOY_ROUTE_HELD) == AITOY_REACH_NO_INTERNET);
    off.state_age_ms = AITOY_REACH_FRESH_MS;
    CHECK(aitoy_reach_press(&off, AITOY_ROUTE_BLE) == AITOY_REACH_NO_INTERNET);
    /* stale (past AITOY_REACH_FRESH_MS): it goes */
    off.state_age_ms = AITOY_REACH_FRESH_MS + 1;
    CHECK(aitoy_reach_press(&off, AITOY_ROUTE_BLE) == AITOY_REACH_GO);
    /* any other state clears it at once: connecting, open (the board keeps none but no_network, mg_cmd_bk.c) */
    off.state_age_ms = 1000;
    off.state = 1;   /* connecting */
    CHECK(aitoy_reach_press(&off, AITOY_ROUTE_BLE) == AITOY_REACH_GO);
    off.state = 2;   /* open */
    CHECK(aitoy_reach_press(&off, AITOY_ROUTE_BLE) == AITOY_REACH_GO);
    off.have_state = false;   /* as the board keeps it after either */
    off.state = AITOY_REACH_SESSION_NO_NETWORK;
    CHECK(aitoy_reach_press(&off, AITOY_ROUTE_BLE) == AITOY_REACH_GO);
    off.have_state = true;
    /* the phone offline doesn't stop what goes over the toy's own Wi-Fi */
    off.state = AITOY_REACH_SESSION_NO_NETWORK;
    off.wifi_session = true;
    CHECK(aitoy_reach_press(&off, AITOY_ROUTE_WIFI) == AITOY_REACH_GO);
    /* no_network while an action through the phone is pending (mic open, or waiting for the answer) ends it;
     * otherwise nothing */
    CHECK(aitoy_reach_state(AITOY_REACH_SESSION_NO_NETWORK, true) == AITOY_REACH_NO_INTERNET);
    CHECK(aitoy_reach_state(AITOY_REACH_SESSION_NO_NETWORK, false) == AITOY_REACH_GO);
    CHECK(aitoy_reach_state(0, true) == AITOY_REACH_GO);   /* closed */

    /* no_network during the pre-roll: begin refuses, nothing sent, the press latched until its lift */
    reset();
    ops.begin = f_begin_maybe;
    g_begin_ok = false;
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    CHECK(g_audio_frames == 0 && g_turn.device_ended && !g_turn.kept && P.state == AITOY_VOICE_LATCHED);
    aitoy_ptt_key(&P, false, g_now);
    CHECK(P.state == AITOY_VOICE_IDLE);
    ops.begin = f_begin;
    g_begin_ok = true;
    /* no_network during the turn: the next frame's send fails, the turn ends at once (device-ended) */
    reset();
    frames_until(2000000);
    aitoy_ptt_key(&P, true, g_now);
    frames_until(g_now + 600000);
    int sent = g_audio_frames;
    g_audio_fail_at = sent + 1;
    frames_until(g_now + 20000);
    CHECK(g_turns == 1 && g_turn.device_ended && P.state == AITOY_VOICE_LATCHED && g_mic_off == 1);
    aitoy_ptt_key(&P, false, g_now);
    CHECK(P.state == AITOY_VOICE_IDLE);
}

/* aitoy_face.h with mgcommands.h's assistant states: thinking and responding wait at most AITOY_FACE_TURN_MS for the
 * next state (reply audio holds it), done, error and idle end the wait, and a client that never reports ends the turn
 * with its playback. */
static void test_face(void)
{
    const int64_t s = 1000000, turn = (int64_t)AITOY_FACE_TURN_MS * 1000;
    aitoy_face_t f;
    /* a reply that streams (responding) and never gets done or idle: idle after the fallback */
    memset(&f, 0, sizeof(f));
    CHECK(aitoy_face_turn_end(&f, true, 0) == AITOY_FACE_NONE);
    aitoy_face_state(&f, mg_assistant_state_responding, 2 * s);
    CHECK(aitoy_face_tick(&f, false, true, 2 * s + turn - 1) == AITOY_FACE_NONE);
    CHECK(aitoy_face_tick(&f, false, true, 2 * s + turn) == AITOY_FACE_IDLE && !f.armed);
    CHECK(aitoy_face_tick(&f, false, true, 2 * s + 2 * turn) == AITOY_FACE_NONE);
    /* thinking from the client re-arms it */
    memset(&f, 0, sizeof(f));
    aitoy_face_turn_end(&f, true, 0);
    aitoy_face_state(&f, mg_assistant_state_thinking, 100 * s);
    CHECK(aitoy_face_tick(&f, false, true, turn) == AITOY_FACE_NONE);
    CHECK(aitoy_face_tick(&f, false, true, 100 * s + turn) == AITOY_FACE_IDLE);
    /* done, error and idle end the wait: nothing more from the timer */
    const uint8_t ends[] = {mg_assistant_state_done, mg_assistant_state_error, mg_assistant_state_idle};
    for (size_t i = 0; i < sizeof(ends); i++) {
        memset(&f, 0, sizeof(f));
        aitoy_face_turn_end(&f, true, 0);
        aitoy_face_state(&f, mg_assistant_state_responding, s);
        aitoy_face_state(&f, ends[i], 2 * s);
        CHECK(!f.armed && aitoy_face_tick(&f, false, true, 2 * s + 2 * turn) == AITOY_FACE_NONE);
    }
    /* the reply's audio holds responding; the fallback counts from its end */
    memset(&f, 0, sizeof(f));
    aitoy_face_turn_end(&f, true, 0);
    aitoy_face_state(&f, mg_assistant_state_responding, s);
    CHECK(aitoy_face_tick(&f, true, true, s + turn) == AITOY_FACE_NONE);
    CHECK(aitoy_face_tick(&f, true, true, s + 2 * turn) == AITOY_FACE_NONE);
    CHECK(aitoy_face_tick(&f, false, true, s + 2 * turn + s) == AITOY_FACE_NONE);
    CHECK(aitoy_face_tick(&f, false, true, s + 3 * turn + s - 1) == AITOY_FACE_NONE);
    CHECK(aitoy_face_tick(&f, false, true, s + 3 * turn + s) == AITOY_FACE_IDLE);
    /* a client that sends no assistant_state: its playback's end is the turn's end */
    memset(&f, 0, sizeof(f));
    aitoy_face_turn_end(&f, true, 0);
    CHECK(aitoy_face_tick(&f, true, false, s) == AITOY_FACE_NONE);
    CHECK(aitoy_face_tick(&f, false, false, 2 * s) == AITOY_FACE_DONE && !f.armed);
    /* a press too short to keep goes idle at once */
    memset(&f, 0, sizeof(f));
    CHECK(aitoy_face_turn_end(&f, false, 0) == AITOY_FACE_IDLE && !f.armed);
}

int main(void)
{
    test_tap();
    test_hold();
    test_debounced_edge();
    test_short_hold_not_kept();
    test_lift_seen_before_threshold_frame();
    test_threshold_waits_for_the_key();
    test_keys_lost();
    test_ptt_off_mid_hold();
    test_talk_handoff();
    test_end_cancelled();
    test_device_end_latches();
    test_refused();
    test_held_route();
    test_wifi_route();
    test_press_cuts_postroll();
    test_restart_hold();
    test_mic_unseen_fails_closed();
    test_client_capture();
    test_aec_gate();
#if AITOY_CLIP
    test_clip_words();
    test_clip_turns();
#endif
    test_reach();
    test_face();
    printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures != 0;
}
