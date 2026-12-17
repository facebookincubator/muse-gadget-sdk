# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Dictation into a text field (CONFIG_MUSE_DICTATION_FIELD: muse_dictate_begin): the production
transcript handlers, the turn's start, its audio pump and the cross-thread transcript read, with host stubs. A
dictation turn publishes each cumulative transcript, keeps its finals as segments, ends with its stream on the last
transcript and never posts to the chat; an error or a failed stream ends it with ERROR."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_cjson import cjson_dir, cjson_source  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
JSON = cjson_dir()


class Dictation(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        constants = source[source.index('#define MIC_RATE'):source.index('/* ---- Voice task')]
        types = source[source.index('enum phase_t'):source.index('/* 10 KB')]
        store_at = source.rindex('#if CONFIG_MUSE_DICTATION_FIELD', 0, source.index("/* Dictation's transcript"))
        store = source[store_at:source.index('static std::atomic<bool> s_incoming{false};')]
        end = source.index('static void on_dictation_end(')
        lines_at = source.rindex('#if CONFIG_MUSE_DICTATION_FIELD', 0, source.index('static void on_dictate_line('))
        lines = source[lines_at:source.index('\n}\n', end) + 3]
        read_at = source.index('extern "C" uint32_t muse_dictation_text(')
        read = source[read_at:source.index('\n}\n', read_at) + 3]
        kinds = source.index('enum kind_t')
        kinds = source[kinds:source.index('\n', kinds) + 1]
        stream_at = source.index('struct stream_t {')
        stream = source[stream_at:source.index('};\n', stream_at) + 3]
        dse_at = source.index('static void dict_stream_end(')
        dse = source[dse_at:source.index('\n}\n', dse_at) + 3]
        cancel_at = source.index('extern "C" void muse_hatch_turn_cancel(void)')
        cancel = source[cancel_at:source.index('\n}\n', cancel_at) + 3]
        wc_at = source.index('static size_t whole_chars(const char *s, size_t n)\n{')
        whole = source[wc_at:source.index('\n}\n', wc_at) + 3]
        resampling = source[source.index('/* ---- Resampling ---- */'):source.index('/* ---- Turn: dictation ---- */')]
        pump_at = source.index('static bool pump_mic(void)')
        pump = source[pump_at:source.index('\n}\n', pump_at) + 3].replace('pump_mic(', 'real_pump_mic(')
        goes_at = source.index('static bool note_goes_on(void)')
        goes = source[goes_at:source.index('\n}\n', goes_at) + 3]
        note_at = source.index('static bool record_note(void)')
        note = source[note_at:source.index('\n}\n', note_at) + 3].replace('record_note(', 'real_record_note(')
        cmds_at = source.index('enum cmd_type_t')
        cmds_end = source.index('struct cmd_t {', cmds_at)
        cmds = source[cmds_at:source.index('};\n', cmds_end) + 3]
        api_at = source.index('extern "C" bool muse_dictate_begin(void)')
        api = source[api_at:source.index('\n}\n', api_at) + 3]
        forget_at = source.index('extern "C" void muse_hatch_chat_forget(void)')
        forget = source[forget_at:source.index('\n}\n', forget_at) + 3]
        start_at = source.rindex('#if CONFIG_MUSE_DICTATION_FIELD', 0, source.index('static void dictate_begin(uint32_t gen)'))
        start = source[start_at:source.index('static void handle(const cmd_t &cmd)', start_at)]
        code = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "host_compat.h"
#include "cJSON.h"
#include "minimp3.h"
#include "muse_chat_priv.h"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
''' + constants + cmds + types + kinds + stream + r'''
static turn_t s_turn;
static int heard_events, done_events, fail_events, chats, error_events;
static void emit(muse_hatch_ev_t type, const char *) {
    if (s_turn.text) return;   /* as the session's: typed turns report to the console */
    if (type == MUSE_HATCH_EV_HEARD) heard_events++;
    if (type == MUSE_HATCH_EV_DONE) done_events++;
    if (type == MUSE_HATCH_EV_ERROR) error_events++;
}
static void turn_finish() { s_turn.phase = P_IDLE; s_turn.dict_id = 0; }
static void turn_fail(const char *) { fail_events++; turn_finish(); }
static void post_chat(const char *) { chats++; s_turn.chat_posted = true; }
/* The dictation stream: open while s_open_dict names it (a stream that ended is gone). */
static int64_t s_open_dict;
static int resets;
static int64_t reset_id;
static void *find_stream(int64_t id) { return id && id == s_open_dict ? &s_open_dict : nullptr; }
static bool send_reset(int64_t id) { resets++; reset_id = id; s_open_dict = 0; return true; }
static std::atomic<uint32_t> s_gen{100};   /* past the cases' own turn gens */
static std::atomic<bool (*)(void)> s_turn_guard{nullptr};   /* a note's guard (none in these cases) */
/* The gates' state (muse_passcode.h, muse_link.h). */
static bool s_locked_now;
static bool muse_passcode_locked(void) { return s_locked_now; }
static bool muse_passcode_locked_at_press(void) { return s_locked_now; }
typedef enum { MUSE_LINK_ONLINE, MUSE_LINK_CONFIRM } muse_link_state_t;
static muse_link_state_t s_link_state;
static muse_link_state_t muse_link_state(void) { return s_link_state; }
static bool guard_false(void) { return false; }
static int guard_calls;
static bool guard_flips(void) { return ++guard_calls == 1; }   /* on for the first look, off after */
/* pump_mic's side: the mic's stream buffer, the clock and the request body. */
static void *s_in;
static int16_t s_mic[8000];
static size_t s_mic_left;
static size_t xStreamBufferReceive(void *, void *buf, size_t cap, int) {
    size_t n = cap < s_mic_left * 2 ? cap : s_mic_left * 2;
    memcpy(buf, s_mic, n);
    s_mic_left -= n / 2;
    return n;
}
static int64_t s_now;
static int64_t now_us(void) { return s_now; }
static int body_sends;
static bool revoke_in_send;   /* a cancel or the next turn asked for while a body write blocks */
static bool send_body(int64_t, const uint8_t *, size_t, bool) {
    body_sends++;
    if (revoke_in_send) s_gen++;
    return true;
}
/* The voice task's side: what muse_dictate_begin() and muse_hatch_chat_forget() queue. */
static int posted = -1;
static void xStreamBufferReset(void *) {}
static void drain_out(void) {}
static void post(cmd_type_t type, uint32_t) { posted = type; }
static int s_cmds_q;
static void *s_cmds = &s_cmds_q;
static bool queue_full;
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
static int xQueueSend(void *, const void *item, int) {
    if (queue_full) return 0;
    posted = static_cast<const cmd_t *>(item)->type;
    return pdTRUE;
}
/* record_note's side: a voice note's parts. */
enum mark_t : uint8_t { M_RELEASE, M_SENT };
static void mark(mark_t) {}
static int note_sends;
static bool revoke_in_note;   /* a cancel or the next turn asked for while a note part's write blocks */
static bool send_note_part(bool) {
    note_sends++;
    s_turn.note_len = 0;
    if (revoke_in_note) s_gen++;
    return true;
}
/* The session's side of a dictation turn's start: the stream it opens, and what carries its audio. */
static bool started_ok = true;
static int opened, notes, pumps, disconnects;
static char opened_path[96];
static bool turn_start(uint32_t gen, bool text) { (void)text; s_turn = turn_t{}; s_turn.gen = gen; return started_ok; }
static int64_t open_stream(kind_t kind, const char *method, const char *path, const char *, const char *ctype,
                           const char *, bool) {
    assert(kind == K_DICT && !strcmp(method, "POST") && !strcmp(ctype, "application/x-ndjson"));
    opened++;
    strlcpy(opened_path, path, sizeof(opened_path));
    return 7;
}
static void disconnect(const char *) { disconnects++; }
static bool record_note() { notes++; return true; }
static bool pump_mic() { pumps++; return true; }
''' + resampling + whole + store + lines + dse + read + start + pump + goes + note + api + forget + cancel + r'''
static void line(const char *json) {
    cJSON *j = cJSON_Parse(json);
    assert(j);
    on_dictation_line(j);
    cJSON_Delete(j);
}
/* Hands the transcript to dictation `gen`, cleared, as muse_dictate_begin() does with its own number. */
static void hand_over(uint32_t gen) {
    std::lock_guard<std::mutex> hold(s_dict_lock);
    s_dict_owner = gen;
    s_dict_text[0] = '\0';
    s_dict_final = false;
    s_dict_n++;
}
static void begin(bool dictate) {
    s_turn = turn_t{};
    s_turn.dictate = dictate;
    s_turn.phase = P_LISTEN;
    s_turn.dict_id = 3;
    s_turn.gen = 1;
    s_open_dict = 0;
    heard_events = done_events = fail_events = chats = resets = 0;
    hand_over(1);   /* muse_dictate_begin()'s hand-over */
}
/* s ends on a character boundary. */
static bool whole_text(const char *s) {
    size_t n = strlen(s), i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 0;
        if (!len || i + len > n) return false;
        i += len;
    }
    return true;
}
static void transcript_is(const char *want, bool want_final) {
    char out[1024];
    bool final = !want_final;
    uint32_t seq = muse_dictation_text(out, sizeof(out), &final);
    assert(seq != 0);
    if (strcmp(out, want) || final != want_final) {
        fprintf(stderr, "got '%s' final %d, want '%s' final %d\n", out, final, want, want_final);
        assert(0);
    }
}
int main(int argc, char **argv) {
    int c = argc > 1 ? atoi(argv[1]) : 0;
    switch (c) {
    case 1: {   /* partials replace each other; the final and the stream's end finish it without a chat message */
        begin(true);
        line("{\"type\":\"session\",\"session_id\":\"dictation-x\"}");
        line("{\"type\":\"partial\",\"text\":\"hello wor\"}");
        transcript_is("hello wor", false);
        line("{\"type\":\"partial\",\"text\":\"hello world how\"}");
        transcript_is("hello world how", false);
        s_turn.end_sent = true;
        line("{\"type\":\"final\",\"text\":\"Hello world, how are you?\"}");
        transcript_is("Hello world, how are you?", false);
        assert(done_events == 0 && s_turn.phase == P_LISTEN);
        on_dictation_end(true);
        transcript_is("Hello world, how are you?", true);
        assert(done_events == 1 && chats == 0 && s_turn.phase == P_IDLE && heard_events == 3);
        return 0;
    }
    case 2: {   /* a final before the half-close is a segment: kept, and the rest follows */
        begin(true);
        line("{\"type\":\"final\",\"text\":\"First part.\"}");
        transcript_is("First part.", false);
        assert(done_events == 0 && s_turn.phase == P_LISTEN);
        line("{\"type\":\"partial\",\"text\":\"second\"}");
        transcript_is("First part. second", false);
        s_turn.end_sent = true;
        line("{\"type\":\"final\",\"text\":\"Second part.\"}");
        on_dictation_end(true);
        transcript_is("First part. Second part.", true);
        assert(done_events == 1 && chats == 0);
        return 0;
    }
    case 3: {   /* the stream ends after the half-close with no final: the last transcript stands */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"almost there\"}");
        s_turn.end_sent = true;
        on_dictation_end(true);
        transcript_is("almost there", true);
        assert(done_events == 1 && chats == 0 && fail_events == 0);
        return 0;
    }
    case 4: {   /* the stream ends before the half-close: a failure, nothing posted */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"cut\"}");
        on_dictation_end(false);
        assert(fail_events == 1 && chats == 0 && done_events == 0);
        return 0;
    }
    case 5: {   /* a voice turn still posts its transcript to the chat */
        begin(false);
        line("{\"type\":\"partial\",\"text\":\"voice note\"}");
        s_turn.end_sent = true;
        line("{\"type\":\"final\",\"text\":\"Voice note.\"}");
        assert(chats == 1);
        return 0;
    }
    case 6: {   /* the read cuts on a character boundary */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"caf\\u00e9 au lait\"}");
        char out[5];
        bool final = true;
        assert(muse_dictation_text(out, sizeof(out), &final) && !final);
        assert(!strcmp(out, "caf"));
        return 0;
    }
    case 7: {   /* a dictation turn opens the streaming dictation request, and its audio goes there, never into a
                 * voice note, whatever VOICE_NOTE says; a voice turn's audio still goes the VOICE_NOTE way */
        hand_over(5);
        dictate_begin(5);
        assert(opened == 1 && !strcmp(opened_path, "/api/voice/dictation?sample_rate_hz=24000"));
        assert(s_turn.dictate && s_turn.phase == P_LISTEN && s_turn.dict_id == 7 && s_turn.gen == 5);
        transcript_is("", false);
        s_gen.store(5);
        assert(listen_pump() && pumps == 1 && notes == 0);
        s_turn.dictate = false;
        assert(listen_pump() && (VOICE_NOTE ? notes == 1 && pumps == 1 : pumps == 2));
        s_turn.dictate = true;
        s_gen.store(6);   /* a cancel, or the next turn's start, asked for: the mic's audio is the next turn's */
        int before = pumps + notes;
        assert(listen_pump() && pumps + notes == before);
        started_ok = false;   /* a turn that can't start opens nothing */
        dictate_begin(6);
        assert(opened == 1 && !disconnects);
        return 0;
    }
    case 8: {   /* a dictation past 1 KB keeps its first 1023 bytes in whole characters: nothing in the middle is lost,
                 * and later speech isn't added */
        begin(true);
        char seg[300] = "", prev[1024] = "", got[1024];
        for (int i = 0; i < 125; i++) strcat(seg, "\xc3\xa9");   /* 250 bytes of 2-byte characters */
        char json[400];
        snprintf(json, sizeof(json), "{\"type\":\"final\",\"text\":\"%s\"}", seg);
        char partial[400];
        snprintf(partial, sizeof(partial), "{\"type\":\"partial\",\"text\":\"%s\"}", seg);
        bool final = true;
        for (int i = 0; i < 6; i++) {
            if (i == 4) {   /* a partial across the limit is cut on a character too */
                line(partial);
                muse_dictation_text(got, sizeof(got), &final);
                assert(!final && whole_text(got) && !strncmp(got, prev, strlen(prev)) && strlen(got) <= 1023);
            }
            line(json);
            muse_dictation_text(got, sizeof(got), &final);
            assert(!final && whole_text(got) && !strncmp(got, prev, strlen(prev)) && strlen(got) <= 1023);
            strcpy(prev, got);
        }
        char all[2048] = "";
        for (int i = 0; i < 6; i++) {
            if (i) strcat(all, " ");
            strcat(all, seg);
        }
        assert(strlen(prev) == 1022 && !memcmp(prev, all, 1022));   /* exactly the first 1023 bytes, whole characters */
        line("{\"type\":\"partial\",\"text\":\"more\"}");
        transcript_is(prev, false);
        s_turn.end_sent = true;
        line("{\"type\":\"final\",\"text\":\"the end\"}");
        on_dictation_end(true);
        transcript_is(prev, true);
        assert(done_events == 1 && chats == 0);
        return 0;
    }
    case 9: {   /* a dictation that times out after the half-close fails and cancels its stream, so none of its late
                 * lines reach the next turn; one whose stream ended has nothing to cancel */
        begin(true);
        s_open_dict = 3;
        line("{\"type\":\"partial\",\"text\":\"abc\"}");
        s_turn.end_sent = true;
        on_dictation_end(true);   /* check_turn's final timeout */
        assert(resets == 1 && reset_id == 3 && fail_events == 1 && done_events == 0);
        transcript_is("abc", false);
        begin(true);
        s_turn.end_sent = true;
        on_dictation_end(true);   /* the stream's own end */
        assert(resets == 0 && done_events == 1);
        return 0;
    }
    case 10: {   /* a stream that fails after the half-close, or that reported an error, ends the dictation with
                  * ERROR, its transcript not final */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"abc\"}");
        s_turn.end_sent = true;
        on_dictation_end(false);
        assert(fail_events == 1 && done_events == 0);
        transcript_is("abc", false);
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"xyz\"}");
        line("{\"type\":\"error\",\"message\":\"asr unavailable\"}");
        s_turn.end_sent = true;
        on_dictation_end(true);
        assert(fail_events == 1 && done_events == 0);
        transcript_is("xyz", false);
        begin(true);   /* an error, then a final after the half-close: still an error */
        line("{\"type\":\"error\",\"message\":\"session_cap\"}");
        s_turn.end_sent = true;
        line("{\"type\":\"final\",\"text\":\"late\"}");
        on_dictation_end(true);
        assert(fail_events == 1 && done_events == 0);
        return 0;
    }
    case 11: {   /* audio ahead of real time waits for the next poll: pump_mic reports nothing failed */
        s_turn = turn_t{};
        s_turn.dict_id = 3;
        s_turn.phase = P_LISTEN;
        s_turn.gen = s_gen.load();
        s_turn.start_us = s_now = 0;
        s_turn.sent24 = 2 * DICT_RATE;   /* two seconds sent at the start */
        s_mic_left = 1600;
        resampler_init(&s_turn.up, MIC_RATE, DICT_RATE);
        assert(real_pump_mic() && body_sends == 0 && s_mic_left == 1600);
        return 0;
    }
    case 12: {   /* a segment's final that comes after the half-close doesn't end the dictation: what follows is kept */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"one two\"}");
        s_turn.end_sent = true;
        line("{\"type\":\"final\",\"text\":\"One two.\"}");
        line("{\"type\":\"final\",\"text\":\"Three.\"}");
        assert(done_events == 0);
        on_dictation_end(true);
        transcript_is("One two. Three.", true);
        assert(done_events == 1 && fail_events == 0 && chats == 0);
        return 0;
    }
    case 13: {   /* starting a dictation, or a settings change, clears the last transcript at once, and a line still on
                  * its way from the last dictation (or account) doesn't bring it back */
        begin(true);
        s_turn.end_sent = true;
        line("{\"type\":\"final\",\"text\":\"old text\"}");
        on_dictation_end(true);
        transcript_is("old text", true);
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"old again\"}");
        assert(muse_dictate_begin() && posted == CMD_DICTATE);
        transcript_is("", false);
        line("{\"type\":\"final\",\"text\":\"stale\"}");   /* the last dictation's, before the new one starts */
        transcript_is("", false);
        s_turn = turn_t{};   /* the new dictation's turn, as dictate_begin starts it */
        s_turn.dictate = true;
        s_turn.phase = P_LISTEN;
        s_turn.dict_id = 3;
        s_turn.gen = s_gen.load();
        line("{\"type\":\"partial\",\"text\":\"new\"}");
        transcript_is("new", false);
        uint32_t before = s_gen.load();
        muse_hatch_chat_forget();
        assert(posted == CMD_FORGET && s_gen.load() == before);   /* not renumbered: a running turn's error arrives */
        transcript_is("", false);
        line("{\"type\":\"partial\",\"text\":\"new words\"}");   /* before CMD_FORGET ends it */
        transcript_is("", false);
        queue_full = true;   /* a dictation the session can't take: the caller is told */
        assert(!muse_dictate_begin());
        queue_full = false;
        return 0;
    }
    case 14: {   /* a stream that ends without a 2xx answer (a redirect, say) is an error, not a transcript */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"abc\"}");
        s_turn.end_sent = true;
        stream_t s{};
        s.status = 302;
        dict_stream_end(&s, true);
        assert(fail_events == 1 && done_events == 0);
        transcript_is("abc", false);
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"abc\"}");
        s_turn.end_sent = true;
        s.status = 200;
        dict_stream_end(&s, true);
        assert(fail_events == 0 && done_events == 1);
        transcript_is("abc", true);
        return 0;
    }
    case 15: {   /* a cancelled dictation's transcript stays as it was: its stream's end on the way can't finish it */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"abc\"}");
        s_turn.end_sent = true;
        muse_hatch_turn_cancel();
        assert(posted == CMD_CANCEL);
        on_dictation_end(true);   /* before CMD_CANCEL is handled */
        transcript_is("abc", false);
        return 0;
    }
    case 16: {   /* a cancel or the next turn asked for while a body write blocks: the pump takes no more mic audio */
        static uint8_t chunk[DICT_CHUNK_BYTES];
        s_turn = turn_t{};
        s_turn.chunk = chunk;
        s_turn.dict_id = 3;
        s_turn.phase = P_LISTEN;
        s_turn.gen = s_gen.load();
        s_turn.start_us = s_now = 0;
        s_mic_left = 1600;
        resampler_init(&s_turn.up, MIC_RATE, DICT_RATE);
        body_sends = 0;
        revoke_in_send = false;
        size_t left = 0;
        /* fill the 8192-byte chunk to just under a send: 1600 samples at 16 kHz are 2400 at 24 kHz, 4800 bytes */
        assert(real_pump_mic() && body_sends == 0 && s_mic_left == 0);
        s_mic_left = 1600;
        revoke_in_send = true;
        assert(real_pump_mic() && body_sends == 1);
        left = s_mic_left;
        assert(left > 0);   /* the rest is the next turn's: not read */
        s_mic_left = 1600;
        s_turn.end_requested = true;
        assert(real_pump_mic() && body_sends == 1 && s_mic_left == 1600 && !s_turn.end_sent);
        revoke_in_send = false;
        return 0;
    }
    case 17: {   /* a voice note's pump in a dictation build takes no more mic audio once a cancel or the next turn is
                  * asked for while a part's write blocks, and sends no last part */
        static uint8_t note_buf[NOTE_PART_BYTES + 16];
        s_turn = turn_t{};
        s_turn.note = note_buf;
        s_turn.phase = P_LISTEN;
        s_turn.gen = s_gen.load();
        s_mic_left = NOTE_PART_BYTES / 2 + 800;
        revoke_in_note = true;
        assert(real_record_note() && note_sends == 1 && s_mic_left == 800);
        s_turn.end_requested = true;
        assert(real_record_note() && note_sends == 1 && s_mic_left == 800 && s_turn.phase == P_LISTEN);
        return 0;
    }
    case 18: {   /* a dictation asked for before a settings change never opens on the next account: it ends with an
                  * error; one asked for after it opens */
        s_turn = turn_t{};
        uint32_t asked = s_gen.load();
        muse_hatch_chat_forget();
        dictate_cmd(asked);
        assert(opened == 0 && error_events == 1);
        s_turn.text = true;   /* the last turn was typed: the error still reaches the caller */
        asked = s_gen.load();
        muse_hatch_chat_forget();
        dictate_cmd(asked);
        assert(opened == 0 && error_events == 2);
        assert(muse_dictate_begin());
        dictate_cmd(s_gen.load());
        assert(opened == 1 && error_events == 2);
        return 0;
    }
    case 19: {   /* a locked gadget refuses to start a dictation; nothing is queued */
        posted = -1;
        s_locked_now = true;
        assert(!muse_dictate_begin());
        assert(posted == -1);
        s_locked_now = false;
        assert(muse_dictate_begin() && posted == CMD_DICTATE);   /* unlocked, it starts */
        return 0;
    }
    case 20: {   /* while the pairing confirmation waits for its press, dictation won't start: the press that
                  * confirms must not double as a dictation's start */
        posted = -1;
        s_link_state = MUSE_LINK_CONFIRM;
        assert(!muse_dictate_begin());
        assert(posted == -1);
        s_link_state = MUSE_LINK_ONLINE;
        assert(muse_dictate_begin() && posted == CMD_DICTATE);
        return 0;
    }
    case 21: {   /* locking destroys the transcript: a read while locked gets nothing, unlocking brings nothing
                  * back, and a line still on its way can't restore it */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"my secret\"}");
        transcript_is("my secret", false);
        s_locked_now = true;
        char out[64];
        bool final = true;
        assert(muse_dictation_text(out, sizeof(out), &final) && !out[0] && !final);
        s_locked_now = false;
        transcript_is("", false);
        line("{\"type\":\"partial\",\"text\":\"my secret again\"}");   /* on its way when the lock hit */
        transcript_is("", false);
        return 0;
    }
    case 22: {   /* a note's listening guard never outlives its note into a dictation */
        s_turn_guard = guard_false;
        assert(muse_dictate_begin());
        assert(s_turn_guard.load() == nullptr);
        return 0;
    }
    case 23: {   /* a note part read as listening turned off never leaves the gadget */
        static uint8_t note_buf[NOTE_PART_BYTES + 16];
        s_turn = turn_t{};
        s_turn.note = note_buf;
        s_turn.phase = P_LISTEN;
        s_turn.gen = s_gen.load();
        s_mic_left = NOTE_PART_BYTES / 2;   /* exactly one part's worth */
        guard_calls = 0;
        s_turn_guard = guard_flips;         /* on while the part is read, off by the time it's whole */
        note_sends = 0;
        assert(real_record_note());
        assert(note_sends == 0 && fail_events == 1);   /* the part is dropped with the turn, never sent */
        s_turn_guard = nullptr;
        return 0;
    }
    case 24: {   /* the lock engaging wipes the transcript, even with no read while locked: unlocking brings
                  * nothing back, and a line still on its way publishes nothing */
        begin(true);
        line("{\"type\":\"partial\",\"text\":\"my secret\"}");
        transcript_is("my secret", false);
        muse_dictation_locked();   /* as muse_passcode_platform_locked(true) calls it */
        transcript_is("", false);   /* read after the unlock: nothing came back */
        line("{\"type\":\"partial\",\"text\":\"my secret again\"}");   /* on its way when the lock engaged */
        transcript_is("", false);
        return 0;
    }
    default: return 2;
    }
}
'''
        (out / 'dict.cpp').write_text(code)
        flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-I', str(JSON),
                 '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                 '-I', str(ROOT / 'components/minimp3/include'), '-DCONFIG_MUSE_DICTATION_FIELD=1',
                 *sanitizer_flags('-fno-sanitize-recover=undefined')]
        for command in [
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', *flags,
             '-c', *cjson_source(JSON), '-o', str(out / 'cjson.o')],
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', *flags,
             str(out / 'dict.cpp'), str(out / 'cjson.o'), '-o', str(out / 'dict')],
        ]:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'dict'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_partials_replace_and_the_stream_end_finishes_without_a_chat_message(self):
        self.run_case(1)

    def test_a_final_before_the_half_close_is_kept_and_continued(self):
        self.run_case(2)

    def test_no_final_after_the_half_close_settles_on_the_last_transcript(self):
        self.run_case(3)

    def test_a_stream_lost_before_the_half_close_fails_and_posts_nothing(self):
        self.run_case(4)

    def test_a_voice_turn_still_posts_to_the_chat(self):
        self.run_case(5)

    def test_the_read_keeps_whole_characters(self):
        self.run_case(6)

    def test_a_dictation_turn_streams_to_dictation_whatever_the_voice_note_mode(self):
        self.run_case(7)

    def test_a_long_dictation_keeps_its_first_kilobyte_in_whole_characters(self):
        self.run_case(8)

    def test_a_timed_out_dictation_fails_and_cancels_its_stream(self):
        self.run_case(9)

    def test_a_failed_or_errored_stream_after_the_half_close_is_an_error(self):
        self.run_case(10)

    def test_audio_ahead_of_real_time_is_not_a_send_failure(self):
        self.run_case(11)

    def test_a_final_after_the_half_close_does_not_end_the_dictation(self):
        self.run_case(12)

    def test_a_new_dictation_or_a_settings_change_clears_the_transcript_and_drops_stale_lines(self):
        self.run_case(13)

    def test_a_stream_without_a_2xx_answer_is_an_error(self):
        self.run_case(14)

    def test_a_cancelled_dictation_is_never_finished(self):
        self.run_case(15)

    def test_the_pump_takes_no_more_mic_audio_once_revoked_mid_send(self):
        self.run_case(16)

    def test_a_voice_notes_pump_takes_no_more_mic_audio_once_revoked_mid_send(self):
        self.run_case(17)

    def test_a_dictation_asked_for_before_a_settings_change_never_opens(self):
        self.run_case(18)

    def test_a_locked_gadget_refuses_to_start_a_dictation(self):
        self.run_case(19)

    def test_a_pending_pairing_confirmation_refuses_a_dictation(self):
        self.run_case(20)

    def test_locking_destroys_the_transcript(self):
        self.run_case(21)

    def test_a_dictation_start_leaves_no_note_guard_behind(self):
        self.run_case(22)

    def test_a_note_part_read_as_listening_turned_off_never_leaves(self):
        self.run_case(23)

    def test_the_lock_engaging_wipes_the_transcript_without_a_read(self):
        self.run_case(24)


if __name__ == '__main__':
    unittest.main()
