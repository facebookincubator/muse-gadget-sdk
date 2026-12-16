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

/* Drives muse_call_register.c for test_muse_call_register.py: one mode per argument. */

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "muse_call_register.h"

static char s_got[8][MUSE_CR_MSG_MAX + 1];
static size_t s_got_len[8];
static int s_n;

static int s_stop_at;   /* got() asks for no more after this many messages (0: never) */

static bool got(void *ctx, const char *json, size_t len)
{
    (void)ctx;
    assert(s_n < 8);
    assert(json[len] == '\0');   /* NUL-terminated for the parser */
    memcpy(s_got[s_n], json, len + 1);
    s_got_len[s_n++] = len;
    return s_n != s_stop_at;
}

static size_t put(uint8_t *out, const char *json, size_t n)
{
    out[0] = (uint8_t)n, out[1] = (uint8_t)(n >> 8), out[2] = (uint8_t)(n >> 16), out[3] = (uint8_t)(n >> 24);
    memcpy(out + 4, json, n);
    return n + 4;
}

static void framing(void)
{
    const char *a = "{\"id\":\"r1\",\"ok\":true}", *b = "{\"method\":\"link.invoke\",\"id\":\"i\"}";
    size_t la = 0, lb = 0;
    uint8_t *fa = muse_cr_frame(a, &la), *fb = muse_cr_frame(b, &lb);
    assert(fa && fb && la == strlen(a) + 4 && fa[0] == strlen(a) && !fa[1] && !fa[2] && !fa[3]);
    assert(!muse_cr_frame("", &la));
    uint8_t stream[256];
    size_t n = 0;
    memcpy(stream + n, fa, la), n += la;
    memset(stream + n, 0, 4), n += 4;   /* a zero-length message: skipped */
    memcpy(stream + n, fb, lb), n += lb;
    free(fa), free(fb);
    /* one byte at a time, and all at once: the same two messages */
    for (int whole = 0; whole < 2; whole++) {
        muse_cr_decoder_t d = { 0 };
        s_n = 0;
        if (whole) {
            assert(muse_cr_feed(&d, stream, n, got, NULL));
        } else {
            for (size_t i = 0; i < n; i++) {
                assert(muse_cr_feed(&d, stream + i, 1, got, NULL));
            }
        }
        assert(s_n == 2 && !strcmp(s_got[0], a) && !strcmp(s_got[1], b) && d.len == 0);
        muse_cr_decoder_reset(&d);
        assert(!d.buf && !d.cap);
    }
}

static void bounds(void)
{
    static uint8_t big[3 * (MUSE_CR_MSG_MAX + 4)];
    static char json[MUSE_CR_MSG_MAX + 1];
    /* three messages of the largest size, in one feed larger than one message can be */
    memset(json, 'x', MUSE_CR_MSG_MAX);
    json[0] = '"', json[MUSE_CR_MSG_MAX - 1] = '"', json[MUSE_CR_MSG_MAX] = '\0';
    size_t n = 0;
    for (int i = 0; i < 3; i++) n += put(big + n, json, MUSE_CR_MSG_MAX);
    muse_cr_decoder_t d = { 0 };
    s_n = 0;
    assert(muse_cr_feed(&d, big, n, got, NULL));
    assert(s_n == 3 && s_got_len[2] == MUSE_CR_MSG_MAX && d.len == 0);
    assert(d.cap <= 2 * (MUSE_CR_MSG_MAX + 5));   /* bounded by one message, never the feed */
    /* one byte over: refused, from its length alone */
    uint8_t head[4] = { (uint8_t)(MUSE_CR_MSG_MAX + 1), (uint8_t)((MUSE_CR_MSG_MAX + 1) >> 8),
                        (uint8_t)((MUSE_CR_MSG_MAX + 1) >> 16), 0 };
    assert(!muse_cr_feed(&d, head, 4, got, NULL));
    muse_cr_decoder_reset(&d);
    uint8_t huge[4] = { 0xff, 0xff, 0xff, 0xff };
    assert(!muse_cr_feed(&d, huge, 4, got, NULL));
    muse_cr_decoder_reset(&d);
    uint8_t *largest = muse_cr_frame(json, &n);   /* the largest message frames; one more byte doesn't */
    assert(largest && n == MUSE_CR_MSG_MAX + 4);
    free(largest);
}

static void stop(void)
{
    /* the handler asks for no more after the first of three messages in one feed: the others, and anything fed
     * later, are never read; the buffer is whole for the reset afterwards */
    uint8_t stream[3 * 64];
    size_t n = 0;
    const char *m[] = { "{\"id\":\"r1\"}", "{\"method\":\"link.invoke\",\"id\":\"i\"}", "{\"x\":1}" };
    for (int i = 0; i < 3; i++) n += put(stream + n, m[i], strlen(m[i]));
    for (int whole = 0; whole < 2; whole++) {
        muse_cr_decoder_t d = { 0 };
        s_n = 0, s_stop_at = 1;
        if (whole) {
            assert(muse_cr_feed(&d, stream, n, got, NULL));
        } else {
            for (size_t i = 0; i < n; i++) assert(muse_cr_feed(&d, stream + i, 1, got, NULL));
        }
        assert(s_n == 1 && !strcmp(s_got[0], m[0]) && d.stopped);
        assert(muse_cr_feed(&d, stream, n, got, NULL) && s_n == 1);   /* still stopped */
        muse_cr_decoder_reset(&d);   /* reads again */
        assert(!d.buf && !d.stopped);
        s_stop_at = 0;
        assert(muse_cr_feed(&d, stream, n, got, NULL) && s_n == 4);
        muse_cr_decoder_reset(&d);
    }
    /* stopped in a feed larger than one message can be: the rest of the feed isn't read either */
    static uint8_t big[3 * (MUSE_CR_MSG_MAX + 4)];
    static char json[MUSE_CR_MSG_MAX + 1];
    memset(json, ' ', MUSE_CR_MSG_MAX);
    json[0] = '1', json[MUSE_CR_MSG_MAX] = '\0';
    n = 0;
    for (int i = 0; i < 3; i++) n += put(big + n, json, MUSE_CR_MSG_MAX);
    muse_cr_decoder_t d = { 0 };
    s_n = 0, s_stop_at = 1;
    assert(muse_cr_feed(&d, big, n, got, NULL) && s_n == 1 && d.stopped);
    muse_cr_decoder_reset(&d);
    s_stop_at = 0;
}

static muse_cr_msg_t kind(const char *json, const char *reg, char *code)
{
    return muse_cr_classify(json, strlen(json), reg, code, code ? 16 : 0);
}

static void classify(void)
{
    char code[16];
    assert(kind("{\"id\":\"r1\",\"ok\":true}", "r1", code) == MUSE_CR_MSG_ACCEPTED && !code[0]);
    assert(kind("{\"id\":\"r1\"}", "r1", NULL) == MUSE_CR_MSG_ACCEPTED);
    assert(kind("{\"id\":\"r1\",\"ok\":false,\"error\":{\"code\":\"not_allowed\",\"message\":\"m\"}}", "r1", code)
           == MUSE_CR_MSG_REFUSED && !strcmp(code, "not_allowed"));
    assert(kind("{\"id\":\"r1\",\"ok\":false}", "r1", code) == MUSE_CR_MSG_REFUSED && !code[0]);
    /* "error": null or false is no error, as Link's own session reads its register answer */
    assert(kind("{\"id\":\"r1\",\"type\":\"res\",\"result\":{\"status\":\"registered\"},\"error\":null}", "r1", code)
           == MUSE_CR_MSG_ACCEPTED && !code[0]);
    assert(kind("{\"id\":\"r1\",\"type\":\"res\",\"result\":{\"status\":\"registered\"},\"error\":false}", "r1", code)
           == MUSE_CR_MSG_ACCEPTED && !code[0]);
    assert(kind("{\"id\":\"r1\",\"error\":null,\"ok\":false}", "r1", NULL) == MUSE_CR_MSG_REFUSED);
    assert(kind("{\"id\":\"r1\",\"error\":0}", "r1", NULL) == MUSE_CR_MSG_REFUSED);
    /* a string code: printable ASCII only, cut to the room */
    assert(kind("{\"id\":\"r1\",\"error\":\"bad\\u0007code-that-is-long\"}", "r1", code) == MUSE_CR_MSG_REFUSED
           && !strcmp(code, "bad?code-that-i"));
    /* another id, no registration in flight, or a request that reuses the id: not the answer */
    assert(kind("{\"id\":\"r2\",\"ok\":true}", "r1", NULL) == MUSE_CR_MSG_OTHER);
    assert(kind("{\"id\":\"r1\",\"ok\":true}", "", NULL) == MUSE_CR_MSG_OTHER);
    assert(kind("{\"id\":\"r1\",\"ok\":true}", NULL, NULL) == MUSE_CR_MSG_OTHER);
    assert(kind("{\"type\":\"req\",\"id\":\"r1\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}", "r1", NULL)
           == MUSE_CR_MSG_INVOKE);
    assert(kind("{\"method\":\"link.invoke\",\"command\":\"test.echo\"}", "r1", NULL) == MUSE_CR_MSG_OTHER);
    assert(kind("{\"method\":\"link.invoke\",\"id\":7}", "r1", NULL) == MUSE_CR_MSG_OTHER);
    assert(kind("{\"event\":\"link.unpaired\"}", "r1", NULL) == MUSE_CR_MSG_UNPAIRED);
    assert(kind("{\"event\":\"node.unpaired\"}", "r1", NULL) == MUSE_CR_MSG_UNPAIRED);
    assert(kind("{\"event\":\"link.something\"}", "r1", NULL) == MUSE_CR_MSG_OTHER);
    assert(kind("[1,2]", "r1", NULL) == MUSE_CR_MSG_BAD);
    assert(kind("not json", "r1", NULL) == MUSE_CR_MSG_BAD);
    /* the length bounds the parse: a valid prefix of a longer buffer */
    const char *two = "{\"id\":\"r1\"}{\"x\":1}";
    assert(muse_cr_classify(two, 11, "r1", NULL, 0) == MUSE_CR_MSG_ACCEPTED);
}

static void states(void)
{
    const int64_t w = MUSE_CR_REGISTER_WAIT_US;
    assert(!muse_cr_settled(MUSE_CR_SENT, 1000, 1000 + w));    /* the call waits for the answer ... */
    assert(muse_cr_settled(MUSE_CR_SENT, 1000, 1001 + w));     /* ... no longer than the bound */
    for (int st = MUSE_CR_NONE; st <= MUSE_CR_HANDING_BACK; st++) {
        if (st != MUSE_CR_SENT) assert(muse_cr_settled((muse_cr_state_t)st, 1000, 1000));
    }
    assert(muse_cr_poll(MUSE_CR_SENT, 0, w) == MUSE_CR_SENT && muse_cr_poll(MUSE_CR_SENT, 0, w + 1) == MUSE_CR_UNANSWERED);
    assert(muse_cr_poll(MUSE_CR_OWNS, 0, 10 * w) == MUSE_CR_OWNS);
    assert(muse_cr_answered(MUSE_CR_SENT, true) == MUSE_CR_OWNS);
    assert(muse_cr_answered(MUSE_CR_SENT, false) == MUSE_CR_REFUSED);
    assert(muse_cr_answered(MUSE_CR_UNANSWERED, true) == MUSE_CR_OWNS);   /* late, still taken */
    assert(muse_cr_answered(MUSE_CR_HANDING_BACK, true) == MUSE_CR_HANDING_BACK);   /* after the call let go */
    assert(muse_cr_answered(MUSE_CR_NONE, true) == MUSE_CR_NONE);
    assert(muse_cr_held(MUSE_CR_SENT) && muse_cr_held(MUSE_CR_OWNS) && muse_cr_held(MUSE_CR_UNANSWERED));
    assert(!muse_cr_held(MUSE_CR_NONE) && !muse_cr_held(MUSE_CR_REFUSED) && !muse_cr_held(MUSE_CR_HANDING_BACK));
    /* no platform until one is set */
    static const muse_call_register_platform_t p = { 0 };
    assert(!muse_call_register_platform());
    muse_call_register_set_platform(&p);
    assert(muse_call_register_platform() == &p);
}

/* A fake platform: Link's own session (hand_back, handed_back, forward) and one fake command, test.echo. */
static struct {
    int asked;          /* hand_back() calls */
    int up_for;         /* hand_back() says Link is up for this many asks (then down) */
    int answered_from;  /* handed_back() is true once this many asks went (0: never) */
    unsigned seq;       /* Link's answered hand-backs */
    int forwarded;      /* answers Link's own session sent */
    bool forward_ok;
    int sent;           /* answers the call's stream took */
    muse_cr_send_t send;
} F;

static bool f_hand_back(unsigned *seq)
{
    F.asked++;
    if (F.asked > F.up_for) return false;
    *seq = F.seq;
    if (F.answered_from && F.asked >= F.answered_from) F.seq++;   /* (Link's answer to this ask) */
    return true;
}

static bool f_handed_back(unsigned seq)
{
    return F.seq != seq;
}

static bool f_forward(const char *json)
{
    assert(strstr(json, "\"method\":\"link.result\""));
    F.forwarded += F.forward_ok;
    return F.forward_ok;
}

static char *f_invoke(const char *json, size_t len)
{
    char id[MUSE_CR_ID_MAX] = "";
    assert(muse_cr_classify(json, len, "", NULL, 0) == MUSE_CR_MSG_INVOKE);
    const char *p = strstr(json, "\"id\":\"");
    assert(p && strstr(json, "\"command\":\"test.echo\""));
    sscanf(p + 6, "%39[^\"]", id);
    char *out = malloc(128);
    snprintf(out, 128, "{\"method\":\"link.result\",\"id\":\"%s\",\"ok\":true}", id);
    return out;
}

static muse_cr_send_t f_send(void *ctx, const char *json)
{
    (void)ctx;
    assert(strstr(json, "\"method\":\"link.result\""));
    F.sent += F.send == MUSE_CR_SEND_OK;
    return F.send;
}

static const muse_call_register_platform_t s_fake = {
    .invoke = f_invoke, .hand_back = f_hand_back, .handed_back = f_handed_back, .forward = f_forward,
};

static void fake_reset(int up_for, int answered_from)
{
    memset(&F, 0, sizeof(F));
    F.up_for = up_for;
    F.answered_from = answered_from;
    F.forward_ok = true;
    F.send = MUSE_CR_SEND_OK;
}

static void handback(void)
{
    const int64_t try_us = MUSE_CR_HANDBACK_TRY_US;
    muse_cr_handback_t h = { 0 };
    /* answered on the second ask: asked at once, again one try later, then done, and never asked again */
    fake_reset(9, 2);
    assert(muse_cr_handback_start(&h, &s_fake, 0) == MUSE_CR_HB_WAITING && F.asked == 1 && h.active);
    assert(muse_cr_handback_poll(&h, &s_fake, try_us - 1) == MUSE_CR_HB_WAITING && F.asked == 1);
    assert(muse_cr_handback_poll(&h, &s_fake, try_us) == MUSE_CR_HB_WAITING && F.asked == 2);
    assert(muse_cr_handback_poll(&h, &s_fake, try_us + 1) == MUSE_CR_HB_DONE && !h.active);
    assert(muse_cr_handback_poll(&h, &s_fake, 10 * try_us) == MUSE_CR_HB_DONE && F.asked == 2);
    /* never answered: MUSE_CR_HANDBACK_TRIES asks, a try apart, then it gives up and asks no more */
    fake_reset(9, 0);
    muse_cr_handback_start(&h, &s_fake, 0);
    for (int64_t t = 0; t < 10 * try_us; t += try_us / 10) {
        muse_cr_hb_t r = muse_cr_handback_poll(&h, &s_fake, t);
        assert(r == (t >= MUSE_CR_HANDBACK_TRIES * try_us ? (t == MUSE_CR_HANDBACK_TRIES * try_us ? MUSE_CR_HB_GAVE_UP
                                                                                                   : MUSE_CR_HB_DONE)
                                                          : MUSE_CR_HB_WAITING));
        assert(F.asked == (t >= (MUSE_CR_HANDBACK_TRIES - 1) * try_us ? MUSE_CR_HANDBACK_TRIES : 1 + (int)(t / try_us)));
    }
    assert(!h.active);
    /* Link down: asked once, nothing to wait for; down on a later ask: stops there */
    fake_reset(0, 0);
    assert(muse_cr_handback_start(&h, &s_fake, 0) == MUSE_CR_HB_DOWN && F.asked == 1 && !h.active);
    fake_reset(1, 0);
    muse_cr_handback_start(&h, &s_fake, 0);
    assert(muse_cr_handback_poll(&h, &s_fake, try_us) == MUSE_CR_HB_DOWN && F.asked == 2 && !h.active);
    /* asked afresh while asking (the call's stream went meanwhile): from the first try again */
    fake_reset(9, 0);
    muse_cr_handback_start(&h, &s_fake, 0);
    muse_cr_handback_poll(&h, &s_fake, try_us);
    assert(F.asked == 2 && h.tries == 2);
    muse_cr_handback_start(&h, &s_fake, try_us + 5);
    assert(F.asked == 3 && h.tries == 1 && h.next_us == 2 * try_us + 5);
    /* the last ask (a new call took the node): watched to the end of its try, never asked again */
    fake_reset(9, 0);
    muse_cr_handback_start(&h, &s_fake, 0);
    muse_cr_handback_last(&h);
    assert(muse_cr_handback_poll(&h, &s_fake, try_us - 1) == MUSE_CR_HB_WAITING && F.asked == 1);
    assert(muse_cr_handback_poll(&h, &s_fake, try_us) == MUSE_CR_HB_GAVE_UP && F.asked == 1 && !h.active);
    fake_reset(9, 1);
    muse_cr_handback_start(&h, &s_fake, 0);
    muse_cr_handback_last(&h);
    assert(muse_cr_handback_poll(&h, &s_fake, 1) == MUSE_CR_HB_DONE && F.asked == 1);
    /* no platform, or no hand-back: down */
    assert(muse_cr_handback_start(&h, NULL, 0) == MUSE_CR_HB_DOWN);
    static const muse_call_register_platform_t none = { 0 };
    assert(muse_cr_handback_start(&h, &none, 0) == MUSE_CR_HB_DOWN);
}

static void answers(void)
{
    const char *inv = "{\"type\":\"req\",\"id\":\"i1\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}";
    /* each answer goes at most once, one way: the call's stream while it takes it, else Link's own session, but
     * never Link's once part of it may have gone on the stream */
    struct {
        bool open;
        muse_cr_send_t send;
        bool forward_ok;
        muse_cr_answer_t went;
        int sent, forwarded;
    } cases[] = {
        { true, MUSE_CR_SEND_OK, true, MUSE_CR_ANSWER_CALL, 1, 0 },       /* the call holds the node */
        { true, MUSE_CR_SEND_UNSENT, true, MUSE_CR_ANSWER_LINK, 0, 1 },   /* none of it went on the stream */
        { true, MUSE_CR_SEND_BROKEN, true, MUSE_CR_ANSWER_NONE, 0, 0 },   /* part of it may have: nowhere else */
        { false, MUSE_CR_SEND_OK, true, MUSE_CR_ANSWER_LINK, 0, 1 },      /* its stream went before */
        { false, MUSE_CR_SEND_OK, false, MUSE_CR_ANSWER_NONE, 0, 0 },     /* and Link can't: lost, sent nowhere */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        fake_reset(9, 0);
        F.send = cases[i].send;
        F.forward_ok = cases[i].forward_ok;
        char *result = s_fake.invoke(inv, strlen(inv));
        assert(strstr(result, "\"id\":\"i1\""));
        assert(muse_cr_answer(&s_fake, result, cases[i].open, f_send, NULL) == cases[i].went);
        assert(F.sent == cases[i].sent && F.forwarded == cases[i].forwarded && F.sent + F.forwarded <= 1);
        free(result);
    }
    static const muse_call_register_platform_t no_forward = { .invoke = f_invoke };
    fake_reset(9, 0);
    assert(muse_cr_answer(&no_forward, "{\"method\":\"link.result\"}", false, f_send, NULL) == MUSE_CR_ANSWER_NONE);
    assert(muse_cr_answer(&s_fake, NULL, true, f_send, NULL) == MUSE_CR_ANSWER_NONE && !F.sent && !F.forwarded);
}

int main(int argc, char **argv)
{
    void (*const modes[])(void) = { framing, bounds, classify, states, handback, answers, stop };
    int m = argc == 2 ? atoi(argv[1]) : -1;
    if (m < 0 || m >= (int)(sizeof(modes) / sizeof(modes[0]))) return 2;
    modes[m]();
    puts("ok");
    return 0;
}
