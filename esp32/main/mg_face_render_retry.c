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

#include "mg_face_render_retry.h"

#define RENDER_RETRY_FIRST_US (1000 * 1000LL)        /* 1 s, doubling, */
#define RENDER_RETRY_MAX_US   (30 * 1000 * 1000LL)   /* ...to 30 s */

void face_render_retry_failed(face_render_retry_t *r, int64_t now_us)
{
    if (r->wait_us < RENDER_RETRY_FIRST_US) {
        r->wait_us = RENDER_RETRY_FIRST_US;
    } else {
        r->wait_us = r->wait_us >= RENDER_RETRY_MAX_US / 2 ? RENDER_RETRY_MAX_US : r->wait_us * 2;
    }
    r->at_us = now_us + r->wait_us;
}

void face_render_retry_now(face_render_retry_t *r, int64_t now_us)
{
    r->at_us = now_us > 0 ? now_us : 1;
}

void face_render_retry_clear(face_render_retry_t *r)
{
    r->at_us = 0;
    r->wait_us = 0;
}

bool face_render_retry_due(const face_render_retry_t *r, int64_t now_us)
{
    return r->at_us > 0 && now_us >= r->at_us;
}
