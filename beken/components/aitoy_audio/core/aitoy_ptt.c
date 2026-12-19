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

/* The push-to-talk state machine (aitoy_ptt.h). */
#include "aitoy_ptt.h"

#include <string.h>

#define HOLD_US ((int64_t)AITOY_HOLD_MS * 1000)
#define POSTROLL_US ((int64_t)AITOY_POSTROLL_MS * 1000)
#define KEEP_US ((int64_t)AITOY_KEEP_MS * 1000)
#define CAP_US ((int64_t)AITOY_TALK_CAP_MS * 1000)

/* Before the mic goes live: the restart hold (false: the gadget is restarting, the mic stays off). */
static bool mic_hold(aitoy_ptt_t *p)
{
    return p->mic || !p->ops->mic_hold || p->ops->mic_hold(true);
}

/* The mic on (its hold taken) or off (the hold given back). */
static void set_mic(aitoy_ptt_t *p, bool on)
{
    if (p->mic != on) {
        p->mic = on;
        if (!on && p->ops->mic_hold) {
            p->ops->mic_hold(false);
        }
        if (p->ui && p->ui->mic) {
            p->ui->mic(on, p->ui->arg);
        }
    }
}

static void set_listening(aitoy_ptt_t *p, bool on)
{
    if (p->listening != on) {
        p->listening = on;
        if (p->ui && p->ui->listening) {
            p->ui->listening(on, p->ui->arg);
        }
    }
}

static void barge_resume(aitoy_ptt_t *p)
{
    if (p->barge_owed) {
        p->barge_owed = false;
        if (p->ops->barge_pause) {
            p->ops->barge_pause(false);
        }
    }
}

static void gesture_up(aitoy_ptt_t *p)
{
    if (p->gesture_down) {
        p->gesture_down = false;
        if (p->ops->gesture) {
            p->ops->gesture(false);
        }
    }
}

static void report(aitoy_ptt_t *p)
{
    p->turn.sent_ms = p->sent_frames * 10;
    if (p->ui && p->ui->turn) {
        p->ui->turn(&p->turn, p->ui->arg);
    }
}

/* Keeps the newest frame; outside a pre-roll only the lookback stays. */
static void store(aitoy_ptt_t *p, const int16_t *pcm, int64_t end_us)
{
    memcpy(p->ring[p->head], pcm, sizeof(p->ring[0]));
    p->ring_end[p->head] = end_us;
    p->head = (p->head + 1) % AITOY_PTT_RING;
    unsigned cap = p->state == AITOY_VOICE_PREROLL ? AITOY_PTT_RING : AITOY_PTT_LOOKBACK;
    p->count = p->count < cap ? p->count + 1 : cap;
}

static unsigned oldest(const aitoy_ptt_t *p)
{
    return (p->head + AITOY_PTT_RING - p->count) % AITOY_PTT_RING;
}

/* Drops kept frames that ended at or before the touch-down. */
static void trim_before(aitoy_ptt_t *p, int64_t at_us)
{
    while (p->count && p->ring_end[oldest(p)] <= at_us) {
        p->count--;
    }
}

static bool send(aitoy_ptt_t *p, const int16_t *pcm)
{
    p->sent_frames++;
    return p->ops->audio(pcm, AITOY_PTT_FRAME);
}

/* Push-to-talk still on for a press's turn (aitoy_voice_ops_t.talk_on). */
static bool talk_on(const aitoy_ptt_t *p)
{
    return !p->ops->talk_on || p->ops->talk_on();
}

/* The stored clip (bench builds only, AITOY_CLIP): it feeds an armed press instead of the mic. */
#if AITOY_CLIP
/* At a touch-down: 0 the mic feeds the press, 1 the clip does, -1 refuse it. */
static int clip_press(aitoy_ptt_t *p)
{
    int src = p->clip ? aitoy_clip_press(p->clip) : 0;
    p->clip_on = src > 0;
    p->clip_ended = false;
    if (p->clip_on) {
        p->clip_meter.rise = 0.0f;
    }
    return src;
}

static bool clip_feeding(const aitoy_ptt_t *p)
{
    return p->clip_on;
}

/* At the threshold: the arm goes (a tap takes none). */
static void clip_take(aitoy_ptt_t *p)
{
    if (p->clip_on) {
        aitoy_clip_take(p->clip);
    }
}

/* The clip replaces the mic's frame before everything else sees it, silence after its end. */
static const int16_t *clip_source(aitoy_ptt_t *p, const int16_t *pcm)
{
    if (p->clip_on && (p->state == AITOY_VOICE_PREROLL || p->state == AITOY_VOICE_TALKING ||
                       p->state == AITOY_VOICE_POSTROLL)) {
        aitoy_clip_fill(p->clip, p->clip_frame);
        aitoy_meter_feed(&p->clip_meter, p->clip_frame, AITOY_PTT_FRAME);
        return p->clip_frame;
    }
    return pcm;
}

/* The clip ran out (not held to the release): its end is the release. */
static bool clip_ran_out(aitoy_ptt_t *p)
{
    if (p->clip_on && !p->clip_ended && aitoy_clip_done(p->clip) && !p->clip->hold) {
        p->clip_ended = true;
        return true;
    }
    return false;
}

static void clip_end(aitoy_ptt_t *p, aitoy_clip_end_t how)
{
    if (p->clip) {
        aitoy_clip_turn_end(p->clip, p->clip_on, p->sent_frames, p->clip_on && p->clip_ended ? AITOY_CLIP_END_CLIP : how);
    }
    p->turn.clip = p->clip_on;
    p->clip_on = p->clip_ended = false;
}

static void clip_drop(aitoy_ptt_t *p)
{
    if (p->clip_on && p->clip) {
        aitoy_clip_drop(p->clip);
    }
    p->clip_on = p->clip_ended = false;
}
#else
static int clip_press(aitoy_ptt_t *p)
{
    (void)p;
    return 0;
}

static bool clip_feeding(const aitoy_ptt_t *p)
{
    (void)p;
    return false;
}

static void clip_take(aitoy_ptt_t *p)
{
    (void)p;
}

static const int16_t *clip_source(aitoy_ptt_t *p, const int16_t *pcm)
{
    (void)p;
    return pcm;
}

static bool clip_ran_out(aitoy_ptt_t *p)
{
    (void)p;
    return false;
}

static void clip_end(aitoy_ptt_t *p, aitoy_clip_end_t how)
{
    (void)p;
    (void)how;
}

static void clip_drop(aitoy_ptt_t *p)
{
    (void)p;
}
#endif

/*
 * Every end of a press-driven turn, in this order: button_up (if it isn't
 * out yet), then mg_voice_end (its last frame, then stop_mic), then the
 * speaker's claim goes. A device-ended turn latches the press: its lift sends
 * nothing. A turn whose push-to-talk went off (talk_on) keeps nothing, whichever
 * way it ends: the encoder's last partial frame is encoded and discarded, never
 * sent.
 */
static void end_turn_as(aitoy_ptt_t *p, int64_t now_us, bool device, bool may_keep)
{
    clip_end(p, device ? AITOY_CLIP_END_DEVICE : AITOY_CLIP_END_RELEASE);
    gesture_up(p);
    int64_t held = (p->state == AITOY_VOICE_POSTROLL ? p->up_us : now_us) - p->down_us;
    bool keep = may_keep && held >= KEEP_US && talk_on(p);
    keep = p->ops->end(keep) && keep;   /* the end's own check, in its handoff, may cancel it */
    if (p->ops->claim_turn) {
        p->ops->claim_turn(false);
    }
    set_listening(p, false);
    set_mic(p, false);
    p->turn.kept = keep;
    p->turn.device_ended = device;
    p->turn.held_ms = (uint32_t)(held > 0 ? held / 1000 : 0);
    p->turns++;
    p->kept += keep;
    p->device_ends += device;
    report(p);
    p->state = device ? AITOY_VOICE_LATCHED : AITOY_VOICE_IDLE;
    p->refused = false;
}

static void end_turn(aitoy_ptt_t *p, int64_t now_us, bool device)
{
    end_turn_as(p, now_us, device, true);
}

static void end_client(aitoy_ptt_t *p)
{
    clip_end(p, AITOY_CLIP_END_DEVICE);
    bool kept = p->ops->end(true);
    set_listening(p, false);
    set_mic(p, false);
    p->turn.kept = kept;
    p->client_turns++;
    report(p);
    p->state = AITOY_VOICE_IDLE;
}

/* Held past the threshold: the client hears the press, then the backlog, then live audio. */
static void open_turn(aitoy_ptt_t *p, int64_t now_us)
{
    const aitoy_voice_ops_t *o = p->ops;
    int64_t seen_us;
    /* Push-to-talk already off for a turn to the phone: nothing opens (no button_down, no start, no buzz, no stop),
     * the pre-roll dropped. A held turn (the client not yet proven) is exempt, as its route says. */
    bool off = p->route == AITOY_ROUTE_BLE && !talk_on(p);
    if (off || (o->mic_seen && !o->mic_seen(&seen_us))) {
        /* The mic dot never reached the panel, or push-to-talk is off: fail closed, nothing sent. */
        p->count = 0;
        clip_drop(p);
        set_mic(p, false);
        barge_resume(p);
        p->unseen += !off;
        memset(&p->turn, 0, sizeof(p->turn));
        p->turn.route = AITOY_ROUTE_NONE;
        report(p);
        p->state = AITOY_VOICE_LATCHED;
        return;
    }
    if (p->route == AITOY_ROUTE_HELD && o->held_begin) {
        o->held_begin();
    } else if (p->route == AITOY_ROUTE_BLE && o->hold) {
        o->hold();
    }
    clip_take(p);
    p->gesture_down = o->gesture && o->gesture(true);
    p->barge_owed = false;   /* the turn's claim ends the touch-down's pause */
    if (o->claim_turn) {
        o->claim_turn(true);
    }
    bool clip_on = clip_feeding(p);
    memset(&p->turn, 0, sizeof(p->turn));
    p->turn.route = p->route;
    p->turn.clip = clip_on;
    p->sent_frames = 0;
    if (!o->begin(p->route, false)) {
        p->state = AITOY_VOICE_TALKING;
        end_turn_as(p, now_us, true, false);   /* the route couldn't take it after all */
        return;
    }
    p->state = AITOY_VOICE_TALKING;
    set_listening(p, true);
    unsigned n = p->count, at = oldest(p);
    p->turn.preroll_ms = n * 10;
    p->count = 0;
    for (unsigned i = 0; i < n; i++) {
        if (!talk_on(p) || !send(p, p->ring[(at + i) % AITOY_PTT_RING])) {
            end_turn(p, now_us, true);   /* push-to-talk off: nothing more of the backlog, none kept */
            return;
        }
    }
}

static void start_press(aitoy_ptt_t *p, int64_t at_us)
{
    const aitoy_voice_ops_t *o = p->ops;
    p->down_us = at_us;
    p->held = false;
    p->barge_owed = true;
    if (o->barge_pause) {
        o->barge_pause(true);   /* the barge-in echo rule: the reply goes quiet at touch-down */
    }
    /* decided once, at the press; the Wi-Fi path (voice notes over the VM session) when it can take one */
    bool wifi = o->wifi_ready && o->wifi_ready();
    p->route = o->route(wifi);
    if (p->route != AITOY_ROUTE_BLE && p->route != AITOY_ROUTE_QUEUE && p->route != AITOY_ROUTE_HELD &&
        !(p->route == AITOY_ROUTE_WIFI && wifi)) {
        /* Nowhere takes a turn: the press is only a gesture (a ready client still gets it). */
        barge_resume(p);
        p->refused = true;
        p->gesture_down = o->gesture && o->gesture(true);
        p->refusals++;
        memset(&p->turn, 0, sizeof(p->turn));
        p->turn.route = p->route;
        report(p);
        p->state = AITOY_VOICE_LATCHED;
        p->count = 0;
        return;
    }
    int src = clip_press(p);
    if (src < 0) {
        /* Armed for the stored clip, none stored: refused, nothing sent, never a silent mic turn. */
        barge_resume(p);
        p->clip_refusals++;
        memset(&p->turn, 0, sizeof(p->turn));
        p->turn.route = AITOY_ROUTE_NONE;
        p->turn.clip_refused = true;
        report(p);
        p->refused = false;   /* its lift sends nothing either */
        p->state = AITOY_VOICE_LATCHED;
        p->count = 0;
        return;
    }
    if (!mic_hold(p)) {
        /* The gadget is restarting (a host's 1200 baud): refused, nothing sent, the reply resumes. */
        clip_drop(p);
        barge_resume(p);
        p->refusals++;
        memset(&p->turn, 0, sizeof(p->turn));
        p->turn.route = AITOY_ROUTE_NONE;
        report(p);
        p->refused = false;
        p->state = AITOY_VOICE_LATCHED;
        p->count = 0;
        return;
    }
    p->state = AITOY_VOICE_PREROLL;
    if (src > 0) {
        p->count = 0;   /* the clip from its first sample: none of the room before the press */
    } else {
        trim_before(p, at_us);
    }
    set_mic(p, true);   /* the mic dot from key-down (a clip's capture shows it too) */
}

void aitoy_ptt_init(aitoy_ptt_t *p, const aitoy_voice_ops_t *ops, const aitoy_voice_ui_t *ui,
                    int16_t (*ring)[AITOY_PTT_FRAME])
{
    memset(p, 0, sizeof(*p));
    p->ops = ops;
    p->ui = ui;
    p->ring = ring;
    p->state = AITOY_VOICE_IDLE;
}

void aitoy_ptt_key(aitoy_ptt_t *p, bool down, int64_t at_us)
{
    switch (p->state) {
    case AITOY_VOICE_IDLE:
        if (down) {
            start_press(p, at_us);
        }
        break;
    case AITOY_VOICE_PREROLL:
        if (down) {
            break;
        }
        if (at_us - p->down_us < HOLD_US) {
            /* A tap: nothing reaches the client, the paused reply plays on; the clip's arm stays. */
            p->count = 0;
            clip_drop(p);
            set_mic(p, false);
            barge_resume(p);
            p->taps++;
            p->state = AITOY_VOICE_IDLE;
            break;
        }
        open_turn(p, at_us);   /* held through the threshold before we saw it: the turn, then its end */
        if (p->state != AITOY_VOICE_TALKING) {
            p->state = p->state == AITOY_VOICE_LATCHED ? AITOY_VOICE_IDLE : p->state;   /* already lifted */
            break;
        }
        /* fall through */
    case AITOY_VOICE_TALKING:
        if (!down) {
            gesture_up(p);   /* at once, ahead of the post-roll */
            p->up_us = at_us;
            p->state = AITOY_VOICE_POSTROLL;
        }
        break;
    case AITOY_VOICE_POSTROLL:
        if (down) {
            /* A new press cuts the post-roll: this turn ends whole, the mic runs on into the next pre-roll. */
            end_turn(p, at_us, false);
            start_press(p, at_us);
        }
        break;
    case AITOY_VOICE_LATCHED:
        if (!down) {
            if (p->refused) {
                gesture_up(p);
            }
            p->refused = false;
            p->state = AITOY_VOICE_IDLE;
        } else if (!p->refused) {
            /* A lift we never saw: this down is a fresh press. */
            p->state = AITOY_VOICE_IDLE;
            start_press(p, at_us);
        }
        break;
    case AITOY_VOICE_CLIENT:
        /* The client drives this capture: a press is only a gesture. */
        if (p->ops->gesture) {
            p->ops->gesture(down);
        }
        break;
    }
}

void aitoy_ptt_held(aitoy_ptt_t *p)
{
    if (p->state != AITOY_VOICE_PREROLL || p->held) {
        return;
    }
    p->held = true;
    if (p->last_frame_us - p->down_us >= HOLD_US) {
        open_turn(p, p->last_frame_us);   /* the threshold's frames came first: the turn opens with them */
    }
}

void aitoy_ptt_keys_lost(aitoy_ptt_t *p, int64_t now_us)
{
    switch (p->state) {
    case AITOY_VOICE_PREROLL:
        p->count = 0;
        clip_drop(p);
        set_mic(p, false);
        barge_resume(p);
        p->held = false;
        p->state = AITOY_VOICE_IDLE;
        break;
    case AITOY_VOICE_TALKING:
        end_turn(p, now_us, true);
        break;
    case AITOY_VOICE_LATCHED:
        gesture_up(p);
        p->refused = false;
        p->state = AITOY_VOICE_IDLE;
        break;
    default:   /* idle; a post-roll ends by itself; a client's capture is the client's */
        break;
    }
}

void aitoy_ptt_frame(aitoy_ptt_t *p, const int16_t *pcm, int64_t end_us)
{
    p->last_frame_us = end_us;
    pcm = clip_source(p, pcm);
    switch (p->state) {
    case AITOY_VOICE_IDLE:
        if (p->ops->capture_requested && p->ops->capture_requested()) {
            if (!mic_hold(p)) {
                break;   /* the gadget is restarting: the capture doesn't start */
            }
            memset(&p->turn, 0, sizeof(p->turn));
            p->turn.route = AITOY_ROUTE_BLE;
            p->turn.from_client = true;
            p->sent_frames = 0;
            if (!p->ops->begin(AITOY_ROUTE_BLE, true)) {
                (void)p->ops->end(false);
                if (p->ops->mic_hold) {
                    p->ops->mic_hold(false);   /* the mic never went live */
                }
                break;
            }
            p->state = AITOY_VOICE_CLIENT;
            set_mic(p, true);
            int64_t seen_us = end_us;
            if (p->ops->mic_seen && !p->ops->mic_seen(&seen_us)) {
                /* the mic dot never reached the panel: fail closed, nothing sent, as a press does */
                (void)p->ops->end(false);
                set_mic(p, false);
                p->unseen++;
                p->turn.kept = false;
                report(p);
                p->state = AITOY_VOICE_IDLE;
                break;
            }
            /* Unlike a press, which keeps its audio from the touch-down, the app's capture starts once the dot is on
             * the panel: nothing begun before it leaves, this frame and those queued meanwhile included. */
            p->client_from_us = seen_us;
            set_listening(p, true);
            break;
        }
        store(p, pcm, end_us);
        break;
    case AITOY_VOICE_PREROLL:
        store(p, pcm, end_us);
        if (p->held && end_us - p->down_us >= HOLD_US) {
            open_turn(p, end_us);
        }
        break;
    case AITOY_VOICE_TALKING:
        store(p, pcm, end_us);
        if (!talk_on(p) || !send(p, pcm)) {
            /* push-to-talk switched off (or went off as the frame went in: none of it kept), the client stopped it, or
             * the queue is full */
            end_turn(p, end_us, true);
        } else if (end_us - p->down_us >= CAP_US) {
            end_turn(p, end_us, true);   /* the cap: ends as a lift would, no post-roll */
        } else if (clip_ran_out(p)) {
            /* The clip's end is the release: button_up now, the post-roll's silence, then stop_mic. */
            gesture_up(p);
            p->up_us = end_us;
            p->state = AITOY_VOICE_POSTROLL;
        }
        break;
    case AITOY_VOICE_POSTROLL:
        store(p, pcm, end_us);
        if (end_us - AITOY_PTT_FRAME_US < p->up_us + POSTROLL_US) {
            if (!talk_on(p) || !send(p, pcm)) {
                end_turn(p, end_us, false);   /* push-to-talk off: the post-roll's end keeps none */
                break;
            }
        }
        if (end_us >= p->up_us + POSTROLL_US) {
            end_turn(p, end_us, false);
        }
        break;
    case AITOY_VOICE_CLIENT:
        if (end_us - AITOY_PTT_FRAME_US < p->client_from_us) {
            break;   /* begun before the mic dot was on the panel */
        }
        if (!send(p, pcm)) {
            end_client(p);   /* the client stopped it, or the link went */
        }
        break;
    case AITOY_VOICE_LATCHED:
        store(p, pcm, end_us);
        break;
    }
}

void aitoy_ptt_tick(aitoy_ptt_t *p, int64_t now_us)
{
    switch (p->state) {
    case AITOY_VOICE_PREROLL:
        if (p->held && now_us - p->down_us >= HOLD_US + AITOY_PTT_STALL_US) {
            open_turn(p, now_us);   /* no frames came: the turn opens with what there is */
        }
        break;
    case AITOY_VOICE_TALKING:
        if (now_us - p->last_frame_us >= AITOY_PTT_STALL_US && now_us - p->down_us >= AITOY_PTT_STALL_US) {
            end_turn(p, now_us, true);   /* the mic stopped */
        }
        break;
    case AITOY_VOICE_POSTROLL:
        if (now_us >= p->up_us + POSTROLL_US + AITOY_PTT_STALL_US) {
            end_turn(p, now_us, false);
        }
        break;
    case AITOY_VOICE_CLIENT:
        /* Its stop and a lost link reach audio(); capture_requested is only the admission check (it drops a request
         * not begun within the press's window, which an admitted capture outlasts). */
        if (now_us - p->last_frame_us >= AITOY_PTT_STALL_US) {
            end_client(p);   /* the mic stopped */
        }
        break;
    default:
        break;
    }
}
