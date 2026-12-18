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
 * Speaking replies: a hook for a text-to-speech provider.
 *
 * Muse replies to gadgets in text. With no provider set (the default), the
 * voice session shows each reply as captions paced at reading speed, in
 * silence. An app that wants replies spoken registers a provider once at
 * startup, before the Muse session starts:
 *
 *     static const muse_tts_provider_t my_tts = {
 *         .start = my_start, .read = my_read, .state = my_state, .cancel = my_cancel,
 *     };
 *     muse_tts_set_provider(&my_tts);
 *
 * For each reply message, the session calls start() with its text. If start()
 * returns true, the session reads MP3 from read() as it arrives and plays it
 * through the same decoder and speaker path as before, the captions following
 * the audio. If start() returns false, or the provider fails before any audio
 * arrives, that message is shown in silence as without a provider.
 *
 * The provider talks to whatever service it likes (the SDK ships none). Every
 * call is made on the session's task and must not block: fetch on your own
 * task and hand the bytes over through a buffer. One request is active at a
 * time; start() or cancel() invalidates the one before, whose remaining bytes
 * must never be returned by read().
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_TTS_IDLE,     /* nothing started, or cancelled */
    MUSE_TTS_RUNNING,  /* fetching: read what has arrived */
    MUSE_TTS_DONE,     /* the whole MP3 has arrived: read the rest */
    MUSE_TTS_FAILED,   /* the request failed: what was read is all there is */
} muse_tts_state_t;

typedef struct {
    /* Starts speaking `text` (UTF-8, NUL-terminated; copy it, it doesn't
     * outlive the call). False to show this message in silence instead. */
    bool (*start)(const char *text);
    /* Copies up to `len` bytes of MP3 that have arrived; 0 if none yet. */
    size_t (*read)(uint8_t *buf, size_t len);
    /* The current request's state. The session reads it before draining with
     * read(), so once it says DONE or FAILED, a read of 0 means the end. */
    muse_tts_state_t (*state)(void);
    /* Drops the request in flight, if any. Called when a turn ends or is
     * interrupted; harmless when idle. */
    void (*cancel)(void);
} muse_tts_provider_t;

/* Sets the provider (all four functions required), or NULL for text-only
 * replies. Call once at startup, before the Muse session starts; `provider`
 * must stay valid for the life of the program. */
void muse_tts_set_provider(const muse_tts_provider_t *provider);

#ifdef __cplusplus
}
#endif
