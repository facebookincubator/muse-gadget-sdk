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
 * The voice task (include/aitoy_voice.h): key edges and mic frames, in time order, through the push-to-talk
 * state machine (core/aitoy_ptt.c).
 */
#include <string.h>

#include <os/mem.h>
#include <os/os.h>
#include <components/log.h>

#include "aitoy_audio_priv.h"
#include "aitoy_ptt.h"
#include "aitoy_voice.h"

#define TAG "ptt"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define VOICE_PRIO 4            /* Beken scale: just under the capture task */
#define VOICE_STACK 6144        /* mg_voice_audio encodes on this stack */
#define FIFO_FRAMES 64          /* capture -> voice: 640 ms (the turn may wait for the mic dot) */
#define KEYS 16

static struct {
    aitoy_voice_ops_t ops;
#if AITOY_CLIP
    aitoy_clip_t clip;
#endif
    beken_mutex_t lock;   /* the state machine and the clip: the voice task, and the clip words */
    aitoy_voice_ui_t user_ui;
    aitoy_voice_ui_t ui;
    aitoy_ptt_t ptt;
    int16_t (*ring)[AITOY_PTT_FRAME];
    int16_t (*fifo)[AITOY_PTT_FRAME];
    uint64_t fifo_end[FIFO_FRAMES];
    volatile uint32_t wr, rd;
    uint32_t drops;
    struct {
        bool down, held;   /* held: the key's hold mark (aitoy_voice_talk_held), not an edge */
        uint64_t at;
    } keys[KEYS];
    volatile uint32_t kwr, krd;
    volatile bool keys_lost;   /* the queue overflowed: the edges it held went, the press is cancelled */
    beken_semaphore_t wake;
    beken_thread_t task;
    volatile bool running;
} v;

static const char *const s_names[] = { "idle", "preroll", "talking", "postroll", "latched", "client" };

const char *aitoy_voice_state_name(aitoy_voice_state_t st)
{
    return (unsigned)st < sizeof(s_names) / sizeof(s_names[0]) ? s_names[st] : "?";
}

static const char *route_name(int r)
{
    static const char *const n[] = { "wifi", "ble", "queue", "none", "held" };
    return r >= 0 && r <= AITOY_ROUTE_HELD ? n[r] : "?";
}

/* The capture task's frames: into the FIFO, the voice task woken. */
static void on_frame(const int16_t *pcm, size_t n, uint64_t end_us, void *arg)
{
    (void)arg;
    if (n != AITOY_PTT_FRAME) {
        return;
    }
    uint32_t wr = v.wr;
    if (wr - v.rd >= FIFO_FRAMES) {
        v.drops++;   /* the voice task is 640 ms behind: this frame is lost */
        return;
    }
    memcpy(v.fifo[wr % FIFO_FRAMES], pcm, sizeof(v.fifo[0]));
    v.fifo_end[wr % FIFO_FRAMES] = end_us;
    __sync_synchronize();   /* the frame before its index: the voice task may run on the other core */
    v.wr = wr + 1;
    rtos_set_semaphore(&v.wake);
}

static void ui_mic(bool on, void *arg)
{
    (void)arg;
    aitoy_audio_capture_hold(on);
    if (v.user_ui.mic) {
        v.user_ui.mic(on, v.user_ui.arg);
    }
}

static void ui_listening(bool on, void *arg)
{
    (void)arg;
    if (v.user_ui.listening) {
        v.user_ui.listening(on, v.user_ui.arg);
    }
}

static void ui_turn(const aitoy_voice_turn_t *t, void *arg)
{
    (void)arg;
#if AITOY_CLIP
    if (t->clip_refused) {
        LOGI("press refused: armed for the stored clip, none stored (aud clip?)\n");
    } else
#endif
    if (t->route != AITOY_ROUTE_BLE && t->route != AITOY_ROUTE_QUEUE && t->route != AITOY_ROUTE_HELD &&
               !(t->route == AITOY_ROUTE_WIFI && t->held_ms)) {
        LOGI("press refused: route %s\n", route_name(t->route));
    } else {
        LOGI("%s turn (%s, src=%s): held %u ms, backlog %u ms, sent %u ms, %s%s\n", t->from_client ? "client" : "talk",
             route_name(t->route), t->clip ? "clip" : "mic", (unsigned)t->held_ms, (unsigned)t->preroll_ms,
             (unsigned)t->sent_ms, t->kept ? "kept" : "not kept", t->device_ended ? ", ended by the device" : "");
    }
    if (v.user_ui.turn) {
        v.user_ui.turn(t, v.user_ui.arg);
    }
}

/* The next key event: 1 (its fields filled), 0 none, -1 a loss before it (the queue overflowed; taken, it is
 * cleared). peek leaves it queued. */
static int next_key(bool *down, bool *held, uint64_t *at, bool peek)
{
    int got = 0;
    uint32_t f = rtos_enter_critical();
    if (v.keys_lost) {
        if (!peek) {
            v.keys_lost = false;
        }
        got = -1;
    } else if (v.krd != v.kwr) {
        *down = v.keys[v.krd % KEYS].down;
        *held = v.keys[v.krd % KEYS].held;
        *at = v.keys[v.krd % KEYS].at;
        if (!peek) {
            v.krd++;
        }
        got = 1;
    }
    rtos_exit_critical(f);
    return got;
}

/* Keys and frames in time order: an edge goes before the first frame that ended after it. */
static void voice_task(void *arg)
{
    (void)arg;
    for (;;) {
        rtos_get_semaphore(&v.wake, 20);
        for (;;) {
            bool down, held;
            uint64_t at;
            int key = next_key(&down, &held, &at, true);
            bool have_frame = v.rd != v.wr;
            if (!key && !have_frame) {
                break;
            }
            __sync_synchronize();
            if (key < 0 || (key > 0 && (!have_frame || at <= v.fifo_end[v.rd % FIFO_FRAMES]))) {
                key = next_key(&down, &held, &at, false);   /* that event, or a loss that came since */
                rtos_lock_mutex(&v.lock);
                if (key < 0) {
                    aitoy_ptt_keys_lost(&v.ptt, (int64_t)aitoy_audio_now_us());
                } else if (key > 0 && held) {
                    aitoy_ptt_held(&v.ptt);
                } else if (key > 0) {
                    aitoy_ptt_key(&v.ptt, down, (int64_t)at);
                }
                rtos_unlock_mutex(&v.lock);
                if (key < 0) {
                    LOGE("talk key edges lost (the queue was full): the press is cancelled\n");
                }
                continue;
            }
            uint32_t rd = v.rd;
            rtos_lock_mutex(&v.lock);
            aitoy_ptt_frame(&v.ptt, v.fifo[rd % FIFO_FRAMES], (int64_t)v.fifo_end[rd % FIFO_FRAMES]);
#if AITOY_CLIP
            uint8_t level = v.ptt.clip_on ? aitoy_meter_value(&v.ptt.clip_meter) : aitoy_audio_mic_meter();
#else
            uint8_t level = aitoy_audio_mic_meter();
#endif
            rtos_unlock_mutex(&v.lock);
            v.rd = rd + 1;
            if (v.ptt.mic && v.user_ui.level && rd % 5 == 0) {
                /* 20 Hz for the eyes: what the turn carries (the clip's level when it feeds the press) */
                v.user_ui.level(level, v.user_ui.arg);
            }
        }
        rtos_lock_mutex(&v.lock);
        aitoy_ptt_tick(&v.ptt, (int64_t)aitoy_audio_now_us());
        rtos_unlock_mutex(&v.lock);
        if (v.user_ui.tick) {
            v.user_ui.tick(v.user_ui.arg);
        }
    }
}

#if AITOY_CLIP
/* Bench builds: the stored clip (aud clip ...) can feed a press instead of the mic. */
static void *clip_alloc(size_t n)
{
    return psram_malloc(n);
}

static void clip_free(void *p)
{
    psram_free(p);
}

static void clip_reply(void *ctx, const char *line)
{
    (void)ctx;
    BK_LOGI(TAG, "%s\n", line);
}

bool aitoy_voice_clip_word(int argc, char **argv)
{
    if (!v.lock) {
        BK_LOGI(TAG, "@clip error push-to-talk isn't running\n");
        return true;
    }
    rtos_lock_mutex(&v.lock);
    bool taken = aitoy_clip_word(&v.clip, argc, argv, clip_reply, NULL);
    rtos_unlock_mutex(&v.lock);
    return taken;
}
#endif

int aitoy_voice_start(const aitoy_voice_ops_t *ops, const aitoy_voice_ui_t *ui)
{
    if (v.running) {
        return 0;
    }
    if (!ops || !ops->route || !ops->begin || !ops->audio || !ops->end) {
        return -1;
    }
    v.ops = *ops;
    if (ui) {
        v.user_ui = *ui;
    }
    v.ui.mic = ui_mic;
    v.ui.listening = ui_listening;
    v.ui.turn = ui_turn;
    if (!v.ring) {
        v.ring = psram_malloc(sizeof(v.ring[0]) * AITOY_PTT_RING);
        v.fifo = psram_malloc(sizeof(v.fifo[0]) * FIFO_FRAMES);
    }
    if (!v.ring || !v.fifo) {
        LOGE("no memory for the pre-roll\n");
        return -2;
    }
    if (!v.wake && rtos_init_semaphore(&v.wake, 1) != BK_OK) {
        return -3;
    }
    if (!v.lock && rtos_init_mutex(&v.lock) != BK_OK) {
        return -3;
    }
    aitoy_ptt_init(&v.ptt, &v.ops, &v.ui, v.ring);
#if AITOY_CLIP
    if (!v.clip.alloc) {
        aitoy_clip_init(&v.clip, clip_alloc, clip_free);
    }
    v.ptt.clip = &v.clip;
#endif
    v.wr = v.rd = v.kwr = v.krd = 0;
    v.keys_lost = false;
    if (rtos_create_thread(&v.task, VOICE_PRIO, "aud_ptt", voice_task, VOICE_STACK, NULL) != BK_OK) {
        LOGE("voice task failed\n");
        return -4;
    }
    v.running = true;
    aitoy_audio_set_capture_cb(on_frame, NULL);
    LOGI("push-to-talk ready: hold %d ms, pre-roll up to %d ms, post-roll %d ms\n", AITOY_HOLD_MS,
         AITOY_PREROLL_MS, AITOY_POSTROLL_MS);
    return 0;
}

static void key_report(bool down, bool held, uint64_t at_us)
{
    if (!v.running) {
        return;
    }
    if (!at_us) {
        at_us = aitoy_audio_now_us();
    }
    uint32_t f = rtos_enter_critical();
    if (v.kwr - v.krd >= KEYS) {
        /* full: the queued edges go and the press is cancelled (next_key), never a lost release that leaves it
         * running; this edge starts afresh after the loss */
        v.krd = v.kwr;
        v.keys_lost = true;
    }
    v.keys[v.kwr % KEYS].down = down;
    v.keys[v.kwr % KEYS].held = held;
    v.keys[v.kwr % KEYS].at = at_us;
    v.kwr++;
    rtos_exit_critical(f);
    rtos_set_semaphore(&v.wake);
}

void aitoy_voice_talk_key(bool down, uint64_t at_us)
{
    key_report(down, false, at_us);
}

void aitoy_voice_talk_held(uint64_t at_us)
{
    key_report(true, true, at_us);
}

void aitoy_voice_kick(void)
{
    if (v.running) {
        rtos_set_semaphore(&v.wake);
    }
}

aitoy_voice_state_t aitoy_voice_state(void)
{
    return v.ptt.state;
}

bool aitoy_voice_mic_on(void)
{
    return v.ptt.mic;
}

void aitoy_voice_print_status(void)
{
    const aitoy_ptt_t *p = &v.ptt;
    BK_LOGI(TAG, "ptt %s: %s, mic %s; taps %u, turns %u (kept %u, device-ended %u), refused %u, client %u, "
                 "fifo drops %u\n",
            v.running ? "running" : "stopped", aitoy_voice_state_name(p->state), p->mic ? "on" : "off",
            (unsigned)p->taps, (unsigned)p->turns, (unsigned)p->kept, (unsigned)p->device_ends,
            (unsigned)p->refusals, (unsigned)p->client_turns, (unsigned)v.drops);
#if AITOY_CLIP
    if (p->clip_refusals) {
        BK_LOGI(TAG, "ptt: %u presses refused for an armed clip with none stored\n", (unsigned)p->clip_refusals);
    }
#endif
    if (p->unseen) {
        BK_LOGI(TAG, "ptt: %u turns failed closed (the mic dot not shown in time)\n", (unsigned)p->unseen);
    }
}
