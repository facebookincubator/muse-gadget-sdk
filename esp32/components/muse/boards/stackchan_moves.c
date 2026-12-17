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

#include "stackchan_moves.h"

#include <math.h>
#include <string.h>

/* The gestures, in steps and milliseconds. */
#define NOD_DIP        38     /* ~12 degrees down and back */
#define NOD_PERIOD     700
#define SHAKE_SWING    64     /* ~20 degrees each way */
#define SHAKE_PERIOD   900
#define AROUND_SWING   144    /* ~45 degrees each way */
#define AROUND_LIFT    19     /* ~6 degrees up at either side */
#define AROUND_PERIOD  3600
#define RAMP_MS        300    /* a gesture eases from where it starts onto its centre, and back at its end */

static const float TWO_PI = 6.28318531f;

static int clamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int rnd(float v)
{
    return (int)lroundf(v);
}

/* 0..1 to 0..1, slow at both ends. */
static float ease(float x)
{
    x = x < 0 ? 0 : (x > 1 ? 1 : x);
    return (1.0f - cosf(3.14159265f * x)) * 0.5f;
}

int sc_deg_to_steps(int deg)
{
    int x = deg * SC_STEPS_PER_5_DEG;
    return (x + (x < 0 ? -2 : 2)) / 5;   /* to the nearest */
}

static int period_ms(sc_move_kind_t kind)
{
    switch (kind) {
    case SC_MOVE_NOD: return NOD_PERIOD;
    case SC_MOVE_SHAKE: return SHAKE_PERIOD;
    case SC_MOVE_LOOK_AROUND: return AROUND_PERIOD;
    default: return 0;
    }
}

int sc_move_duration_ms(const sc_move_t *m)
{
    return m->kind == SC_MOVE_LOOK ? m->move_ms : m->count * period_ms(m->kind);
}

void sc_head_init(sc_head_plan_t *p, const sc_window_t *win)
{
    memset(p, 0, sizeof(*p));
    p->win = *win;
}

bool sc_head_push(sc_head_plan_t *p, sc_move_t m, int64_t now_us, int *starts_in_ms)
{
    if (p->n >= SC_MOVES_MAX) {
        return false;
    }
    if (m.kind == SC_MOVE_LOOK) {
        m.yaw = clamp(m.yaw, p->win.yaw.min, p->win.yaw.max);
        m.pitch = clamp(m.pitch, p->win.pitch.min, p->win.pitch.max);
        m.move_ms = m.move_ms < 1 ? 1 : m.move_ms;
        m.hold_ms = m.hold_ms < 0 ? 0 : m.hold_ms;
    } else {
        m.count = clamp(m.count, 1, 5);
    }
    /* When it starts: after what runs and waits before it, a look also after the hold of the look before it. */
    int64_t t = now_us, hold_end = p->owned && !p->blending ? p->hold_until_us : 0;
    if (p->running) {
        int64_t end = p->cur_start_us + (int64_t)sc_move_duration_ms(&p->cur) * 1000;
        t = end > now_us ? end : now_us;
        if (p->cur.kind == SC_MOVE_LOOK) {
            hold_end = t + (int64_t)p->cur.hold_ms * 1000;   /* from its end, or from now if that's overdue */
        }
    }
    for (int i = 0; i <= p->n; i++) {
        const sc_move_t *q = i < p->n ? &p->queue[(p->first + i) % SC_MOVES_MAX] : &m;
        if (q->kind == SC_MOVE_LOOK && hold_end > t) {
            t = hold_end;
        }
        if (i == p->n) {
            break;
        }
        t += (int64_t)sc_move_duration_ms(q) * 1000;
        if (q->kind == SC_MOVE_LOOK) {
            hold_end = t + (int64_t)q->hold_ms * 1000;
        }
    }
    p->queue[(p->first + p->n) % SC_MOVES_MAX] = m;
    p->n++;
    if (starts_in_ms) {
        *starts_in_ms = (int)((t - now_us) / 1000);
    }
    return true;
}

bool sc_head_has_room(const sc_head_plan_t *p)
{
    return p->n < SC_MOVES_MAX;
}

bool sc_head_needs_pose(const sc_head_plan_t *p)
{
    return !p->owned && !p->running && p->n > 0;
}

bool sc_head_busy(const sc_head_plan_t *p)
{
    return p->owned || p->running || p->n > 0;
}

/* The plan lets go of the head: what it held ends with it. */
static void let_go(sc_head_plan_t *p)
{
    p->owned = false;
    p->blending = false;
    p->hold_until_us = 0;
}

void sc_head_cancel(sc_head_plan_t *p)
{
    p->n = 0;
    p->running = false;
    let_go(p);
}

/* The next waiting move starts from (yaw, pitch). */
static void start_next(sc_head_plan_t *p, int64_t now_us, int yaw, int pitch)
{
    const sc_window_t *w = &p->win;
    p->cur = p->queue[p->first];
    p->first = (p->first + 1) % SC_MOVES_MAX;
    p->n--;
    p->running = true;
    p->owned = true;
    p->blending = false;
    p->starts++;
    p->cur_start_us = now_us;
    p->from_yaw = clamp(yaw, w->yaw.min, w->yaw.max);
    p->from_pitch = clamp(pitch, w->pitch.min, w->pitch.max);
    /* A gesture plays around a centre with room for its whole swing. */
    p->base_yaw = p->from_yaw;
    p->base_pitch = p->from_pitch;
    switch (p->cur.kind) {
    case SC_MOVE_NOD:
        p->base_pitch = clamp(p->from_pitch, w->pitch.min + NOD_DIP, w->pitch.max);
        break;
    case SC_MOVE_SHAKE:
        p->base_yaw = clamp(p->from_yaw, w->yaw.min + SHAKE_SWING, w->yaw.max - SHAKE_SWING);
        break;
    case SC_MOVE_LOOK_AROUND:
        p->base_yaw = clamp(p->from_yaw, w->yaw.min + AROUND_SWING, w->yaw.max - AROUND_SWING);
        p->base_pitch = clamp(p->from_pitch, w->pitch.min, w->pitch.max - AROUND_LIFT);
        break;
    default:
        break;
    }
}

/* The running move's pose, elapsed_ms into it. */
static void pose_at(const sc_head_plan_t *p, float elapsed_ms, int *yaw, int *pitch)
{
    const sc_move_t *m = &p->cur;
    if (m->kind == SC_MOVE_LOOK) {
        float k = ease(elapsed_ms / (float)m->move_ms);
        *yaw = rnd(p->from_yaw + (m->yaw - p->from_yaw) * k);
        *pitch = rnd(p->from_pitch + (m->pitch - p->from_pitch) * k);
        return;
    }
    float phase = TWO_PI * elapsed_ms / (float)period_ms(m->kind);
    float y = (float)p->base_yaw, q = (float)p->base_pitch;
    switch (m->kind) {
    case SC_MOVE_NOD:
        q -= NOD_DIP * (1.0f - cosf(phase)) * 0.5f;
        break;
    case SC_MOVE_SHAKE:
        y += SHAKE_SWING * sinf(phase);
        break;
    case SC_MOVE_LOOK_AROUND: {
        float s = sinf(phase);
        y += AROUND_SWING * s;
        q += AROUND_LIFT * s * s;
        break;
    }
    default:
        break;
    }
    /* From where it started onto its centre over the first RAMP_MS, and back over the last. */
    float left_ms = (float)sc_move_duration_ms(m) - elapsed_ms;
    float rest = elapsed_ms < RAMP_MS ? 1.0f - elapsed_ms / RAMP_MS : (left_ms < RAMP_MS ? 1.0f - left_ms / RAMP_MS : 0.0f);
    y += (p->from_yaw - p->base_yaw) * rest;
    q += (p->from_pitch - p->base_pitch) * rest;
    *yaw = clamp(rnd(y), p->win.yaw.min, p->win.yaw.max);
    *pitch = clamp(rnd(q), p->win.pitch.min, p->win.pitch.max);
}

bool sc_head_step(sc_head_plan_t *p, int64_t now_us, int head_yaw, int head_pitch, int auto_yaw, int auto_pitch,
                  int *yaw, int *pitch)
{
    for (;;) {
        /* A look waits out the hold of the look before it; a gesture plays in it. */
        if (!p->running && p->n > 0 &&
            !(p->owned && !p->blending && now_us < p->hold_until_us &&
              p->queue[p->first].kind == SC_MOVE_LOOK)) {
            if (p->owned) {
                start_next(p, now_us, p->out_yaw, p->out_pitch);   /* on from Muse's last pose */
            } else {
                start_next(p, now_us, head_yaw, head_pitch);
            }
        }
        if (!p->running) {
            break;
        }
        int64_t elapsed_us = now_us - p->cur_start_us;
        int64_t duration_us = (int64_t)sc_move_duration_ms(&p->cur) * 1000;
        if (elapsed_us < duration_us) {
            pose_at(p, elapsed_us / 1000.0f, &p->out_yaw, &p->out_pitch);
            *yaw = p->out_yaw;
            *pitch = p->out_pitch;
            return true;
        }
        /* Done: a look leaves its goal and starts its hold; a gesture ends where it started, in the hold before
         * it. The hold counts from this step, which gives the last pose. */
        p->running = false;
        if (p->cur.kind == SC_MOVE_LOOK) {
            p->pose_yaw = p->cur.yaw;
            p->pose_pitch = p->cur.pitch;
            p->hold_until_us = now_us + (int64_t)p->cur.hold_ms * 1000;
        } else {
            p->pose_yaw = p->from_yaw;
            p->pose_pitch = p->from_pitch;
        }
        p->out_yaw = p->pose_yaw;
        p->out_pitch = p->pose_pitch;
    }
    if (!p->owned) {
        return false;
    }
    if (!p->blending && now_us < p->hold_until_us) {
        *yaw = p->out_yaw = p->pose_yaw;
        *pitch = p->out_pitch = p->pose_pitch;
        return true;
    }
    if (!p->blending) {
        p->blending = true;
        p->blend_start_us = now_us;
    }
    float k = (now_us - p->blend_start_us) / (SC_BLEND_MS * 1000.0f);
    if (k >= 1.0f) {
        let_go(p);
        return false;
    }
    float e = ease(k);
    p->out_yaw = rnd(p->pose_yaw + (auto_yaw - p->pose_yaw) * e);
    p->out_pitch = rnd(p->pose_pitch + (auto_pitch - p->pose_pitch) * e);
    *yaw = p->out_yaw;
    *pitch = p->out_pitch;
    return true;
}

void sc_light_set(sc_light_t *l, uint8_t r, uint8_t g, uint8_t b, int hold_ms, int64_t now_us)
{
    if (hold_ms <= 0) {
        sc_light_cancel(l);
        return;
    }
    l->on = true;
    l->shown = false;
    l->ended = false;
    l->r = r;
    l->g = g;
    l->b = b;
    l->until_us = now_us + (int64_t)hold_ms * 1000;
}

sc_light_step_t sc_light_step(sc_light_t *l, int64_t now_us, uint8_t rgb[3])
{
    if (l->on && now_us >= l->until_us) {
        sc_light_cancel(l);
    }
    if (!l->on) {
        if (l->ended) {
            l->ended = false;
            return SC_LIGHT_END;
        }
        return SC_LIGHT_NONE;
    }
    rgb[0] = l->r;
    rgb[1] = l->g;
    rgb[2] = l->b;
    if (!l->shown) {
        l->shown = true;
        return SC_LIGHT_SHOW;
    }
    return SC_LIGHT_HOLD;
}

void sc_light_cancel(sc_light_t *l)
{
    if (l->on) {
        l->on = false;
        l->ended = true;
    }
}

void sc_light_redraw(sc_light_t *l)
{
    if (l->on) {
        l->shown = false;
    }
}
