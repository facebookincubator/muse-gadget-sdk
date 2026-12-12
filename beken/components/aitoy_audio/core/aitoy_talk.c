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

/* A press's turn checked against push-to-talk in the hold that hands it over (aitoy_talk.h). */
#include "aitoy_talk.h"

int aitoy_talk_state_of(const aitoy_talk_in_t *in)
{
    if (in->exempt) {
        return AITOY_TALK_EXEMPT;
    }
    if (in->queued) {
        return AITOY_TALK_ON;
    }
    if (in->cut) {
        return AITOY_TALK_OFF;
    }
    return in->held || in->ptt ? AITOY_TALK_ON : AITOY_TALK_OFF;
}

bool aitoy_talk_audio(const aitoy_talk_t *t, const int16_t *pcm, size_t n)
{
    t->lock();
    int s = t->state();
    bool ok = false;
    if (s == AITOY_TALK_ON) {
        ok = t->audio(pcm, n);   /* nothing switches it off before this frame is in */
    }
    t->unlock();
    if (s == AITOY_TALK_EXEMPT) {
        ok = t->audio(pcm, n);
    }
    return ok;
}

bool aitoy_talk_end(const aitoy_talk_t *t, bool keep)
{
    t->lock();
    int s = t->state();
    if (s != AITOY_TALK_EXEMPT) {
        keep = keep && s == AITOY_TALK_ON;   /* a kept end flushes in this hold; an end after the switch keeps none */
        t->end(keep);
    }
    t->unlock();
    if (s == AITOY_TALK_EXEMPT) {
        t->end(keep);
    }
    return keep;
}

bool aitoy_talk_on(const aitoy_talk_t *t)
{
    t->lock();
    int s = t->state();
    t->unlock();
    return s != AITOY_TALK_OFF;
}
