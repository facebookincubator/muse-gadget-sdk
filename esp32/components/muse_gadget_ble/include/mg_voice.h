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

#include "mg_route.h"

#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"   /* MG_VOICE_ENCODER_STACK's option */
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The voice transport layer between a gadget's push-to-talk loop and where
 * the audio goes. Each utterance asks mg_voice_route() once, at the press:
 *
 *   MG_ROUTE_WIFI   the loop's existing path to Muse, untouched
 *   MG_ROUTE_BLE    mg_voice_begin/audio/end stream it to the mg client
 *   MG_ROUTE_QUEUE  mg_voice_begin/audio/end record it to the offline queue
 *   MG_ROUTE_NONE   refuse the press
 *
 * The policy is CONFIG_MUSE_GADGET_BLE_ROUTE_*. PCM is 16 kHz mono in any
 * chunk size. Call these from the voice task only (the one that reads the
 * mic); a talk press's gestures (mg_voice_press_down/up) from wherever presses
 * are seen.
 */

/*
 * Stack the voice task needs on top of its own for mg_voice_audio's encoders:
 * Opus encodes with its scratch arrays on the caller's stack (mg_opus.h,
 * MG_OPUS_ENCODE_STACK; mg_voice.c checks the two agree). 0 without Opus.
 */
#if defined(CONFIG_MUSE_GADGET_BLE_OPUS) && CONFIG_MUSE_GADGET_BLE_OPUS
#define MG_VOICE_ENCODER_STACK 20480
#else
#define MG_VOICE_ENCODER_STACK 0
#endif

/* wifi_ready: the existing path could start a turn now. */
mg_route_t mg_voice_route(bool wifi_ready);

/* A gesture for a caller that keeps no press of its own (a client's capture,
 * the local sender, main/voice.c): an mg client that's ready gets [gesture].
 * False if it didn't go. A button_up goes only while the client holds a
 * button_down without its up, or one still waits to go: not once the device
 * has closed that press itself (a token clear, a new setup, a given-up close)
 * or a new link began. The device's talk press uses mg_voice_press_down/up
 * instead, which carry its id to its release and rollback. */
bool mg_voice_gesture(bool down);

/*
 * The bench guard: ptt.minrise=N on the consoles
 * (automation; 1-40 dB, 0 off; RAM only, off at every boot, never stored).
 * mg_voice_hold, just before a BLE push-to-talk turn's button_down: with N
 * set, the turn is held on the gadget (mg_proto_turn_hold: nothing of it
 * reaches the client) until its capture rises N dB over its own floor, then
 * released whole and in order; one that never rises is dropped at its end,
 * unsent, logged "ptt: nothing heard (rise X dB < N): turn not sent" and
 * counted (ptt_nothing on the status line); mg_voice_turn_dropped says so
 * after mg_voice_end. False: not held (N is 0, or no ready client).
 */
/*
 * The held live turn (route MG_ROUTE_HELD; mg_proto_held_turn_begin):
 * mg_voice_held_begin, just before the press's button_down, holds the turn
 * (its gestures, SBC 16 kHz audio and end) until the client is proven and
 * ready, then it goes live with everything held; not within MG_HELD_TURN_MS
 * of the press (or the link dropped), the held audio becomes an offline clip
 * and the capture goes on into it. mg_voice_turn_queued says, after
 * mg_voice_end, that this turn went to the clip queue by its end (one still
 * held then goes live, or to the queue at its deadline, by the worker).
 * mg_voice_held_begin false: not held (no link, or a held turn already open).
 */
bool mg_voice_held_begin(void);
bool mg_voice_turn_queued(void);

void mg_voice_set_minrise(uint8_t db);
uint8_t mg_voice_minrise(void);
uint32_t mg_voice_nothing_heard(void);
bool mg_voice_hold(void);
bool mg_voice_turn_dropped(void);
/* A live press whose button_down didn't go (mg_voice_press_down returned 0): no ready client, recovery mode, a staged
 * local capture under way, the capture's control queue full with an earlier utterance's close, owed ends or held
 * output ahead of it, or a drop of an earlier capture's output on its way that took its button_down too. The turn
 * never starts. This drops the bench guard's held turn (mg_voice_hold) and any held
 * live turn (mg_voice_held_begin), whichever press began it: none of their audio is sent or kept for the clip queue. */
void mg_voice_press_refused(void);
/* A talk press carried by its id (mg_proto_press_down/up/abandon): its button_down (0: refused), its release's
 * button_up (nothing if that press is over: rolled back, closed by the device, or its link went), and its rollback
 * when its capture couldn't start (mg_voice_begin false): unsent if it still waits, else closed with what of its
 * button_up and stop_mic hasn't gone. A press with push-to-talk off at its button_down, not a held live turn's own,
 * and no capture is a gesture only, over once its button_up is taken or queued. Ids are 16-bit, skip 0 and keep
 * counting across links: a stale id names the open press again only after 65535 newer presses. */
uint16_t mg_voice_press_down(void);
void mg_voice_press_up(uint16_t id);
void mg_voice_press_abandon(uint16_t id);
/* The press's turn ends normally, before mg_voice_end: its one button_up (unless it went or waits) goes at once
 * when no capture control waits, else queued in order at the audio's current end; the stop_mic follows the audio.
 * Then the press is over (mg_proto_press_close): a release already on its way sends nothing. */
void mg_voice_press_close(uint16_t id);
/* The press's capture under way lost its consent before its end (the board's own check: a call's Mic turned off during
 * the press's joining turn; start_mic is ignored while an owner call is asked, connecting or live, and a client capture
 * under way when the call starts is asked to stop): everything the capture outbox still holds goes unsent, an earlier
 * utterance's tail included (a client capture's tail with its stop_mic, nothing owed, as at a held call), and what the
 * client heard of a press is closed once, its ends owed (mg_proto_capture_revoke). mg_voice_press_close and
 * mg_voice_end(false) after it send nothing more. */
void mg_voice_revoke(void);

/*
 * Opens an utterance on `route` (BLE or QUEUE). For push-to-talk
 * (from_client false) on BLE, plays the activation buzz on the board's
 * vibration motor first, if it has one and the client turned haptics on.
 * False if the route can't take it any more.
 */
bool mg_voice_begin(mg_route_t route, bool from_client);
/* False once the utterance should end (client gone, stop_mic, or the queue's full). */
bool mg_voice_audio(const int16_t *pcm, size_t frames);

/* The talk-threshold buzz through the haptics core (its rules,
 * and it takes the motor from a client's pattern). False without the core:
 * the caller buzzes the board directly as before. */
bool mg_ble_haptic_talk_cue(uint16_t ms);
/* Closes it: a live one always ends with [stop_mic]. keep: the utterance
 * counts (a queued clip is stored, a short tap's isn't). */
void mg_voice_end(bool keep);
#if CONFIG_MUSE_GADGET_BLE_LOCAL_CAPTURE
/* A staged local capture's lease. Both return the same token, this
 * connection's listen epoch (a new token proof, lost readiness, or push-to-talk
 * turned off moves it, and a staged capture under way ends with it), or 0 while
 * no staged capture may start: the client must be proven and ready, with
 * push-to-talk on and no bench override, in an owner call too. Those are
 * necessary, not sufficient: a lease can still be refused or end.
 * mg_voice_handsfree_lease: no call needed.
 * mg_voice_call_capture_lease: nonzero only while a proven, unheld owner call is
 * also live. That says only that such a call is live now: the token isn't tied
 * to the call. */
uint32_t mg_voice_handsfree_lease(void);
uint32_t mg_voice_call_capture_lease(void);
/* That listen epoch, read without waiting for the stack's lock (0 while the stack is down). The same value before and
 * after one of the look-ups above, which can wait for the lock, means no lease ended while it waited; a lease that
 * became usable meanwhile has the same value, and a caller checks the call itself. */
uint32_t mg_voice_handsfree_epoch(void);
/* Cancels only the staged local capture this predicate began under this
 * generation (the pair it passed to mg_voice_handsfree_send), whether it still
 * stages or drains: mg_voice_handsfree_cancel(current, generation). Never a
 * capture of a later generation, nor a manual one. */
void mg_voice_handsfree_cancel(bool (*owner)(uint32_t), uint32_t generation);
/* A complete locally staged utterance. It goes to the client as a press's turn (button_down, its label, the audio,
 * button_up, stop_mic) with no physical press and no press window (it opens none for a client's start_mic), and has
 * no Wi-Fi or clip fallback. Not with an older capture pending, nor while a talk press or the client's utterance is
 * open. current() is a cheap local opt-in generation check, and must bind a call's staged utterance to its call: one
 * committed after that call ended is otherwise admitted as an ordinary capture while push-to-talk is on. A board that
 * stages captures sends its presses through the press calls (mg_voice_press_*), which are refused while a staged
 * capture stages or drains; the plain mg_voice_gesture() isn't. */
bool mg_voice_handsfree_send(const int16_t *pcm, size_t frames, uint32_t lease,
                             bool (*current)(uint32_t generation), uint32_t generation);
#endif

/* The client asked for capture with start_mic and still wants it. */
bool mg_voice_capture_requested(void);
/* An utterance is open (live, held or recorded to the clip queue), from mg_voice_begin to mg_voice_end (for a clip, until
 * mg_voice_end has handed it to the worker to save). Any task. */
bool mg_voice_capturing(void);

/*
 * The voice loop takes the speaker and mic (a push-to-talk turn, a chirp):
 * a client's playback ends with stop_streaming drop, and new playback is
 * refused until it's released.
 */
void mg_voice_claim(bool claim);
/* A push-to-talk turn holds the speaker (mg_proto_claim_turn): a client's
 * reply that starts meanwhile waits and plays once this goes off. */
void mg_voice_claim_turn(bool on);
/* A talk press's touch-down mutes the reply, its audio kept; off (a tap)
 * resumes it where it paused; the turn's claim ends it too
 * (mg_proto_barge_pause: the barge-in echo rule). */
void mg_voice_barge_pause(bool on);
/* A client's stream is open on the speaker (playing, buffering, or empty
 * between a Live call's replies): the codecs stay open for it. */
bool mg_voice_playing(void);
/* A client's audio is playing (mg_play_audible): held, or played within the
 * last 300 ms; not an open stream's silence between replies. The speaking
 * face, the panel hold and "playback over" follow this. */
bool mg_voice_audible(void);
/* Echo suppression uses actual speaker PCM energy, not encoded/pending
 * activity; legacy face/stream ownership keep mg_voice_audible semantics. */
bool mg_voice_speaker_active(void);

/* The connected client has sent assistant_state; older clients never do. */
bool mg_voice_client_reports_state(void);

/* A client's BLE link is up, whether or not its session is ready or
 * push-to-talk is on. */
bool mg_voice_client_linked(void);

/*
 * Logs a face (or LED ring) change of a musegadgets turn as
 * "mg.face: <what>", which the Nordic UART mirror carries to the client.
 */
void mg_voice_face(const char *what);

/* The bench pairing auto-confirm (the Nordic UART's !PAIR AUTO or the
 * USB console's >pair.auto): armed now (the confirm screen says so); take = press it, once. */
bool mg_ble_pair_auto_armed(void);
bool mg_ble_pair_auto_take(void);   /* both in mg_ble.c */
/* Link modes (mg_ble.h, in mg_ble.c), for the input task: the talk
 * press's activity, and a user's wake or touch (sleep -> ready). */
void mg_ble_link_activity(void);
/* Control's queue counts for the USB status line (mg_ble.h, in mg_ble.c). */
int mg_ble_reply_stats(bool json, char *out, size_t n);
void mg_ble_link_turn(void);
void mg_ble_link_user(const char *why);

#ifdef __cplusplus
}
#endif
