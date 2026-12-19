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
 * The board's audio on the musegadgets layer: push-to-talk on mg_voice, the reply
 * player on mg_play, the eyes' mic dot and levels, and muse_gadget's audio
 * hooks (mg_bk.h).
 */
#include <components/log.h>

#include "aitoy_ui.h"
#include "mg_ble_priv.h"
#include "mg_bk.h"
#include "mg_proto.h"
#include "mg_route.h"
#include "mg_voice.h"
#include "mgcommands.h"

#include "aitoy_audio_priv.h"
#include "aitoy_face.h"
#include "aitoy_reach.h"
#include "aitoy_talk.h"
#include "aitoy_voice.h"

#define MIC_SEEN_CAP_MS 600   /* the dot must reach the panel by then, or the turn sends nothing */

_Static_assert((int)MG_ROUTE_WIFI == AITOY_ROUTE_WIFI && (int)MG_ROUTE_BLE == AITOY_ROUTE_BLE &&
                   (int)MG_ROUTE_QUEUE == AITOY_ROUTE_QUEUE && (int)MG_ROUTE_NONE == AITOY_ROUTE_NONE &&
                   (int)MG_ROUTE_HELD == AITOY_ROUTE_HELD,
               "aitoy_voice's route values are mg_route_t's");
_Static_assert(AITOY_TALK_CAP_MS == MG_MAX_UTTERANCE_S * 1000, "the longest turn is mg_voice's");

/* The Wi-Fi route: a voice note to the agent's chat over the gadget's own VM session (components/mg_chat). */
bool mg_chat_ready(void);
bool mg_chat_note_begin(void);
bool mg_chat_note_audio(const int16_t *pcm, size_t n);
void mg_chat_note_end(bool keep);
static bool s_wifi_turn;   /* the voice task's: this turn is a voice note */

/* Why a press can't reach Muse (aitoy_reach.h): the press's own state, the voice task's; the flags the phone's
 * no_network sets, any task. */
static bool s_press_refused;           /* this press can't reach Muse: no turn, no gesture to the app */
static volatile bool s_phone_press;    /* this press's turn goes through the phone (BLE or held) */
static volatile bool s_phone_wait;     /* a kept turn through the phone waits for its answer (the face thinks) */
static volatile bool s_phone_abort;    /* the phone has no internet: the turn through it ends, nothing kept */
static bool s_from_client;             /* under mg_lock: this capture is the client's (start_mic), not a press */
/* Push-to-talk's cuts, under mg_lock: a count the core's ptt_off hook bumps at every switch to off, and the count when
 * this press began (taken before its first route snapshot). They differ once the press was cut; nothing clears that.
 * And the link the press began on (mg_bk_link_gen): a new connection's push-to-talk was never this press's (the core
 * clears it with the link, without the hook), so a press whose link changed is cut too. */
static uint32_t s_off_gen, s_press_gen, s_press_link;
static bool s_down_live;               /* under mg_lock: a button_down went to the core, its button_up not yet */
static bool s_down_held;               /* ...and it went into a held turn (it goes, or is dropped, with that turn) */
static uint32_t s_down_ht;             /* ...and the core's held-turn releases then (capq.ht_live) */
static uint32_t s_down_link;           /* ...and the link it went on (mg_bk_link_gen): its button_up goes on that one */

static void reach_show(aitoy_reach_t why)
{
    const char *text = aitoy_reach_text(why);
    if (!text) {
        return;
    }
    BK_LOGI("ptt", "@reach %s\r\n", text);
    if (!aitoy_ui_screen_is_on()) {
        aitoy_ui_screen(true);
    }
    aitoy_ui_caption(text, AITOY_REACH_SHOW_MS);
}

static int route(bool wifi_ready)
{
    /* a press: its own origin, and push-to-talk's cut count as it begins, before anything samples the protocol for
     * it: a switch to off from here on, during the route's own snapshot included, cuts it */
    mg_lock();
    s_from_client = false;
    s_press_gen = s_off_gen;
    s_press_link = mg_bk_link_gen();
    mg_unlock();
    int r = (int)mg_voice_route(wifi_ready);
    s_press_refused = false;
    s_phone_press = false;
    s_phone_wait = false;
    s_phone_abort = false;
    aitoy_reach_in_t in = {.set_up = mg_bk_set_up(), .phone_link = mg_bk_connected(), .wifi_session = wifi_ready};
    in.have_state = mg_bk_phone_session_state(&in.state, &in.state_age_ms);
    aitoy_reach_t why = aitoy_reach_press(&in, r);
    if (why == AITOY_REACH_NO_PHONE || why == AITOY_REACH_NO_INTERNET) {
        s_press_refused = true;
        reach_show(why);
        return AITOY_ROUTE_NONE;   /* refused: nothing starts, the eyes stay where they were */
    }
    s_phone_press = r == AITOY_ROUTE_BLE || r == AITOY_ROUTE_HELD;
    return r;
}

static bool press_cut(void);

/* The held turn this press's button_down went into is gone without being released (the cut, a failed proof, a
 * staleness bound or the link dropped it, the down with it). */
static bool down_dropped(const mg_proto_t *p)
{
    return s_down_held && !mg_proto_held_turn(p) && p->capq.ht_live == s_down_ht;
}

/* The held output's staleness bound is due at t, the protocol's clock (the core's next pump discards it: output_stale).
 */
static bool stale_due(const mg_proto_t *p, uint32_t t)
{
    const mg_capq_t *q = &p->capq;
    return q->stale_armed && (int32_t)(t - q->stale_at) >= 0 &&
           !(mg_proto_held_turn(p) && mg_proto_held_turn_queueable(p));
}

/* A refused press's own empty turn, made after its cut (the cut took any turn before it, and only a press makes one):
 * retired as mg_voice_begin's failure does, but keeping the staleness bound of what waits in front of it. */
static void retire_turn(mg_proto_t *p)
{
    mg_capq_t *q = &p->capq;
    if (q->gate) {
        (void)mg_proto_turn_drop(p, false);
    }
    if (mg_proto_held_turn(p)) {
        bool armed = q->stale_armed;
        uint32_t at = q->stale_at;
        (void)mg_proto_held_turn_take(p, NULL, 0);
        if (armed && mg_proto_capture_pending(p)) {
            q->stale_armed = true;
            q->stale_at = at;
        }
    }
}

static bool begin(int r, bool from_client)
{
    mg_lock();
    s_from_client = from_client;   /* under the lock: push-to-talk's switch reads it (mg_bk_audio_ptt_off) */
    mg_unlock();
    if (from_client) {
        s_press_refused = false; /* a capture the app asked for: an earlier press's refusal isn't its gestures' */
        s_phone_abort = false;   /* a new capture the app asked for: an older no_network ended its own turn */
    } else if (s_phone_abort) {
        return false;   /* no_network came during the press's pre-roll */
    }
    s_wifi_turn = r == AITOY_ROUTE_WIFI && !from_client;
    if (s_wifi_turn) {
        return mg_chat_note_begin();
    }
    if (from_client) {
        return mg_voice_begin((mg_route_t)r, true);
    }
    /* A press is admitted in the hold that checks it, its capture opened in the same hold, so no switch lands
     * between: one already cut, or whose button_down's held turn is gone unreleased, opens no capture (its own empty
     * turn retired, nothing else touched); the turn then ends with nothing to send and nothing to discard. */
    mg_lock();
    mg_proto_t *p = mg_proto_get();
    bool cut = press_cut();
    bool ok = !cut && !down_dropped(p);
    if (cut) {
        retire_turn(p);
    }
    ok = ok && mg_voice_begin((mg_route_t)r, false);
    mg_unlock();
    return ok;
}

/* Push-to-talk switched off, told where the core changes it (mg_bk.h), under mg_lock: the press's turn is cut from
 * here, live or held, and the core drops its output still queued (true) when a press's capture is open (not a
 * client's or a Wi-Fi note) or a turn is still held for the client. Only a press makes a held turn, but a client's
 * capture begun while it is held is queued inside it and goes with it (fail-closed: nothing of either is sent). Every
 * button_down queued while a turn is held went into it (the turn's own press, a press that joined it, a key during an
 * app capture begun meanwhile), so a dropped held turn took that button_down too, and its release goes nowhere
 * (gesture). */
bool mg_bk_audio_ptt_off(void)
{
    s_off_gen++;
    return (s_phone_press && !s_from_client && !s_wifi_turn) || mg_proto_held_turn(mg_proto_get());
}

/* This press was cut: push-to-talk went off since it began, or its link changed (a press of the phone's, not an app's
 * capture). */
static bool press_cut(void)
{
    return s_phone_press && !s_from_client && (s_press_gen != s_off_gen || s_press_link != mg_bk_link_gen());
}

/* A press's turn against push-to-talk, read in the protocol lock (aitoy_talk.h). */
static int talk_state(void)
{
    const mg_proto_t *p = mg_proto_get();
    aitoy_talk_in_t in = {
        .exempt = s_from_client || !s_phone_press || s_wifi_turn,
        .queued = mg_voice_capturing() && mg_voice_turn_queued(),   /* never here: this board has no clip queue */
        .cut = press_cut(),
        .held = mg_proto_held_turn(p),
        .ptt = mg_proto_ptt_enabled(p),
    };
    return aitoy_talk_state_of(&in);
}

/* The voice path's end, in the talk hold (aitoy_talk.c). A capture the core already removed (neither open nor held: a
 * held turn the cut, a failed proof or its staleness bound took) has nothing of its own left to discard, and
 * mg_voice_end's not-kept path would discard the whole outbox (mg_proto_live_discard), an earlier capture still
 * waiting in front of it included. Its kept path retires the encoder and the voice state instead: it encodes the
 * encoder's last partial frame into a send the removed capture refuses (mg_proto_send_data: not open), so nothing of
 * it leaves, mg_proto_live_end has nothing to end, and the level it notes for the next end is cleared again. A press
 * refused at its admission opened no capture: the voice path has nothing to end. */
static void voice_end(bool keep)
{
    mg_lock();
    mg_proto_t *p = mg_proto_get();
    bool gone = !mg_proto_live(p) && !mg_proto_held_turn(p);
    mg_voice_end(keep || gone);
    if (gone) {
        static const mg_capture_level_t none;
        mg_proto_capture_level(p, &none);
    }
    mg_unlock();
}

static const aitoy_talk_t s_talk = {
    .lock = mg_lock,
    .unlock = mg_unlock,
    .state = talk_state,
    .audio = mg_voice_audio,
    .end = voice_end,
};

static bool audio(const int16_t *pcm, size_t n)
{
    if (s_phone_abort && !s_wifi_turn) {
        return false;   /* the phone has no internet: the turn ends now */
    }
    /* a press's frame goes in the hold that checked push-to-talk: no frame encoded once it is off */
    return s_wifi_turn ? mg_chat_note_audio(pcm, n) : aitoy_talk_audio(&s_talk, pcm, n);
}

static bool end(bool keep)
{
    if (s_wifi_turn) {
        s_wifi_turn = false;
        mg_chat_note_end(keep);
        return keep;
    }
    /* in the hold that checked push-to-talk: a kept end flushes before anything can switch it off, and one after the
     * switch keeps nothing (the encoder's last partial frame is encoded and discarded, never sent); the turn reports
     * what it did */
    return aitoy_talk_end(&s_talk, keep && !s_phone_abort);
}

/* A button_down and its button_up go as a pair, each decided in the mg_lock hold that hands it to the core: a press's
 * own down never goes once the press was cut (a cut between its held turn and its down included); an up goes only
 * for a down that went, on the same link, and not when the held turn that down went into is gone without being
 * released (the cut, a failed proof, the staleness bound or the link dropped it, the down with it, the down's own
 * handoff included). A key during an app's capture (only a gesture, no route()) is its own pair. */
static bool gesture(bool down)
{
    mg_lock();
    const mg_proto_t *p = mg_proto_get();
    bool sent = false;
    if (down) {
        /* what the down goes into, read before it goes: the call can pump the queue and expire that turn itself. The
         * protocol's clock is latched for the check and the call, so the due check and the core's pumps see one
         * instant (released right after the call; nothing in it waits on time) */
        uint32_t t = mg_bk_clock_hold();
        bool held = mg_proto_held_turn(p);
        uint32_t ht = p->capq.ht_live, link = mg_bk_link_gen();
        bool full = p->capq.nctl == MG_CAPQ_CTL_MAX, due = stale_due(p, t);
        /* a refused press: the eyes said why, and the app gets nothing of it */
        sent = !s_press_refused && !press_cut() && mg_voice_gesture(true);
        mg_bk_clock_release();
        if (sent && held && !mg_proto_held_turn(p) && p->capq.ht_live == ht) {
            /* the turn went during the call, unreleased: with the control queue full the core pumps before it queues
             * the down, and a turn that expired there left the down outside it, live (queued after the reset, or sent
             * at once); otherwise the down was queued inside the turn and went with it */
            held = !((full && due) || p->capq.nctl > 0);
        }
        s_down_live = sent;
        s_down_held = sent && held;
        s_down_ht = ht;
        s_down_link = link;
    } else {
        /* a held turn released went (its down with it), whatever closed it since; one dropped took the down; a down
         * on an earlier link has no up on this one */
        sent = s_down_live && !down_dropped(p) && s_down_link == mg_bk_link_gen() && mg_voice_gesture(false);
        s_down_live = s_down_held = false;
    }
    mg_unlock();
    return sent;
}

static bool mic_seen(int64_t *seen_us)
{
    if (aitoy_ui_wait_mic_dot(MIC_SEEN_CAP_MS)) {
        *seen_us = (int64_t)aitoy_audio_now_us();   /* the dot is on the panel by now: the capture's clock */
        return true;
    }
    BK_LOGW("ptt", "the mic dot wasn't on the panel within %d ms: the turn fails closed, nothing sent\r\n",
            MIC_SEEN_CAP_MS);
    return false;
}

/* The storage component's USB (ait_usb.c): a host's 1200-baud restart never cuts a recording. */
bool aitoy_restart_hold(void);
void aitoy_restart_release(void);

static bool mic_hold(bool on)
{
    static bool said;
    if (!on) {
        aitoy_restart_release();
        return true;
    }
    if (aitoy_restart_hold()) {
        said = false;
        return true;
    }
    if (!said) {
        said = true;
        BK_LOGI("ptt", "the gadget is restarting (a host's 1200 baud): the mic doesn't start\r\n");
    }
    return false;
}

/* The press's turn may still send (aitoy_voice_ops_t.talk_on): not once push-to-talk is off while it streams live to
 * the phone (talk_state). A snapshot, for the turn's own decisions; audio and end check again in their handoff's
 * hold. */
static bool talk_on(void)
{
    return aitoy_talk_on(&s_talk);
}

/* The turn's claim on the speaker, in the hold that checks the press: a press already cut (push-to-talk off, or its
 * link changed) claims nothing, so the reply playing goes on and no stop_streaming goes. A claim that went is always
 * released, whatever the link is now (the device's one claim would otherwise hold every later reply); the release
 * sends nothing, it only lets replies play and ends the touch-down's pause. Without a claim, a release goes on the
 * press's own link only (a same-link cut's ends its pause). */
static bool s_claimed;   /* under mg_lock: this press's claim went, its release not yet */

static void claim_turn(bool on)
{
    mg_lock();
    if (on) {
        s_claimed = !press_cut();
        if (s_claimed) {
            mg_voice_claim_turn(true);
        }
    } else {
        bool stale = s_phone_press && !s_from_client && s_press_link != mg_bk_link_gen();
        if (s_claimed || !stale) {
            mg_voice_claim_turn(false);
        }
        s_claimed = false;
    }
    mg_unlock();
}

static const aitoy_voice_ops_t s_ops = {
    .route = route,
    .gesture = gesture,
    .begin = begin,
    .audio = audio,
    .end = end,
    .capture_requested = mg_voice_capture_requested,
    .claim_turn = claim_turn,
    .barge_pause = mg_voice_barge_pause,
    .held_begin = mg_voice_held_begin,
    .hold = mg_voice_hold,
    .mic_seen = mic_seen,
    .wifi_ready = mg_chat_ready,
    .mic_hold = mic_hold,
    .talk_on = talk_on,
};

/* The mic dot from the key's touch-down; the eyes listen once a turn opens. */
static void ui_mic(bool on, void *arg)
{
    (void)arg;
    aitoy_ui_set_mic(on);
}

static void ui_listening(bool on, void *arg)
{
    (void)arg;
    mg_bk_ui_listening(on);
}

static void ui_level(int level, void *arg)
{
    (void)arg;
    mg_bk_ui_level(level);
}

/* The turn's face timer (aitoy_face.h), under mg_lock: the protocol's own state is read with it. */
static aitoy_face_t s_face;

static void face_act(aitoy_face_act_t act, const char *why)
{
    if (act == AITOY_FACE_NONE) {
        return;
    }
    BK_LOGI("ptt", "face: %s (%s)\r\n", act == AITOY_FACE_DONE ? "done" : "idle", why);
    mg_bk_ui_assistant_state(act == AITOY_FACE_DONE ? mg_assistant_state_done : mg_assistant_state_idle);
}

static void ui_turn(const aitoy_voice_turn_t *t, void *arg)
{
    (void)arg;
    if (s_phone_abort) {
        /* ended for the phone's lost internet; the words are up already, the face goes back */
        s_phone_abort = false;
        s_phone_press = false;
        s_phone_wait = false;
        if (t->route == AITOY_ROUTE_BLE || t->route == AITOY_ROUTE_HELD || t->from_client) {
            mg_lock();
            s_face.armed = false;
            mg_unlock();
            face_act(AITOY_FACE_IDLE, "the phone has no internet");
        }
        return;
    }
    if (t->route != AITOY_ROUTE_BLE && t->route != AITOY_ROUTE_QUEUE && t->route != AITOY_ROUTE_HELD) {
        return;   /* refused, or failed closed: never listened */
    }
    s_phone_wait = s_phone_press && t->kept;
    s_phone_press = false;
    mg_lock();
    aitoy_face_act_t act = aitoy_face_turn_end(&s_face, t->kept, (int64_t)aitoy_audio_now_us());
    mg_unlock();
    face_act(act, "a press too short to keep");
}

static void ui_tick(void *arg)
{
    (void)arg;
    if (!mg_active()) {
        return;
    }
    bool playing = mg_voice_audible();
    mg_lock();
    bool reports = mg_proto_get()->reports_state;
    aitoy_face_act_t act = aitoy_face_tick(&s_face, playing, reports, (int64_t)aitoy_audio_now_us());
    mg_unlock();
    face_act(act, act == AITOY_FACE_DONE ? "playback over, the client sends no assistant_state"
                                         : "120 s without an assistant_state");
}

void mg_bk_audio_assistant_state(uint8_t state)
{
    mg_lock();
    aitoy_face_state(&s_face, state, (int64_t)aitoy_audio_now_us());
    mg_unlock();
    if (state != mg_assistant_state_thinking && state != mg_assistant_state_responding) {
        s_phone_wait = false;   /* the turn's answer settled */
    }
}

/* The phone's device-session state. no_network while a turn through it is pending ends the turn: the mic's
 * (the voice task ends it at its next frame: nothing kept) or the wait for its answer (the face goes back). */
void mg_bk_audio_phone_state(uint8_t state)
{
    aitoy_voice_state_t st = aitoy_voice_state();
    bool capturing = (s_phone_press && (st == AITOY_VOICE_PREROLL || st == AITOY_VOICE_TALKING ||
                                        st == AITOY_VOICE_POSTROLL)) ||
                     st == AITOY_VOICE_CLIENT;
    mg_lock();
    bool waiting = s_phone_wait && s_face.armed;
    mg_unlock();
    aitoy_reach_t why = aitoy_reach_state(state, capturing || waiting);
    if (why == AITOY_REACH_GO) {
        return;
    }
    reach_show(why);
    if (capturing) {
        s_phone_abort = true;
        aitoy_voice_kick();
        return;
    }
    s_phone_wait = false;
    mg_lock();
    s_face.armed = false;
    mg_unlock();
    face_act(AITOY_FACE_IDLE, "the phone has no internet");
}

static const aitoy_voice_ui_t s_ui = {
    .mic = ui_mic,
    .listening = ui_listening,
    .level = ui_level,
    .turn = ui_turn,
    .tick = ui_tick,
};

void aitoy_audio_start(void)
{
    aitoy_audio_set_volume(mg_bk_speaker_volume());
    int rc = aitoy_audio_path_start();
    if (rc) {
        BK_LOGE("aud", "audio path failed (%d): no speaker or mic\r\n", rc);
        return;
    }
    if (aitoy_player_start() != 0) {
        BK_LOGE("aud", "no playback task\r\n");
    }
    if (aitoy_voice_start(&s_ops, &s_ui) != 0) {
        BK_LOGE("aud", "no push-to-talk\r\n");
    }
}

/* A key event's time (mg_now_ms, the AON clock in ms) on the audio clock. */
static uint64_t key_us(uint32_t t_ms)
{
    uint64_t now_us = aitoy_audio_now_us();
    uint32_t ago_ms = mg_now_ms() - t_ms;
    return ago_ms < 10000 && now_us > ago_ms * 1000ULL ? now_us - ago_ms * 1000ULL : now_us;
}

/* The talk key's debounced edge; t_ms is its touch-down (or its release). */
void mg_bk_audio_talk(bool down, uint32_t t_ms)
{
    aitoy_voice_talk_key(down, key_us(t_ms));
}

/* The talk key still down at a hold mark of held_ms, at t_ms: from the threshold's on, the press is a turn. */
void mg_bk_audio_talk_held(uint32_t t_ms, uint32_t held_ms)
{
    if (held_ms >= AITOY_HOLD_MS) {
        aitoy_voice_talk_held(key_us(t_ms));
    }
}

void mg_bk_audio_play_kick(void)
{
    aitoy_player_kick();
}

void mg_bk_audio_capture_request(bool start)
{
    (void)start;
    aitoy_voice_kick();   /* the voice task polls mg_voice_capture_requested */
}

void mg_bk_audio_set_volume(uint8_t volume)
{
    aitoy_audio_set_volume(volume);
}

void mg_bk_audio_mic_gain(uint8_t gain)
{
    aitoy_audio_set_mic_level(gain);
}
