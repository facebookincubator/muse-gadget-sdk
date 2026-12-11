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

/* The devices every board with the full UI can describe (board_capabilities.h). */

#include "board_capabilities.h"

#include <stdatomic.h>

#include "muse_board.h"
#include "capabilities_registry.h"
#include "muse_state.h"
#include "muse_voice.h"

/* The well-known battery, exactly as components/muse_apps/sdk/api/api.json has it. */
static const capability_field_t s_battery_fields[] = {
    {"percent", "%", 0, 100},
    {"volts", "V", 0, 5},
    {"charging", "", 0, 1},
    {"usb", "", 0, 1},
};

/* The input task reads the power chip every 2 s (10 s at rest) and keeps the
 * result (muse_input.c), so this never touches the bus. */
static int battery_read(const capability_t *dev, float *values)
{
    (void)dev;
    muse_power_t p = muse_state_power();
    if (p.battery_pct < 0) {
        return -1;   /* no battery, or not read yet */
    }
    values[0] = (float)p.battery_pct;
    values[1] = p.battery_mv / 1000.0f;   /* 0 where the board can't measure it */
    values[2] = p.charging ? 1.0f : 0.0f;
    values[3] = p.usb ? 1.0f : 0.0f;
    return 4;
}

static const capability_t s_battery = {
    .name = "battery",
    .desc = "The gadget's battery, as its power chip last measured it (every few seconds).",
    .fields = s_battery_fields,
    .n_fields = 4,
    .rate = 0,
    .read = battery_read,
};

static const capability_field_t s_tone_params[] = {
    {"hz", "Hz", 100, 8000},
    {"ms", "ms", 1, 2000},
    {"volume", "%", 0, 100},
};

static const capability_action_t s_speaker_actions[] = {
    { "tone", "Plays a tone.", s_tone_params, 3, false },
};

static int speaker_call(const capability_t *dev, int action, const float *params, int n_params, const char *text)
{
    (void)dev;
    (void)text;
    if (action != 0 || n_params < 2) {
        return -1;   /* hz and ms; volume defaults to the speaker's own */
    }
    int volume = n_params > 2 ? (int)params[2] : 100;
    return muse_voice_request_tone((int)params[0], (int)params[1], volume) ? 0 : CAPABILITY_BUSY;
}

static const capability_t s_speaker = {
    .name = "speaker",
    .desc = "The gadget's speaker, at the volume set on the gadget; a new tone replaces one still playing, "
            "so tones in quick succession glide.",
    .actions = s_speaker_actions,
    .n_actions = 1,
    .call = speaker_call,
};

static const char *const s_capacitive_events[] = {
    [MUSE_CAPACITIVE_PAD_A_PRESS] = "pad_a_press",
    [MUSE_CAPACITIVE_PAD_A_RELEASE] = "pad_a_release",
    [MUSE_CAPACITIVE_PAD_B_PRESS] = "pad_b_press",
    [MUSE_CAPACITIVE_PAD_B_RELEASE] = "pad_b_release",
    [MUSE_CAPACITIVE_SWIPE_A_TO_B] = "swipe_a_to_b",
    [MUSE_CAPACITIVE_SWIPE_B_TO_A] = "swipe_b_to_a",
};

static atomic_uint s_capacitive_session;
static atomic_uint s_capacitive_rate;
/* Only the owning subscription can read a cached sample. Zero is idle. */
static atomic_uint s_capacitive_position_session;
static atomic_uint s_capacitive_position;

static const capability_field_t s_capacitive_fields[] = {
    {"touched", "", 0, 1},
    {"position", "%", 0, 100},
};

unsigned board_capabilities_capacitive_session(void)
{
    unsigned session = atomic_load(&s_capacitive_session);
    return (session & 1u) ? session : 0;
}

static int capacitive_read(const capability_t *dev, float *values)
{
    (void)dev;
    unsigned owner = atomic_load(&s_capacitive_position_session);
    unsigned position = owner && owner == board_capabilities_capacitive_session()
        ? atomic_load(&s_capacitive_position) : 0;
    values[0] = position != 0;
    values[1] = position ? (position - 1) * (100.0f / MUSE_CAPACITIVE_POSITION_MAX) : 0;
    return 2;
}

static int capacitive_start(const capability_t *dev, int rate_hz)
{
    (void)dev;
    atomic_store(&s_capacitive_rate, rate_hz);
    unsigned session = atomic_load(&s_capacitive_session);
    if (!(session & 1u)) atomic_store(&s_capacitive_session, session + 1);
    return 0;
}

static void capacitive_stop(const capability_t *dev)
{
    (void)dev;
    atomic_store(&s_capacitive_rate, 0);
    unsigned session = atomic_load(&s_capacitive_session);
    if (session & 1u) atomic_store(&s_capacitive_session, session + 1);
}

static const capability_t s_capacitive_touch = {
    .name = "capacitive_touch",
    .desc = "Capacitive button and swipe events, with live slider position from pad A (0%) to pad B (100%).",
    .fields = s_capacitive_fields,
    .n_fields = sizeof(s_capacitive_fields) / sizeof(s_capacitive_fields[0]),
    .rate = 50,
    .read = capacitive_read,
    .events = s_capacitive_events,
    .n_events = sizeof(s_capacitive_events) / sizeof(s_capacitive_events[0]),
    .start = capacitive_start,
    .stop = capacitive_stop,
};

void board_capabilities_register_capacitive_touch(void)
{
    capabilities_registry_register(&s_capacitive_touch);
}

void board_capabilities_capacitive_event(unsigned session, muse_capacitive_event_t event)
{
    if (session && session == board_capabilities_capacitive_session()) {
        capabilities_registry_event(&s_capacitive_touch, event);
    }
}

void board_capabilities_capacitive_sample(unsigned owner, bool held, uint32_t position, int64_t now_us)
{
    static unsigned last_session;
    static bool last_held;
    static int64_t last_us;
    unsigned session = board_capabilities_capacitive_session();
    if (!owner || owner != session) return;

    if (position > MUSE_CAPACITIVE_POSITION_MAX) position = MUSE_CAPACITIVE_POSITION_MAX;
    atomic_store(&s_capacitive_position, held ? position + 1 : 0);
    atomic_store(&s_capacitive_position_session, owner);

    unsigned rate = atomic_load(&s_capacitive_rate);
    if (!rate) {
        last_session = 0;
        return;
    }
    if (session == last_session && held == last_held &&
        (!held || now_us - last_us < 1000000 / rate)) return;

    float values[2];
    capacitive_read(&s_capacitive_touch, values);
    capabilities_registry_push(&s_capacitive_touch, values, 2);
    last_session = session;
    last_held = held;
    last_us = now_us;
}

void board_capabilities_init(void)
{
    if (muse_board && muse_board->read_power) {
        capabilities_registry_register(&s_battery);
    }
    if (muse_board && muse_board->audio_init) {   /* a speaker codec (a board with mic_init has none) */
        capabilities_registry_register(&s_speaker);
    }
}
