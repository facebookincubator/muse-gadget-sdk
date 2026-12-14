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
 * LVGL's callbacks for apps: events (lv_obj_add_event_cb), timers
 * (lv_timer_create) and animations (lv_anim_t).
 *
 * LVGL calls back on its own task, and the app runs on the app task, so
 * each callback is kept here (what the event, timer or animation step was)
 * and run on the app's next turn, through the app's gadget_lvgl_support.c
 * trampolines (gadget_lvgl_cb1/cb2, which call the app's function pointer).
 * An event's getters (lv_event_get_code, lv_indev_get_point...) read what was
 * kept; it's too late to stop or change the event. LVGL's own functions
 * passed as an animation's exec_cb (lv_obj_set_x) or path_cb
 * (lv_anim_path_ease_out) run on LVGL's task, so animations stay smooth.
 *
 * Each object, timer or animation the gadget hands LVGL is one of its own:
 * an app's timer, animation and event handles are slots here, checked on
 * every use, and an object deleted, a timer done or an animation ended
 * leaves nothing behind that LVGL or the app can reach.
 */

#include <string.h>

#include "esp_log.h"
#include "lvgl.h"
#include "muse_apps_lvgl_priv.h"
#include "muse_apps_priv.h"
#include "muse_apps_ui_priv.h"
#include "src/misc/lv_timer_private.h"   /* a timer's repeat count, for auto-delete */
#include "wasm_export.h"

static const char *TAG = "muse.apps.lvgl";

#define MAX_REGS 128    /* lv_obj_add_event_cb registrations */
#define MAX_TIMERS 16
#define MAX_TMPLS 16    /* lv_anim_t's set up (by address) */
#define MAX_ANIMS 32    /* animations running, or with callbacks to come */
#define QUEUE_LEN 64    /* callbacks waiting for the app's turn */

typedef struct {
    lv_event_dsc_t *dsc;   /* NULL: free */
    int32_t obj;           /* the object's handle */
    uint32_t cb, user_data, filter;
    uint16_t gen;
} reg_t;

typedef struct {
    lv_timer_t *t;   /* NULL: free */
    uint32_t cb, user_data;
    bool auto_delete, pending;
    bool running;    /* its callback is running (without LVGL's lock) */
    uint16_t gen;
} timer_rec_t;

/* What an animation calls, beside LVGL's lv_anim_t. */
typedef struct {
    uint32_t var, exec, custom_exec, start_cb, completed_cb, deleted_cb;
    const muse_lvgl_fn_t *exec_fn;   /* exec is one of LVGL's functions: runs on LVGL's task */
} anim_calls_t;

typedef struct {
    uint32_t app;   /* the app's lv_anim_t's address; 0: free */
    lv_anim_t a;    /* times, values, repeats, path, user data */
    anim_calls_t c;
} tmpl_t;

typedef struct {
    bool used;
    lv_anim_t *running;   /* NULL once LVGL ended or deleted it */
    lv_anim_t copy;       /* as it was at its last callback: getters after it ended */
    anim_calls_t c;
    uint8_t pending;      /* callbacks waiting that name it */
    bool exec_queued;     /* an app exec_cb is waiting: only the latest value counts */
    bool finished;        /* LVGL ran it to its end: its last value is still the app's to apply */
    bool doomed;          /* its exec failed inside lv_anim_start: deleted once that returns */
    int32_t value;
    uint16_t gen;
} anim_rec_t;

enum { Q_EVENT = 1, Q_TIMER, Q_EXEC, Q_CUSTOM_EXEC, Q_START, Q_COMPLETED, Q_DELETED };

/* A callback waiting, with what LVGL gave it then. */
typedef struct {
    uint8_t kind, idx;
    uint16_t gen;
    uint32_t code, user_data;
    int32_t target, current, value;
    uint32_t key;
    int32_t rotary;
    lv_point_t point, vect;
    uint8_t gesture, scroll_dir;
    bool has_indev;
    uint16_t prev_state;
} q_t;

typedef struct {
    wasm_module_inst_t inst;
    wasm_function_inst_t cb1, cb2;   /* gadget_lvgl_cb1(fn, a), gadget_lvgl_cb2(fn, a, b) */
    bool closing;
    reg_t regs[MAX_REGS];
    timer_rec_t timers[MAX_TIMERS];
    tmpl_t tmpls[MAX_TMPLS];
    anim_rec_t anims[MAX_ANIMS];
    q_t queue[QUEUE_LEN];
    int q_head, q_len;
    uint32_t dropped;
    const q_t *cur;      /* the event running, its handles */
    uint32_t cur_event, cur_indev, serial;
} cb_t;

static cb_t *s_cb;

static cb_t *state(void)
{
    if (!s_cb) {
        s_cb = muse_apps_calloc(1, sizeof(cb_t));
    }
    return s_cb;
}

/* ---- Handles ---- */

static uint32_t handle(uint32_t tag, int idx, uint16_t gen)
{
    return tag | (uint32_t)gen << 8 | (uint32_t)idx;
}

/* The slot a handle names (idx < n), if its generation is current; -1 if not. */
static int slot_of(uint32_t h, uint32_t tag, int n)
{
    if ((h & MUSE_LVGL_TAG_MASK) != tag || (int)(h & 0xFF) >= n) {
        return -1;
    }
    return (int)(h & 0xFF);
}

static uint16_t next_gen(uint16_t gen)
{
    return (uint16_t)(gen == 0xFFFF ? 1 : gen + 1);
}

/* ---- The queue (LVGL's lock held: LVGL's task, or the app's in a call) ---- */

/* False if it was dropped: the caller marks nothing pending for it. */
static bool push(const q_t *q)
{
    cb_t *s = s_cb;
    if (!s || s->closing) {
        return false;
    }
    if (s->q_len == QUEUE_LEN) {
        if (!s->dropped++) {
            ESP_LOGW(TAG, "the app's LVGL callbacks are %d behind: dropping", QUEUE_LEN);
        }
        return false;
    }
    s->queue[(s->q_head + s->q_len++) % QUEUE_LEN] = *q;
    if (s->q_len == 1) {
        muse_apps_wake();
    }
    return true;
}

/* The event that came last again (a held press, a scroll): only the latest counts. */
static bool repeat_of_last(const q_t *q)
{
    cb_t *s = s_cb;
    if (!s || !s->q_len) {
        return false;
    }
    q_t *last = &s->queue[(s->q_head + s->q_len - 1) % QUEUE_LEN];
    if (last->kind != Q_EVENT || last->idx != q->idx || last->gen != q->gen || last->code != q->code) {
        return false;
    }
    *last = *q;
    return true;
}

/* ---- Events ---- */

/* Events a callback after LVGL's can use: input, values, changes, deletion,
 * and the app's own. Not drawing, hit tests or sizes, which LVGL needs
 * answered while it asks. */
static bool deliverable(uint32_t code)
{
    return (code >= LV_EVENT_PRESSED && code <= LV_EVENT_HOVER_LEAVE && code != LV_EVENT_HIT_TEST) ||
           (code >= LV_EVENT_VALUE_CHANGED && code <= LV_EVENT_UNCHECKED) || code == LV_EVENT_DELETE ||
           code == LV_EVENT_CHILD_CHANGED || code == LV_EVENT_CHILD_CREATED || code == LV_EVENT_CHILD_DELETED ||
           code == LV_EVENT_SIZE_CHANGED || code == LV_EVENT_STYLE_CHANGED || code == LV_EVENT_LAYOUT_CHANGED ||
           (code >= LV_EVENT_LAST && code <= LV_EVENT_LAST_CUSTOM);
}

/* Codes an app may send itself: no parameter, nothing the gadget relies on. */
static bool sendable(uint32_t code)
{
    switch (code) {
    case LV_EVENT_PRESSED:
    case LV_EVENT_RELEASED:
    case LV_EVENT_CLICKED:
    case LV_EVENT_SHORT_CLICKED:
    case LV_EVENT_LONG_PRESSED:
    case LV_EVENT_VALUE_CHANGED:
    case LV_EVENT_REFRESH:
    case LV_EVENT_READY:
    case LV_EVENT_CANCEL:
    case LV_EVENT_FOCUSED:
    case LV_EVENT_DEFOCUSED: return true;
    default: return code >= LV_EVENT_LAST && code <= LV_EVENT_LAST_CUSTOM;
    }
}

static bool repeats(uint32_t code)
{
    return code == LV_EVENT_PRESSING || code == LV_EVENT_SCROLL || code == LV_EVENT_HOVER_OVER ||
           code == LV_EVENT_SIZE_CHANGED || code == LV_EVENT_STYLE_CHANGED || code == LV_EVENT_LAYOUT_CHANGED ||
           code == LV_EVENT_CHILD_CHANGED;
}

static void on_event(lv_event_t *e)
{
    cb_t *s = s_cb;
    reg_t *r = lv_event_get_user_data(e);
    if (!s || r < s->regs || r >= s->regs + MAX_REGS || !r->dsc) {
        return;
    }
    uint32_t code = lv_event_get_code(e) & ~LV_EVENT_PREPROCESS;
    if (!deliverable(code)) {
        return;
    }
    lv_obj_t *target = lv_event_get_target_obj(e);
    q_t q = {.kind = Q_EVENT, .idx = (uint8_t)(r - s->regs), .gen = r->gen, .code = code, .current = r->obj,
             .user_data = r->user_data, .target = muse_apps_ui_handle(target)};
    if (!q.target && target == lv_event_get_current_target_obj(e)) {
        q.target = r->obj;   /* being deleted: the table let go of it first */
    }
    lv_indev_t *indev = lv_indev_active();
    if (indev) {
        q.has_indev = true;
        lv_indev_get_point(indev, &q.point);
        lv_indev_get_vect(indev, &q.vect);
        q.gesture = (uint8_t)lv_indev_get_gesture_dir(indev);
        q.scroll_dir = (uint8_t)lv_indev_get_scroll_dir(indev);
        q.key = lv_indev_get_key(indev);
    }
    if (code == LV_EVENT_KEY) {
        q.key = lv_event_get_key(e);
    } else if (code == LV_EVENT_ROTARY) {
        q.rotary = lv_event_get_rotary_diff(e);
    } else if (code == LV_EVENT_STATE_CHANGED) {
        q.prev_state = lv_event_get_prev_state(e);
    }
    if (!repeats(code) || !repeat_of_last(&q)) {
        push(&q);
    }
}

static bool queued(cb_t *s, int idx, uint16_t gen)
{
    for (int k = 0; k < s->q_len; k++) {
        const q_t *q = &s->queue[(s->q_head + k) % QUEUE_LEN];
        if (q->kind == Q_EVENT && q->idx == idx && q->gen == gen) {
            return true;
        }
    }
    return false;
}

/* Frees registrations whose object has gone (LVGL freed their dsc with it),
 * once their last events (the deletion) have run. */
static void forget_dead_regs(cb_t *s)
{
    for (int i = 0; i < MAX_REGS; i++) {
        if (s->regs[i].dsc && !muse_apps_ui_obj(s->regs[i].obj) && !queued(s, i, s->regs[i].gen)) {
            s->regs[i].dsc = NULL;
            s->regs[i].gen = next_gen(s->regs[i].gen);
        }
    }
}

static void unregister(cb_t *s, reg_t *r)
{
    lv_obj_t *o = muse_apps_ui_obj(r->obj);
    if (o) {
        lv_obj_remove_event_dsc(o, r->dsc);
    }
    r->dsc = NULL;
    r->gen = next_gen(r->gen);
    (void)s;
}

/* ---- Timers ---- */

static void timer_free(timer_rec_t *m);

static void on_timer(lv_timer_t *t)
{
    cb_t *s = s_cb;
    timer_rec_t *m = lv_timer_get_user_data(t);
    if (!s || m < s->timers || m >= s->timers + MAX_TIMERS || m->t != t) {
        return;
    }
    q_t q = {.kind = Q_TIMER, .idx = (uint8_t)(m - s->timers), .gen = m->gen};
    if (!m->pending && m->cb) {
        m->pending = push(&q);
    }
    /* Its last run with nothing queued (no callback, or the queue full) and
     * no callback running: nothing would free it, as LVGL deletes such a
     * timer. A running one's dispatch frees it after. */
    if (!m->pending && !m->running && m->auto_delete && t->repeat_count == 0) {
        timer_free(m);
    }
}

static void timer_free(timer_rec_t *m)
{
    if (m->t) {
        lv_timer_delete(m->t);
    }
    m->t = NULL;
    m->pending = false;
    m->gen = next_gen(m->gen);
}

lv_timer_t *muse_apps_lvgl_timer(uint32_t h)
{
    int i = slot_of(h, MUSE_LVGL_TAG_TIMER, MAX_TIMERS);
    if (i < 0 || !s_cb || !s_cb->timers[i].t || s_cb->timers[i].gen != (uint16_t)(h >> 8)) {
        return NULL;
    }
    return s_cb->timers[i].t;
}

static timer_rec_t *timer_arg(uint32_t h)
{
    return muse_apps_lvgl_timer(h) ? &s_cb->timers[h & 0xFF] : NULL;
}

/* ---- Animations ---- */

static anim_rec_t *rec_of(void *var)
{
    cb_t *s = s_cb;
    anim_rec_t *r = var;
    return s && r >= s->anims && r < s->anims + MAX_ANIMS && r->used ? r : NULL;
}

static uint32_t anim_handle(const anim_rec_t *r)
{
    return handle(MUSE_LVGL_TAG_ANIM, (int)(r - s_cb->anims), r->gen);
}

static void rec_free_if_done(anim_rec_t *r)
{
    if (!r->running && !r->pending) {
        r->used = false;
        r->gen = next_gen(r->gen);
    }
}

static bool queue_anim(anim_rec_t *r, uint8_t kind)
{
    q_t q = {.kind = kind, .idx = (uint8_t)(r - s_cb->anims), .gen = r->gen};
    if (!push(&q)) {
        return false;
    }
    r->pending++;
    return true;
}

static void anim_exec(void *var, int32_t v)
{
    anim_rec_t *r = rec_of(var);
    if (!r || !r->running) {
        return;
    }
    if (r->c.exec_fn) {
        uint64_t raw[MUSE_LVGL_MAX_ARGS + 1] = {r->c.var, (uint32_t)v};
        if (!muse_apps_lvgl_soft_call(s_cb->inst, r->c.exec_fn, raw)) {
            if (r->running == (lv_anim_t *)1) {
                r->doomed = true;   /* inside lv_anim_start, which still uses it */
            } else {
                lv_anim_delete(r, NULL);   /* its object went, or the call doesn't take (var, value) */
            }
        }
        return;
    }
    r->value = v;
    if (r->c.exec && !r->exec_queued) {
        r->exec_queued = queue_anim(r, Q_EXEC);
    }
}

static void anim_custom_exec(lv_anim_t *a, int32_t v)
{
    anim_rec_t *r = rec_of(a->var);
    if (r && r->c.custom_exec && !r->exec_queued) {
        r->value = v;
        r->copy = *a;
        r->exec_queued = queue_anim(r, Q_CUSTOM_EXEC);
    } else if (r) {
        r->value = v;
    }
}

static void anim_started(lv_anim_t *a)
{
    anim_rec_t *r = rec_of(a->var);
    if (r && r->c.start_cb) {
        r->copy = *a;
        queue_anim(r, Q_START);
    }
}

static void anim_completed(lv_anim_t *a)
{
    anim_rec_t *r = rec_of(a->var);
    if (r) {
        r->copy = *a;
        r->finished = true;
        if (r->c.completed_cb) {
            queue_anim(r, Q_COMPLETED);
        }
    }
}

static void anim_deleted(lv_anim_t *a)
{
    anim_rec_t *r = rec_of(a->var);
    if (!r) {
        return;
    }
    r->copy = *a;
    r->running = NULL;
    if (r->c.deleted_cb) {
        queue_anim(r, Q_DELETED);
    }
    rec_free_if_done(r);
}

lv_anim_t *muse_apps_lvgl_anim(uint32_t v)
{
    cb_t *s = s_cb;
    if (!s) {
        return NULL;
    }
    int i = slot_of(v, MUSE_LVGL_TAG_ANIM, MAX_ANIMS);
    if (i >= 0) {
        anim_rec_t *r = &s->anims[i];
        return r->used && r->gen == (uint16_t)(v >> 8) ? (r->running ? r->running : &r->copy) : NULL;
    }
    for (int k = 0; v && k < MAX_TMPLS; k++) {
        if (s->tmpls[k].app == v) {
            return &s->tmpls[k].a;
        }
    }
    return NULL;
}

/* The calls of an app's lv_anim_t: a template it set up, or one that ran. */
static anim_calls_t *calls_of(uint32_t v)
{
    cb_t *s = s_cb;
    int i = slot_of(v, MUSE_LVGL_TAG_ANIM, MAX_ANIMS);
    if (s && i >= 0) {
        return s->anims[i].used && s->anims[i].gen == (uint16_t)(v >> 8) ? &s->anims[i].c : NULL;
    }
    for (int k = 0; s && v && k < MAX_TMPLS; k++) {
        if (s->tmpls[k].app == v) {
            return &s->tmpls[k].c;
        }
    }
    return NULL;
}

/* Running animations of var (and exec, if not 0): each one LVGL runs for the app. */
static int delete_anims(uint32_t var, uint32_t exec, bool all)
{
    int n = 0;
    for (int i = 0; s_cb && i < MAX_ANIMS; i++) {
        anim_rec_t *r = &s_cb->anims[i];
        if (r->used && r->running &&
            (all || (r->c.var == var && (!exec || r->c.exec == exec || r->c.custom_exec == exec)))) {
            lv_anim_delete(r, NULL);
            n++;
        }
    }
    return n;
}

/* As LVGL deletes an object's animations with it: an app's exec_cb never sees the object gone. */
void muse_apps_lvgl_object_gone(int32_t handle)
{
    for (int i = 0; s_cb && i < MAX_ANIMS; i++) {
        anim_rec_t *r = &s_cb->anims[i];
        if (r->used && r->c.var == (uint32_t)handle) {
            r->finished = false;   /* a last value waiting has nothing to go to */
            if (r->running) {
                lv_anim_delete(r, NULL);
            }
        }
    }
}

/* ---- Calls by hand ---- */

static void ret_u32(uint64_t *raw, uint32_t v)
{
    *(uint32_t *)raw = v;
}

/* The event running, if e is its handle. */
static const q_t *event_arg(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint32_t e)
{
    if (!s_cb || !s_cb->cur || e != s_cb->cur_event) {
        muse_apps_lvgl_fail(inst, f, "0x%x isn't the event whose callback is running", (unsigned)e);
        return NULL;
    }
    return s_cb->cur;
}

static const q_t *indev_arg(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint32_t indev)
{
    if (!s_cb || !s_cb->cur || !s_cb->cur->has_indev || indev != s_cb->cur_indev) {
        muse_apps_lvgl_fail(inst, f, "0x%x isn't the input device of the event running", (unsigned)indev);
        return NULL;
    }
    return s_cb->cur;
}

static bool have_trampolines(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint32_t cb)
{
    if (cb && (!s_cb->cb1 || !s_cb->cb2)) {
        muse_apps_lvgl_fail(inst, f, "callbacks need the SDK's gadget_lvgl_support.c: build with build.py");
        return false;
    }
    return true;
}

static void anim_special(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint64_t *raw)
{
    cb_t *s = s_cb;
    uint32_t a0 = (uint32_t)raw[0], a1 = (uint32_t)raw[1];
    if (f->special == LS_ANIM_INIT) {
        if (!muse_apps_lvgl_app_bytes(inst, a0, 4)) {
            muse_apps_lvgl_fail(inst, f, "0x%x isn't in the app's memory", (unsigned)a0);
            return;
        }
        tmpl_t *t = NULL, *spare = NULL;
        for (int k = 0; k < MAX_TMPLS && !t; k++) {
            t = s->tmpls[k].app == a0 ? &s->tmpls[k] : NULL;
            spare = spare || s->tmpls[k].app ? spare : &s->tmpls[k];
        }
        t = t ? t : spare;
        if (!t) {
            muse_apps_lvgl_fail(inst, f, "more than %d lv_anim_t set up", MAX_TMPLS);
            return;
        }
        t->app = a0;
        lv_anim_init(&t->a);
        t->c = (anim_calls_t){0};
        return;
    }
    if (f->special == LS_ANIM_START || f->special == LS_ANIM_DELETE || f->special == LS_ANIM_DELETE_ALL ||
        f->special == LS_ANIM_GET) {
        if (f->special == LS_ANIM_DELETE_ALL) {
            delete_anims(0, 0, true);
            return;
        }
        if (f->special == LS_ANIM_DELETE) {
            int n = delete_anims(a0, a1, false);
            lv_obj_t *o = muse_apps_ui_obj((int32_t)a0);
            if (o && !a1) {
                n += lv_anim_delete(o, NULL);   /* LVGL's own on it too: lv_obj_fade_in, scrolling */
            }
            ret_u32(raw, n > 0);
            return;
        }
        if (f->special == LS_ANIM_GET) {
            uint32_t h = 0;
            for (int i = 0; i < MAX_ANIMS && !h; i++) {
                anim_rec_t *r = &s->anims[i];
                h = r->used && r->running && r->c.var == a0 && (!a1 || r->c.exec == a1 || r->c.custom_exec == a1)
                        ? anim_handle(r)
                        : 0;
            }
            ret_u32(raw, h);
            return;
        }
        lv_anim_t *a = muse_apps_lvgl_anim(a0);
        anim_calls_t *c = calls_of(a0);
        if (!a || !c) {
            muse_apps_lvgl_fail(inst, f, "0x%x isn't an animation lv_anim_init set up", (unsigned)a0);
            return;
        }
        if (!have_trampolines(inst, f, c->custom_exec | c->start_cb | c->completed_cb | c->deleted_cb |
                                           (c->exec_fn ? 0 : c->exec))) {
            return;
        }
        anim_calls_t calls = *c;   /* a may go below: a running one replaced */
        lv_anim_t tmp = *a;
        if (tmp.early_apply && (calls.exec || calls.custom_exec)) {
            delete_anims(calls.var, calls.exec ? calls.exec : calls.custom_exec, false);   /* as LVGL replaces one */
        }
        anim_rec_t *r = NULL;
        for (int i = 0; i < MAX_ANIMS && !r; i++) {
            r = s->anims[i].used ? NULL : &s->anims[i];
        }
        if (!r) {
            muse_apps_lvgl_fail(inst, f, "more than %d animations", MAX_ANIMS);
            return;
        }
        *r = (anim_rec_t){.used = true, .c = calls, .gen = r->gen ? r->gen : 1};
        tmp.var = r;
        tmp.exec_cb = calls.exec ? anim_exec : NULL;
        tmp.custom_exec_cb = calls.custom_exec ? anim_custom_exec : NULL;
        tmp.start_cb = anim_started;
        tmp.completed_cb = anim_completed;
        tmp.deleted_cb = anim_deleted;
        tmp.get_value_cb = NULL;
        r->copy = tmp;
        r->running = (lv_anim_t *)1;   /* early_apply runs exec now: it's live */
        r->running = lv_anim_start(&tmp);
        if (r->running && r->doomed) {
            lv_anim_delete(r, NULL);   /* its first step failed */
            ret_u32(raw, 0);
            return;
        }
        if (!r->running) {
            r->used = false;
            ret_u32(raw, 0);
            return;
        }
        ret_u32(raw, anim_handle(r));
        return;
    }
    lv_anim_t *a = muse_apps_lvgl_anim(a0);
    anim_calls_t *c = calls_of(a0);
    if (!a || !c) {
        muse_apps_lvgl_fail(inst, f, "0x%x isn't an animation lv_anim_init set up", (unsigned)a0);
        return;
    }
    switch (f->special) {
    case LS_ANIM_SET_VAR: c->var = a1; return;
    case LS_ANIM_SET_EXEC: {
        const muse_lvgl_fn_t *fn = muse_apps_lvgl_slot_fn(a1);
        c->exec = a1;
        c->exec_fn = muse_apps_lvgl_exec_ok(fn) ? fn : NULL;   /* else it's called on the app's turn */
        return;
    }
    case LS_ANIM_SET_CUSTOM_EXEC: c->custom_exec = a1; return;
    case LS_ANIM_SET_PATH: {
        const muse_lvgl_fn_t *fn = muse_apps_lvgl_slot_fn(a1);
        if (a1 && (!fn || strncmp(fn->name, "lv_anim_path_", 13))) {
            muse_apps_lvgl_fail(inst, f, "a path must be one of LVGL's lv_anim_path_* functions");
            return;
        }
        a->path_cb = fn ? (lv_anim_path_cb_t)fn->fn : lv_anim_path_linear;
        return;
    }
    case LS_ANIM_SET_START_CB: c->start_cb = a1; return;
    case LS_ANIM_SET_COMPLETED_CB: c->completed_cb = a1; return;
    case LS_ANIM_SET_DELETED_CB: c->deleted_cb = a1; return;
    case LS_ANIM_SET_GET_VALUE:
        if (a1) {
            muse_apps_lvgl_fail(inst, f, "get_value callbacks aren't served");
        }
        return;
    case LS_ANIM_SET_USER_DATA: a->user_data = (void *)(uintptr_t)a1; return;
    case LS_ANIM_GET_USER_DATA: ret_u32(raw, (uint32_t)(uintptr_t)a->user_data); return;
    case LS_ANIM_DELETE_VAR:   /* lv_obj_delete_anim_completed_cb(a): a's object, if it's still there */
        if (muse_apps_ui_obj((int32_t)c->var) && gadget_ui_delete(NULL, (int32_t)c->var) < 0) {
            muse_apps_lvgl_fail(inst, f, "the app's screen stays where the gadget put it");
        }
        return;
    default: muse_apps_lvgl_fail(inst, f, "not served"); return;
    }
}

void muse_apps_lvgl_cb_special(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint64_t *raw)
{
    cb_t *s = state();
    if (!s) {
        muse_apps_lvgl_fail(inst, f, "out of memory");
        return;
    }
    s->inst = inst;
    uint32_t a0 = (uint32_t)raw[0], a1 = (uint32_t)raw[1], a2 = (uint32_t)raw[2], a3 = (uint32_t)raw[3];
    const q_t *q;
    switch (f->special) {
    /* ---- Events ---- */
    case LS_ADD_EVENT: {
        lv_obj_t *o = muse_apps_ui_obj((int32_t)a0);
        uint32_t filter = a2 & ~LV_EVENT_PREPROCESS;
        if (!o) {
            muse_apps_lvgl_fail(inst, f, "0x%x isn't a live object", (unsigned)a0);
            return;
        }
        if (!a1 || !have_trampolines(inst, f, a1)) {
            if (!a1) {
                muse_apps_lvgl_fail(inst, f, "no callback");
            }
            return;
        }
        if (filter != LV_EVENT_ALL && !deliverable(filter)) {
            muse_apps_lvgl_fail(inst, f, "event %u needs an answer while LVGL asks: not served", (unsigned)filter);
            return;
        }
        reg_t *r = NULL;
        for (int pass = 0; pass < 2 && !r; pass++) {
            if (pass) {
                forget_dead_regs(s);
            }
            for (int i = 0; i < MAX_REGS && !r; i++) {
                r = s->regs[i].dsc ? NULL : &s->regs[i];
            }
        }
        if (!r) {
            muse_apps_lvgl_fail(inst, f, "more than %d event callbacks", MAX_REGS);
            return;
        }
        r->gen = r->gen ? r->gen : 1;
        r->obj = (int32_t)a0;
        r->cb = a1;
        r->filter = filter;
        r->user_data = a3;
        r->dsc = lv_obj_add_event_cb(o, on_event, (lv_event_code_t)filter, r);
        ret_u32(raw, r->dsc ? handle(MUSE_LVGL_TAG_DSC, (int)(r - s->regs), r->gen) : 0);
        return;
    }
    case LS_REMOVE_EVENT_CB:
    case LS_REMOVE_EVENT_CB_UD: {
        uint32_t n = 0;
        for (int i = 0; i < MAX_REGS; i++) {
            reg_t *r = &s->regs[i];
            if (r->dsc && r->obj == (int32_t)a0 && r->cb == a1 &&
                (f->special == LS_REMOVE_EVENT_CB || r->user_data == a2)) {
                unregister(s, r);
                n++;
            }
        }
        ret_u32(raw, n);
        return;
    }
    case LS_REMOVE_EVENT_DSC: {
        int i = slot_of(a1, MUSE_LVGL_TAG_DSC, MAX_REGS);
        reg_t *r = i >= 0 ? &s->regs[i] : NULL;
        bool ok = r && r->dsc && r->gen == (uint16_t)(a1 >> 8) && r->obj == (int32_t)a0 && muse_apps_ui_obj(r->obj);
        if (ok) {
            unregister(s, r);
        }
        ret_u32(raw, ok);
        return;
    }
    case LS_SEND_EVENT: {
        lv_obj_t *o = muse_apps_ui_obj((int32_t)a0);
        if (!o) {
            muse_apps_lvgl_fail(inst, f, "0x%x isn't a live object", (unsigned)a0);
            return;
        }
        if (a2 || !sendable(a1)) {
            muse_apps_lvgl_fail(inst, f, "only input, value and the app's own events, without a parameter");
            return;
        }
        ret_u32(raw, lv_obj_send_event(o, (lv_event_code_t)a1, NULL));
        return;
    }
    case LS_EV_CODE:
        if ((q = event_arg(inst, f, a0))) {
            ret_u32(raw, q->code);
        }
        return;
    case LS_EV_TARGET:
        if ((q = event_arg(inst, f, a0))) {
            ret_u32(raw, (uint32_t)q->target);
        }
        return;
    case LS_EV_CURRENT:
        if ((q = event_arg(inst, f, a0))) {
            ret_u32(raw, (uint32_t)q->current);
        }
        return;
    case LS_EV_USER_DATA:
        if ((q = event_arg(inst, f, a0))) {
            ret_u32(raw, q->user_data);
        }
        return;
    case LS_EV_PARAM:
        if (event_arg(inst, f, a0)) {
            ret_u32(raw, 0);   /* LVGL's, in LVGL's memory */
        }
        return;
    case LS_EV_KEY:
        if ((q = event_arg(inst, f, a0))) {
            ret_u32(raw, q->key);
        }
        return;
    case LS_EV_ROTARY:
        if ((q = event_arg(inst, f, a0))) {
            ret_u32(raw, (uint32_t)q->rotary);
        }
        return;
    case LS_EV_INDEV:
        if ((q = event_arg(inst, f, a0))) {
            ret_u32(raw, q->has_indev ? s->cur_indev : 0);
        }
        return;
    case LS_EV_PREV_STATE:
        if ((q = event_arg(inst, f, a0))) {
            ret_u32(raw, q->prev_state);
        }
        return;
    case LS_EV_STOP: event_arg(inst, f, a0); return;
    /* ---- The input device of the event running ---- */
    case LS_INDEV_ACTIVE: ret_u32(raw, s->cur && s->cur->has_indev ? s->cur_indev : 0); return;
    case LS_INDEV_POINT:
    case LS_INDEV_VECT: {
        void *out = muse_apps_lvgl_app_bytes(inst, a1, sizeof(lv_point_t));
        if ((q = indev_arg(inst, f, a0))) {
            if (!out) {
                muse_apps_lvgl_fail(inst, f, "0x%x is outside the app's memory", (unsigned)a1);
                return;
            }
            memcpy(out, f->special == LS_INDEV_POINT ? &q->point : &q->vect, sizeof(lv_point_t));
        }
        return;
    }
    case LS_INDEV_GESTURE:
        if ((q = indev_arg(inst, f, a0))) {
            ret_u32(raw, q->gesture);
        }
        return;
    case LS_INDEV_SCROLL_DIR:
        if ((q = indev_arg(inst, f, a0))) {
            ret_u32(raw, q->scroll_dir);
        }
        return;
    case LS_INDEV_KEY:
        if ((q = indev_arg(inst, f, a0))) {
            ret_u32(raw, q->key);
        }
        return;
    case LS_INDEV_WAIT_RELEASE: indev_arg(inst, f, a0); return;   /* the press is over by now */
    /* ---- Timers ---- */
    case LS_TIMER_CREATE: {
        bool basic = !strcmp(f->name, "lv_timer_create_basic");
        uint32_t cb = basic ? 0 : a0, period = basic ? 500 : a1, data = basic ? 0 : a2;
        if (!have_trampolines(inst, f, cb)) {
            return;
        }
        timer_rec_t *m = NULL;
        for (int i = 0; i < MAX_TIMERS && !m; i++) {
            m = s->timers[i].t ? NULL : &s->timers[i];
        }
        if (!m) {
            muse_apps_lvgl_fail(inst, f, "more than %d timers", MAX_TIMERS);
            return;
        }
        *m = (timer_rec_t){.cb = cb, .user_data = data, .auto_delete = true, .gen = m->gen ? m->gen : 1};
        m->t = lv_timer_create(on_timer, period, m);
        if (m->t) {
            lv_timer_set_auto_delete(m->t, false);   /* the gadget deletes it, after its last callback */
        }
        ret_u32(raw, m->t ? handle(MUSE_LVGL_TAG_TIMER, (int)(m - s->timers), m->gen) : 0);
        return;
    }
    case LS_TIMER_DELETE:
    case LS_TIMER_SET_CB:
    case LS_TIMER_SET_USER_DATA:
    case LS_TIMER_GET_USER_DATA:
    case LS_TIMER_AUTO_DELETE: {
        timer_rec_t *m = timer_arg(a0);
        if (!m) {
            muse_apps_lvgl_fail(inst, f, "0x%x isn't one of the app's timers", (unsigned)a0);
            return;
        }
        if (f->special == LS_TIMER_DELETE) {
            timer_free(m);
        } else if (f->special == LS_TIMER_SET_CB) {
            if (have_trampolines(inst, f, a1)) {
                m->cb = a1;
            }
        } else if (f->special == LS_TIMER_SET_USER_DATA) {
            m->user_data = a1;
        } else if (f->special == LS_TIMER_GET_USER_DATA) {
            ret_u32(raw, m->user_data);
        } else {
            m->auto_delete = a1 != 0;
        }
        return;
    }
    default: anim_special(inst, f, raw); return;
    }
}

/* ---- The app's turn ---- */

static bool call_cb(cb_t *s, uint32_t fn, uint32_t a, uint32_t b, bool two, const char *where)
{
    uint32_t argv[3] = {fn, a, b};
    /* LVGL draws and takes input while the app's code runs, until its first
     * LVGL call takes the lock (kept until it returns, as on_event's). */
    muse_apps_ui_unlock();
    if (!muse_apps_call_cb(two ? s->cb2 : s->cb1, two ? 3 : 2, argv, where)) {
        return false;   /* it trapped: the app has stopped */
    }
    muse_apps_ui_lock();   /* the call gave LVGL's lock back as it returned: the rest touches LVGL's state */
    return true;
}

bool muse_apps_lvgl_turn(void)
{
    for (int k = 0; k < QUEUE_LEN; k++) {
        muse_apps_ui_lock();   /* the queue is LVGL's lock's; a call gives it back as it returns */
        cb_t *s = s_cb;
        if (!s || !s->q_len) {
            muse_apps_ui_unlock();
            return true;
        }
        q_t q = s->queue[s->q_head];
        s->q_head = (s->q_head + 1) % QUEUE_LEN;
        s->q_len--;
        bool ok = true;
        switch (q.kind) {
        case Q_EVENT: {
            reg_t *r = &s->regs[q.idx];
            /* Gone since (removed, or its object deleted): LVGL wouldn't have called it. */
            if (r->gen != q.gen || (!r->dsc && q.code != LV_EVENT_DELETE) ||
                (q.code != LV_EVENT_DELETE && !muse_apps_ui_obj(q.current))) {
                break;
            }
            s->serial = (s->serial + 1) & 0xFFFFFF;
            s->cur = &q;
            s->cur_event = MUSE_LVGL_TAG_EVENT | s->serial;
            s->cur_indev = MUSE_LVGL_TAG_INDEV | s->serial;
            ok = call_cb(s, r->cb, s->cur_event, 0, false, "an LVGL event callback");
            if (ok && s_cb) {
                s_cb->cur = NULL;
                if (q.code == LV_EVENT_DELETE && r->gen == q.gen) {   /* its object, and its dsc, are gone */
                    r->dsc = NULL;
                    r->gen = next_gen(r->gen);
                }
            }
            break;
        }
        case Q_TIMER: {
            timer_rec_t *m = &s->timers[q.idx];
            if (m->gen != q.gen || !m->t) {
                break;
            }
            m->pending = false;
            m->running = true;
            ok = !m->cb || call_cb(s, m->cb, handle(MUSE_LVGL_TAG_TIMER, q.idx, q.gen), 0, false,
                                   "an LVGL timer callback");   /* cleared while its tick waited */
            if (ok && s_cb) {
                m->running = false;
            }
            /* Its last run, unless LVGL ran it again while the app's code ran:
             * LVGL would have deleted it after that one. */
            if (ok && s_cb && m->gen == q.gen && m->t && m->auto_delete && m->t->repeat_count == 0 && !m->pending) {
                timer_free(m);
            }
            break;
        }
        default: {   /* an animation's */
            anim_rec_t *r = &s->anims[q.idx];
            if (!r->used || r->gen != q.gen) {
                break;
            }
            uint32_t h = anim_handle(r);
            switch (q.kind) {
            case Q_EXEC:
                r->exec_queued = false;
                if (r->running || r->finished) {
                    ok = call_cb(s, r->c.exec, r->c.var, (uint32_t)r->value, true, "an LVGL animation's exec_cb");
                }
                break;
            case Q_CUSTOM_EXEC:
                r->exec_queued = false;
                if (r->running || r->finished) {
                    ok = call_cb(s, r->c.custom_exec, h, (uint32_t)r->value, true, "an LVGL animation's exec_cb");
                }
                break;
            case Q_START: ok = call_cb(s, r->c.start_cb, h, 0, false, "an LVGL animation's start_cb"); break;
            case Q_COMPLETED: ok = call_cb(s, r->c.completed_cb, h, 0, false, "an LVGL animation's completed_cb"); break;
            case Q_DELETED: ok = call_cb(s, r->c.deleted_cb, h, 0, false, "an LVGL animation's deleted_cb"); break;
            default: break;
            }
            if (ok && s_cb) {
                r->pending--;   /* held while its callback ran: LVGL may finish it meanwhile */
                rec_free_if_done(r);
            }
            break;
        }
        }
        if (!ok) {
            return false;   /* it trapped: the app has stopped, and all this is gone */
        }
    }
    muse_apps_ui_unlock();
    return true;
}

/* ---- Start and stop ---- */

void muse_apps_lvgl_cb_start(wasm_module_inst_t inst)
{
    wasm_function_inst_t cb1 = wasm_runtime_lookup_function(inst, "gadget_lvgl_cb1");
    wasm_function_inst_t cb2 = wasm_runtime_lookup_function(inst, "gadget_lvgl_cb2");
    if (!cb1 && !cb2) {
        return;   /* no LVGL callbacks in this app */
    }
    bool ok1 = cb1 && wasm_func_get_param_count(cb1, inst) == 2 && !wasm_func_get_result_count(cb1, inst);
    bool ok2 = cb2 && wasm_func_get_param_count(cb2, inst) == 3 && !wasm_func_get_result_count(cb2, inst);
    cb_t *s = state();
    if (s) {
        s->inst = inst;
        s->cb1 = ok1 ? cb1 : NULL;
        s->cb2 = ok2 ? cb2 : NULL;
    }
}

void muse_apps_lvgl_cb_release(lv_obj_t *root)
{
    cb_t *s = s_cb;
    if (!s) {
        return;
    }
    s->closing = true;   /* what deleting them calls back queues nothing */
    for (int i = 0; i < MAX_TIMERS; i++) {
        timer_free(&s->timers[i]);
    }
    delete_anims(0, 0, true);
    for (int i = 0; i < MAX_REGS; i++) {
        if (s->regs[i].dsc && s->regs[i].obj == GADGET_UI_ROOT && root) {
            lv_obj_remove_event_dsc(root, s->regs[i].dsc);   /* the root stays: the rest went with their objects */
        }
    }
    if (s->dropped) {
        ESP_LOGW(TAG, "%u LVGL callbacks dropped while the app was behind", (unsigned)s->dropped);
    }
    s_cb = NULL;
    muse_apps_free(s);
}
