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
#include "muse_vstream.h"

static mg_audio_format_t f;       /* a staged capture's format (begin) */
static const uint8_t silence[240];
static bool blocked;              /* the stack refuses every notification */
static bool block_data;           /* the Data channel is full; Control still goes */
static bool refuse_replies;       /* the stack takes a gesture or stop_mic but no other Control message */
static bool want = true;          /* the staged capture's opt-in */
static uint32_t call_epoch;       /* its context: anything but 0 revokes it */
static unsigned wanted_calls, revoke_at;
static uint32_t call_consent = 42;
static size_t alloc_limit = 4096;
static unsigned data, controls, ends;
static unsigned lease_calls, lease_revoke_at;   /* the call consent's reads; from the lease_revoke_at-th on: 0 */
static bool call_mic = true;      /* the board's Mic for the owner's call (ops.call_mic_on) */
static unsigned mic_reads, mic_back_at;   /* the Mic's reads; from the mic_back_at-th on it reads on again */
static unsigned call_ends;        /* the gadget's call end requests the client heard */
static uint8_t heard[32];         /* what the client heard, in order: 'D'own, 'L'abel, 'A'udio, 'U'p, 'S'top */
static unsigned nheard;
static uint32_t clock_now = 1000;

static uint32_t call_consent_lease(void *ctx)
{
    (void)ctx;
    lease_calls++;
    return lease_revoke_at && lease_calls >= lease_revoke_at ? 0 : call_consent;
}

static bool call_mic_on(void *ctx)
{
    (void)ctx;
    mic_reads++;
    return call_mic || (mic_back_at && mic_reads >= mic_back_at);
}

static bool notify(void *ctx, mg_ch_t ch, const uint8_t *m, size_t n)
{
    (void)ctx;
    if (blocked) {
        return false;
    }
    if (refuse_replies && ch == MG_CH_CONTROL && !(n == 2 && m[0] == mg_command_gesture) &&
        !(n == 1 && m[0] == mg_command_stop_mic)) {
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
    call_ends += n == 2 && m[0] == mg_command_live_call && m[1] == mg_live_call_request_end;
    ends += (n == 1 && m[0] == mg_command_stop_mic) ||
            (n == 2 && m[0] == mg_command_gesture && m[1] == mg_gesture_button_up);
    char k = 0;
    if (n == 1 && m[0] == mg_command_stop_mic) {
        k = 'S';
    } else if (n == 2 && m[0] == mg_command_gesture) {
        k = m[1] == mg_gesture_button_up ? 'U' : m[1] == mg_gesture_button_down ? 'D' : 0;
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

/* The staged capture's opt-in, generation 7: off with want, a context (call_epoch), or from its revoke_at-th check. */
static bool wanted(uint32_t gen)
{
    wanted_calls++;
    return (!revoke_at || wanted_calls < revoke_at) && want && gen == 7 && call_epoch == 0;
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
    clock_now = 1000;
    blocked = false;
    block_data = false;
    want = true;
    call_epoch = 0;
    alloc_limit = 4096;
    wanted_calls = revoke_at = 0;
    lease_calls = lease_revoke_at = 0;
    call_mic = true;
    mic_reads = mic_back_at = 0;
    call_ends = 0;
}

static void stop(mg_proto_t *p)
{
    mg_proto_disconnect(p);
}

/* The owner's live call, as a proven client's live_call leaves it. */
static void owner_call(mg_proto_t *p)
{
    p->cfg.live_call = true;
    p->call.state = mg_live_call_state_live;
    p->call.owner_on = true;
}

/* ...with the board's call-mic consent hook, consenting. */
static void owner_call_consent(mg_proto_t *p)
{
    owner_call(p);
    p->ops.call_capture_lease = call_consent_lease;
    call_consent = 42;
}

/* Fills the capture queue's first n slots with held stop_mic controls of an earlier utterance. */
static void held_stops(mg_proto_t *p, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        p->capq.ctl[i] = (mg_capq_ctl_t){ .at = p->capq.wseq, .queued_ms = 1000, .held = true, .len = 1,
                                          .msg = { mg_command_stop_mic } };
    }
    p->capq.nctl = (uint8_t)n;
}

/* Pads the capture queue to MG_CAPQ_CTL_MAX with other gestures at the audio's end. */
static void pad_gestures(mg_proto_t *p)
{
    while (p->capq.nctl < MG_CAPQ_CTL_MAX) {
        p->capq.ctl[p->capq.nctl] = (mg_capq_ctl_t){ .at = p->capq.wseq, .queued_ms = 1000, .len = 2,
                                                     .msg = { mg_command_gesture, 0x7f } };
        p->capq.nctl++;
    }
}

/* Fills the reply outbox to one record short of MG_CTLQ_MAX with busy errors (refused while refuse_replies). */
static void replies_waiting(mg_proto_t *p)
{
    static const uint8_t busy[] = { mg_command_error, mg_command_set_settings, mg_error_data_code, mg_error_code_busy,
                                    0 };
    while (p->ctlq.n < MG_CTLQ_MAX - 1) {
        uint8_t *r = p->ctlq.buf + p->ctlq.used;
        r[0] = sizeof(busy);
        r[1] = 0;
        memcpy(r + 2, busy, sizeof(busy));
        p->ctlq.used = (uint16_t)(p->ctlq.used + 2 + sizeof(busy));
        p->ctlq.n++;
    }
}

/* Pumps until the capture queue has drained (40 rounds at most). */
static void drain(mg_proto_t *p)
{
    for (int i = 0; i < 40 && (p->capq.nctl || mg_proto_capture_pending(p)); i++) {
        mg_proto_capture_pump(p);
    }
}

static bool video(mg_proto_t *p, int fps)
{
    uint8_t m[16] = { mg_command_stream_video, mg_stream_video_start_streaming, fps < 0 ? 3 : 4,
                      mg_stream_video_parameter_codec, mg_data_type_video_h264,
                      mg_stream_video_parameter_width, 160, 0,
                      mg_stream_video_parameter_height, 120, 0,
                      mg_stream_video_parameter_fps, (uint8_t)fps };
    mg_proto_write(p, MG_CH_CONTROL, m, fps < 0 ? 11 : 13);
    return mg_proto_video_active(p);
}

static void video_caps(bool enforced)
{
    static uint8_t ring[8192];
    static muse_vstream_t vs;
    static mg_video_caps_t caps;
    static mg_proto_t v;
    caps = (mg_video_caps_t){ .display_w = 320, .display_h = 240, .max_w = 240, .max_h = 240, .max_fps = 30,
                              .max_fps_enforced = enforced, .sug_w = 160, .sug_h = 120, .sug_fps = 15,
                              .sug_kbps = 300 };
    muse_vstream_init(&vs, ring, sizeof(ring), 1024);
    mg_proto_config_t c = { .video = &caps, .vstream = &vs };
    mg_proto_ops_t o = { .notify = notify, .now_ms = clock_ms };
    mg_proto_init(&v, &c, &o, NULL);
    mg_proto_connect(&v);
    mg_proto_set_mtu(&v, 247);
    mg_proto_subscribe(&v, MG_CH_CONTROL, true);
    mg_proto_subscribe(&v, MG_CH_DATA, true);
    assert(video(&v, 15));
    v.video.shown = 5;   /* a replacement would start its count again */
    if (enforced) {
        assert(video(&v, 31) && v.video.shown == 5);
        assert(video(&v, 30) && !v.video.shown && video(&v, -1));
    } else {
        assert(video(&v, 31) && !v.video.shown);
    }
    mg_proto_disconnect(&v);
}

/* A staged local capture of 30 SBC frames under this connection's lease and generation 7. */
static bool begin(mg_proto_t *p)
{
    assert(mg_codec_format(mg_data_type_audio_sbc, &f));
    return mg_proto_local_capture_begin(p, &f, f.frame_bytes * 30u, p->listen_epoch, 7, wanted);
}

/* A whole staged capture, its output all still queued (the stack refusing everything). */
static void queued(mg_proto_t *p)
{
    blocked = true;
    assert(begin(p));
    assert(mg_proto_send_data(p, silence, f.frame_bytes * 3u));
    mg_proto_gesture(p, mg_gesture_button_up);
    mg_proto_live_end(p, true);
    assert(!p->live && mg_proto_capture_pending(p) && p->local_capture.active);
}

static void local_admission(void)
{
    static mg_proto_t p;
    init(&p);
    want = false;
    assert(!begin(&p) && !data && !controls && !p.live);
    stop(&p);
    /* No room for the whole utterance: refused before anything goes. */
    init(&p);
    alloc_limit = 0;
    assert(!begin(&p) && !data && !controls && !p.live && !p.local_capture.active);
    stop(&p);
    /* Push-to-talk off: refused before anything goes, in the owner's live call too, with or without the board's
     * consent hook (its consent isn't read). */
    init(&p);
    p.ptt_enabled = false;
    assert(!begin(&p) && !data && !controls);
    stop(&p);
    for (unsigned hook = 0; hook < 2; hook++) {
        init(&p);
        p.ptt_enabled = false;
        if (hook) {
            owner_call_consent(&p);
        } else {
            owner_call(&p);
        }
        assert(!begin(&p) && !data && !controls && !p.live && !p.local_capture.active && !lease_calls);
        stop(&p);
    }
    puts("PASS local admission: refused without the opt-in or room for the whole utterance, and with push-to-talk off, "
         "in the owner's live call too");
}

static void local_revocation(void)
{
    static mg_proto_t p;
    /* Its opt-in goes: its queued output is discarded, never sent. */
    init(&p);
    queued(&p);
    want = false;
    mg_proto_capture_pump(&p);
    assert(!mg_proto_capture_pending(&p) && !p.local_capture.active && p.local_capture.aborted);
    blocked = false;
    mg_proto_capture_pump(&p);
    mg_proto_pump(&p);
    assert(!data && !controls);
    stop(&p);
    /* A new proof (the lease's epoch moves). */
    init(&p);
    queued(&p);
    uint32_t lease = p.listen_epoch;
    mg_proto_proof_reset(&p);
    assert(p.listen_epoch != lease);
    mg_proto_capture_pump(&p);
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && !mg_proto_capture_pending(&p) && !p.local_capture.active);
    stop(&p);
    /* Its context. */
    init(&p);
    queued(&p);
    call_epoch = 1;
    mg_proto_capture_pump(&p);
    assert(!mg_proto_capture_pending(&p) && p.local_capture.aborted);
    stop(&p);
    /* No ordinary capture while it stages; a stale token never ends the newer one. */
    init(&p);
    blocked = true;
    assert(begin(&p));
    uint32_t t = p.local_capture.token;
    assert(!mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_local_capture_abort(&p, t));
    assert(begin(&p));
    uint32_t newer = p.local_capture.token;
    assert(newer != t);
    assert(!mg_proto_local_capture_abort(&p, t) && p.live && p.local_capture.token == newer);
    want = false;
    mg_proto_capture_pump(&p);
    stop(&p);
    /* Lossless: once its hold is full a frame is refused, never the oldest dropped. */
    init(&p);
    blocked = true;
    assert(begin(&p));
    while (p.capq.cap - (p.capq.wseq - p.capq.rseq) >= f.frame_bytes * 3u) {
        assert(mg_proto_send_data(&p, silence, f.frame_bytes * 3u));
    }
    uint32_t dropped = p.capq.utt_dropped;
    assert(!mg_proto_send_data(&p, silence, f.frame_bytes * 3u) && p.capq.utt_dropped == dropped);
    mg_proto_local_capture_abort(&p, p.local_capture.token);
    stop(&p);
    /* A complete drain ends it, and its token then aborts nothing. */
    init(&p);
    queued(&p);
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!p.local_capture.active && p.local_capture.complete && !p.local_capture.aborted && data > 0 &&
           !mg_proto_capture_pending(&p));
    assert(!mg_proto_local_capture_abort(&p, p.local_capture.token));
    stop(&p);
    /* Admission reads the opt-in once, right before the claim: gone by then, nothing is claimed or sent; gone at any
     * later read, the take is admitted whole and the next pump ends it, its ends owed and no audio sent. */
    for (unsigned at = 1; at <= 2; at++) {
        init(&p);
        nheard = 0;
        revoke_at = at;
        bool ok = begin(&p);
        assert(ok == (at == 2) && wanted_calls == 1);
        if (ok) {
            assert(nheard == 2 && !memcmp(heard, "DL", 2) && p.turn);
            mg_proto_capture_pump(&p);
            assert(p.local_capture.aborted && !data && nheard == 4 && !memcmp(heard, "DLUS", 4));
        } else {
            assert(!nheard && !p.turn && !p.live && !mg_proto_capture_pending(&p));
        }
        stop(&p);
    }
    /* ...and in the owner's call the board's consent is read with it, once: the capture starts under that value, and
     * a change during its admission is the next pump's to act on. */
    init(&p);
    owner_call_consent(&p);
    nheard = 0;
    lease_revoke_at = 2;
    assert(begin(&p) && lease_calls == 1 && p.capture_call_lease == 42 && nheard == 2);
    mg_proto_capture_pump(&p);
    assert(p.local_capture.aborted && !data && nheard == 4 && !memcmp(heard, "DLUS", 4));
    stop(&p);
    puts("PASS local revocation: the opt-in, a new proof, the context and a stale token; a lossless hold and a "
         "complete drain; the opt-in and the call's consent read once, at admission");
}

static void call_consent_gate(void)
{
    static mg_proto_t p;
    /* No capture in the owner's call without the board's consent. */
    init(&p);
    owner_call_consent(&p);
    call_consent = 0;
    assert(!mg_proto_live_begin(&p, mg_data_type_audio_sbc) && !data);
    stop(&p);
    /* A call capture's queued audio goes unsent once the call ends (and its consent with it). */
    init(&p);
    owner_call_consent(&p);
    blocked = true;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_send_data(&p, silence, 120));
    mg_proto_live_end(&p, true);
    assert(p.capture_call_lease == 42 && mg_proto_capture_pending(&p));
    call_consent = 0;
    p.call.owner_on = false;
    p.call.state = mg_live_call_state_ended;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && !mg_proto_capture_pending(&p) && !p.capture_call_lease);
    stop(&p);
    /* A new consent value never revives the old capture's audio; a new capture takes it. */
    init(&p);
    owner_call_consent(&p);
    blocked = true;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_send_data(&p, silence, 120));
    mg_proto_live_end(&p, true);
    call_consent = 43;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && !mg_proto_capture_pending(&p));
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_send_data(&p, silence, 120) && data > 0);
    mg_proto_live_end(&p, true);
    stop(&p);
    /* A capture under way when the owner call goes live takes the call's consent, and ends when it changes. */
    init(&p);
    p.cfg.live_call = true;
    p.ops.call_capture_lease = call_consent_lease;
    call_consent = 42;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc) && !p.capture_call_lease);
    assert(mg_proto_send_data(&p, silence, 120));
    p.call.state = mg_live_call_state_live;
    p.call.owner_on = true;
    assert(mg_proto_send_data(&p, silence, 120) && p.capture_call_lease == 42);
    unsigned before = data;
    call_consent = 43;
    assert(!mg_proto_send_data(&p, silence, 120) && !p.live && data == before && !mg_proto_capture_pending(&p));
    stop(&p);
    puts("PASS call-mic consent: none without it, End discards queued call audio, a new value revives nothing, a "
         "capture under way takes it as the call goes live");
}

static void readiness_loss(void)
{
    static mg_proto_t p;
    init(&p);
    queued(&p);
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    mg_proto_subscribe(&p, MG_CH_DATA, true);
    assert(mg_proto_ready(&p));
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && !mg_proto_capture_pending(&p) && !p.local_capture.active && p.local_capture.aborted);
    stop(&p);
    init(&p);
    owner_call_consent(&p);
    blocked = true;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_send_data(&p, silence, 120));
    mg_proto_live_end(&p, true);
    mg_proto_subscribe(&p, MG_CH_CONTROL, false);
    mg_proto_subscribe(&p, MG_CH_CONTROL, true);
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && !mg_proto_capture_pending(&p) && !p.capture_call_lease);
    stop(&p);
    init(&p);
    blocked = true;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_send_data(&p, silence, 120));
    mg_proto_live_end(&p, true);
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    mg_proto_subscribe(&p, MG_CH_DATA, true);
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(data > 0);
    stop(&p);
    puts("PASS readiness loss: local and call captures retired before restore, ordinary capture unchanged");
}

static void ptt_off_on(void)
{
    static mg_proto_t p;
    const uint8_t off_on[] = { mg_command_set_settings, mg_setting_parameter_push_to_talk_enabled, 0,
                               mg_setting_parameter_push_to_talk_enabled, 1 };
    init(&p);
    queued(&p);
    mg_proto_write(&p, MG_CH_CONTROL, off_on, sizeof off_on);
    assert(p.ptt_enabled);
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && !mg_proto_capture_pending(&p) && !p.local_capture.active && p.local_capture.aborted);
    stop(&p);
    /* In the owner's live call too, with or without the board's consent hook: a staged capture the client heard,
     * still under way, ends at its next send, none of its audio sent; its up and stop are owed and go once, nothing
     * after them. */
    for (unsigned hook = 0; hook < 2; hook++) {
        init(&p);
        if (hook) {
            owner_call_consent(&p);
        } else {
            owner_call(&p);
        }
        nheard = 0;
        block_data = true;
        assert(begin(&p) && nheard == 2 && !memcmp(heard, "DL", 2));
        assert(mg_proto_send_data(&p, silence, f.frame_bytes * 3u));
        mg_proto_write(&p, MG_CH_CONTROL, off_on, sizeof off_on);
        assert(p.ptt_enabled);
        assert(!mg_proto_send_data(&p, silence, f.frame_bytes * 3u));
        assert(p.local_capture.aborted && !p.live && !mg_proto_capture_pending(&p));
        block_data = false;
        drain(&p);
        mg_proto_capture_pump(&p);
        assert(!data && nheard == 4 && !memcmp(heard, "DLUS", 4) && !p.wire_held && !p.wire_open);
        stop(&p);
    }
    /* A press's capture with the call's consent keeps that consent: its queued audio and its stop go. */
    init(&p);
    owner_call_consent(&p);
    nheard = 0;
    block_data = true;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc) && p.capture_call_lease == 42);
    assert(mg_proto_send_data(&p, silence, 120));
    mg_proto_write(&p, MG_CH_CONTROL, off_on, sizeof off_on);
    mg_proto_live_end(&p, true);
    block_data = false;
    drain(&p);
    assert(data > 0 && !mg_proto_capture_pending(&p) && nheard == 3 && !memcmp(heard, "LAS", 3));
    stop(&p);
    puts("PASS push-to-talk off and on in one write: a home capture ends, and so does an owner call's, its ends owed "
         "once; a press's capture with the call's consent goes on");
}

static void video_fps(void)
{
    video_caps(true);
    video_caps(false);
    puts("PASS video fps: an enforced 30 fps cap refuses 31 without replacing the stream; 15, 30 and unstated go; "
         "unenforced unchanged");
}

static void local_abort(void)
{
    static mg_proto_t p;
    init(&p);
    assert(begin(&p) && p.local_capture.down_sent);
    want = false;
    mg_proto_capture_pump(&p);
    assert(p.local_capture.aborted && ends == 2);
    stop(&p);
    init(&p);
    blocked = true;
    assert(begin(&p) && !p.local_capture.down_sent);
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(p.local_capture.down_sent);
    want = false;
    mg_proto_capture_pump(&p);
    assert(p.local_capture.aborted && ends == 2);
    stop(&p);
    /* Aborted by losing the Control subscription: its up and stop stay owed and reach the client once Control is
     * back; a fresh local capture after is whole. */
    init(&p);
    nheard = 0;
    assert(begin(&p) && p.local_capture.down_sent && nheard >= 1 && heard[0] == 'D');
    mg_proto_subscribe(&p, MG_CH_CONTROL, false);
    mg_proto_capture_pump(&p);
    assert(!p.local_capture.active && p.local_capture.aborted && (p.ends_owed || p.owe_up || p.owe_stop));
    /* The worker's 5 ms rounds (mg_ble.c: session || capq) stop while Control is off, owed output kept. */
    assert(!mg_proto_capture_pump(&p) && !mg_proto_session_pump(&p));
    const uint8_t rq[] = { mg_command_request_status };
    mg_proto_write(&p, MG_CH_CONTROL, rq, sizeof(rq));   /* replies wait too */
    assert(p.ctlq.n && !mg_proto_session_pump(&p) && !mg_proto_capture_pump(&p));
    unsigned heard0 = nheard;
    blocked = true;
    mg_proto_subscribe(&p, MG_CH_CONTROL, true);
    assert(mg_proto_session_pump(&p) || mg_proto_capture_pump(&p));   /* back, and the stack refusing: rounds again */
    blocked = false;
    for (int i = 0; i < 8; i++) {
        mg_proto_session_pump(&p);
        mg_proto_capture_pump(&p);
    }
    assert(!p.ctlq.n && !p.owe_up && !p.owe_stop);
    assert(heard[heard0] == 'U' && heard[heard0 + 1] == 'S');   /* the owed ends first, then the replies */
    nheard = 0;
    assert(begin(&p) && nheard >= 1 && heard[0] == 'D');
    stop(&p);
    /* Its button_up already went while its audio still drains: aborted, it owes only its stop_mic. */
    init(&p);
    nheard = 0;
    assert(begin(&p) && nheard >= 1);
    assert(mg_proto_gesture(&p, mg_gesture_button_up) && !p.wire_held && p.wire_open);
    unsigned h1 = nheard;
    assert(mg_proto_local_capture_abort(&p, p.local_capture.token));
    mg_proto_capture_pump(&p);
    assert(nheard == h1 + 1 && heard[h1] == 'S' && !p.wire_open);
    stop(&p);
    puts("PASS local abort: up and stop only after a button_down that left, owed while Control is off; only the stop "
         "once its up went");
}

/* A press's joining turn while the owner's call connects (no call lease yet), its audio held by a full Data
 * channel: the board's Mic Off revokes it (mg_voice_revoke: mg_proto_capture_revoke). What it holds never goes, the
 * utterance the client heard is closed once (up, stop), the press is over (its release, close and end send nothing),
 * and the next press is whole. One whose button_down still waits goes with nothing heard at all. */
static void joining_mute(void)
{
    static mg_proto_t p;
    init(&p);
    owner_call_consent(&p);
    p.call.state = mg_live_call_state_connecting;
    nheard = 0;
    uint16_t id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && nheard == 2 && !memcmp(heard, "DL", 2));
    block_data = true;
    assert(mg_proto_send_data(&p, silence, 120) && mg_proto_send_data(&p, silence, 120));
    assert(mg_proto_capture_pending(&p) && !data);
    mg_proto_capture_revoke(&p);
    block_data = false;
    drain(&p);
    assert(!data && !mg_proto_capture_pending(&p) && !p.live && nheard == 4 && !memcmp(heard, "DLUS", 4));
    assert(!mg_proto_press_up(&p, id) && !mg_proto_press_close(&p, id));
    mg_proto_live_end(&p, true);
    drain(&p);
    assert(nheard == 4 && !data);
    uint16_t id2 = mg_proto_press_down(&p);
    assert(id2 && id2 != id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && mg_proto_send_data(&p, silence, 120));
    assert(nheard >= 7 && !memcmp(heard + 4, "DLA", 3));
    stop(&p);
    init(&p);
    owner_call_consent(&p);
    p.call.state = mg_live_call_state_connecting;
    nheard = 0;
    blocked = true;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && mg_proto_send_data(&p, silence, 120));
    mg_proto_capture_revoke(&p);
    blocked = false;
    drain(&p);
    assert(!nheard && !data && !mg_proto_press_up(&p, id));
    stop(&p);
    puts("PASS joining mute: a revoked joining turn sends nothing it held, closes once with up and stop, and leaves "
         "its press over");
}

/* The same joining turn, its audio held by a full Data channel, when the board's Mic for the call goes off
 * (ops.call_mic_on) and Data has room again: the worker pumps before the voice task runs, and no revoke comes from
 * the caller. Nothing it holds goes and its press is closed once (up, stop), while it still captures, after its release
 * and capture end, and once the call is live (a drain the live call doesn't adopt). The same when the call's end
 * reaches the transport before any pump: the client's ended, or the gadget's own end while the call connects or is
 * only asked. The end acts on the one read of the Mic it makes, so a Mic back on right after that read keeps nothing,
 * and the gadget's end request is queued ahead of the ends it owes, so a reply outbox with one record left still takes
 * it. With the Mic on, or with no hook, the drain goes (after an end, as an ordinary push-to-talk turn). */
static void joining_mic_off(void)
{
    static mg_proto_t p;
    static const uint8_t ended[] = { mg_command_live_call, mg_live_call_state_ended };
    /* 0 capturing, 1 released and ended, 2 then the call live, 3 no hook; released and ended, then before any pump:
     * 4 the client's ended, 5 the gadget's end while connecting, 6 the gadget's end while only asked, 7 the client's
     * ended with the Mic on, 8 the client's ended with the Mic back on from the read after the end's, 9 the gadget's
     * end while connecting with the stack refusing replies and one record left in the reply outbox */
    for (int at = 0; at < 10; at++) {
        init(&p);
        owner_call_consent(&p);
        p.call.state = mg_live_call_state_connecting;
        if (at == 6) {
            p.call.state = mg_live_call_state_idle;
            p.call.owner_on = false;
            mg_proto_live_call_request(&p, true);   /* pending until the client answers */
        }
        if (at != 3) {
            p.ops.call_mic_on = call_mic_on;
        }
        nheard = 0;
        uint16_t id = mg_proto_press_down(&p);
        assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && nheard == 2 && !memcmp(heard, "DL", 2));
        block_data = true;
        assert(mg_proto_send_data(&p, silence, 120) && mg_proto_send_data(&p, silence, 120));
        if (at) {
            assert(mg_proto_press_up(&p, id));
            mg_proto_live_end(&p, true);
            assert(!p.live && mg_proto_capture_pending(&p));
        }
        if (at == 2) {
            p.call.state = mg_live_call_state_live;
            mg_proto_capture_pump(&p);
            assert(mg_proto_capture_pending(&p) && !p.capture_call_lease && !data);
        }
        call_mic = at == 7;
        block_data = false;
        if (at == 8) {
            mic_back_at = mic_reads + 2;   /* the end's read sees it off, every later one on */
        }
        if (at == 9) {
            refuse_replies = true;
            replies_waiting(&p);
        }
        if (at == 4 || at == 7 || at == 8) {
            mg_proto_write(&p, MG_CH_CONTROL, ended, sizeof(ended));
            assert(!p.call.owner_on);
        } else if (at == 5 || at == 6 || at == 9) {
            mg_proto_live_call_request(&p, false);
            assert(!p.call.pending && !p.call.owner_on);
        } else {
            mg_proto_capture_pump(&p);
        }
        if (at == 9) {
            refuse_replies = false;
            mg_proto_capture_pump(&p);
            assert(call_ends == 1 && !p.ctlq.n && !p.owe_stop);   /* the end request went, then the owed stop */
        }
        if (at == 3 || at == 7) {
            drain(&p);
            assert(data > 0 && !mg_proto_capture_pending(&p) && nheard == 5 && !memcmp(heard, "DLUAS", 5));
        } else {
            assert(!data && !mg_proto_capture_pending(&p) && !p.live && nheard == 4 && !memcmp(heard, "DLUS", 4));
            assert(!mg_proto_send_data(&p, silence, 120) && !mg_proto_press_up(&p, id));   /* the voice task's next */
            mg_proto_live_end(&p, true);
            drain(&p);
            assert(nheard == 4 && !data);
        }
        stop(&p);
    }
    puts("PASS joining mic off: the call's Mic going off ends a joining turn and its queued audio at the worker's "
         "pump, closed once, also after its release, once the call is live and when the call's end comes first, on "
         "the end's one read of the Mic and with the gadget's end request kept; with the Mic on or without the hook "
         "the drain goes");
}

static void call_mute(void)
{
    static mg_proto_t p;
    const uint8_t bad[] = { mg_command_change_data_type };   /* too short: its invalid_length reply waits */
    /* Muted before anything of the press went: nothing of it ever goes. */
    init(&p);
    owner_call_consent(&p);
    blocked = true;
    assert(mg_proto_gesture(&p, mg_gesture_button_down));
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc) && mg_proto_send_data(&p, silence, 120));
    call_consent = 0;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && !controls && !mg_proto_capture_pending(&p) && !p.live);
    stop(&p);
    /* Its button_down heard: the mute closes it with up and stop. */
    init(&p);
    owner_call_consent(&p);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && controls == 1);
    blocked = true;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc) && mg_proto_send_data(&p, silence, 120));
    call_consent = 0;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && ends == 2 && controls == 3);
    stop(&p);
    /* Press 1 heard (down, label), its up and stop waiting; press 2's down waits behind them: the mute sends press
     * 1's ends, and nothing of press 2. */
    init(&p);
    owner_call_consent(&p);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc) &&
           controls == 2);
    blocked = true;
    assert(mg_proto_send_data(&p, silence, 120));
    mg_proto_gesture(&p, mg_gesture_button_up);
    mg_proto_live_end(&p, true);
    mg_proto_gesture(&p, mg_gesture_button_down);
    assert(p.capq.nctl >= 3 && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    call_consent = 0;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(!data && controls == 4 && ends == 2 && !mg_proto_capture_pending(&p));
    stop(&p);
    /* The mute's up and stop kept in the reply outbox (the stack refused them): the next press's down goes after
     * them. */
    init(&p);
    owner_call_consent(&p);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    blocked = true;
    call_consent = 0;
    mg_proto_capture_pump(&p);
    assert(p.ctlq.n >= 2 && !p.wire_held && !p.wire_open);   /* its ends kept */
    p.call.owner_on = false;
    nheard = 0;
    blocked = false;
    assert(mg_proto_gesture(&p, mg_gesture_button_down));
    mg_proto_capture_pump(&p);
    assert(nheard == 3 && heard[0] == 'U' && heard[1] == 'S' && heard[2] == 'D' && !p.ctlq.n && p.wire_held);
    stop(&p);
    /* A press taken behind the mute's kept ends (its down queued, not refused): its capture starts, and the client
     * hears the ends, then its button_down, its label and its audio, in that order. */
    init(&p);
    owner_call_consent(&p);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    blocked = true;
    call_consent = 0;
    mg_proto_capture_pump(&p);
    assert(p.ends_owed && !p.owe_up && !p.owe_stop);   /* its ends kept in the outbox */
    p.call.owner_on = false;
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && p.capq.nctl == 1);   /* queued behind them */
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc) && p.live && mg_proto_send_data(&p, silence, 120));
    nheard = 0;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(nheard >= 5 && !memcmp(heard, "USDLA", 5));
    stop(&p);
    /* The reply outbox full too (16 replies waiting): the mute's up and stop stay owed; the next press finds the
     * capture queue full and takes its best-effort way out, and still goes after them. */
    init(&p);
    owner_call_consent(&p);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    blocked = true;
    for (int i = 0; i < 32 && p.ctlq.n < MG_CTLQ_MAX; i++) {
        mg_proto_write(&p, MG_CH_CONTROL, bad, sizeof(bad));
    }
    assert(p.ctlq.n == MG_CTLQ_MAX);
    call_consent = 0;
    mg_proto_capture_pump(&p);
    assert(p.owe_up && p.owe_stop && !p.wire_held && !p.wire_open);   /* refused everywhere: owed */
    p.call.owner_on = false;
    held_stops(&p, MG_CAPQ_CTL_MAX);
    nheard = 0;
    blocked = false;
    refuse_replies = true;   /* the replies ahead of the owed ends can't go yet; a gesture could */
    assert(!mg_proto_gesture(&p, mg_gesture_button_down) && !nheard && p.owe_up && p.owe_stop);   /* not ahead */
    unsigned data0 = data;
    assert(!mg_proto_live_begin(&p, mg_data_type_audio_sbc) && !p.live);   /* nor its capture: nothing committed */
    assert(!mg_proto_send_data(&p, silence, 120) && data == data0);
    refuse_replies = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 2 && heard[0] == 'U' && heard[1] == 'S' && !p.owe_up && !p.owe_stop && !p.ctlq.n);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && nheard == 3 && heard[2] == 'D');
    p.capq.nctl = 0;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc) && p.live && mg_proto_send_data(&p, silence, 120));
    stop(&p);
    /* Room in the outbox again and the stack open: the owed ends go first on the next press's own way out. */
    init(&p);
    owner_call_consent(&p);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    blocked = true;
    for (int i = 0; i < 32 && p.ctlq.n < MG_CTLQ_MAX; i++) {
        mg_proto_write(&p, MG_CH_CONTROL, bad, sizeof(bad));
    }
    call_consent = 0;
    mg_proto_capture_pump(&p);
    assert(p.owe_up && p.owe_stop);
    p.call.owner_on = false;
    held_stops(&p, MG_CAPQ_CTL_MAX);
    nheard = 0;
    blocked = false;
    assert(mg_proto_gesture(&p, mg_gesture_button_down));
    assert(nheard == 3 && heard[0] == 'U' && heard[1] == 'S' && heard[2] == 'D' && !p.owe_up && !p.owe_stop &&
           !p.ctlq.n);
    p.capq.nctl = 0;
    stop(&p);
    puts("PASS call mute of a press: up and stop only after its button_down left; a down queued behind a heard press "
         "stays unsent; the mute's ends go before the next press's down");
}

/* A heard press in the owner's call, muted with the stack refusing everything: its ends kept in the outbox. */
static void muted_press_kept(mg_proto_t *p)
{
    init(p);
    owner_call_consent(p);
    assert(mg_proto_gesture(p, mg_gesture_button_down) && mg_proto_live_begin(p, mg_data_type_audio_sbc));
    blocked = true;
    call_consent = 0;
    mg_proto_capture_pump(p);
    p->call.owner_on = false;
}

static void press_rollback(void)
{
    static mg_proto_t p;
    /* A press queued behind the kept ends goes out once they do (pumped), then its capture fails: it is closed. */
    muted_press_kept(&p);
    uint16_t id = mg_proto_press_down(&p);
    assert(id && p.capq.nctl == 1);
    nheard = 0;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 3 && !memcmp(heard, "USD", 3) && !p.capq.nctl);   /* pumped */
    mg_proto_press_abandon(&p, id);
    assert(nheard == 5 && !memcmp(heard, "USDUS", 5) && !p.wire_held && !p.wire_open);
    assert(!mg_proto_press_up(&p, id) && nheard == 5);   /* its release, late: nothing */
    stop(&p);
    /* A taken press whose capture can't start: still queued behind the kept ends, its button_down goes unsent;
     * heard, it is closed with button_up and stop_mic as ends the device sends itself. */
    muted_press_kept(&p);
    id = mg_proto_press_down(&p);
    assert(id && p.capq.nctl == 1);   /* queued, not heard */
    mg_proto_press_abandon(&p, id);
    assert(!p.capq.nctl);
    nheard = 0;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 2 && heard[0] == 'U' && heard[1] == 'S');   /* the old ends only */
    id = mg_proto_press_down(&p);
    assert(id && nheard == 3 && heard[2] == 'D' && p.wire_held && p.wire_open);   /* heard */
    mg_proto_press_abandon(&p, id);
    assert(nheard == 5 && heard[3] == 'U' && heard[4] == 'S' && !p.wire_held && !p.wire_open);
    stop(&p);
    /* Its release during the failed start: queued behind kept ends, its down and up both go unsent; heard, with
     * its up still queued, the up comes out of the queue and its up and stop go, in order, as ends kept until
     * taken; heard and its up sent, only its stop_mic. */
    muted_press_kept(&p);
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_press_up(&p, id) && p.capq.nctl == 2);
    mg_proto_press_abandon(&p, id);
    assert(!p.capq.nctl);
    nheard = 0;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 2 && !memcmp(heard, "US", 2));   /* the old ends only */
    id = mg_proto_press_down(&p);
    assert(id && nheard == 3);   /* heard */
    blocked = true;
    assert(mg_proto_press_up(&p, id) && p.capq.nctl == 1);   /* its release's up waits */
    mg_proto_press_abandon(&p, id);
    assert(!p.capq.nctl && (p.ends_owed || p.owe_up));   /* kept as ends, in order */
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 5 && heard[3] == 'U' && heard[4] == 'S' && !p.wire_held && !p.wire_open);
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_press_up(&p, id) && nheard == 7);   /* heard: D, U */
    mg_proto_press_abandon(&p, id);
    assert(nheard == 8 && heard[7] == 'S' && !p.wire_open);   /* only its stop_mic */
    stop(&p);
    /* Its release claimed, then the failed start closes the press before the release's up goes: the late up sends
     * nothing, whether or not a new press opened meanwhile (that one keeps its own up). */
    init(&p);
    nheard = 0;
    id = mg_proto_press_down(&p);
    assert(id && nheard == 1);
    mg_proto_press_abandon(&p, id);
    assert(nheard == 3 && !memcmp(heard, "DUS", 3));
    assert(!mg_proto_press_up(&p, id) && nheard == 3);
    id = mg_proto_press_down(&p);
    assert(id && nheard == 4);
    uint16_t id2 = mg_proto_press_down(&p);
    assert(id2 && id2 != id && nheard == 5);   /* a rapid new press */
    mg_proto_press_abandon(&p, id);
    assert(!mg_proto_press_up(&p, id) && nheard == 5);   /* the old one's: nothing at all */
    assert(mg_proto_press_up(&p, id2) && nheard == 6 && heard[5] == 'U');   /* the new press keeps its own */
    stop(&p);
    /* Heard down, its release's up in the capture queue's last slot, then the failed start: the up leaves the
     * queue and its up and stop go as kept ends, in order, Control writable or not; the older controls stay. */
    for (int refused = 0; refused < 2; refused++) {   /* 0: Control writable, Data blocked; 1: all refused, then not */
        init(&p);
        nheard = 0;
        block_data = !refused;
        id = mg_proto_press_down(&p);
        assert(id && nheard == 1);
        held_stops(&p, MG_CAPQ_CTL_MAX - 1);
        assert(mg_proto_press_up(&p, id) && p.capq.nctl == MG_CAPQ_CTL_MAX && nheard == 1);   /* queued last */
        mg_capq_ctl_t kept[MG_CAPQ_CTL_MAX - 1];
        memcpy(kept, p.capq.ctl, sizeof(kept));
        blocked = refused;
        mg_proto_press_abandon(&p, id);
        assert(p.capq.nctl == MG_CAPQ_CTL_MAX - 1 && !memcmp(kept, p.capq.ctl, sizeof(kept)));
        if (refused) {
            assert(nheard == 1 && (p.ends_owed || p.owe_up || p.owe_stop));
            blocked = false;
            mg_proto_capture_pump(&p);
        }
        assert(nheard == 3 && !memcmp(heard, "DUS", 3) && !p.owe_up && !p.owe_stop && !p.wire_held && !p.wire_open);
        assert(!mg_proto_press_up(&p, id) && nheard == 3);   /* a late release: nothing */
        block_data = false;
        p.capq.nctl = 0;
        stop(&p);
    }
    /* The press's button_down takes the capture queue's last slot; its label then finds no room, so its capture is
     * refused: the press withdraws only its own unsent down (the controls before it stay), and the next press is
     * whole. */
    init(&p);
    held_stops(&p, MG_CAPQ_CTL_MAX - 1);
    nheard = 0;
    id = mg_proto_press_down(&p);
    assert(id && p.capq.nctl == MG_CAPQ_CTL_MAX && !nheard);   /* taken: queued last */
    assert(!mg_proto_live_begin(&p, mg_data_type_audio_sbc) && !p.live);   /* its label has no place */
    mg_proto_press_abandon(&p, id);
    assert(p.capq.nctl == MG_CAPQ_CTL_MAX - 1 && p.capq.ctl[MG_CAPQ_CTL_MAX - 2].msg[0] == mg_command_stop_mic &&
           !nheard);
    p.capq.nctl = 0;
    mg_proto_capture_pump(&p);
    assert(!nheard);   /* nothing of it ever reaches the client */
    assert(mg_proto_press_down(&p) && mg_proto_live_begin(&p, mg_data_type_audio_sbc) &&
           mg_proto_send_data(&p, silence, 120));
    assert(nheard >= 3 && !memcmp(heard, "DLA", 3));
    stop(&p);
    puts("PASS press rollback: a press whose capture can't start owes exactly what of its close went unsent; a late "
         "release sends nothing");
}

static void press_closed(void)
{
    static mg_proto_t p;
    /* The client drops its Data subscription mid-press in an owner call (Control still on): the call's capture ends
     * and the device closes the heard press itself (U, S). That press is over: its late release, its rollback and
     * the Data subscription's return send nothing more; the next press is whole. */
    init(&p);
    owner_call_consent(&p);
    nheard = 0;
    uint16_t id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && p.capture_call_lease);
    assert(nheard == 2 && !memcmp(heard, "DL", 2));
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    mg_proto_capture_pump(&p);
    assert(nheard == 4 && !memcmp(heard, "DLUS", 4) && !p.wire_held && !p.wire_open && !p.press.id);
    assert(!mg_proto_press_up(&p, id) && nheard == 4);
    mg_proto_press_abandon(&p, id);
    assert(nheard == 4 && !p.owe_up && !p.owe_stop);
    mg_proto_subscribe(&p, MG_CH_DATA, true);
    mg_proto_capture_pump(&p);
    assert(nheard == 4);
    uint16_t id2 = mg_proto_press_down(&p);
    assert(id2 && nheard == 5 && heard[4] == 'D' && mg_proto_press_up(&p, id2) && nheard == 6);
    stop(&p);
    /* A press whose button_down still waits when the call's lease goes (the stack refusing everything): it goes
     * unsent with the dropped controls, and its release sends nothing. */
    init(&p);
    owner_call_consent(&p);
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    blocked = true;
    id = mg_proto_press_down(&p);
    assert(id && p.capq.nctl >= 1 && !p.press.down_sent);
    call_consent = 0;
    mg_proto_capture_pump(&p);
    assert(!p.press.id && !p.capq.nctl);
    blocked = false;
    nheard = 0;
    assert(!mg_proto_press_up(&p, id) && !nheard);
    stop(&p);
    /* The same with the client's Control subscription off when the capture goes (nothing can be told), then back. */
    init(&p);
    owner_call_consent(&p);
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    blocked = true;
    id = mg_proto_press_down(&p);
    assert(id && !p.press.down_sent);
    mg_proto_subscribe(&p, MG_CH_CONTROL, false);
    call_consent = 0;
    mg_proto_capture_pump(&p);
    assert(!p.press.id && !p.capq.nctl);
    mg_proto_subscribe(&p, MG_CH_CONTROL, true);
    blocked = false;
    nheard = 0;
    mg_proto_capture_pump(&p);
    assert(!mg_proto_press_up(&p, id) && !nheard);
    stop(&p);
    /* A heard press when the call's lease goes with Control unsubscribed: its up and stop stay owed and reach the
     * client once Control is back; its late release sends nothing more. */
    init(&p);
    owner_call_consent(&p);
    nheard = 0;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && nheard == 2);
    mg_proto_subscribe(&p, MG_CH_CONTROL, false);
    call_consent = 0;
    mg_proto_capture_pump(&p);
    assert(!p.press.id && nheard == 2 && (p.ends_owed || p.owe_up || p.owe_stop));
    mg_proto_subscribe(&p, MG_CH_CONTROL, true);
    for (int i = 0; i < 4; i++) {
        mg_proto_capture_pump(&p);
    }
    assert(nheard == 4 && !memcmp(heard, "DLUS", 4) && !p.owe_up && !p.owe_stop);
    assert(!mg_proto_press_up(&p, id) && nheard == 4);
    stop(&p);
    /* A release that comes after the link went and came back: that press is gone with the link; its up and its
     * rollback send nothing. */
    init(&p);
    nheard = 0;
    id = mg_proto_press_down(&p);
    assert(id && nheard == 1);
    mg_proto_disconnect(&p);
    mg_proto_connect(&p);
    mg_proto_set_mtu(&p, 247);
    mg_proto_subscribe(&p, MG_CH_CONTROL, true);
    mg_proto_subscribe(&p, MG_CH_DATA, true);
    p.proof.state = MG_PROOF_MATCHED;
    assert(!mg_proto_press_up(&p, id) && nheard == 1);
    mg_proto_press_abandon(&p, id);
    assert(nheard == 1 && !p.owe_up && !p.owe_stop);
    stop(&p);
    /* A plain gesture's press (no id) that the device closes while the talk key is still held (the owner's app clears
     * the token): its up and stop go once, and the caller's own release after them sends no second up. */
    init(&p);
    p.ops.proof_key = proof_key;
    p.ops.proof_clear = proof_clear;
    p.ops.random = proof_random;
    nheard = 0;
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_send_data(&p, silence, 120) && nheard == 3 && !memcmp(heard, "DLA", 3));
    const uint8_t token_clear[] = { mg_command_token_proof, mg_token_proof_clear };
    mg_proto_write(&p, MG_CH_CONTROL, token_clear, sizeof(token_clear));
    assert(!p.live && nheard == 5 && !memcmp(heard, "DLAUS", 5) && !p.wire_held && !p.wire_open);
    assert(!mg_proto_gesture(&p, mg_gesture_button_up) && nheard == 5);
    mg_proto_live_end(&p, true);
    drain(&p);
    assert(nheard == 5);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_gesture(&p, mg_gesture_button_up));
    assert(nheard == 7 && !memcmp(heard + 5, "DU", 2));   /* the next press is whole */
    stop(&p);
    puts("PASS closed press: one the device closed or the link took sends nothing more at its release or rollback");
}

static void held_turns(void)
{
    static mg_proto_t p;
    /* A held live turn (the client not ready yet) taken to the offline clip queue while connected: its press's
     * unsent button_down goes with it, and its release (before or after the rollback) sends nothing; an earlier
     * unheld control stays. */
    init(&p);
    blocked = true;
    p.ptt_enabled = false;   /* push-to-talk off: the live turn waits (held) */
    p.capq.ctl[0] = (mg_capq_ctl_t){ .at = p.capq.wseq, .queued_ms = 1000, .len = 1, .msg = { mg_command_stop_mic } };
    p.capq.nctl = 1;
    assert(mg_proto_held_turn_begin(&p, 0));
    uint16_t id = mg_proto_press_down(&p);
    assert(id && p.capq.nctl == 2 && p.capq.ctl[1].held);
    (void)mg_proto_held_turn_take(&p, NULL, 0);
    assert(!p.press.id && p.capq.nctl == 1 && p.capq.ctl[0].msg[0] == mg_command_stop_mic);
    nheard = 0;
    blocked = false;
    assert(!mg_proto_press_up(&p, id));
    mg_proto_press_abandon(&p, id);
    mg_proto_capture_pump(&p);
    assert(nheard == 1 && heard[0] == 'S');   /* only the earlier control */
    stop(&p);
    /* A held turn dropped while a press's button_down still waits outside it: that press keeps going (its down
     * and, later, its up). */
    init(&p);
    nheard = 0;
    blocked = true;
    id = mg_proto_press_down(&p);
    assert(id && p.capq.nctl == 1 && !p.capq.ctl[0].held);
    assert(mg_proto_turn_hold(&p, 6) && mg_proto_turn_drop(&p, false));
    assert(p.press.id == id && p.capq.nctl == 1);
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 1 && heard[0] == 'D');
    assert(mg_proto_press_up(&p, id) && nheard == 2 && heard[1] == 'U');
    stop(&p);
    /* An older utterance still draining (its audio, up and stop wait) and the next press held for the minrise
     * guard: its capture fails and the held turn is dropped with its button_down. Rolling it back owes nothing and
     * never stops the older utterance early: the client hears the older one whole, once. */
    init(&p);
    nheard = 0;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc));   /* D, L heard */
    blocked = true;
    assert(mg_proto_send_data(&p, silence, 120));
    mg_proto_press_up(&p, id);
    mg_proto_live_end(&p, true);
    assert(p.wire_open && mg_proto_turn_hold(&p, 6));
    id = mg_proto_press_down(&p);
    assert(id);   /* held */
    assert(mg_proto_turn_drop(&p, false));
    assert(!p.press.id && !mg_proto_press_up(&p, id));   /* dropped unsent with its held turn: no orphan up later */
    mg_proto_press_abandon(&p, id);
    assert(!p.owe_up && !p.owe_stop && !p.ends_owed);
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 5 && !memcmp(heard, "DLAUS", 5) && !p.wire_open);   /* the older one whole; nothing of the next */
    assert(mg_proto_press_down(&p) && nheard == 6 && heard[5] == 'D');   /* a fresh press */
    stop(&p);
    /* A held live turn queued before push-to-talk was on goes once the client enables it: its button_down is an
     * utterance's. The stack takes that down and refuses its label, and the call's consent goes before the next pump:
     * the given-up close owes its up and its stop, each once. */
    init(&p);
    owner_call_consent(&p);
    p.ptt_enabled = false;
    nheard = 0;
    assert(mg_proto_held_turn_begin(&p, 0));
    id = mg_proto_press_down(&p);
    assert(id && p.capq.ctl[0].held && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    p.ptt_enabled = true;
    refuse_replies = true;
    mg_proto_capture_pump(&p);
    assert(nheard == 1 && heard[0] == 'D' && p.wire_held && p.capq.nctl);   /* released; its label waits */
    refuse_replies = false;
    call_consent = 0;
    mg_proto_capture_pump(&p);
    drain(&p);
    assert(nheard == 3 && !memcmp(heard, "DUS", 3) && !p.wire_held && !p.wire_open && !p.press.id);
    stop(&p);
    /* The same turn released before its capture begins (push-to-talk comes on between its button_down and its
     * capture start): its button_down still counts as an utterance's. Its label refused and Data's subscription lost
     * before the label goes, the given-up close owes its up and its stop, each once. */
    init(&p);
    p.ptt_enabled = false;
    nheard = 0;
    assert(mg_proto_held_turn_begin(&p, 0));
    id = mg_proto_press_down(&p);
    assert(id && p.capq.ctl[0].held);
    p.ptt_enabled = true;
    mg_proto_capture_pump(&p);
    assert(nheard == 1 && heard[0] == 'D' && !mg_proto_held_turn(&p));   /* released */
    refuse_replies = true;
    assert(mg_proto_live_begin(&p, mg_data_type_audio_sbc) && p.capq.nctl);   /* its label waits */
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    mg_proto_live_end(&p, true);
    refuse_replies = false;
    drain(&p);
    assert(nheard == 3 && !memcmp(heard, "DUS", 3) && !p.wire_held && !p.wire_open && !p.press.id);
    stop(&p);
    /* That turn's press released before its capture begins (its up taken), and the capture then refused (Data's
     * subscription lost first): the press still carries an utterance, so its rollback owes its stop, once, and a
     * staged capture starts once Data is back. */
    init(&p);
    p.ptt_enabled = false;
    nheard = 0;
    assert(mg_proto_held_turn_begin(&p, 0));
    id = mg_proto_press_down(&p);
    assert(id && p.capq.ctl[0].held);
    p.ptt_enabled = true;
    mg_proto_capture_pump(&p);
    assert(nheard == 1 && heard[0] == 'D' && !mg_proto_held_turn(&p));   /* released */
    assert(mg_proto_press_up(&p, id) && nheard == 2 && heard[1] == 'U');
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    assert(!mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    mg_proto_press_abandon(&p, id);
    drain(&p);
    assert(nheard == 3 && !memcmp(heard, "DUS", 3) && !p.wire_held && !p.wire_open && !p.press.id);
    mg_proto_subscribe(&p, MG_CH_DATA, true);
    assert(begin(&p) && nheard == 5 && !memcmp(heard + 3, "DL", 2));   /* a fresh staged capture */
    stop(&p);
    /* A gesture-only press queued behind that held turn (a Wi-Fi-routed press still sends its BLE gesture): only the
     * held turn's own button_down counts as an utterance's, so once push-to-talk is on the client hears the turn
     * whole, then that press's down and up, and nothing is left open. */
    init(&p);
    p.ptt_enabled = false;
    nheard = 0;
    assert(mg_proto_held_turn_begin(&p, 0));
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_send_data(&p, silence, 120) && mg_proto_gesture(&p, mg_gesture_button_up));
    mg_proto_live_end(&p, true);
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_gesture(&p, mg_gesture_button_up));
    p.ptt_enabled = true;
    drain(&p);
    assert(nheard == 7 && !memcmp(heard, "DLAUSDU", 7) && !p.wire_held && !p.wire_open);
    stop(&p);
    /* A second press's capture held behind a held turn (its own hold refused while the first is held): its own
     * button_down counts as an utterance's too. Once push-to-talk is on the first turn goes whole and the second's
     * button_down goes, its label refused; Data's subscription lost before that label goes, the given-up close owes
     * the second's up and its stop, each once. */
    init(&p);
    p.ptt_enabled = false;
    nheard = 0;
    assert(mg_proto_held_turn_begin(&p, 0));
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    assert(mg_proto_send_data(&p, silence, 120) && mg_proto_gesture(&p, mg_gesture_button_up));
    mg_proto_live_end(&p, true);
    assert(!mg_proto_held_turn_begin(&p, 0));   /* the first is still held */
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    p.ptt_enabled = true;
    block_data = true;
    mg_proto_capture_pump(&p);
    assert(nheard == 2 && !memcmp(heard, "DL", 2));   /* released; the first's audio waits for Data */
    block_data = false;
    refuse_replies = true;
    mg_proto_capture_pump(&p);
    assert(nheard == 6 && !memcmp(heard, "DLAUSD", 6) && p.wire_held && p.capq.nctl);   /* the second's label waits */
    mg_proto_subscribe(&p, MG_CH_DATA, false);
    mg_proto_live_end(&p, true);
    refuse_replies = false;
    drain(&p);
    assert(nheard == 8 && !memcmp(heard, "DLAUSDUS", 8) && !p.wire_held && !p.wire_open);
    stop(&p);
    puts("PASS held turns: a dropped held turn takes only its own press's unsent controls; an older utterance goes "
         "whole; a released one closed before its label goes owes its up and stop, also when released before its "
         "capture began; one whose press is released before a capture that can't begin owes its stop at the "
         "rollback; a gesture-only press queued behind one leaves nothing open; a second capture held behind one "
         "closes with its stop");
}

static void press_close(void)
{
    static mg_proto_t p;
    /* The turn ends normally while its release is on its way (claimed, not yet at the protocol): the turn's close
     * sends the one up (at once, as a release's goes: ahead of the post-roll audio), then the stop after the audio;
     * the late release sends nothing; a fresh press is whole. */
    init(&p);
    nheard = 0;
    block_data = true;
    uint16_t id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && mg_proto_send_data(&p, silence, 120));
    assert(mg_proto_press_close(&p, id));
    mg_proto_live_end(&p, true);
    assert(!mg_proto_press_up(&p, id));   /* the release, late */
    block_data = false;
    drain(&p);
    assert(nheard == 5 && !memcmp(heard, "DLUAS", 5));
    uint16_t id2 = mg_proto_press_down(&p);
    assert(id2 && nheard == 6 && heard[5] == 'D');
    stop(&p);
    /* ...with the stack refusing everything: its up waits at the audio's end behind its stop's place, and a late
     * release still sends nothing more. */
    init(&p);
    nheard = 0;
    blocked = true;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && mg_proto_send_data(&p, silence, 120));
    assert(mg_proto_press_close(&p, id) && !p.press.up_sent);
    mg_proto_live_end(&p, true);
    assert(!mg_proto_press_up(&p, id));
    blocked = false;
    drain(&p);
    assert(nheard == 5 && !memcmp(heard, "DLAUS", 5));
    stop(&p);
    /* ...its release's up queued with Control blocked (not yet sent): the close adds no second up; on recovery one
     * U, then S. */
    init(&p);
    nheard = 0;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && nheard == 2);
    blocked = true;
    assert(mg_proto_send_data(&p, silence, 120) && mg_proto_press_up(&p, id));
    assert(!p.press.up_sent && p.capq.nctl >= 1 && p.capq.ctl[p.capq.nctl - 1].press == id &&
           p.capq.ctl[p.capq.nctl - 1].msg[1] == mg_gesture_button_up);
    unsigned n_before = p.capq.nctl;
    assert(mg_proto_press_close(&p, id) && p.capq.nctl == n_before);
    mg_proto_live_end(&p, true);
    blocked = false;
    drain(&p);
    assert(nheard == 5 && !memcmp(heard, "DLAUS", 5));
    stop(&p);
    /* ...and when its release's up already went (Data blocked only): the close adds no second up. */
    init(&p);
    nheard = 0;
    block_data = true;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && mg_proto_send_data(&p, silence, 120));
    assert(mg_proto_press_up(&p, id) && mg_proto_press_close(&p, id));
    mg_proto_live_end(&p, true);
    block_data = false;
    drain(&p);
    assert(nheard == 5 && !memcmp(heard, "DLUAS", 5));
    stop(&p);
    /* An earlier press's normal close waits behind its audio (Data blocked, Control open) in the close slots: a new
     * press's button_down never goes ahead of it by the full queue's fallback; once the audio goes, D, L, audio,
     * U, S, then the new press. */
    init(&p);
    nheard = 0;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && nheard == 2);
    block_data = true;
    assert(mg_proto_send_data(&p, silence, 120));
    pad_gestures(&p);
    assert(mg_proto_press_up(&p, id) && p.capq.nctl == MG_CAPQ_CTL_MAX + 1);
    mg_proto_live_end(&p, true);
    assert(p.capq.nctl == MG_CAPQ_CTL_SLOTS);
    assert(!mg_proto_press_down(&p) && nheard == 2 && p.press.id == id);   /* refused; nothing went */
    block_data = false;
    drain(&p);
    assert(nheard == 5 && !memcmp(heard, "DLAUS", 5));
    id2 = mg_proto_press_down(&p);
    assert(id2 && nheard == 6 && heard[5] == 'D');
    stop(&p);
    /* A heard press's normal close with the capture queue full of earlier controls: its release's button_up and its
     * stop_mic still wait at their place (the slots kept for a close), and the client hears D, L, the controls
     * before, the audio, U, S in order; a fresh press after is whole. */
    init(&p);
    nheard = 0;
    blocked = true;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc) && p.capq.nctl == 2);
    pad_gestures(&p);
    assert(mg_proto_send_data(&p, silence, 120));
    assert(mg_proto_press_up(&p, id) && p.capq.nctl == MG_CAPQ_CTL_MAX + 1);   /* kept, not lost */
    mg_proto_live_end(&p, true);
    assert(p.capq.nctl == MG_CAPQ_CTL_SLOTS);
    assert(!mg_proto_press_down(&p) && p.press.id == id);   /* no successor ahead of that close; its record kept */
    blocked = false;
    drain(&p);
    assert(nheard == 5 && !memcmp(heard, "DLAUS", 5) && !p.wire_held && !p.wire_open);
    id2 = mg_proto_press_down(&p);
    assert(id2 && nheard == 6 && heard[5] == 'D');
    stop(&p);
    /* Ids wrap without ever naming a press a queued control still carries. */
    init(&p);
    blocked = true;
    p.press_next = 0xfffe;
    id = mg_proto_press_down(&p);
    assert(id == 0xffff && p.capq.ctl[p.capq.nctl - 1].press == 0xffff);
    mg_proto_press_up(&p, id);
    p.capq.ctl[0].press = 1;   /* an older control still carrying id 1 */
    id2 = mg_proto_press_down(&p);
    assert(id2 == 2);   /* skips 0 and 1 */
    blocked = false;
    stop(&p);
    puts("PASS press close: one button_up, at its place, also from the close slots of a full queue; ids skip any a "
         "queued control carries");
}

static void press_and_local(void)
{
    static mg_proto_t p;
    /* A talk press while a staged local capture stages or drains is refused and sends nothing: the client hears the
     * local utterance whole. A local capture is refused while a press is open or the client's utterance is (a
     * button_down without its stop_mic), before any gesture. */
    init(&p);
    nheard = 0;
    block_data = true;
    assert(begin(&p) && nheard == 2 && !memcmp(heard, "DL", 2));
    assert(mg_proto_send_data(&p, silence, f.frame_bytes * 3u));
    assert(!mg_proto_press_down(&p) && nheard == 2 && !p.press.id);   /* while it stages */
    assert(mg_proto_gesture(&p, mg_gesture_button_up));
    mg_proto_live_end(&p, true);
    assert(!mg_proto_press_down(&p) && nheard == 3);   /* while it drains */
    block_data = false;
    drain(&p);
    assert(nheard == 5 && !memcmp(heard, "DLUAS", 5) && p.local_capture.complete && !p.local_capture.aborted);
    uint16_t id = mg_proto_press_down(&p);
    assert(id && nheard == 6 && heard[5] == 'D');   /* after it: a whole press */
    assert(!begin(&p) && nheard == 6 && !p.local_capture.active);   /* a press open */
    mg_proto_press_abandon(&p, id);
    assert(nheard == 8 && !memcmp(heard + 6, "US", 2));
    assert(begin(&p) && nheard >= 9 && heard[8] == 'D');
    stop(&p);
    init(&p);
    nheard = 0;
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_gesture(&p, mg_gesture_button_up));
    assert(p.wire_open && !begin(&p) && nheard == 2);   /* the client's utterance still open */
    stop(&p);
    /* With push-to-talk off a press is a gesture only: no stop_mic follows, its button_up closes it, and a staged
     * capture is admitted after it. */
    init(&p);
    p.ptt_enabled = false;
    nheard = 0;
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_gesture(&p, mg_gesture_button_up));
    assert(nheard == 2 && !p.wire_held && !p.wire_open);
    p.ptt_enabled = true;
    assert(begin(&p) && nheard >= 3 && heard[2] == 'D');
    stop(&p);
    /* ...also one queued (the stack refusing) that push-to-talk comes on behind: it goes as the gesture it was. */
    init(&p);
    p.ptt_enabled = false;
    nheard = 0;
    blocked = true;
    assert(mg_proto_gesture(&p, mg_gesture_button_down) && mg_proto_gesture(&p, mg_gesture_button_up));
    assert(!nheard && p.capq.nctl == 2);
    p.ptt_enabled = true;
    blocked = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 2 && !memcmp(heard, "DU", 2) && !p.wire_held && !p.wire_open);
    assert(begin(&p) && nheard >= 3 && heard[2] == 'D');
    stop(&p);
    /* ...and a tagged one (a press with an id): over once its up is taken, it leaves no press open. */
    init(&p);
    p.ptt_enabled = false;
    nheard = 0;
    id = mg_proto_press_down(&p);
    assert(id && mg_proto_press_up(&p, id) && nheard == 2 && !p.press.id && !p.wire_held && !p.wire_open);
    p.ptt_enabled = true;
    assert(begin(&p) && nheard >= 3 && heard[2] == 'D');
    stop(&p);
    puts("PASS press and local capture: neither starts inside the other's utterance; a gesture-only press, tagged or "
         "queued while push-to-talk comes on, leaves none open");
}

static void refused_press(void)
{
    static mg_proto_t p;
    /* A refused button_down never brings back a stale record of the last press: the full queue's pump sent that
     * press's queued button_down on the way in, so its rollback owes its up and stop. */
    init(&p);
    nheard = 0;
    blocked = true;
    uint16_t id = mg_proto_press_down(&p);
    assert(id && p.capq.nctl == 1 && !p.press.down_sent);   /* queued */
    for (unsigned i = 1; i <= MG_CAPQ_CTL_MAX; i++) {
        p.capq.ctl[i] = (mg_capq_ctl_t){ .at = p.capq.wseq, .queued_ms = 1000, .held = true, .len = 2,
                                         .msg = { mg_command_gesture, mg_gesture_button_up } };
    }
    p.capq.nctl = MG_CAPQ_CTL_MAX + 1;
    blocked = false;
    assert(!mg_proto_press_down(&p) && nheard == 1 && heard[0] == 'D');   /* refused after its pump sent the down */
    assert(p.press.id == id && p.press.down_sent && !p.press.up_sent);
    mg_proto_press_abandon(&p, id);
    assert(nheard == 3 && !memcmp(heard, "DUS", 3) && !p.wire_held && !p.wire_open);
    p.capq.nctl = 0;
    stop(&p);
    puts("PASS refused press: the last press's record stays current");
}

/* One utterance of the owner's call, all of it queued (the stack refusing everything): its press's button_down, its
 * label, its audio, its button_up and its stop_mic. */
static void call_utterance_queued(mg_proto_t *p)
{
    uint16_t id = mg_proto_press_down(p);
    assert(id && mg_proto_live_begin(p, mg_data_type_audio_sbc) && mg_proto_send_data(p, silence, 120));
    assert(mg_proto_press_close(p, id));
    mg_proto_live_end(p, true);
}

static void discarded_press(void)
{
    static mg_proto_t p;
    /* A press taken while an earlier call utterance's stop_mic still waits behind its audio, the call's consent
     * having gone since the last pump: the pump on its way drops that output, its button_down with it. Refused:
     * no press, nothing of it heard; the earlier utterance's stop_mic is owed and goes. */
    init(&p);
    owner_call_consent(&p);
    nheard = 0;
    uint16_t id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    block_data = true;
    assert(mg_proto_send_data(&p, silence, 120));
    assert(mg_proto_press_close(&p, id));
    mg_proto_live_end(&p, true);
    assert(nheard == 3 && !memcmp(heard, "DLU", 3) && p.capq.nctl == 1);
    call_consent = 0;   /* no pump has run since */
    assert(!mg_proto_press_down(&p) && !p.press.id && !p.capq.nctl);
    assert(nheard == 4 && heard[3] == 'S' && !p.wire_open);
    block_data = false;
    mg_proto_capture_pump(&p);
    assert(nheard == 4 && !data);
    stop(&p);
    /* The capture queue full of three call utterances when the consent goes: the full queue's pump drops them
     * before the new press's button_down takes its place. That press keeps its record, so the rollback of its
     * capture (refused without the consent) takes its unsent button_down back: nothing of it is ever heard. */
    init(&p);
    owner_call_consent(&p);
    blocked = true;
    for (int i = 0; i < 3; i++) {
        call_utterance_queued(&p);
    }
    assert(p.capq.nctl == MG_CAPQ_CTL_MAX);
    call_consent = 0;
    id = mg_proto_press_down(&p);
    assert(id && p.press.id == id && p.capq.nctl == 1 && p.capq.ctl[0].press == id);
    assert(!mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    mg_proto_press_abandon(&p, id);
    assert(!p.press.id && !p.capq.nctl);
    blocked = false;
    nheard = 0;
    mg_proto_capture_pump(&p);
    assert(!nheard && !data && !p.wire_held && !p.wire_open);
    stop(&p);
    puts("PASS discarded press: one whose button_down a drop on its way discards is refused; one queued after a "
         "drop keeps its record");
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
     * still on); its held audio never follows them after the resubscribe, and a staged capture is admitted. */
    init(&p);
    nheard = 0;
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
    assert(begin(&p) && nheard >= 5 && heard[4] == 'D');
    stop(&p);
    puts("PASS data blip: a turn ended with Data unsubscribed owes its up and stop once, never its held audio; a "
         "staged capture after is admitted");
}

static void stale_reproof(void)
{
    static mg_proto_t p;
    /* A heard press's stop_mic still waits behind its audio when the client proves itself again (a challenge on the
     * kept link), and the new proof doesn't match within MG_OUTPUT_STALE_MS: the held output goes unsent and the
     * stop is owed and goes, once; a staged capture after the new proof matches is admitted. */
    init(&p);
    p.ops.proof_key = proof_key;
    p.ops.proof_clear = proof_clear;
    p.ops.random = proof_random;
    nheard = 0;
    uint16_t id = mg_proto_press_down(&p);
    assert(id && mg_proto_live_begin(&p, mg_data_type_audio_sbc));
    block_data = true;
    assert(mg_proto_send_data(&p, silence, 120) && mg_proto_press_close(&p, id));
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
    assert(begin(&p) && nheard >= 5 && heard[4] == 'D');
    stop(&p);
    puts("PASS stale re-proof: a heard stop_mic held past the proof's staleness bound is owed and goes once; a staged "
         "capture after is admitted");
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } cases[] = {
        { "local_admission", local_admission },
        { "local_revocation", local_revocation },
        { "call_consent", call_consent_gate },
        { "readiness_loss", readiness_loss },
        { "ptt_off_on", ptt_off_on },
        { "video_fps", video_fps },
        { "local_abort", local_abort },
        { "call_mute", call_mute },
        { "joining_mute", joining_mute },
        { "joining_mic_off", joining_mic_off },
        { "press_rollback", press_rollback },
        { "press_closed", press_closed },
        { "held_turns", held_turns },
        { "press_close", press_close },
        { "press_and_local", press_and_local },
        { "refused_press", refused_press },
        { "discarded_press", discarded_press },
        { "proof_answer", proof_answer },
        { "data_blip", data_blip },
        { "stale_reproof", stale_reproof },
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
