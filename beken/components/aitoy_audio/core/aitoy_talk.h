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
 * A press's turn checked against push-to-talk in the same protocol-lock hold that hands its audio and its end over
 * (portable: the lock and the calls are the board's). Every change of push-to-talk is made under that lock; one to
 * off marks the press's turn cut where the core changes it (the board's mg_proto_ops_t.ptt_off), live or held for the
 * client's proof, and the core drops what it still holds of the press (a held turn, audio waiting for the link). So
 * between the check and the handoff nothing can switch it: a frame or an end checked "on" is handed over whole, and
 * one after the switch is checked "off" (no frame encoded, an end that keeps nothing: the encoder's last partial frame
 * encoded and discarded, never sent), even if push-to-talk came back on meanwhile. A client's capture and a Wi-Fi
 * voice note aren't push-to-talk's: handed over outside the lock (a client's capture begun inside a held press's turn
 * goes with it, though).
 */
#ifndef AITOY_TALK_H
#define AITOY_TALK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { AITOY_TALK_EXEMPT = 0, AITOY_TALK_ON, AITOY_TALK_OFF };

/* What decides it, read under the lock. */
typedef struct {
    bool exempt;   /* a client's capture or a Wi-Fi voice note, or no press of the phone's */
    bool queued;   /* the turn's capture went to the clip queue: nothing of it is live */
    bool cut;      /* push-to-talk went off since the press began */
    bool held;     /* the turn is held for the client's proof (released only with push-to-talk on) */
    bool ptt;      /* push-to-talk is on */
} aitoy_talk_in_t;
/* EXEMPT; ON for a queued turn; OFF once cut; else ON while held or with push-to-talk on, OFF without. */
int aitoy_talk_state_of(const aitoy_talk_in_t *in);

typedef struct {
    void (*lock)(void);     /* the protocol lock (recursive: the calls below take it too) */
    void (*unlock)(void);
    int (*state)(void);     /* AITOY_TALK_*, read under the lock */
    bool (*audio)(const int16_t *pcm, size_t n);
    void (*end)(bool keep);
} aitoy_talk_t;

/* A frame of a turn: handed over in the hold that checked it; refused (false, nothing encoded) once it is off. */
bool aitoy_talk_audio(const aitoy_talk_t *t, const int16_t *pcm, size_t n);
/* A turn's end: in the hold that checked it; one that is off keeps nothing. Whether it was kept. */
bool aitoy_talk_end(const aitoy_talk_t *t, bool keep);
/* Whether its turn may still send (aitoy_voice_ops_t.talk_on): not once it is off. */
bool aitoy_talk_on(const aitoy_talk_t *t);

#ifdef __cplusplus
}
#endif

#endif
