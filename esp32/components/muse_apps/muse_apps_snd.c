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
 * snd_*: an app's samples on the gadget's speaker, played by Muse's voice
 * task (muse_voice_play_sound). snd_play copies them into the app's budget,
 * so the app can refill its buffer at once; the copy goes when it has played
 * or been cut short, with EV_SOUND. The app task delivers each EV_SOUND from
 * here (muse_apps_snd_take), not the input queue, so none is lost when that's
 * full.
 */

#include <stdatomic.h>
#include <string.h>

#include "capabilities_registry.h"
#include "muse_apps_priv.h"
#include "muse_voice.h"

#define SOUND_MAX (64 * 1024)   /* limits.sound_bytes */
#define SOUNDS_QUEUED 2         /* limits.sounds_queued: muse_voice_play_sound's two */

static atomic_int s_queued;   /* the app's buffers the voice task holds */
static atomic_bool s_quiet;   /* the app is stopping: no events */
/* The app task's own count of its buffers: from snd_play until their EV_SOUND
 * is taken (SOUNDS_QUEUED at most), so there are always slots for the events. */
static atomic_int s_slots;
/* Buffers through whose EV_SOUND the app hasn't had yet, oldest first: added
 * by whichever task finishes them (one at a time, muse_voice.h), taken by the
 * app task. */
static struct {
    int left;
    bool played;
} s_done[SOUNDS_QUEUED];
static atomic_uint s_done_in, s_done_out;

/* The voice task is through with a copy (muse_voice.h): one at a time. */
static void sound_done(void *ctx, bool played, int left)
{
    muse_apps_free(ctx);
    atomic_fetch_sub(&s_queued, 1);
    if (atomic_load(&s_quiet)) {
        return;
    }
    unsigned in = atomic_load(&s_done_in);
    s_done[in % SOUNDS_QUEUED].left = left;
    s_done[in % SOUNDS_QUEUED].played = played;
    atomic_store(&s_done_in, in + 1);
    muse_apps_wake();
}

bool muse_apps_snd_take(int *left, int *played)
{
    unsigned out = atomic_load(&s_done_out);
    if (out == atomic_load(&s_done_in)) {
        return false;
    }
    *left = s_done[out % SOUNDS_QUEUED].left;
    *played = s_done[out % SOUNDS_QUEUED].played;
    atomic_store(&s_done_out, out + 1);
    atomic_fetch_sub(&s_slots, 1);
    return true;
}

int32_t gadget_snd_play(wasm_exec_env_t env, const void *samples, uint32_t samples_len)
{
    (void)env;
    if (!capabilities_registry_find("speaker")) {
        return GADGET_ERR_UNSUPPORTED;
    }
    if (!samples_len || samples_len % sizeof(int16_t) || samples_len > SOUND_MAX) {
        return GADGET_ERR_ARG;
    }
    if (atomic_load(&s_slots) >= SOUNDS_QUEUED) {
        return GADGET_ERR_LIMIT;
    }
    int16_t *copy = muse_apps_alloc(samples_len);
    if (!copy) {
        return GADGET_ERR_NO_MEMORY;
    }
    memcpy(copy, samples, samples_len);   /* the app's memory needn't be aligned */
    int queued = atomic_fetch_add(&s_queued, 1) + 1;   /* before: it may play and go at once */
    atomic_fetch_add(&s_slots, 1);
    if (!muse_voice_play_sound(copy, samples_len / sizeof(int16_t), sound_done, copy)) {
        atomic_fetch_sub(&s_queued, 1);
        atomic_fetch_sub(&s_slots, 1);
        muse_apps_free(copy);
        return GADGET_ERR_BUSY;   /* Muse has the speaker */
    }
    return queued;
}

int32_t gadget_snd_stop(wasm_exec_env_t env)
{
    (void)env;
    muse_voice_stop_sound();
    return 0;
}

void muse_apps_snd_stop(void)
{
    atomic_store(&s_quiet, true);
    muse_voice_stop_sound();
    muse_voice_stop_tone();   /* a tone (dev_act on the speaker) goes with its app too */
    atomic_store(&s_done_out, atomic_load(&s_done_in));   /* events the app won't have now */
    atomic_store(&s_slots, 0);
    atomic_store(&s_quiet, false);
}
