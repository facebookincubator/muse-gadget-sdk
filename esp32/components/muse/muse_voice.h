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

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sdkconfig.h"

/*
 * StopWatch with realtime enabled defaults to a held-mic call: hold yellow to
 * talk, release to listen in the same call, blue to end. Release hides the mic
 * meter immediately and keeps at most 120 ms of capture tail for codec lag.
 * Settings > Sound can select voice notes instead. Other boards retain their
 * existing note/tap flow.
 * Notes recorded out of reach are saved to PSRAM on boards with PSRAM.
 * Consumes muse_input_event_t from `queue` and drives muse_state for the UI.
 */
esp_err_t muse_voice_start(QueueHandle_t queue);

/* UI-loop state, including startup and teardown. PTT is pinned for the call. */
typedef enum {
    MUSE_VOICE_VIEW_NONE,
    MUSE_VOICE_VIEW_CONNECTING,
    MUSE_VOICE_VIEW_READY,
    MUSE_VOICE_VIEW_LISTENING,
    MUSE_VOICE_VIEW_THINKING,
    MUSE_VOICE_VIEW_WORKING,   /* nothing playing or said, Muse still has a caller turn open */
    MUSE_VOICE_VIEW_SPEAKING,
    MUSE_VOICE_VIEW_ENDING,
} muse_voice_view_t;
muse_voice_view_t muse_voice_call_view(void);
bool muse_voice_in_call(void);
/* Full-duplex calls (muse_board_t.echo_cancelled): attenuate the uplink while Muse talks unless a talker stands clear
 * of its echo residue (muse_vc_talk_frame). Off by default: the uplink goes at full level, the mic shut only while the
 * canceller converges on a new reply. Any task. */
void muse_voice_set_duplex_gate(bool on);
/* A reply plays on the gadget now: a musegadgets client's stream_audio
 * reaching the speaker, or a Live call's subtitles band on screen
 * (it holds a lit panel until it ends; it never wakes a dark one). Any task. */
bool muse_voice_reply_holds_panel(void);
/* Muse's own sound (sound.play) plays now: the home's top row shows a speaker while it does. Any task. */
bool muse_voice_sound_playing(void);
bool muse_voice_ptt_call(void);
bool muse_voice_ptt_enabled(void);   /* next press, not the current call */
#if CONFIG_MUSE_REALTIME_VOICE_CALL_HOOKS
/* Asked on the voice task when a push-to-talk press starts a call: true starts that call hands-free instead (an open
 * mic and Muse's turn-taking: no holding to talk, no pre-roll), as boards without push-to-talk start theirs (a tap
 * on the talk key included). Not asked for a gadget that's locked, during a phone's call, for a waking tap that
 * interrupted a reply, or for a press on the screen or a touch pad, which may turn out a swipe (push-to-talk then).
 * No default: with the hooks on, the firmware defines it, in any of its files (a missing one fails the link, never a
 * silent default in its place). It runs on the voice task (its stack in PSRAM: no flash reads or writes) and must
 * answer at once; a C++ definition needs C linkage (extern "C"). */
bool muse_voice_call_handsfree(void);
#endif
const char *muse_voice_call_label(void);   /* NULL outside a PTT call */
const char *muse_voice_call_hint(void);    /* yellow button, NULL outside PTT */
/* Bounded best effort before software poweroff; suppresses new calls until
 * shutdown is cancelled (only when the board's power-off operation fails). */
void muse_voice_shutdown(int wait_ms);
void muse_voice_cancel_shutdown(void);

#if CONFIG_MUSE_WAKEWORD_ENABLE
/* Wake word: the next record() starts with this audio (copied,
 * whole 20 ms chunks, at most a second) instead of the push-to-talk
 * pre-roll ring, so a hands-free note includes the wake word itself. */
void muse_voice_seed_preroll(const int16_t *pcm, size_t frames);   /* NULL clears */
#endif

/* While on (settings' Sound page), idle mic audio feeds muse_voice_monitor_db(). */
void muse_voice_set_monitor(bool on);
/* Smoothed mic level in dBFS (fast attack, slow release). */
float muse_voice_monitor_db(void);

/* Plays a short chirp at the current volume (when idle). */
void muse_voice_request_chirp(void);

/* Runs muse_audio_loopback_test() at the current volume (when idle); results go to the log. */
void muse_voice_request_loopback(void);

/* Bench test: decodes and plays a built-in MP3 reply. */
void muse_voice_request_mp3test(void);

#if CONFIG_MUSE_SOUND_PLAY
/* sound.play: the voice task runs and the board has a speaker. Any task. */
bool muse_voice_clip_supported(void);
/* The owner a clip is for: it changes with muse_voice_notes_forget(). Any task. */
unsigned muse_voice_owner(void);
/* The speaker off, at volume 0 or quiet face down (muse_motion_quiet()): a clip wouldn't be heard. Any task. */
bool muse_voice_clip_muted(void);
/* The speaker setting or face-down quiet changed (their listeners call it): muted now, a clip waiting to play or
 * to go on after a reply is stopped for good, as one playing is. Any task. */
void muse_voice_clip_mute_changed(void);
/* A phone's Live call starting (muse_call.c): a sound asked for before it is stale, and goes for good. Any task. */
void muse_voice_clip_call_started(void);
/* A clip queued or playing: another would need PSRAM beside it. Any task. */
bool muse_voice_clip_pending(void);
/* The stops for good so far (a talk press, a call starting, a client's capture, a mute): read as a sound is asked
 * for, and passed to muse_voice_request_clip() once it's ready. Any task. */
uint32_t muse_voice_clip_drops(void);
/* Whether a clip's token (its session, say) is still current: checked before each chunk, so it must not block. */
typedef bool (*muse_voice_clip_fence_t)(uint32_t token);
typedef enum {
    MUSE_VOICE_CLIP_QUEUED,
    MUSE_VOICE_CLIP_BUSY,          /* another clip waits or plays */
    MUSE_VOICE_CLIP_MUTED,         /* muse_voice_clip_muted() */
    MUSE_VOICE_CLIP_UNSUPPORTED,   /* not muse_voice_clip_supported() */
    MUSE_VOICE_CLIP_STALE,         /* owner isn't muse_voice_owner() any more */
    MUSE_VOICE_CLIP_DROPPED,       /* a stop for good since drops: it would have stopped it queued */
    MUSE_VOICE_CLIP_FENCED,        /* fence(token) is false */
} muse_voice_clip_t;
/* Queues a decoded 16 kHz mono clip for owner while fence(token) holds, taking it on QUEUED. The voice task
 * plays it at the current volume once it and a client's reply are idle and no reply from Muse waits, however
 * long a reply holds the speaker. A client's reply, one from Muse or a call asked for stops it, and it goes on
 * from there after; a talk press, a call starting (a hands-free one or a phone's), a client's capture, a mute, an
 * owner change, a failed fence, a shutdown or a failed write stops it for good, and one since drops
 * (muse_voice_clip_drops() when it was asked for) refuses it, so a sound still downloading never plays after the
 * call or the turn. One queued once a call is under way waits the call out. Playing, it wakes a dark screen and
 * holds it lit until it ends, with the home's sound icon up (muse_voice_sound_playing). */
muse_voice_clip_t muse_voice_request_clip(int16_t *pcm, size_t frames, unsigned owner, uint32_t drops,
                                          muse_voice_clip_fence_t fence, uint32_t token);
#endif

/*
 * A musegadgets client's assistant_state (mg_assistant_state_t), for the
 * face after a BLE turn; idle when it disconnects. Any task.
 */
void muse_voice_assistant_state(uint8_t state);

/* Asleep with nothing to play: codecs off, Wi-Fi dozing. */
bool muse_voice_resting(void);

/* Reply audio has drained: use a quiet avatar pose, retaining reply status,
 * captions and progress. False again as soon as more audio plays. */
bool muse_voice_reply_waiting(void);

/* Voice notes recorded out of Muse's reach wait to go, the oldest from the
 * last half hour: worth keeping Wi-Fi up for. */
bool muse_voice_notes_waiting(void);

/* How many voice notes are saved to send later (PSRAM only: a restart drops them). Any task. */
int muse_voice_notes_saved(void);

/* The gadget changed hands (a Link setup's owner change): every note recorded so far, one being recorded included, was
 * the last owner's, and none of them goes, nor does a sound.play clip queued or playing. Any task: it wakes the voice
 * task, which drops them at once. Notes recorded after it stay. */
void muse_voice_notes_forget(void);

/* A voice note over Wi-Fi is under way (recorded, going up, or its reply on
 * its way; a saved note going up too) or a call is on. Any task. */
bool muse_voice_wifi_busy(void);

/* The talk input was let go (input task): a musegadgets client gets
 * button_up only if the press passed the hold threshold and its button_down
 * went (a tap sends nothing). */
void muse_voice_talk_released(void);
/* The talk input went down (input task, at touch-down): a musegadgets
 * client's reply is muted at once, its audio kept, until the voice task
 * decides the press (a tap resumes it, a hold claims the turn): the
 * barge-in echo rule (mg_proto_barge_pause). */
void muse_voice_talk_pressed(void);
/* A talk press that starts nothing (the passcode keypad's): Muse's sound still stops. Input task. */
void muse_voice_clip_pressed(void);
/* Where the voice task is (a static string) and for how long, *ms: the
 * input task's stuck-task report (muse_input.c) and the console's voice?. */
const char *muse_voice_where(uint32_t *ms);
/* A client's capture: the voice task has taken it up (it's capturing for the
 * client now), and whether that capture has read no mic chunk for stall_ms. */
bool muse_voice_in_client_capture(void);
bool muse_voice_capture_stalled(uint32_t stall_ms);
/* The voice task's FreeRTOS state: X running, R ready (waiting for its core),
 * B blocked, S suspended, D deleted, - not started. */
char muse_voice_task_state(void);
/* Since the voice task's last sign of life (a place in its loop, a mic read,
 * a speaker write, a delay or a rest slice), in ms; 0 before it starts. */
uint32_t muse_voice_quiet_ms(void);
