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
 * When the avatar face draws its stored picture again after a render that
 * failed for memory, or a stored record that couldn't be read now
 * (CONFIG_MUSE_AVATAR_WHITE_MATTE, main/mg_face.c): 1 s after the first
 * failure, doubling to 30 s, until one is drawn, hidden or forgotten. From
 * the record on flash only, never a request to the VM. No I/O or
 * allocation; the caller holds its lock and passes the time.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int64_t at_us;     /* when it's drawn again; 0: nothing to draw again */
    int64_t wait_us;   /* the last wait */
} face_render_retry_t;

/* A render or read failed at now_us: the next try waits longer. */
void face_render_retry_failed(face_render_retry_t *r, int64_t now_us);
/* Draw it again at the next chance (now_us), the wait kept: a drawing put off. */
void face_render_retry_now(face_render_retry_t *r, int64_t now_us);
/* A picture shown, hidden or forgotten: nothing to draw again. */
void face_render_retry_clear(face_render_retry_t *r);
/* Draw it again now? */
bool face_render_retry_due(const face_render_retry_t *r, int64_t now_us);
