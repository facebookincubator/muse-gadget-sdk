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

/* The stored-clip mic source and its console words (aitoy_clip.h). */
#include "aitoy_clip.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aitoy_dsp.h"

uint32_t aitoy_crc32(const void *data, size_t n)
{
    static uint32_t table[16];
    if (!table[1]) {
        for (uint32_t i = 0; i < 16; i++) {
            uint32_t c = i;
            for (int k = 0; k < 4; k++) {
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            table[i] = c;
        }
    }
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        crc = table[crc & 15] ^ (crc >> 4);
        crc = table[crc & 15] ^ (crc >> 4);
    }
    return crc ^ 0xFFFFFFFFu;
}

static int b64_value(char ch)
{
    if (ch >= 'A' && ch <= 'Z') {
        return ch - 'A';
    }
    if (ch >= 'a' && ch <= 'z') {
        return ch - 'a' + 26;
    }
    if (ch >= '0' && ch <= '9') {
        return ch - '0' + 52;
    }
    return ch == '+' ? 62 : ch == '/' ? 63 : -1;
}

int aitoy_base64_decode(const char *s, uint8_t *out, size_t cap)
{
    size_t len = strlen(s), n = 0;
    if (len % 4) {
        return -1;
    }
    for (size_t i = 0; i < len; i += 4) {
        int v[4], pad = 0;
        for (int k = 0; k < 4; k++) {
            char ch = s[i + k];
            if (ch == '=' && i + 4 == len && k >= 2) {
                v[k] = 0;
                pad++;
            } else if (pad || (v[k] = b64_value(ch)) < 0) {
                return -1;
            }
        }
        uint32_t w = (uint32_t)v[0] << 18 | (uint32_t)v[1] << 12 | (uint32_t)v[2] << 6 | (uint32_t)v[3];
        size_t take = 3 - (size_t)pad;
        if (n + take > cap) {
            return -1;
        }
        for (size_t k = 0; k < take; k++) {
            out[n++] = (uint8_t)(w >> (16 - 8 * k));
        }
    }
    return (int)n;
}

void aitoy_clip_init(aitoy_clip_t *c, void *(*alloc)(size_t), void (*release)(void *))
{
    memset(c, 0, sizeof(*c));
    c->alloc = alloc;
    c->release = release;
}

static void say(aitoy_clip_reply_t reply, void *ctx, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void say(aitoy_clip_reply_t reply, void *ctx, const char *fmt, ...)
{
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    reply(ctx, line);
}

static void free_clip(aitoy_clip_t *c)
{
    if (c->pcm) {
        c->release(c->pcm);
    }
    c->pcm = NULL;
    c->bytes = c->fill = 0;
    c->loading = c->stored = false;
}

static const char *end_name(aitoy_clip_end_t e)
{
    return e == AITOY_CLIP_END_CLIP ? "clip-end" : e == AITOY_CLIP_END_RELEASE ? "release"
                                                 : e == AITOY_CLIP_END_DEVICE ? "device" : "-";
}

static void status(aitoy_clip_t *c, aitoy_clip_reply_t reply, void *ctx)
{
    char last[64] = "none";
    if (c->last_valid) {
        snprintf(last, sizeof(last), "src=%s fed %u frames (%u ms) ended %s", c->last_clip ? "clip" : "mic",
                 (unsigned)c->last_frames, (unsigned)(c->last_frames * 10), end_name(c->last_end));
    }
    if (c->stored) {
        say(reply, ctx, "@clip armed %u%s, stored %u bytes (%u ms) crc %08x; last turn %s; clip turns %u, refused %u",
            (unsigned)c->armed, c->hold ? " hold" : "", (unsigned)c->bytes, (unsigned)(c->bytes / 32),
            (unsigned)c->crc, last, (unsigned)c->turns, (unsigned)c->refused);
    } else {
        say(reply, ctx, "@clip armed %u%s, stored none%s; last turn %s; clip turns %u, refused %u", (unsigned)c->armed,
            c->hold ? " hold" : "", c->loading ? " (a load in progress)" : "", last, (unsigned)c->turns,
            (unsigned)c->refused);
    }
}

bool aitoy_clip_word(aitoy_clip_t *c, int argc, char **argv, aitoy_clip_reply_t reply, void *ctx)
{
    if (argc < 1) {
        return false;
    }
    if (!strcmp(argv[0], "clip?")) {
        status(c, reply, ctx);
        return true;
    }
    if (strcmp(argv[0], "clip")) {
        return false;
    }
    const char *w = argc > 1 ? argv[1] : "status";
    if (!strcmp(w, "status") || !strcmp(w, "?")) {
        status(c, reply, ctx);
    } else if (!strcmp(w, "load")) {
        if (argc < 4) {
            say(reply, ctx, "@clip error usage: clip load BYTES CRC32");
            return true;
        }
        if (c->in_use) {
            say(reply, ctx, "@clip busy: a turn is feeding the clip");
            return true;
        }
        uint32_t bytes = (uint32_t)strtoul(argv[2], NULL, 10), crc = (uint32_t)strtoul(argv[3], NULL, 16);
        if (bytes % 2 || bytes < AITOY_CLIP_MIN_BYTES || bytes > AITOY_CLIP_MAX_BYTES) {
            say(reply, ctx, "@clip error size %u: 16 kHz mono s16, %u-%u bytes (0.5-5 s)", (unsigned)bytes,
                (unsigned)AITOY_CLIP_MIN_BYTES, (unsigned)AITOY_CLIP_MAX_BYTES);
            return true;
        }
        free_clip(c);
        c->pcm = c->alloc(bytes);
        if (!c->pcm) {
            say(reply, ctx, "@clip error no memory for %u bytes", (unsigned)bytes);
            return true;
        }
        c->bytes = bytes;
        c->crc_want = crc;
        c->loading = true;
        say(reply, ctx, "@clip ready %u", (unsigned)bytes);
    } else if (!strcmp(w, "d")) {
        if (!c->loading || argc < 4) {
            say(reply, ctx, "@clip error %s", c->loading ? "usage: clip d OFFSET BASE64" : "no load in progress");
            return true;
        }
        uint32_t off = (uint32_t)strtoul(argv[2], NULL, 10);
        if (off < c->fill) {
            say(reply, ctx, "@clip ok %u", (unsigned)c->fill);   /* a repeat: already taken */
            return true;
        }
        if (off > c->fill) {
            say(reply, ctx, "@clip resend %u", (unsigned)c->fill);
            return true;
        }
        int n = aitoy_base64_decode(argv[3], (uint8_t *)c->pcm + c->fill, c->bytes - c->fill);
        if (n <= 0) {
            say(reply, ctx, "@clip error chunk at %u: bad base64 or past %u bytes", (unsigned)off, (unsigned)c->bytes);
            return true;
        }
        c->fill += (uint32_t)n;
        say(reply, ctx, "@clip ok %u", (unsigned)c->fill);
    } else if (!strcmp(w, "end")) {
        if (!c->loading) {
            say(reply, ctx, "@clip error no load in progress");
            return true;
        }
        if (c->fill != c->bytes) {
            say(reply, ctx, "@clip error short: %u of %u bytes", (unsigned)c->fill, (unsigned)c->bytes);
            return true;
        }
        c->loading = false;
        c->crc = aitoy_crc32(c->pcm, c->bytes);
        if (c->crc != c->crc_want) {
            uint32_t got = c->crc;
            free_clip(c);
            say(reply, ctx, "@clip error crc %08x, want %08x: nothing stored", (unsigned)got, (unsigned)c->crc_want);
            return true;
        }
        c->stored = true;
        size_t n = c->bytes / 2;
        say(reply, ctx, "@clip stored %u bytes (%u ms) crc %08x, rms %.1f dBFS, peak %.1f dBFS", (unsigned)c->bytes,
            (unsigned)(c->bytes / 32), (unsigned)c->crc, (double)aitoy_ac_dbfs(c->pcm, n),
            (double)aitoy_peak_dbfs(c->pcm, n));
    } else if (!strcmp(w, "arm")) {
        int n = argc > 2 ? atoi(argv[2]) : 1;
        if (n < 1 || n > AITOY_CLIP_ARM_MAX) {
            say(reply, ctx, "@clip error usage: clip arm N [hold], N 1-%d", AITOY_CLIP_ARM_MAX);
            return true;
        }
        c->armed = (uint32_t)n;
        c->hold = argc > 3 && !strcmp(argv[3], "hold");
        say(reply, ctx, "@clip armed %u%s%s", (unsigned)c->armed,
            c->hold ? ": silence after the clip until the release" : ": the clip's end ends the turn",
            c->stored ? "" : "; no clip stored: armed presses are refused");
    } else if (!strcmp(w, "off")) {
        c->armed = 0;
        say(reply, ctx, "@clip off");
    } else if (!strcmp(w, "clear")) {
        if (c->in_use) {
            say(reply, ctx, "@clip busy: a turn is feeding the clip");
            return true;
        }
        c->armed = 0;
        free_clip(c);
        say(reply, ctx, "@clip cleared");
    } else {
        say(reply, ctx, "@clip error usage: clip load BYTES CRC32 | d OFFSET BASE64 | end | arm N [hold] | off | clear | ?");
    }
    return true;
}

int aitoy_clip_press(aitoy_clip_t *c)
{
    if (!c->armed) {
        return 0;
    }
    if (!c->stored) {
        c->refused++;
        return -1;
    }
    c->in_use = true;
    c->pos = 0;
    return 1;
}

void aitoy_clip_take(aitoy_clip_t *c)
{
    if (c->in_use && c->armed) {
        c->armed--;
    }
}

void aitoy_clip_fill(aitoy_clip_t *c, int16_t *frame)
{
    uint32_t total = c->bytes / 2, n = 0;
    if (c->in_use && c->pos < total) {
        n = total - c->pos < AITOY_CLIP_FRAME ? total - c->pos : AITOY_CLIP_FRAME;
        memcpy(frame, c->pcm + c->pos, n * sizeof(int16_t));
        c->pos += n;
    }
    memset(frame + n, 0, (AITOY_CLIP_FRAME - n) * sizeof(int16_t));
}

bool aitoy_clip_done(const aitoy_clip_t *c)
{
    return c->pos >= c->bytes / 2;
}

void aitoy_clip_drop(aitoy_clip_t *c)
{
    c->in_use = false;
}

void aitoy_clip_turn_end(aitoy_clip_t *c, bool clip, uint32_t frames, aitoy_clip_end_t how)
{
    c->last_valid = true;
    c->last_clip = clip;
    c->last_frames = frames;
    c->last_end = how;
    c->turns += clip;
    c->in_use = false;
}
