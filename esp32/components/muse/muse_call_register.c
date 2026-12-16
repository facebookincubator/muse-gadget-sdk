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

#include "muse_call_register.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static const muse_call_register_platform_t *s_platform;

void muse_call_register_set_platform(const muse_call_register_platform_t *platform)
{
    s_platform = platform;
}

const muse_call_register_platform_t *muse_call_register_platform(void)
{
    return s_platform;
}

bool muse_cr_held(muse_cr_state_t st)
{
    return st == MUSE_CR_SENT || st == MUSE_CR_OWNS || st == MUSE_CR_UNANSWERED;
}

bool muse_cr_settled(muse_cr_state_t st, int64_t sent_us, int64_t now_us)
{
    return st != MUSE_CR_SENT || now_us - sent_us > MUSE_CR_REGISTER_WAIT_US;
}

muse_cr_state_t muse_cr_answered(muse_cr_state_t st, bool accepted)
{
    if (st != MUSE_CR_SENT && st != MUSE_CR_UNANSWERED) {
        return st;   /* (handing back, or never sent: a late answer changes nothing) */
    }
    return accepted ? MUSE_CR_OWNS : MUSE_CR_REFUSED;
}

muse_cr_state_t muse_cr_poll(muse_cr_state_t st, int64_t sent_us, int64_t now_us)
{
    return st == MUSE_CR_SENT && now_us - sent_us > MUSE_CR_REGISTER_WAIT_US ? MUSE_CR_UNANSWERED : st;
}

muse_cr_hb_t muse_cr_handback_start(muse_cr_handback_t *h, const muse_call_register_platform_t *p, int64_t now_us)
{
    h->active = false;
    h->tries = 1;
    if (!p || !p->hand_back || !p->hand_back(&h->seq)) {
        return MUSE_CR_HB_DOWN;
    }
    h->active = true;
    h->next_us = now_us + MUSE_CR_HANDBACK_TRY_US;
    return MUSE_CR_HB_WAITING;
}

muse_cr_hb_t muse_cr_handback_poll(muse_cr_handback_t *h, const muse_call_register_platform_t *p, int64_t now_us)
{
    if (!h->active) {
        return MUSE_CR_HB_DONE;
    }
    if (p->handed_back && p->handed_back(h->seq)) {
        h->active = false;
        return MUSE_CR_HB_DONE;
    }
    if (now_us < h->next_us) {
        return MUSE_CR_HB_WAITING;
    }
    if (h->tries >= MUSE_CR_HANDBACK_TRIES) {
        h->active = false;
        return MUSE_CR_HB_GAVE_UP;
    }
    h->tries++;
    h->next_us = now_us + MUSE_CR_HANDBACK_TRY_US;
    if (!p->hand_back(&h->seq)) {
        h->active = false;
        return MUSE_CR_HB_DOWN;
    }
    return MUSE_CR_HB_WAITING;
}

void muse_cr_handback_last(muse_cr_handback_t *h)
{
    h->tries = MUSE_CR_HANDBACK_TRIES;
}

muse_cr_answer_t muse_cr_answer(const muse_call_register_platform_t *p, const char *json, bool stream_open,
                                muse_cr_send_t (*send)(void *ctx, const char *json), void *ctx)
{
    if (!json) {
        return MUSE_CR_ANSWER_NONE;
    }
    muse_cr_send_t sent = stream_open ? send(ctx, json) : MUSE_CR_SEND_UNSENT;
    if (sent == MUSE_CR_SEND_OK) {
        return MUSE_CR_ANSWER_CALL;
    }
    if (sent == MUSE_CR_SEND_BROKEN) {
        return MUSE_CR_ANSWER_NONE;   /* (Muse may have it: never a second one) */
    }
    return p && p->forward && p->forward(json) ? MUSE_CR_ANSWER_LINK : MUSE_CR_ANSWER_NONE;
}

static void copy_code(const cJSON *err, char *code, size_t cap)
{
    if (!code || !cap) {
        return;
    }
    code[0] = '\0';
    const char *s = cJSON_IsString(err) ? err->valuestring
                                        : cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(err, "code"));
    size_t n = 0;
    for (; s && *s && n + 1 < cap; s++) {
        code[n++] = (*s >= 0x20 && *s < 0x7f) ? *s : '?';
    }
    code[n] = '\0';
}

muse_cr_msg_t muse_cr_classify(const char *json, size_t len, const char *reg_id, char *code, size_t code_cap)
{
    if (code && code_cap) {
        code[0] = '\0';
    }
    cJSON *m = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(m)) {
        cJSON_Delete(m);
        return MUSE_CR_MSG_BAD;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(m, "id");
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(m, "method");
    const cJSON *event = cJSON_GetObjectItemCaseSensitive(m, "event");
    muse_cr_msg_t kind = MUSE_CR_MSG_OTHER;
    if (!method && cJSON_IsString(id) && reg_id && reg_id[0] && !strcmp(id->valuestring, reg_id)) {
        const cJSON *err = cJSON_GetObjectItemCaseSensitive(m, "error");
        bool refused = (err && !cJSON_IsNull(err) && !cJSON_IsFalse(err)) ||
                       cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(m, "ok"));
        if (refused) {
            copy_code(err, code, code_cap);
        }
        kind = refused ? MUSE_CR_MSG_REFUSED : MUSE_CR_MSG_ACCEPTED;
    } else if (cJSON_IsString(method) && !strcmp(method->valuestring, "link.invoke") && cJSON_IsString(id)) {
        kind = MUSE_CR_MSG_INVOKE;
    } else if (cJSON_IsString(event) &&
               (!strcmp(event->valuestring, "link.unpaired") || !strcmp(event->valuestring, "node.unpaired"))) {
        kind = MUSE_CR_MSG_UNPAIRED;
    }
    cJSON_Delete(m);
    return kind;
}

bool muse_cr_feed(muse_cr_decoder_t *d, const uint8_t *data, size_t len,
                  bool (*fn)(void *ctx, const char *json, size_t len), void *ctx)
{
    if (d->stopped) {
        return true;   /* (nothing more is read until the decoder is reset) */
    }
    if (len > MUSE_CR_MSG_MAX + 4 - d->len) {
        /* more than one message can be waiting: take what fits, a whole message at a time */
        while (len) {
            size_t take = MUSE_CR_MSG_MAX + 4 - d->len;
            if (!take) {
                return false;
            }
            take = take < len ? take : len;
            if (!muse_cr_feed(d, data, take, fn, ctx)) {
                return false;
            }
            if (d->stopped) {
                return true;
            }
            data += take;
            len -= take;
        }
        return true;
    }
    if (d->len + len + 1 > d->cap) {
        size_t cap = d->cap ? d->cap : 4096;
        while (cap < d->len + len + 1) {
            cap *= 2;
        }
        uint8_t *nb = (uint8_t *)realloc(d->buf, cap);
        if (!nb) {
            return false;
        }
        d->buf = nb;
        d->cap = cap;
    }
    memcpy(d->buf + d->len, data, len);
    d->len += len;
    size_t off = 0;
    while (d->len - off >= 4) {
        const uint8_t *p = d->buf + off;
        uint32_t n = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        if (n > MUSE_CR_MSG_MAX) {
            return false;
        }
        if (d->len - off - 4 < n) {
            break;
        }
        if (n) {
            /* NUL-terminated in place for the parser (the next length's first byte, restored after) */
            uint8_t keep = p[4 + n];
            d->buf[off + 4 + n] = '\0';
            bool more = fn(ctx, (const char *)p + 4, n);
            d->buf[off + 4 + n] = keep;
            if (!more) {
                d->stopped = true;
                d->len = 0;   /* (the rest is never read) */
                return true;
            }
        }
        off += 4 + n;
    }
    memmove(d->buf, d->buf + off, d->len - off);
    d->len -= off;
    return true;
}

void muse_cr_decoder_reset(muse_cr_decoder_t *d)
{
    free(d->buf);
    d->buf = NULL;
    d->len = d->cap = 0;
    d->stopped = false;
}

uint8_t *muse_cr_frame(const char *json, size_t *out_len)
{
    size_t n = json ? strlen(json) : 0;
    if (!n || n > MUSE_CR_MSG_MAX) {
        return NULL;
    }
    uint8_t *out = (uint8_t *)malloc(n + 4);
    if (!out) {
        return NULL;
    }
    out[0] = (uint8_t)n;
    out[1] = (uint8_t)(n >> 8);
    out[2] = (uint8_t)(n >> 16);
    out[3] = (uint8_t)(n >> 24);
    memcpy(out + 4, json, n);
    *out_len = n + 4;
    return out;
}
