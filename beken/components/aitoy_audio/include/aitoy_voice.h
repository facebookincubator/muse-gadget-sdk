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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The board side of mg_voice: the push-to-talk loop. The talk key's touch-down starts a pre-roll; held 250 ms it
 * becomes a turn (gesture down, begin, the pre-roll, live audio); its release
 * sends gesture up, captures 200 ms more, then ends the turn. A tap sends
 * nothing. The key wiring stays the caller's: it reports edges with
 * aitoy_voice_talk_key() and the 250 ms mark with aitoy_voice_talk_held().
 *
 * The protocol layer is reached only through these hooks, whose types are
 * mg_voice.h's (aitoy_mg.c fills them from it). Route values are
 * mg_route_t's. Any hook may be NULL except route, begin, audio and end.
 */

enum {
    AITOY_ROUTE_WIFI = 0,   /* mg_route_t, in order */
    AITOY_ROUTE_BLE,
    AITOY_ROUTE_QUEUE,
    AITOY_ROUTE_NONE,
    AITOY_ROUTE_HELD,
};

typedef struct {
    int (*route)(bool wifi_ready);                 /* mg_voice_route */
    bool (*gesture)(bool down);                    /* mg_voice_gesture */
    bool (*begin)(int route, bool from_client);    /* mg_voice_begin */
    bool (*audio)(const int16_t *pcm, size_t n);   /* mg_voice_audio */
    bool (*end)(bool keep);                        /* mg_voice_end: whether it was kept (a last check may cancel) */
    bool (*capture_requested)(void);               /* mg_voice_capture_requested */
    void (*claim_turn)(bool on);                   /* mg_voice_claim_turn */
    void (*barge_pause)(bool on);                  /* mg_voice_barge_pause */
    bool (*held_begin)(void);                      /* mg_voice_held_begin */
    bool (*hold)(void);                            /* mg_voice_hold */
    /* The mic indicator is on the panel (the dot before any audio leaves): true, *seen_us when the wait saw it
     * there, on the frames' clock; false at its cap: the turn fails closed, nothing sent. NULL: not checked. */
    bool (*mic_seen)(int64_t *seen_us);
    /* The Wi-Fi path can take a turn now (the gadget's own VM session: components/mg_chat's voice notes). NULL:
     * this board has none (mg_voice's route then never picks Wi-Fi when nothing else can take it). */
    bool (*wifi_ready)(void);
    /* The hold a restart respects (a host's 1200 baud): on, before the mic goes live for a press or the client's
     * capture (false: the gadget is restarting, nothing starts); off, as the mic goes off. NULL: not checked. */
    bool (*mic_hold)(bool on);
    /* A press's turn may still send: false once the client switched push-to-talk off (set_settings
     * push_to_talk_enabled 0, or a new token proof) while the turn streams live to it. The turn then ends at once:
     * no frame handed over from then on, and its end keeps nothing (the encoder's last partial frame is encoded and
     * discarded, never sent). NULL: never off. */
    bool (*talk_on)(void);
} aitoy_voice_ops_t;

#define AITOY_HOLD_MS 250          /* a press held this long is a turn */
#define AITOY_PREROLL_MS 1000      /* the backlog's cap */
#define AITOY_LOOKBACK_MS 120      /* idle audio kept only to reach back to a debounced key's edge */
#define AITOY_POSTROLL_MS 200      /* captured after button_up */
#define AITOY_KEEP_MS 300          /* a turn held shorter isn't kept */
#define AITOY_TALK_CAP_MS 30000    /* the longest turn: mg_voice's own (MG_MAX_UTTERANCE_S) */

typedef enum {
    AITOY_VOICE_IDLE,
    AITOY_VOICE_PREROLL,    /* key down, before the threshold: audio kept, nothing sent */
    AITOY_VOICE_TALKING,    /* a turn: audio goes to the client */
    AITOY_VOICE_POSTROLL,   /* released: the last 200 ms */
    AITOY_VOICE_LATCHED,    /* the device ended the turn (or refused the press): waiting for the lift */
    AITOY_VOICE_CLIENT,     /* the client's own capture (start_mic) */
} aitoy_voice_state_t;

/* What a turn did, for the UI (the eyes' thinking face after a kept BLE turn). */
typedef struct {
    int route;
    bool kept;
    bool from_client;
    bool device_ended;       /* the cap, the client, or the mic: not a lift */
    uint32_t held_ms;        /* touch-down to lift (or to the device's end) */
    uint32_t preroll_ms;     /* backlog sent at the threshold */
    uint32_t sent_ms;        /* audio handed to mg_voice_audio */
    bool clip;               /* the stored clip fed it, not the mic (bench builds) */
    bool clip_refused;       /* armed for a clip with none stored: refused, nothing sent */
} aitoy_voice_turn_t;

typedef struct {
    void (*mic)(bool on, void *arg);                               /* the mic indicator: on from touch-down */
    void (*listening)(bool on, void *arg);                         /* a turn for the app opened / ended */
    void (*level)(int level, void *arg);                           /* the mic level 0-100, 20 Hz while the mic is on */
    void (*turn)(const aitoy_voice_turn_t *turn, void *arg);       /* each turn's end */
    void (*tick)(void *arg);                                       /* the voice task's round, at least every 20 ms */
    void *arg;
} aitoy_voice_ui_t;

/* Starts the voice task (after aitoy_audio_path_start; aitoy_audio_start does both). ops and ui are copied. */
int aitoy_voice_start(const aitoy_voice_ops_t *ops, const aitoy_voice_ui_t *ui);
/* The client asked for capture (start_mic): look now, not at the next frame. */
void aitoy_voice_kick(void);

/*
 * The talk key's edge, from any task. at_us: when the edge happened
 * (bk_aon_rtc_get_us()), 0 for now; a debounced key passes its first
 * edge's time so the pre-roll starts at the real touch-down.
 */
void aitoy_voice_talk_key(bool down, uint64_t at_us);
/*
 * The talk key is still down at its AITOY_HOLD_MS mark (at_us, 0 for now),
 * through the same queue. A press becomes a turn only once this or its
 * release past the threshold comes, so a tap's late release never opens one.
 */
void aitoy_voice_talk_held(uint64_t at_us);

aitoy_voice_state_t aitoy_voice_state(void);
bool aitoy_voice_mic_on(void);
const char *aitoy_voice_state_name(aitoy_voice_state_t s);

#ifdef __cplusplus
}
#endif
