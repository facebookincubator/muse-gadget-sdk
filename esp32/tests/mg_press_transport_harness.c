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
 * test_mg_press_transport's harness: the real mg_proto.c, one named case per
 * run (argv[1]), each ending with its own PASS line. The client is a fake
 * notify that records what it heard; all audio is silence.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_codec.h"
#include "mg_proto.h"

static const uint8_t silence[240];
static bool blocked;              /* the stack refuses every notification */
static bool block_data;           /* the Data channel is full; Control still goes */
static size_t alloc_limit = 4096;
static unsigned data, controls, ends;
static uint8_t heard[48];         /* what the client heard, in order: 'D'own, 'L'abel, 'A'udio, 'U'p, 'S'top, 'G' other */
static unsigned nheard;
static uint32_t clock_now = 1000;

static bool notify(void *ctx, mg_ch_t ch, const uint8_t *m, size_t n)
{
    (void)ctx;
    if (blocked) {
        return false;
    }
    if (ch == MG_CH_DATA && block_data) {
        return false;
    }
    if (ch == MG_CH_DATA) {
        data++;
        if (nheard && nheard < sizeof(heard) && heard[nheard - 1] != 'A') {
            heard[nheard++] = 'A';
        }
        return true;
    }
    controls++;
    ends += (n == 1 && m[0] == mg_command_stop_mic) ||
            (n == 2 && m[0] == mg_command_gesture && m[1] == mg_gesture_button_up);
    char k = 0;
    if (n == 1 && m[0] == mg_command_stop_mic) {
        k = 'S';
    } else if (n == 2 && m[0] == mg_command_gesture) {
        k = m[1] == mg_gesture_button_up ? 'U' : m[1] == mg_gesture_button_down ? 'D' : 'G';
    } else if (n >= 2 && m[0] == mg_command_change_data_type) {
        k = 'L';
    }
    if (k && nheard < sizeof(heard)) {
        heard[nheard++] = (uint8_t)k;
    }
    return true;
}

static void *alloc(void *ctx, size_t want_bytes, size_t *got)
{
    (void)ctx;
    *got = want_bytes < alloc_limit ? want_bytes : alloc_limit;
    return *got ? malloc(*got) : NULL;
}

static void release(void *ctx, void *m)
{
    (void)ctx;
    free(m);
}

static uint32_t clock_ms(void *ctx)
{
    (void)ctx;
    return clock_now;
}

/* The token proof's ops, for a case that has the client prove itself again (a fixed key and nonce). */
static bool proof_key(void *ctx, uint8_t k[MG_TOKEN_PROOF_KEY_LEN])
{
    (void)ctx;
    memset(k, 0x5a, MG_TOKEN_PROOF_KEY_LEN);
    return true;
}

static void proof_clear(void *ctx)
{
    (void)ctx;
}

static bool proof_random(void *ctx, uint8_t *out, size_t n)
{
    (void)ctx;
    memset(out, 0xa5, n);
    return true;
}

/* A proven, ready client with push-to-talk on. */
static void init(mg_proto_t *p)
{
    mg_proto_config_t c = { .output_proof = true };
    mg_proto_ops_t o = { .notify = notify, .capq_alloc = alloc, .capq_free = release, .now_ms = clock_ms };
    mg_proto_init(p, &c, &o, NULL);
    mg_proto_connect(p);
    mg_proto_set_mtu(p, 247);
    mg_proto_subscribe(p, MG_CH_CONTROL, true);
    mg_proto_subscribe(p, MG_CH_DATA, true);
    p->proof.state = MG_PROOF_MATCHED;
    p->ptt_enabled = true;
    data = controls = ends = 0;
    nheard = 0;
    clock_now = 1000;
    blocked = false;
    block_data = false;
    alloc_limit = 4096;
}

static void stop(mg_proto_t *p)
{
    mg_proto_disconnect(p);
}

/* Pads the capture queue to n controls with other gestures at the audio's end (an earlier turn's waiting). */
static void pad_gestures(mg_proto_t *p, unsigned n)
{
    while (p->capq.nctl < n) {
        p->capq.ctl[p->capq.nctl] = (mg_capq_ctl_t){ .at = p->capq.wseq, .queued_ms = 1000, .len = 2,
                                                     .msg = { mg_command_gesture, 0x7f } };
        p->capq.nctl++;
    }
}

/* Pumps until the capture queue has drained (40 rounds at most). */
static void drain(mg_proto_t *p)
{
    for (int i = 0; i < 40 && (p->capq.nctl || mg_proto_capture_pending(p) || p->ctlq.n); i++) {
        mg_proto_capture_pump(p);
    }
}

/* heard[from..] without the padding gestures ('G'), as a string. */
static const char *heard_from(unsigned from)
{
    static char s[sizeof(heard) + 1];
    unsigned k = 0;
    for (unsigned i = from; i < nheard; i++) {
        if (heard[i] != 'G') {
            s[k++] = (char)heard[i];
        }
    }
    s[k] = 0;
    return s;
}

static void proof_answer(void)
{
    static mg_proto_t p;
    /* A token proof answer waiting while the client isn't subscribed to Control: the worker's rounds stop (both
     * pumps it combines), its expiry still runs (the busy error replaces it), and once Control is back (Data still
     * off) it goes, with rounds again while the stack refuses it. */
    init(&p);
    mg_proto_subscribe(&p, MG_CH_CONTROL, false);
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    p.proof_out.len = 3;
    p.proof_out.msg[0] = mg_command_token_proof;
    p.proof_out.since_ms = clock_now;
    assert(!mg_proto_session_pump(&p) && !mg_proto_capture_pump(&p) && p.proof_out.len == 3 && !p.proof_out.busy);
    clock_now += MG_PROOF_ANSWER_MS;
    assert(!mg_proto_session_pump(&p) && !mg_proto_capture_pump(&p) && p.proof_out.busy);   /* expired while off */
    blocked = true;
    mg_proto_subscribe(&p, MG_CH_CONTROL, true);
    assert(mg_proto_session_pump(&p) && mg_proto_capture_pump(&p));   /* runnable: refused, so rounds again */
    unsigned c0 = controls;
    blocked = false;
    mg_proto_session_pump(&p);
    assert(controls == c0 + 1 && !p.proof_out.len && !mg_proto_session_pump(&p));
    stop(&p);
    puts("PASS proof answer: kept while Control is off, where it still expires; it goes once Control is back");
}

static void data_blip(void)
{
    static mg_proto_t p;
    /* The client drops its Data subscription mid-turn on a kept link: the turn's audio can't go and its release is
     * refused. Ending the turn drops what of it still waits and owes its up and stop, which go at once (Control is
     * still on); its held audio never follows them after the resubscribe, its late release sends nothing, and the
     * next press is heard. */
    init(&p);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    block_data = true;
    assert(mg_proto_send_data(&p, silence, 120));   /* held: Data is full */
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    assert(!mg_proto_send_data(&p, silence, 120) && !mg_proto_gesture(&p, mg_gesture_button_up));
    mg_proto_live_end(&p, true);
    assert(nheard == 4 && !memcmp(heard, "DLUS", 4) && !mg_proto_capture_pending(&p));
    block_data = false;
    mg_proto_subscribe(&p, MG_CH_DATA, true);
    drain(&p);
    assert(nheard == 4 && !data && !p.wire_held && !p.wire_open);
    assert(!mg_proto_gesture(&p, mg_gesture_button_up) && nheard == 4);   /* its release, late: no up alone */
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && nheard == 5 && heard[4] == 'D');
    stop(&p);
    puts("PASS data blip: a turn ended with Data unsubscribed owes its up and stop once, never its held audio; its "
         "late release sends nothing; the next press is heard");
}

static void stale_reproof(void)
{
    static mg_proto_t p;
    /* A heard press's stop_mic still waits behind its audio when the client proves itself again (a challenge on the
     * kept link), and the new proof doesn't match within MG_OUTPUT_STALE_MS: the held output goes unsent and the
     * stop is owed and goes, once; a press after the new proof matches is heard. */
    init(&p);
    p.ops.proof_key = proof_key;
    p.ops.proof_clear = proof_clear;
    p.ops.random = proof_random;
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    block_data = true;
    assert(mg_proto_send_data(&p, silence, 120) && mg_proto_gesture(&p, mg_gesture_button_up));
    mg_proto_live_end(&p, true);
    assert(nheard == 3 && !memcmp(heard, "DLU", 3) && p.wire_open);   /* its stop_mic waits behind its audio */
    uint8_t challenge[2 + MG_TOKEN_PROOF_NONCE_LEN] = { mg_command_token_proof, mg_token_proof_challenge };
    mg_proto_write(&p, MG_CH_CONTROL, challenge, sizeof(challenge));
    assert(!mg_proto_proof_matched(&p) && !p.ptt_enabled && mg_proto_output_waiting(&p));
    block_data = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 3 && !data);   /* held for the proof */
    clock_now += MG_OUTPUT_STALE_MS;
    mg_proto_capture_pump(&p);
    assert(nheard == 4 && heard[3] == 'S' && !data && !mg_proto_capture_pending(&p) && !p.wire_open);
    drain(&p);
    assert(nheard == 4);
    p.proof.state = MG_PROOF_MATCHED;   /* the new proof matches, and the client enables push-to-talk again */
    p.ptt_enabled = true;
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && nheard == 5 && heard[4] == 'D');
    stop(&p);
    puts("PASS stale re-proof: a heard stop_mic held past the proof's staleness bound is owed and goes once; a press "
         "after is heard");
}

static void close_slots(void)
{
    static mg_proto_t p;
    /* With the stack refusing everything, a press's controls and an earlier turn's fill the capture queue to
     * MG_CAPQ_CTL_MAX: the press's close (its button_up and stop_mic) still waits in the slots kept for it, lost to
     * nothing; a new button_down is refused while that close waits, and so is a capture start; once the stack takes
     * them again everything goes in order and the next press is heard. */
    init(&p);
    blocked = true;
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(p.capq.nctl == 2);
    pad_gestures(&p, MG_CAPQ_CTL_MAX);
    unsigned lost = p.capq.ctl_lost;
    assert(mg_proto_gesture(&p, mg_gesture_button_up));
    mg_proto_live_end(&p, true);
    assert(p.capq.nctl == MG_CAPQ_CTL_SLOTS && p.capq.ctl_lost == lost);   /* both kept, at their place */
    assert(!mg_proto_gesture(&p, mg_gesture_button_down) && p.capq.nctl == MG_CAPQ_CTL_SLOTS);
    assert(!mg_proto_live_begin(&p, mg_data_type_audio_sbc) && !p.live);
    blocked = false;
    drain(&p);
    assert(!strcmp(heard_from(0), "DLUS") && !p.wire_held && !p.wire_open);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && !strcmp(heard_from(0), "DLUSD"));
    stop(&p);
    puts("PASS close slots: a turn's button_up and stop_mic wait in the slots kept for them; a new button_down and a "
         "capture start are refused while they wait; everything goes in order after");
}

static void owed_ends_first(void)
{
    static mg_proto_t p;
    /* A turn the device ends itself while the client's Data subscription is off owes its up and stop; the stack
     * refuses them, so they wait among the replies. A new press's button_down waits behind them, and goes only once
     * they have: the client never hears a button_down ahead of the last press's close. */
    init(&p);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    blocked = true;
    mg_proto_live_end(&p, true);   /* its ends: owed, kept in the reply outbox */
    assert(nheard == 2 && !memcmp(heard, "DL", 2) && p.ends_owed);
    mg_proto_subscribe(&p, MG_CH_DATA, true);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && p.capq.nctl == 1);   /* queued, behind the ends */
    blocked = false;
    drain(&p);
    assert(nheard == 5 && !memcmp(heard, "DLUSD", 5) && !p.ends_owed && p.wire_held);
    stop(&p);
    puts("PASS owed ends first: a device-ended turn's up and stop go before the next press's button_down");
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } cases[] = {
        { "proof_answer", proof_answer },
        { "data_blip", data_blip },
        { "stale_reproof", stale_reproof },
        { "close_slots", close_slots },
        { "owed_ends_first", owed_ends_first },
    };
    assert(argc == 2);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (!strcmp(argv[1], cases[i].name)) {
            cases[i].run();
            return 0;
        }
    }
    return 2;
}
