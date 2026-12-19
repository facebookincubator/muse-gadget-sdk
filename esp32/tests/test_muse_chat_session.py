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

"""Exercise production PSRAM reply handlers and turn completion with host-side event sinks."""
import json
import os
import re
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


class ChatSession(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        constants = source[source.index('#define MIC_RATE'):source.index('/* ---- Voice task')]
        types = source[source.index('enum phase_t'):source.index('/* 10 KB')]
        handlers = source[source.index('static int find_msg('):source.index('static void on_chat_ack(')]
        reset = source[source.index('static bool turn_start('):source.index('static void turn_begin(')]
        begin_turn = source[source.index('static void turn_begin('):source.index('/* Moves mic audio to the dictation')]
        done = source[source.index('static void turn_done('):source.index('/* Ends any turn')]
        check = source[source.index('static void check_turn('):source.index('/* ---- Inbound dispatch')]
        chat = source[source.index('static void option_unsent('):source.index('static void on_dictation_line(')]
        kinds = source.index('enum kind_t')
        kinds = source[kinds:source.index('\n', kinds) + 1]
        # The muse_tts.h hook (provider, tts_speak, tts_pump) and start_tts.
        tts = source.index('/* ---- Speaking replies (muse_tts.h)')
        start_tts = source[tts:source.index('\n}\n', source.index('static void start_tts(void)')) + 3]
        # The voice task's caption lookup, with the playback-cursor helpers it uses.
        lookup = source[source.index('/* Both caption paging and the rim follow'):source.index('static uint32_t reply_frames(')]
        frames = source.index('static uint32_t reply_frames(')
        lookup += source[frames:source.index('\n}\n', frames) + 3]
        caption = source.index('extern "C" bool muse_chat_turn_caption(')
        lookup += source[caption:source.index('\n}\n', caption) + 3]
        code = r'''
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "host_compat.h"
#include "cJSON.h"
#include "muse_options.h"
#include "minimp3.h"
#include "muse_chat_priv.h"
#include "muse_state.h"
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
#include "muse_review.h"
#include "muse_text.h"
#endif
#include "muse_tts.h"
static void tts_cancel(void);   /* defined with the muse_tts.h hook below; a retraction calls it */
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
''' + constants + types + r'''
static turn_t s_turn;
static pending_t s_pending;
static std::atomic<bool> s_incoming{false};
static std::atomic<bool> s_incoming_used{true};
static char s_reply_shown[EV_TEXT];
static int64_t s_last_seq, s_last_row_seq, s_last_user_seq, s_marks[4];
static bool psram_fails;
static void *psram_alloc(size_t n) { return psram_fails ? nullptr : malloc(n); }
static muse_presence_t presence = MUSE_PRESENCE_UNKNOWN;
static char presence_text[MUSE_PRESENCE_TEXT_MAX];
static int presence_sets;
void muse_state_set_presence(muse_presence_t p, const char *text) {
    presence = p;
    strlcpy(presence_text, text ? text : "", sizeof(presence_text));
    presence_sets++;
}
static int captions, console_events;
static char last_caption[EV_TEXT];
static int done_events;
static int64_t clock_us = 12345;
static char done_text[EV_TEXT], console_type[32], console_fields[128];
enum mark_t { M_TEXT, M_DONE, M_SENT, M_MP3 };
static void mark(mark_t) {}
static int mp3_inits;   /* tts_speak() resets the decoder for each spoken message */
extern "C" void mp3dec_init(mp3dec_t *dec) { memset(dec, 0, sizeof(*dec)); mp3_inits++; }
static int64_t now_us() { return clock_us; }
static void emit(muse_chat_ev_t type, const char *text) {
    if (s_turn.text) return;
    if (type == MUSE_CHAT_EV_REPLY) {
        captions++;
        strlcpy(last_caption, text ? text : "", sizeof(last_caption));
    }
    if (type == MUSE_CHAT_EV_DONE) {
        done_events++;
        strlcpy(done_text, text ? text : "", sizeof(done_text));
    }
}
static int console_finals;
static char console_final[64];   /* the last "final" line's text */
void muse_chat_console(const char *type, const char *text, const char *fields, ...) {
    console_events++;
    strlcpy(console_type, type, sizeof(console_type));
    if (!strcmp(type, "final")) {
        console_finals++;
        strlcpy(console_final, text ? text : "", sizeof(console_final));
    }
    va_list args;
    va_start(args, fields);
    if (fields) vsnprintf(console_fields, sizeof(console_fields), fields, args);
    else console_fields[0] = '\0';
    va_end(args);
}
void muse_chat_tail_words(const char *text, char *out, size_t cap) { strlcpy(out, text, cap); }
bool muse_chat_caption_at(const char *text, size_t, char *out, size_t cap) {
    strlcpy(out, text, cap); return text[0];
}
static void turn_finish() { s_turn.phase = P_IDLE; }
static muse_options_t *s_option_send;   /* the picker answer being sent (muse_chat_session.cpp's) */
static bool s_option_sending;
static int fail_events;
static char fail_text[EV_TEXT];
static void turn_fail(const char *text) {
    fail_events++;
    strlcpy(fail_text, text, sizeof(fail_text));
    turn_finish();
}
static bool ensure_connected() { return true; }
bool muse_chat_configured() { return true; }
static void resampler_init(resampler_t *, int, int) {}
static void on_dictation_end(bool) {}
static void log_marks() {}
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
/* The real review store, read back whole: one page holds all of it here. */
int muse_chat_caption_page(const char *text, int, char *out, size_t cap) {
    strlcpy(out, text, cap); return 1;
}
void muse_text_to_ascii(char *, size_t) {}
void muse_text_to_caption(char *, size_t) {}
#endif
''' + kinds + r'''static char chat_body[256];
static int64_t open_stream(kind_t kind, const char *verb, const char *path, const char *, const char *,
                           const char *body, bool end_body) {
    assert(kind == K_CHAT && !strcmp(verb, "POST") && !strcmp(path, "/chat/stream") && body && end_body);
    strlcpy(chat_body, body, sizeof(chat_body));
    return 7;
}
static bool send_body(int64_t, const uint8_t *, size_t, bool) { return true; }
/* The app's: Link's node id, which every chat body names (muse_chat_priv.h); "" when there's none to use. */
static const char *chat_node = "gadget-0a1b2c";
const char *muse_chat_node_id(void) { return chat_node; }
static int disconnects, note_opens;
static bool malloc_failed;   /* fail_one_malloc(): the first allocation fails, the rest go through */
static void *fail_one_malloc(size_t n) {
    if (!malloc_failed) {
        malloc_failed = true;
        return nullptr;
    }
    return malloc(n);
}
static void disconnect(const char *) { disconnects++; }
static bool open_note(void) { note_opens++; return true; }   /* the voice note's request (test_muse_voice_note.py) */
static bool send_reset(int64_t) { return true; }
''' + done + reset + handlers + start_tts + lookup + check + chat + begin_turn + r'''
static void begin(bool typed = false) {
    clock_us = 12345;
    assert(turn_start(s_turn.gen + 1, typed));
    s_turn.phase = P_WAIT_REPLY;
    s_turn.chat_us = clock_us;
    s_turn.acked = true;
    strlcpy(s_turn.user_ids[0], "note", sizeof(s_turn.user_ids[0]));
    strlcpy(s_turn.user_ids[1], "parent", sizeof(s_turn.user_ids[1]));
    captions = console_events = 0;
    done_events = fail_events = 0;
    done_text[0] = fail_text[0] = console_type[0] = console_fields[0] = '\0';
}
static void event(const char *kind, const char *id, const char *parent = "", const char *text = "") {
    cJSON *root = cJSON_CreateObject(), *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "event");
    cJSON_AddStringToObject(root, "event", kind);
    cJSON_AddItemToObject(root, "payload", payload);
    cJSON_AddStringToObject(payload, "message_id", id);
    if (parent[0]) cJSON_AddStringToObject(payload, "reply_to_message_id", parent);
    cJSON_AddStringToObject(payload, "text", text);
    /* Message rows carry display_text; streamed events don't (delta.message_done carries a transcript). */
    if (!strncmp(kind, "message.", 8)) cJSON_AddStringToObject(payload, "display_text", text);
    on_event(root);
    cJSON_Delete(root);
}
static void rejected_deltas() {
    for (bool typed : {false, true}) {
        begin(typed);
        event("delta.message_start", "other", "elsewhere");
        event("delta.text_append", "other", "", "Wrong reply");
        event("delta.message_done", "other");
        event("message.assistant", "other", "", "Wrong final");
        assert(!s_turn.nmsgs && !captions && !console_events);
        assert(!s_turn.last_content_us && !s_turn.last_event_us);
        event("delta.message_start", "reply", "note");
        event("delta.text_append", "reply", "", "Our reply");
        event("delta.message_done", "reply");
        assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].len == 9);
        assert(typed ? console_events == 2 : captions == 1);
        begin(typed);
        event("message.assistant", "other", "", "New turn");
        assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done);
    }
}
static void valid_parents() {
    begin();
    event("message.assistant", "first", "note", "First");
    event("message.assistant", "second", "parent", "Second");
    event("message.assistant", "third", "first", "Third");
    event("message.assistant", "fourth", "", "Live");
    assert(s_turn.nmsgs == 4);
    for (int i = 0; i < s_turn.nmsgs; i++) assert(s_turn.msgs[i].done);
    cJSON *payload = cJSON_Parse("{\"parent_message_id\":\"elsewhere\"}");
    assert(bind_msg("fallback", payload) == -1);
    cJSON_Delete(payload);
    event("message.assistant", "fallback", "", "Wrong final");
    assert(s_turn.nmsgs == 4);
}
static void bounded_rejections() {
    begin();
    event("delta.message_start", "reply", "note");
    char id[20];
    for (int i = 0; i < 9; i++) { /* exceed the eight rejected IDs retained per turn */
        snprintf(id, sizeof(id), "other%d", i);
        event("delta.message_start", id, "elsewhere");
    }
    event("message.assistant", "other0", "", "Wrong final");
    event("message.assistant", id, "", "Overflow final");
    assert(s_turn.nmsgs == 1 && !captions && !console_events);
    event("delta.text_append", "reply", "", "Our reply");
    event("delta.message_done", "reply");
    event("message.assistant", "second", "note", "Second");
    assert(s_turn.nmsgs == 2 && s_turn.msgs[0].done && s_turn.msgs[1].done);
}
static char s_texts[MAX_MSGS * TEXT_MAX];
/* A voice reply streamed as these pieces; returns the text kept for its captions. */
static const char *voice_reply(std::initializer_list<const char *> pieces) {
    s_turn.texts = s_texts;   /* turn_start() keeps it */
    begin();
    event("delta.message_start", "long", "note");
    for (const char *piece : pieces) event("delta.text_append", "long", "", piece);
    event("delta.message_done", "long");
    return s_texts;
}
static void cut_inside_a_character() {
    /* The cut falls inside a two-byte character: it's left out whole, and so is
     * everything after it, even what would fit in the byte that frees. */
    static char head[TEXT_MAX];
    memset(head, 'a', TEXT_MAX - 2);
    head[TEXT_MAX - 2] = '\0';
    const char *kept = voice_reply({head, "\xc3\xa9" "bbb", "z"});
    assert(strlen(kept) == TEXT_MAX - 2 && !strpbrk(kept, "\xc3" "bz"));
    assert(s_turn.msgs[0].len == TEXT_MAX - 2 + 5 + 1);
    s_turn.texts = nullptr;
}
static void character_split_across_pieces() {
    /* A piece ends with a character's first byte, exactly at the cut; its last
     * byte comes in the next piece and doesn't fit. */
    static char head[TEXT_MAX];
    memset(head, 'a', TEXT_MAX - 2);
    head[TEXT_MAX - 2] = '\xc3';
    head[TEXT_MAX - 1] = '\0';
    const char *kept = voice_reply({head, "\xa9" "bbb"});
    assert(strlen(kept) == TEXT_MAX - 2 && !strpbrk(kept, "\xc3" "b"));
    s_turn.texts = nullptr;
}
static void paced_to_the_kept_text() {
    /* Speaker off, a reply is shown at reading pace: for the text kept, not
     * for the whole reply, which would crawl the kept part across its time. */
    static char reply[TEXT_MAX + 1000];
    memset(reply, 'a', sizeof(reply) - 1);
    reply[sizeof(reply) - 1] = '\0';
    const char *kept = voice_reply({reply});
    start_tts();
    const msg_t &m = s_turn.msgs[0];
    assert(m.tts == TTS_ACTIVE && m.len == sizeof(reply) - 1 && strlen(kept) == TEXT_MAX - 1);
    assert(m.pcm_frames == (uint32_t)((TEXT_MAX - 1) * MIC_RATE / TEXT_CHARS_PER_S));
    voice_reply({"Short reply"});   /* nothing left out: paced as before */
    start_tts();
    assert(s_turn.msgs[0].pcm_frames == (uint32_t)(11 * MIC_RATE / TEXT_CHARS_PER_S));
    s_turn.texts = nullptr;
}
/* A muse_tts.h provider: records what it's asked, hands over `fake_mp3`. */
static char tts_text[TEXT_MAX];
static int tts_starts, tts_cancels;
static bool tts_accepts = true;
static muse_tts_state_t tts_st = MUSE_TTS_RUNNING;
static const uint8_t *fake_mp3;
static size_t fake_mp3_len, fake_mp3_off;
static bool fake_start(const char *text) {
    tts_starts++;
    strlcpy(tts_text, text, sizeof(tts_text));
    return tts_accepts;
}
static size_t fake_read(uint8_t *buf, size_t len) {
    size_t n = fake_mp3_len - fake_mp3_off < len ? fake_mp3_len - fake_mp3_off : len;
    memcpy(buf, fake_mp3 + fake_mp3_off, n);
    fake_mp3_off += n;
    return n;
}
static muse_tts_state_t fake_state(void) { return tts_st; }
static void fake_cancel(void) { tts_cancels++; }
static const muse_tts_provider_t fake_tts = {fake_start, fake_read, fake_state, fake_cancel};
static void tts_reset(const uint8_t *mp3, size_t len, muse_tts_state_t st, bool accepts) {
    tts_starts = tts_cancels = 0;
    tts_text[0] = '\0';
    tts_accepts = accepts;
    tts_st = st;
    fake_mp3 = mp3;
    fake_mp3_len = len;
    fake_mp3_off = 0;
    if (!s_turn.mp3) s_turn.mp3 = static_cast<uint8_t *>(malloc(MP3_BUF));
}
static void spoken_by_the_provider() {
    /* A provider takes the reply: the message waits on its MP3, not on silence. */
    static const uint8_t mp3[300] = {0xff, 0xfb};
    muse_tts_set_provider(&fake_tts);
    tts_reset(mp3, sizeof(mp3), MUSE_TTS_RUNNING, true);
    voice_reply({"Hello there"});
    start_tts();
    const msg_t &m = s_turn.msgs[0];
    assert(tts_starts == 1 && !strcmp(tts_text, "Hello there"));
    assert(m.tts == TTS_ACTIVE && s_turn.tts_msg == 0 && s_turn.spoken && !s_turn.silent);
    assert(m.pcm_frames == 0 && m.pcm_start == s_turn.pcm_out && mp3_inits > 0);
    /* Its bytes move into the session's MP3 buffer; the end waits for DONE. */
    tts_pump();
    assert(s_turn.mp3_len == sizeof(mp3) && !memcmp(s_turn.mp3, mp3, sizeof(mp3)) && !s_turn.mp3_ended);
    tts_st = MUSE_TTS_DONE;
    tts_pump();
    assert(s_turn.mp3_ended && s_turn.mp3_len == sizeof(mp3));
    /* The turn ends: the request is dropped. */
    tts_cancel();
    assert(tts_cancels == 1 && !s_turn.spoken);
    tts_cancel();   /* not speaking: the provider isn't called again */
    assert(tts_cancels == 1);
    muse_tts_set_provider(nullptr);
    s_turn.texts = nullptr;
}
static void provider_declines_or_fails() {
    /* Declined: shown in silence at reading pace, as without a provider. */
    muse_tts_set_provider(&fake_tts);
    tts_reset(nullptr, 0, MUSE_TTS_IDLE, false);
    voice_reply({"Short reply"});
    start_tts();
    assert(tts_starts == 1 && s_turn.silent && !s_turn.spoken);
    assert(s_turn.msgs[0].pcm_frames == (uint32_t)(11 * MIC_RATE / TEXT_CHARS_PER_S));
    /* Failed before any audio: the same silent pacing takes over. */
    tts_reset(nullptr, 0, MUSE_TTS_RUNNING, true);
    voice_reply({"Short reply"});
    start_tts();
    assert(s_turn.spoken && !s_turn.silent);
    tts_st = MUSE_TTS_FAILED;
    tts_pump();
    assert(s_turn.silent && !s_turn.spoken);
    assert(s_turn.msgs[0].pcm_frames == (uint32_t)(11 * MIC_RATE / TEXT_CHARS_PER_S));
    /* Failed after some audio: what arrived plays, then the message ends. */
    static const uint8_t part[100] = {0xff, 0xfb};
    tts_reset(part, sizeof(part), MUSE_TTS_RUNNING, true);
    voice_reply({"Short reply"});
    start_tts();
    tts_pump();
    tts_st = MUSE_TTS_FAILED;
    tts_pump();
    assert(!s_turn.silent && s_turn.mp3_ended && s_turn.mp3_len == sizeof(part));
    muse_tts_set_provider(nullptr);
    s_turn.texts = nullptr;
}
static void provider_must_be_whole() {
    /* A provider missing a function is refused: replies stay text. */
    muse_tts_provider_t partial = fake_tts;
    partial.cancel = nullptr;
    muse_tts_set_provider(&partial);
    tts_reset(nullptr, 0, MUSE_TTS_RUNNING, true);
    voice_reply({"Short reply"});
    start_tts();
    assert(tts_starts == 0 && s_turn.silent && !s_turn.spoken);
    /* No provider at all: the same. */
    muse_tts_set_provider(nullptr);
    voice_reply({"Short reply"});
    start_tts();
    assert(tts_starts == 0 && s_turn.silent);
    s_turn.texts = nullptr;
}
static void capped_voice(bool partial) {
    begin();
    s_turn.agent_busy = true;
    /* An acked request Muse is working on lets go at DETACH_US instead (detach()). */
    s_turn.acked = partial;
    if (partial) {
        event("delta.message_start", "reply", "note");
        event("delta.text_append", "reply", "", "Partial reply");
    }
    clock_us = s_turn.start_us + TURN_CAP_US;
    check_turn();
    assert(s_turn.phase == P_WAIT_REPLY && !done_events);
    clock_us++;
    check_turn();
    assert(s_turn.phase == P_IDLE && !console_events);
    if (!partial) { /* no reply at all: the turn fails instead of ending */
        assert(fail_events == 1 && !strcmp(fail_text, "NO REPLY FROM MUSE") && !done_events);
        return;
    }
    assert(done_events == 1 && !fail_events);
    assert(!strcmp(done_text, "REPLY INCOMPLETE"));
    assert(s_turn.msgs[0].len == 13 && !s_turn.msgs[0].done);
}
static void completed_voice() {
    begin();
    event("message.assistant", "reply", "note", "Complete reply");
    s_turn.msgs[0].tts = TTS_FINISHED;
    clock_us += SETTLE_US + 1;
    check_turn();
    assert(s_turn.phase == P_IDLE && done_events == 1 && !done_text[0]);
    assert(!console_events);
}
static void capped_typed() {
    begin(true);
    s_turn.agent_busy = true;
    clock_us = s_turn.start_us + TEXT_TURN_CAP_US;
    check_turn();
    assert(s_turn.phase == P_WAIT_REPLY && !console_events);
    clock_us++;
    check_turn();
    assert(s_turn.phase == P_IDLE && !done_events && console_events == 1);
    assert(!strcmp(console_type, "done"));
    assert(!strcmp(console_fields, "\"messages\":0,\"complete\":false"));
}
static void completed_voice_at_cap(bool busy, int64_t quiet_us) {
    begin();
    clock_us = s_turn.start_us + TURN_CAP_US - quiet_us;
    event("message.assistant", "reply", "note", "Complete reply");
    s_turn.msgs[0].tts = TTS_FINISHED;
    s_turn.agent_busy = busy;
    clock_us = s_turn.start_us + TURN_CAP_US;
    check_turn();
    assert(s_turn.phase == P_WAIT_REPLY && !done_events);
    clock_us++;
    check_turn();
    assert(s_turn.phase == P_IDLE && done_events == 1);
    /* A busy agent may still be replying: the cap cut it off. */
    assert(!strcmp(done_text, busy ? "REPLY INCOMPLETE" : ""));
    assert(!console_events);
}
static void capped_voice_with_pending_playback(tts_t state) {
    begin();
    event("message.assistant", "reply", "note", "Complete reply");
    assert(s_turn.msgs[0].done);
    s_turn.msgs[0].tts = state;
    clock_us = s_turn.start_us + TURN_CAP_US + 1;
    check_turn();
    assert(s_turn.phase == P_IDLE && done_events == 1);
    assert(!strcmp(done_text, "REPLY INCOMPLETE"));
    assert(!console_events);
}
static void typed_reply_at_cap(bool finished, bool busy) {
    /* A finished typed reply waiting out the settle ends complete at the cap;
     * one still streaming, or with the agent still working, ends incomplete. */
    begin(true);
    clock_us = s_turn.start_us + TEXT_TURN_CAP_US - 1000000;
    if (finished) {
        event("message.assistant", "reply", "note", "Complete reply");
        s_turn.msgs[0].tts = TTS_FINISHED;
    } else {
        event("delta.message_start", "reply", "note");
        event("delta.text_append", "reply", "", "Partial reply");
    }
    s_turn.agent_busy = busy;
    clock_us = s_turn.start_us + TEXT_TURN_CAP_US;
    check_turn();
    assert(s_turn.phase == P_WAIT_REPLY);
    console_events = 0;
    clock_us++;
    check_turn();
    assert(s_turn.phase == P_IDLE && !done_events && console_events == 1);
    assert(!strcmp(console_type, "done"));
    assert(!strcmp(console_fields, finished && !busy ? "\"messages\":1,\"complete\":true"
                                                     : "\"messages\":1,\"complete\":false"));
}
/* A dictated turn names the device, so Muse keeps its reply short and plain;
 * a typed one doesn't. Both still ask for text. */
static void chat_request(bool spoken) {
    chat_body[0] = '\0';
    if (spoken) {
        assert(turn_start(s_turn.gen + 1, false));
        post_chat(" Hi");
    } else {
        text_begin("Hi");
    }
    assert(s_turn.phase == P_WAIT_REPLY && s_turn.text == !spoken);
    /* The gadget's node first, at the top level (never chat_context). */
    assert(!strcmp(chat_body, spoken ? "{\"node_id\":\"gadget-0a1b2c\",\"message\":\"Hi\",\"output_modality\":\"text\","
                                       "\"device\":\"mcu-wearable\"}"
                                     : "{\"node_id\":\"gadget-0a1b2c\",\"message\":\"Hi\",\"output_modality\":\"text\"}"));
}
/* No node id the device's credentials are for (identity.h): no turn goes, dictated or typed, and none is left
 * waiting. */
static void no_turn_without_a_node(bool spoken) {
    chat_node = "";
    chat_body[0] = '\0';
    if (spoken) {
        assert(turn_start(s_turn.gen + 1, false));
        post_chat(" Hi");
    } else {
        text_begin("Hi");
    }
    assert(!chat_body[0] && s_turn.phase != P_WAIT_REPLY && !s_turn.chat_id);
}
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
static char review[40000];
static const char *reviewed() {
    int page = 0, pages = 0;
    review[0] = 0;
    muse_review_close();
    if (muse_review_step(1)) assert(muse_review_page(review, sizeof(review), &page, &pages));
    muse_review_close();
    return review;
}
/* Production typed turns: text_begin() starts each one with generation 0. */
static void typed(const char *text) {
    text_begin(text);
    assert(s_turn.phase == P_WAIT_REPLY && s_turn.text && s_turn.gen == 0);
    s_turn.acked = true;
    strlcpy(s_turn.user_ids[0], "note", sizeof(s_turn.user_ids[0]));
}
static void reply(const char *id, const char *text) {
    event("delta.message_start", id, "note");
    event("delta.text_append", id, "", text);
    event("delta.message_done", id);
}
static void typed_turns_replace_the_review() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    typed("one");
    reply("r1", "First reply");
    assert(!strcmp(reviewed(), "First reply"));
    typed("two");
    reply("r2", "Second reply");
    assert(!strcmp(reviewed(), "Second reply"));   /* not joined to the first turn's */
    typed("three");
    reply("a", "Part one");
    reply("b", "Part two");
    assert(!strcmp(reviewed(), "Part one\n\nPart two"));   /* one turn's messages stay together */
    typed("four");   /* no reply: the last one stays */
    assert(!strcmp(reviewed(), "Part one\n\nPart two"));
    for (int i = 0; i < 40; i++) {   /* many serial turns never fill the store */
        char text[32];
        snprintf(text, sizeof(text), "Reply %d", i);
        typed("again");
        reply("r", text);
        assert(!strcmp(reviewed(), text));
    }
    begin(false);   /* a voice turn replaces a typed one, and the other way round */
    reply("v", "Spoken reply");
    assert(!strcmp(reviewed(), "Spoken reply"));
    typed("five");
    reply("t", "Typed again");
    assert(!strcmp(reviewed(), "Typed again"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
static void review_keeps_the_whole_reply() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    static char long_text[5000];
    memset(long_text, 'a', sizeof(long_text) - 1);
    for (bool typed_turn : {false, true}) {
        begin(typed_turn);
        reply("long", long_text);   /* past the 1 KB live-caption copy */
        assert(!strcmp(reviewed(), long_text));
        begin(typed_turn);
        event("delta.message_start", "reply", "note");
        event("delta.text_append", "reply", "", "short delta");
        event("message.assistant", "reply", "note", "Complete final reply");
        assert(!strcmp(reviewed(), "Complete final reply"));
        event("delta.message_done", "reply");
        assert(!strcmp(reviewed(), "Complete final reply"));   /* one completion, stored once */
    }
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* Keeping the whole reply for review doesn't slow the automatic captions:
 * they pace the same first CAPTION_TEXT bytes as other boards, well inside
 * the turn's cap, so a long completed reply isn't cut off as incomplete. */
static void review_keeps_caption_pace() {
    assert(muse_review_init() == 0);
    static char reply[5001];
    memset(reply, 'a', sizeof(reply) - 1);
    const char *kept = voice_reply({reply});
    start_tts();
    const msg_t &m = s_turn.msgs[0];
    assert(m.tts == TTS_ACTIVE && strlen(kept) == sizeof(reply) - 1);
    assert(m.pcm_frames == (uint32_t)((CAPTION_TEXT - 1) * MIC_RATE / TEXT_CHARS_PER_S));
    assert((int64_t)m.pcm_frames * 1000000 / MIC_RATE < TURN_CAP_US / 2);
    assert(!strcmp(reviewed(), reply));
    s_turn.texts = nullptr;
}
#endif
static void status(const char *code) {
    cJSON *root = cJSON_CreateObject(), *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "event");
    cJSON_AddStringToObject(root, "event", "agent.status");
    cJSON_AddItemToObject(root, "payload", payload);
    cJSON_AddStringToObject(payload, "activity_code", code);
    on_event(root);
    cJSON_Delete(root);
}
static void status_line(const char *json) {
    cJSON *line = cJSON_Parse(json);
    assert(line);
    on_event(line);
    cJSON_Delete(line);
}
/* The main chat's agent.status sets Muse's status for the face, whoever
 * asked and whether or not a turn runs; a thread's, or one with no code, doesn't. */
static void presence_follows_the_main_chat() {
    status_line(R"({"type":"event","event":"agent.status","payload":{"activity_code":"online","activity_text":"online","is_thread":false}})");
    assert(presence == MUSE_PRESENCE_IDLE && !strcmp(presence_text, "online") && presence_sets == 1);
    status_line(R"({"type":"event","event":"agent.status","payload":{"activity_code":"working","activity_text":"Searching weather","message_id":"m1"}})");
    assert(presence == MUSE_PRESENCE_BUSY && !strcmp(presence_text, "Searching weather"));
    status_line(R"({"type":"event","event":"agent.status","payload":{"activity_code":"working","activity_text":"Side chat","is_thread":true}})");
    assert(presence_sets == 2 && !strcmp(presence_text, "Searching weather"));
    status_line(R"({"type":"event","event":"agent.status","payload":{"activity_text":"no code"}})");
    assert(presence_sets == 2);
    status_line(R"({"type":"event","event":"agent.status","payload":{"activity_code":"needs_approval","activity_text":"Needs approval"}})");
    assert(presence == MUSE_PRESENCE_APPROVAL);
    status_line(R"({"type":"event","event":"agent.status","payload":{"activity_code":"out_of_credits"}})");
    assert(presence == MUSE_PRESENCE_NO_CREDITS && !presence_text[0]);
    status_line(R"({"type":"event","event":"agent.status","payload":{"activity_code":"brand_new_code","activity_text":"Doing a new thing"}})");
    assert(presence == MUSE_PRESENCE_BUSY && !strcmp(presence_text, "Doing a new thing"));
    status_line(R"({"type":"event","event":"agent.status","payload":{"status":"running"}})");   /* an older server */
    assert(presence == MUSE_PRESENCE_BUSY);
    status_line(R"({"type":"event","event":"agent.status","payload":{"status":"completed"}})");
    assert(presence == MUSE_PRESENCE_IDLE);
    status_line(R"({"type":"event","event":"task.status","payload":{"status":"running"}})");   /* not Muse's status */
    assert(presence == MUSE_PRESENCE_IDLE && presence_sets == 7);
    begin();   /* the board's own turn: the face shows the turn, the status still follows */
    status("responding");
    assert(presence == MUSE_PRESENCE_BUSY && presence_sets == 8);
}
/* Plays out the turn's messages and lets it settle, as check_turn sees it. */
static void settle() {
    for (int i = 0; i < s_turn.nmsgs; i++) s_turn.msgs[i].tts = TTS_FINISHED;
    clock_us += BUSY_HOLD_US + 1;
    check_turn();
}
/* A spoken turn Muse acked and is still working on, 21 s on: it says so and lets go. */
static void detach() {
    pending_clear();
    begin();
    status("working");
    clock_us += DETACH_US + 1;
    check_turn();
    assert(s_turn.detached && s_turn.nmsgs == 1 && s_turn.msgs[0].done && captions == 1);
    s_turn.msgs[0].tts = TTS_FINISHED;
    clock_us += SETTLE_US - 1000000;
    status("working");   /* Muse's status keeps coming: the notice still ends the turn */
    clock_us += 1000001;
    check_turn();
    assert(s_turn.phase == P_IDLE && s_pending.active && s_pending.busy && done_events == 1);
}
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
/* The detached turn's "working on it" notice never replaces the last answer. */
static void detach_notice_keeps_the_review() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    reply("earlier", "Earlier answer");
    assert(!strcmp(reviewed(), "Earlier answer"));
    detach();
    assert(!strcmp(reviewed(), "Earlier answer"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
#endif
static void detaches_only_while_muse_works() {
    begin();   /* Muse doesn't say it's working: the turn waits, then fails as before */
    clock_us += DETACH_US + 1;
    check_turn();
    assert(!s_turn.detached && !s_turn.nmsgs && s_turn.phase == P_WAIT_REPLY);
    clock_us = s_turn.chat_us + REPLY_TIMEOUT_US + 1;
    check_turn();
    assert(fail_events == 1 && !strcmp(fail_text, "NO REPLY FROM MUSE") && !s_pending.active);
    s_incoming_used = false;   /* no voice task plays late replies (Voice PE): it waits as before */
    begin();
    status("working");
    clock_us += DETACH_US + 1;
    check_turn();
    assert(!s_turn.detached && !s_turn.nmsgs && s_turn.phase == P_WAIT_REPLY);
    event("message.assistant", "reply", "note", "Answer");
    settle();   /* ends while Muse is still busy, but nothing would play the rest */
    assert(s_turn.phase == P_IDLE && done_events == 1 && !s_pending.active);
    s_incoming_used = true;
    detach();
}
static void late_reply_matched_by_its_request() {
    detach();
    s_incoming = false;
    /* Live deltas name no request; another chat's row, or one naming nothing, isn't it. */
    event("delta.message_start", "late");
    event("delta.text_append", "late", "", "Streaming");
    event("delta.message_done", "late");
    event("message.assistant", "phone", "elsewhere", "Another chat");
    event("message.assistant", "proactive", "", "Unprompted");
    event("message.assistant", "late", "note", "");   /* text not ready yet */
    assert(s_turn.phase == P_IDLE && !s_incoming && !s_pending.replies);
    event("message.assistant", "late", "note", "The document is ready");
    assert(s_incoming.exchange(false) && s_pending.replies && s_turn.phase == P_IDLE);
    event("message.assistant", "late", "note", "The document is ready");   /* sent again */
    event("message.assistant", "later", "note", "And a summary");   /* before the voice task takes them */
    assert(cJSON_GetArraySize(s_pending.replies) == 2);
    incoming_play(s_turn.gen + 1);
    assert(s_turn.phase == P_WAIT_REPLY && s_turn.incoming && s_turn.agent_busy);
    assert(s_turn.nmsgs == 2 && !strcmp(s_turn.msgs[0].id, "late") && !strcmp(s_turn.msgs[1].id, "later"));
    assert(s_turn.msgs[0].done && s_turn.msgs[1].done);
    assert(s_turn.msgs[0].len == 21 && !s_pending.active && !s_pending.replies);
    /* Delivered, and Muse is done: nothing more is waited for. */
    status("online");
    settle();
    assert(s_turn.phase == P_IDLE && !s_pending.active);
    event("message.assistant", "after", "note", "Too late");
    assert(!s_incoming && !s_pending.replies);
}
static void pending_is_forgotten() {
    detach();   /* Muse stops working and nothing comes: forgotten soon after */
    status("online");
    pending_expire(clock_us + PENDING_IDLE_US - 1);
    assert(s_pending.active);
    pending_expire(clock_us + PENDING_IDLE_US + 1);
    assert(!s_pending.active);
    event("message.assistant", "late", "note", "Too late");
    assert(!s_incoming && !s_pending.replies);
    detach();   /* still working, but not for ever, however often Muse says so */
    int64_t armed = clock_us;
    for (clock_us = armed; clock_us < armed + PENDING_US; clock_us += 60 * 1000000LL) status("working");
    pending_expire(armed + PENDING_US - 1);
    assert(s_pending.active);
    pending_expire(armed + PENDING_US + 1);
    assert(!s_pending.active);
    detach();   /* a reply held for a resting board waits out Muse going idle, then the cap */
    event("message.assistant", "late", "note", "Held");
    status("online");
    pending_expire(clock_us + PENDING_IDLE_US + 1);
    assert(s_pending.active && s_incoming);
    pending_expire(clock_us + PENDING_US + 1);
    assert(!s_pending.active && !s_pending.replies && !s_incoming);
}
static void played_messages_are_not_replayed() {
    pending_clear();
    begin();
    status("working");
    event("delta.message_start", "first");
    event("delta.text_append", "first", "", "On it");
    event("delta.message_done", "first");
    settle();   /* still working after the hold: the rest comes later */
    assert(s_turn.phase == P_IDLE && done_events == 1 && s_pending.active && s_pending.nplayed == 1);
    s_incoming = false;
    event("message.assistant", "first", "note", "On it");   /* its row, after it played */
    assert(!s_incoming && !s_pending.replies);
    event("message.assistant", "second", "note", "Done now");
    assert(s_incoming.exchange(false));
    incoming_play(s_turn.gen + 1);
    event("message.assistant", "first", "note", "On it");
    assert(s_turn.nmsgs == 1 && !strcmp(s_turn.msgs[0].id, "second"));
    event("message.assistant", "third", "first", "Following up on it");   /* answers what played before */
    assert(s_turn.nmsgs == 2 && !strcmp(s_turn.msgs[1].id, "third"));
    int64_t armed = s_pending.armed_us;
    settle();   /* still working: armed again for the same request, as of its first turn */
    assert(s_pending.active && s_pending.nplayed == 3 && s_pending.armed_us == armed);
    event("message.assistant", "first", "note", "On it");
    event("message.assistant", "second", "note", "Done now");
    assert(!s_incoming && !s_pending.replies);
}
static void status_event(const char *parent, const char *code) {
    cJSON *root = cJSON_CreateObject(), *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "event");
    cJSON_AddStringToObject(root, "event", "task.status");
    cJSON_AddItemToObject(root, "payload", payload);
    cJSON_AddStringToObject(payload, "status", code);
    cJSON_AddStringToObject(payload, "reply_to_message_id", parent);
    on_event(root);
    cJSON_Delete(root);
}
static void others_status_and_late_play() {
    detach();   /* another request finishing doesn't end the wait for this one */
    status_event("someone-else", "completed");
    assert(s_pending.busy);
    pending_expire(clock_us + PENDING_IDLE_US + 1);
    assert(s_pending.active);
    status_event("note", "completed");   /* its own does */
    assert(!s_pending.busy);
    detach();   /* a row held past the cap (a long rest, no connection) doesn't play */
    event("message.assistant", "late", "note", "Too old");
    clock_us += PENDING_US + 1;
    fail_events = 0;
    incoming_play(s_turn.gen + 1);
    assert(!s_turn.nmsgs && s_turn.phase == P_IDLE && fail_events == 1 && !fail_text[0]);
    assert(!s_pending.active && !s_pending.replies && !s_incoming);
}
static void chained_and_mid_stream_replies() {
    detach();   /* a reply to the request's reply belongs to it too */
    event("message.assistant", "a", "note", "First");
    event("message.assistant", "b", "a", "Then this");
    event("message.assistant", "c", "elsewhere", "Not this");
    assert(cJSON_GetArraySize(s_pending.replies) == 2);
    event("delta.message_start", "d");   /* starts streaming before the late turn does */
    event("delta.text_append", "d", "", "First ");
    incoming_play(s_turn.gen + 1);
    assert(s_turn.nmsgs == 2 && !strcmp(s_turn.msgs[1].id, "b"));
    event("delta.text_append", "d", "", "second");   /* only its end: wait for the whole row */
    event("delta.message_done", "d");
    assert(s_turn.nmsgs == 2);
    event("message.assistant", "d", "note", "First second");
    assert(s_turn.nmsgs == 3 && s_turn.msgs[2].done && s_turn.msgs[2].len == 12);
    event("delta.message_start", "e");   /* one that starts during the late turn streams as usual */
    event("delta.text_append", "e", "", "More");
    assert(s_turn.nmsgs == 4 && s_turn.msgs[3].len == 4);
}
static void held_rows_outlive_a_newer_request() {
    detach();   /* request A: its reply is held, then a press comes first */
    event("message.assistant", "a1", "note", "A's answer");
    assert(s_pending.replies);
    begin();   /* request B, which Muse is also still working on */
    strlcpy(s_turn.user_ids[0], "b", sizeof(s_turn.user_ids[0]));
    strlcpy(s_turn.user_ids[1], "b", sizeof(s_turn.user_ids[1]));
    status("working");
    clock_us += DETACH_US + 1;
    check_turn();
    settle();
    assert(s_pending.active && !strcmp(s_pending.ids[0], "b") && s_pending.replies);
    event("message.assistant", "b1", "b", "B's answer");
    event("message.assistant", "a2", "note", "Not A's any more");   /* A is no longer remembered */
    incoming_play(s_turn.gen + 1);
    assert(s_turn.nmsgs == 2 && !strcmp(s_turn.msgs[0].id, "a1") && !strcmp(s_turn.msgs[1].id, "b1"));
    assert(!strcmp(s_turn.user_ids[0], "b") && !strcmp(s_turn.user_ids[1], "b"));
}
/* A numbered event: message rows are numbered apart from live deltas. */
static void numbered(const char *kind, const char *id, const char *parent, int seq, const char *field,
                     const char *text, bool padded = false) {
    cJSON *root = cJSON_CreateObject(), *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "event");
    cJSON_AddStringToObject(root, "event", kind);
    cJSON_AddNumberToObject(root, "seq", seq);
    cJSON_AddItemToObject(root, "payload", payload);
    cJSON_AddStringToObject(payload, "message_id", id);
    if (parent[0]) cJSON_AddStringToObject(payload, "reply_to_message_id", parent);
    cJSON_AddStringToObject(payload, field, text);
    if (padded) cJSON_AddStringToObject(payload, "padding", "unused by playback");
    on_event(root);
    cJSON_Delete(root);
}
static void late_rows_by_their_own_order_and_content() {
    detach();
    s_incoming = false;
    numbered("delta.text_append", "live", "", 1150, "text", "Streaming elsewhere");
    /* The finished row, numbered in the chat's order (below the live one), with content only. */
    numbered("message.assistant", "late", "note", 977, "content", "Answer", true);
    assert(s_incoming.exchange(false) && cJSON_GetArraySize(s_pending.replies) == 1);
    cJSON *row = cJSON_GetArrayItem(s_pending.replies, 0);
    assert(cJSON_GetArraySize(row) == 3 && !cJSON_GetObjectItem(row, "padding"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(row, "display_text")), "Answer"));
    numbered("message.assistant", "again", "note", 977, "content", "A replayed row");   /* same number: dropped */
    assert(cJSON_GetArraySize(s_pending.replies) == 1);
    /* A long answer keeps only what a turn keeps. */
    static char longer[TEXT_MAX + 100];
    memset(longer, 'x', sizeof(longer) - 1);
    numbered("message.assistant", "long", "note", 978, "display_text", longer);
    row = cJSON_GetArrayItem(s_pending.replies, 1);
    assert(row && strlen(cJSON_GetStringValue(cJSON_GetObjectItem(row, "display_text"))) == TEXT_MAX - 1);
    /* The message id may come on the event rather than in its payload; one too long to keep is ignored. */
    cJSON *line = cJSON_Parse("{\"type\":\"event\",\"event\":\"message.assistant\",\"message_id\":\"outer\","
                              "\"payload\":{\"reply_to_message_id\":\"note\",\"display_text\":\"Finished\"}}");
    on_event(line);
    cJSON_Delete(line);
    char oversized[100];
    memset(oversized, 'i', sizeof(oversized) - 1);
    oversized[sizeof(oversized) - 1] = '\0';
    numbered("message.assistant", oversized, "note", 979, "display_text", "Too long an id");
    assert(cJSON_GetArraySize(s_pending.replies) == 3);
    incoming_play(s_turn.gen + 1);
    assert(s_turn.nmsgs == 3 && !strcmp(s_turn.msgs[0].id, "late") && s_turn.msgs[0].done);
    assert(s_turn.msgs[0].len == 6 && s_turn.msgs[1].done && !strcmp(s_turn.msgs[2].id, "outer"));
}
/* The user's own row is numbered with the rows, so its number can be far above the live events'. */
static void user_row_leaves_the_reply_deltas() {
    begin();
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "reply", "note", 5, "text", "");
    numbered("delta.text_append", "reply", "", 6, "text", "Noon");
    numbered("delta.message_done", "reply", "", 7, "text", "");
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].len == 4);
    numbered("delta.text_append", "reply", "", 7, "text", "!");
    assert(s_turn.msgs[0].len == 4);   /* a repeated live event is still dropped */
}
/* While this gadget's note waits, another client's message is saved (its user row) and Muse streams the
 * answer to it: streamed pieces name no request, so they aren't this turn's reply. */
static void another_clients_reply_while_waiting() {
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    numbered("delta.message_done", "r", "", 7, "text", "");
    numbered("message.assistant", "r", "phone", 980, "content", "Phone answer");
    assert(s_turn.nmsgs == 0);
}
/* The ack of our message (on_chat_ack's), on the chat "main". */
static void ack_note() {
    cJSON *obj = cJSON_Parse(R"({"message_id":"note","reply_to_message_id":"parent","session_id":"main"})");
    take_ack(obj);
    cJSON_Delete(obj);
}
static void unacked() {
    begin();
    s_turn.acked = false;
    s_turn.user_ids[0][0] = s_turn.user_ids[1][0] = '\0';
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
}
/* Another client's row and its answer's start before our ack, its text after: not this turn's reply. */
static void another_clients_start_before_the_ack() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    ack_note();
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    numbered("delta.message_done", "r", "", 7, "text", "");
    assert(s_turn.nmsgs == 0);
}
/* A reply declined after another client's row is still ours when its finished row names our message. */
static void a_declined_reply_named_ours_later() {
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Noon");
    numbered("message.assistant", "r", "note", 980, "content", "Noon");
    assert(s_turn.nmsgs == 1 && !strcmp(s_turn.msgs[0].id, "r") && s_turn.msgs[0].done);
}
/* Every reply that started before the ack after another client's row goes at the ack, with the rest of it. */
static void every_foreign_start_before_the_ack() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "a", "", 5, "text", "");
    numbered("delta.message_start", "b", "", 6, "text", "");
    ack_note();
    numbered("delta.text_append", "a", "", 7, "text", "Phone answer");
    numbered("delta.text_append", "b", "", 8, "text", "Also the phone's");
    assert(s_turn.nmsgs == 0);
}
/* Muse's main-chat pieces name the reply itself: after another client's row, the finished row naming our
 * message still makes it ours. */
static void self_named_pieces_after_another_clients_row() {
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "r", 6, "text", "Noon");
    numbered("message.assistant", "r", "note", 980, "content", "Noon");
    assert(s_turn.nmsgs == 1 && !strcmp(s_turn.msgs[0].id, "r") && s_turn.msgs[0].done);
}
/* A reply that started before the ack after another client's row goes at the ack, but its finished row naming
 * our message after the ack still makes it ours. */
static void a_start_dropped_at_the_ack_named_ours_after_it() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    ack_note();
    assert(s_turn.nmsgs == 0);
    numbered("message.assistant", "r", "note", 980, "content", "Noon");
    assert(s_turn.nmsgs == 1 && !strcmp(s_turn.msgs[0].id, "r") && s_turn.msgs[0].done);
}
/* A reply declined after another client's row stays declined when our row comes next. */
static void a_declined_reply_stays_declined_after_our_row() {
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.message_start", "q", "", 6, "text", "");
    numbered("message.user", "note", "", 982, "content", "What time is it?");
    numbered("delta.text_append", "r", "", 7, "text", "Phone answer");
    numbered("delta.message_done", "r", "", 8, "text", "");
    numbered("delta.text_append", "q", "", 9, "text", "Another");
    assert(s_turn.nmsgs == 0);
}
/* Our reply started before the ack after another client's row, and its finished row named our message: kept. */
static void a_start_named_ours_before_the_ack() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("message.assistant", "r", "note", 980, "content", "Noon");
    ack_note();
    assert(s_turn.nmsgs == 1 && !strcmp(s_turn.msgs[0].id, "r") && s_turn.msgs[0].done);
}
/* Our own user row and the reply's start can come before the ack names our message: its pieces wait for the ack,
 * then are the reply (linux/tests/test_send_and_wait.py, the answer before the ack). */
static void own_user_row_before_the_ack() {
    unacked();
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "r", 6, "text", "Noon");
    assert(s_turn.nmsgs == 0);
    ack_note();
    numbered("delta.text_append", "r", "r", 7, "text", " now");
    numbered("delta.message_done", "r", "", 8, "text", "");
    assert(s_turn.nmsgs == 1 && !strcmp(s_turn.msgs[0].id, "r") && s_turn.msgs[0].done && s_turn.msgs[0].len == 8);
}
/* Another client's reply naming its own message, streaming before the ack: nothing shows, then or after. */
static void another_clients_named_reply_before_the_ack() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "phone", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    assert(s_turn.nmsgs == 0);
    ack_note();
    numbered("delta.text_append", "r", "", 7, "text", " more");
    numbered("delta.message_done", "r", "", 8, "text", "");
    assert(s_turn.nmsgs == 0);
}
/* Another client's reply row still streaming before the ack, then its text: nothing shows, then or after. */
static void another_clients_unfinished_row_before_the_ack() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","seq":982,"payload":{"message_id":"r","reply_to_message_id":"phone","display_text_ready":false,"content":""}})");
    on_event(line);
    cJSON_Delete(line);
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    assert(s_turn.nmsgs == 0);
    ack_note();
    numbered("delta.text_append", "r", "", 7, "text", " more");
    assert(s_turn.nmsgs == 0);
}
/* Another client's row while our note is still recorded: its answer after our ack isn't ours. */
static void another_clients_row_while_recording() {
    unacked();
    s_turn.phase = P_LISTEN;
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    s_turn.phase = P_WAIT_REPLY;
    ack_note();
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    numbered("delta.message_done", "r", "", 7, "text", "");
    assert(s_turn.nmsgs == 0);
}
/* Our reply's finished row comes before the ack, after pieces that were held: its text once. */
static void a_finished_row_before_the_ack_after_held_text() {
    unacked();
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "r", 6, "text", "Noon");
    numbered("message.assistant", "r", "note", 978, "content", "Noon");
    ack_note();
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].len == 4);
}
/* Our reply's finished row before the ack carries no text: the pieces held before it are its text. */
static void a_textless_finished_row_before_the_ack_after_held_text() {
    unacked();
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "note", 5, "text", "");
    numbered("delta.text_append", "r", "note", 6, "text", "No");
    numbered("delta.text_append", "r", "note", 7, "text", "on");
    numbered("message.assistant", "r", "note", 978, "activity_code", "");
    ack_note();
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].len == 4);
    assert(s_turn.msgs[0].tts != TTS_NONE);   /* shown, at its pace */
}
/* Before the ack: our reply's pieces, its row with a draft, then its row emptied: the replay ends emptied. */
static void a_held_reply_emptied_before_the_ack() {
    unacked();
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "note", 5, "text", "");
    numbered("message.assistant", "r", "note", 0, "display_text", "Draft");
    numbered("message.assistant", "r", "note", 0, "display_text", "");
    ack_note();
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].emptied && !s_turn.msgs[0].len);
}
/* After the ack: another client's row, then ours, then a reply naming no request (taken for ours) whose finished row
 * names the other client's message: it isn't ours after all, and what it showed goes. */
static void a_provisional_reply_named_anothers_later() {
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 976, "content", "Sent from the app");
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].len);
    numbered("message.assistant", "r", "phone", 978, "content", "Phone answer");
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].foreign && !s_turn.msgs[0].len);
    numbered("delta.text_append", "r", "", 7, "text", " more");
    assert(s_turn.nmsgs == 1 && !s_turn.msgs[0].len);
}
/* The same with the reply's done first and its pacing under way: once that's over, the turn still waits for the
 * note's own reply. */
static void a_provisional_reply_paced_then_named_anothers() {
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 976, "content", "Sent from the app");
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    numbered("delta.message_done", "r", "", 7, "text", "");
    s_turn.msgs[0].tts = TTS_ACTIVE;   /* its caption pacing under way */
    numbered("message.assistant", "r", "phone", 978, "content", "Phone answer");
    s_turn.msgs[0].tts = TTS_FINISHED;
    s_turn.agent_busy = false;
    clock_us += 60 * 1000000LL;
    s_turn.chat_us = s_turn.last_event_us = s_turn.last_content_us = clock_us - 10 * 1000000LL;
    check_turn();
    assert(s_turn.phase == P_WAIT_REPLY && !done_events);
}
/* A typed turn: the reply after another client's, taken for ours first, has its own index on the console. */
static void a_typed_reply_after_a_rejected_one_keeps_its_own_index() {
    begin(true);
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 976, "content", "Sent from the app");
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("message.assistant", "r", "phone", 978, "content", "Phone answer");
    numbered("message.assistant", "r2", "note", 979, "content", "Noon");
    assert(s_turn.nmsgs == 2 && !strcmp(s_turn.msgs[1].id, "r2") && s_turn.msgs[1].done);   /* index 1, not 0 again */
}
/* A typed turn: another client's finished row with no text before the ack, then ours: each keeps its own index on the
 * console, the other's never given to ours. */
static void a_foreign_textless_row_before_the_ack_keeps_its_index() {
    unacked();
    s_turn.text = true;
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("message.assistant", "r", "phone", 982, "activity_code", "");
    ack_note();
    numbered("message.assistant", "r2", "note", 983, "content", "Noon");
    assert(s_turn.nmsgs == 2 && !strcmp(s_turn.msgs[1].id, "r2") && s_turn.msgs[1].done);   /* index 1, not 0 again */
}
/* A reply rejected as another's after it was taken for ours: a message naming it as its request isn't ours either. */
static void a_reply_to_a_rejected_reply_isnt_ours() {
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 976, "content", "Sent from the app");
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("message.assistant", "r", "phone", 978, "content", "Phone answer");
    numbered("delta.message_start", "c", "r", 6, "text", "");
    numbered("delta.text_append", "c", "r", 7, "text", "More for the phone");
    numbered("message.assistant", "c", "r", 979, "content", "More for the phone");
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].foreign);
}
/* A reply rejected as another's, then the busy turn lets go: a later message naming it isn't this request's reply. */
static void a_rejected_reply_isnt_a_late_replys_request() {
    pending_clear();
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "phone", "", 976, "content", "Sent from the app");
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("message.assistant", "r", "phone", 978, "content", "Phone answer");
    status("working");
    clock_us += DETACH_US + 1;
    check_turn();
    assert(s_turn.detached);
    for (int i = 0; i < s_turn.nmsgs; i++) s_turn.msgs[i].tts = TTS_FINISHED;   /* the notice said */
    status("working");
    clock_us += SETTLE_US + 1;
    check_turn();
    assert(s_turn.phase == P_IDLE && s_pending.active && !pending_played("r") && !pending_emptied("r"));
}
/* Our reply bound before any user row goes on as it was after one comes, its finished row before the ack too. */
static void a_reply_bound_before_a_user_row_goes_on() {
    unacked();
    numbered("delta.message_start", "r", "note", 5, "text", "");
    numbered("delta.text_append", "r", "note", 6, "text", "Hel");
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.text_append", "r", "note", 7, "text", "lo");
    numbered("message.assistant", "r", "note", 978, "content", "Hello");
    ack_note();
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].len == 5);
}
/* Another client's streamed reply and its finished row with no text, both before the ack: nothing of it shows. */
static void another_clients_textless_finished_row_before_the_ack() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    numbered("message.assistant", "r", "phone", 982, "activity_code", "");
    ack_note();
    assert(s_turn.nmsgs == 0);
}
/* More of our reply's pieces before the ack than are held: none binds half-finished, and its finished row shows it. */
static void more_pieces_before_the_ack_than_held() {
    unacked();
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "note", 5, "text", "");
    for (int i = 0; i < 15; i++) numbered("delta.text_append", "r", "note", 6 + i, "text", "x");
    numbered("delta.message_done", "r", "note", 21, "text", "");
    ack_note();
    assert(s_turn.nmsgs == 0);
    numbered("message.assistant", "r", "note", 978, "content", "Noon");
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].len == 4);
}
/* Before the ack: another client's row, its reply, then our row. The held reply is judged by the row it followed. */
static void a_held_reply_judged_by_the_row_it_followed() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    numbered("message.user", "note", "", 982, "content", "What time is it?");
    ack_note();
    assert(s_turn.nmsgs == 0);
}
/* Another client's reply streaming before the ack shows nothing, then or after. */
static void another_clients_text_before_the_ack() {
    unacked();
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    assert(s_turn.nmsgs == 0);
    ack_note();
    numbered("delta.text_append", "r", "", 7, "text", " more");
    numbered("delta.message_done", "r", "", 8, "text", "");
    assert(s_turn.nmsgs == 0);
}
/* A replay of our user row after another client's isn't the newest row: that client's answer stays its own. */
static void replayed_own_row_after_another_clients() {
    begin();
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("message.user", "note", "", 977, "content", "What time is it?");
    numbered("delta.message_start", "r", "", 5, "text", "");
    numbered("delta.text_append", "r", "", 6, "text", "Phone answer");
    numbered("delta.message_done", "r", "", 7, "text", "");
    assert(s_turn.nmsgs == 0);
}
/* A late reply's row keeps the number it took when it started, so a newer user row can come first. */
static void late_row_after_a_newer_user_row() {
    detach();
    s_incoming = false;
    numbered("message.user", "phone", "", 981, "content", "Sent from the app");
    numbered("message.assistant", "late", "note", 980, "content", "Answer");
    assert(s_incoming.exchange(false) && cJSON_GetArraySize(s_pending.replies) == 1);
    incoming_play(s_turn.gen + 1);
    assert(s_turn.nmsgs == 1 && !strcmp(s_turn.msgs[0].id, "late") && s_turn.msgs[0].done);
}
static void canonical_reply(const char *id, const char *parent, const char *text) {
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{
        "content":"","transcript":{"messages":[
            {"role":"user","content":[{"type":"text","text":"Private request"}]},
            {"role":"tool","content":[{"type":"text","text":"Private tool result"}]},
            {"role":"assistant","content":[{"type":"thinking","text":"Private reasoning"},
                {"type":"text","text":"First line"},{"type":"text","text":"Second line"}]}]}}})");
    assert(line);
    cJSON *payload = cJSON_GetObjectItem(line, "payload");
    cJSON_AddStringToObject(payload, "message_id", id);
    cJSON_AddStringToObject(payload, "reply_to_message_id", parent);
    if (text) {
        cJSON *rows = cJSON_GetObjectItem(cJSON_GetObjectItem(payload, "transcript"), "messages");
        cJSON *blocks = cJSON_GetObjectItem(cJSON_GetArrayItem(rows, 2), "content");
        cJSON_SetValuestring(cJSON_GetObjectItem(cJSON_GetArrayItem(blocks, 1), "text"), text);
        cJSON_DeleteItemFromArray(blocks, 2);
    }
    on_event(line);
    cJSON_Delete(line);
}
static void canonical_late_progress_and_completion() {
    detach();
    canonical_reply("foreign", "elsewhere", "Another request");
    assert(!s_incoming);
    canonical_reply("progress", "note", nullptr);
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(s_pending.replies, 0),
        "display_text")), "First line\nSecond line"));
    incoming_play(s_turn.gen + 1);
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].tts == TTS_QUEUED);
    assert(s_turn.msgs[0].len == strlen("First line\nSecond line"));
    settle();
    assert(s_pending.active);
    canonical_reply("progress", "note", nullptr);
    assert(!s_incoming);
    status("online");
    canonical_reply("finished", "progress", "The task is complete.");
    assert(s_incoming);
    incoming_play(s_turn.gen + 1);
    assert(s_turn.nmsgs == 1 && !strcmp(s_turn.msgs[0].id, "finished"));
    assert(s_turn.msgs[0].tts == TTS_QUEUED && s_turn.msgs[0].len == 21);
    settle();
    assert(s_turn.phase == P_IDLE && !s_pending.active);
}
static void canonical_reply_during_notice() {
    begin();
    status("working");
    clock_us += DETACH_US + 1;
    check_turn();
    assert(s_turn.detached);
    canonical_reply("progress", "note", "I am checking now.");
    assert(s_turn.nmsgs == 2 && s_turn.msgs[1].tts == TTS_QUEUED && s_turn.msgs[1].len == 18);
    settle();
    assert(s_pending.active);
    canonical_reply("finished", "note", "All done.");
    assert(s_incoming);
}
static void canonical_reply_is_bounded_at_a_whole_character() {
    detach();
    static char long_text[TEXT_MAX + 100];
    memset(long_text, 'a', TEXT_MAX - 2);
    strcpy(long_text + TEXT_MAX - 2, "\xc3\xa9" "overflow");
    canonical_reply("long", "note", long_text);
    assert(s_incoming);
    cJSON *row = cJSON_GetArrayItem(s_pending.replies, 0);
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(row, "display_text"));
    assert(text && strlen(text) == TEXT_MAX - 2 && !strchr(text, '\xc3'));
    incoming_play(s_turn.gen + 1);
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].tts == TTS_QUEUED && s_turn.msgs[0].len == TEXT_MAX - 2);
}
static void canonical_reply_reads_one_message_without_commentary() {
    detach();
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{
        "message_id":"final","reply_to_message_id":"note","transcript":{"messages":[
            {"id":"assistant-msg-early","role":"assistant","content":[{"type":"text","text":"Already said"}]},
            {"id":"assistant-msg-final","role":"assistant","content":[
                {"type":"text","recipient":"commentary","text":"Hidden aside"},
                {"type":"text","text":"Final answer"}]},
            {"id":"assistant-msg-after","role":"assistant","content":[{"type":"text","text":"Not this row"}]}]}}})");
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(s_pending.replies, 0),
        "display_text")), "Final answer"));
}
static void canonical_reply_never_reads_another_message() {
    detach();
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{
        "message_id":"tool","reply_to_message_id":"note","transcript":{"messages":[
            {"id":"assistant-msg-early","role":"assistant","content":[{"type":"text","text":"Already said"}]},
            {"id":"assistant-msg-tool","role":"assistant","content":[
                {"type":"text","recipient":"commentary","text":"Hidden aside"}]}]}}})");
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    assert(!s_incoming && cJSON_GetArraySize(s_pending.replies) == 0);
}
/* An event for the request's message `id`, with these payload fields (JSON) besides its ids. */
static void row(const char *kind, const char *id, const char *fields) {
    char json[1024];
    snprintf(json, sizeof(json), R"({"type":"event","event":"%s","payload":{"message_id":"%s","reply_to_message_id":"note"%s%s}})",
             kind, id, fields[0] ? "," : "", fields);
    cJSON *line = cJSON_Parse(json);
    assert(line);
    on_event(line);
    cJSON_Delete(line);
}
static void streamed(const char *id, const char *text) {
    event("delta.message_start", id, "note");
    event("delta.text_append", id, "", text);
}
/* Its row's empty display_text empties a streamed reply on purpose: nothing of it is kept or spoken, and the caption
 * showing it is cleared (never its content in its place). */
static void emptied_display_text_drops_the_streamed_reply() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    assert(captions == 1 && !strcmp(last_caption, "Draft answer"));
    row("message.assistant", "reply", R"("display_text":"","content":"Draft answer")");
    const msg_t &m = s_turn.msgs[0];
    assert(m.done && !m.len && m.tts == TTS_NONE && !s_turn.texts[0] && !m.tail[0]);
    assert(captions == 2 && !last_caption[0]);
    /* Nor its transcript's text: Muse reads hidden commentary back with an empty display_text. */
    begin();
    streamed("reply", "Draft answer");
    row("message.assistant", "reply", R"("display_text":"","transcript":{"messages":[{"id":"assistant-msg-reply",)"
        R"("role":"assistant","content":[{"type":"text","text":"Draft answer"}]}]})");
    assert(s_turn.msgs[0].done && !s_turn.msgs[0].len && s_turn.msgs[0].tts == TTS_NONE);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A final with no display_text says nothing about the text: what streamed stays, and a row with only content plays it. */
static void final_without_display_text_falls_through() {
    begin();
    streamed("reply", "Streamed");
    row("delta.message_done", "reply", "");
    assert(s_turn.msgs[0].done && s_turn.msgs[0].len == 8 && s_turn.msgs[0].tts == TTS_QUEUED);
    row("message.assistant", "more", R"("content":"From content")");
    assert(s_turn.nmsgs == 2 && s_turn.msgs[1].done && s_turn.msgs[1].len == 12 && s_turn.msgs[1].tts == TTS_QUEUED);
}
/* An empty transcript empties it too: the message's own entry with no reply text in it (commentary only), or "";
 * also beside an empty display_text, and with content (raw text) beside it. */
static void emptied_transcript_drops_the_streamed_reply() {
    for (const char *fields : {R"("transcript":{"messages":[{"id":"assistant-msg-reply","role":"assistant",)"
                               R"("content":[{"type":"text","recipient":"commentary","text":"Aside"}]}]})",
                               R"("transcript":"")",
                               R"("display_text":"","transcript":{"messages":[{"id":"assistant-msg-reply",)"
                               R"("role":"assistant","content":[{"type":"text","recipient":"commentary","text":"Aside"}]}]})",
                               R"("content":"Draft answer","transcript":"")"}) {
        s_nwithdrawn = 0;   /* each variant is a message of its own */
        begin();
        streamed("reply", "Draft answer");
        row("delta.message_done", "reply", fields);
        assert(s_turn.msgs[0].done && !s_turn.msgs[0].len && s_turn.msgs[0].tts == TTS_NONE);
    }
}
/* A typed turn's emptied reply: the console reader is told its whole text is empty, never left with what streamed. */
static void typed_emptied_reply_tells_the_reader() {
    begin(true);
    console_finals = 0;
    streamed("reply", "Draft answer");
    row("message.assistant", "reply", R"("display_text":"")");
    assert(console_finals == 1 && !console_final[0]);
    assert(!strcmp(console_type, "message_done") && !strcmp(console_fields, R"("msg":0,"bytes":0)"));
}
/* A late reply held for the voice task, then emptied by its message's next row: it never plays, and nothing is left
 * to wake the board for; a reply to it is still the request's. */
static void emptied_row_drops_a_held_reply() {
    detach();
    event("message.assistant", "late", "note", "Held answer");
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
    event("message.assistant", "late", "note", "");
    assert(!s_incoming && !s_pending.replies && s_pending.active);
    event("message.assistant", "after", "late", "Real answer");
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
}
/* ...also when its row comes while another turn runs: the held row doesn't play after it. */
static void emptied_row_drops_a_held_reply_during_a_turn() {
    detach();
    event("message.assistant", "late", "note", "Held answer");
    begin(true);
    strlcpy(s_turn.user_ids[0], "typed", sizeof(s_turn.user_ids[0]));
    strlcpy(s_turn.user_ids[1], "typed-parent", sizeof(s_turn.user_ids[1]));
    event("message.assistant", "late", "note", "");
    assert(!s_pending.replies && !s_incoming);
}
/* A later row emptying a message already done whose speech hasn't started: it isn't spoken, the caption showing it
 * clears, and a straggling piece doesn't bring it back. */
static void later_emptied_row_drops_a_done_reply() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    row("delta.message_done", "reply", "");
    assert(s_turn.msgs[0].done && s_turn.msgs[0].tts == TTS_QUEUED);
    row("message.assistant", "reply", R"("display_text":"")");
    const msg_t &m = s_turn.msgs[0];
    assert(!m.len && m.tts == TTS_NONE && !s_turn.texts[0] && !last_caption[0]);
    event("delta.text_append", "reply", "", " more");
    assert(!m.len && !s_turn.texts[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...in a typed turn, the console reader is told so after its message_done. */
static void later_emptied_row_tells_the_reader() {
    begin(true);
    console_finals = 0;
    streamed("reply", "Draft answer");
    row("delta.message_done", "reply", "");
    row("message.assistant", "reply", R"("display_text":"")");
    assert(console_finals == 1 && !console_final[0]);
    assert(!strcmp(console_type, "message_done") && !strcmp(console_fields, R"("msg":0,"bytes":0)"));
}
#define CHOICES R"("widgets":[{"kind":"option","widget_id":"choices","data":{"options":["Red","Green"]}}])"
/* A picker on a row that empties its message never takes the streamed draft, the row's content or its transcript as
 * its question. */
static void emptied_row_picker_question() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("message.assistant", "pick", R"("display_text":"","content":"Raw question?",)"
        R"("transcript":{"messages":[{"id":"assistant-msg-pick","role":"assistant","content":[)"
        R"({"type":"text","recipient":"commentary","text":"Hidden aside?"},{"type":"text","text":"Transcript question?"}]}]},)"
        CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !q.question[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...and one a picker showed before goes. */
static void emptied_row_clears_a_picker_question() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("delta.message_done", "pick", CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Draft question?"));
    row("message.assistant", "pick", R"("display_text":"",)" CHOICES);
    assert(muse_options_snapshot(&q) && !q.question[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A picker's question from a transcript leaves its commentary (a hidden aside) out. */
static void picker_question_leaves_commentary_out() {
    muse_options_clear();
    begin();
    row("message.assistant", "pick", R"("transcript":{"messages":[{"id":"assistant-msg-pick","role":"assistant",)"
        R"("content":[{"type":"text","recipient":"Commentary","text":"Hidden aside"},{"type":"text","text":"Pick one?"}]}]},)"
        CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Pick one?"));
}
/* A later row emptying a done message whose caption is being paced (silence in place of speech): its text and the
 * caption showing it still go. */
static void later_emptied_row_clears_a_paced_reply() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    row("delta.message_done", "reply", "");
    s_turn.msgs[0].tts = TTS_ACTIVE;   /* as start_tts() leaves it */
    s_turn.msgs[0].pcm_frames = 16000;
    s_turn.tts_msg = 0;
    s_turn.silent = true;
    row("message.assistant", "reply", R"("display_text":"")");
    assert(!s_turn.msgs[0].len && !s_turn.texts[0] && !last_caption[0]);
    assert(!s_turn.msgs[0].pcm_frames);   /* nothing left to pace */
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...a typed reply that came whole (no pieces streamed): the reader is still told. */
static void later_emptied_whole_reply_tells_the_reader() {
    begin(true);
    console_finals = 0;
    row("message.assistant", "reply", R"("display_text":"Draft answer")");
    assert(console_finals == 1 && !strcmp(console_final, "Draft answer"));
    row("message.assistant", "reply", R"("display_text":"")");
    assert(console_finals == 2 && !console_final[0]);
    assert(!strcmp(console_type, "message_done") && !strcmp(console_fields, R"("msg":0,"bytes":0)"));
}
/* An emptied message given text again by a later row (rows are upserted by id) finishes with that text. */
static void emptied_message_given_text_again() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    row("message.assistant", "reply", R"("display_text":"")");
    assert(s_turn.msgs[0].done && !s_turn.msgs[0].len);
    row("message.assistant", "reply", R"("display_text":"Final answer")");
    assert(s_turn.msgs[0].len == 12 && s_turn.msgs[0].tts == TTS_QUEUED && !strcmp(s_turn.texts, "Final answer"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A live done event arriving after the row that emptied its message (its old transcript) doesn't bring the text back:
 * only a later row does. */
static void late_done_event_keeps_an_emptied_message_empty() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    row("message.assistant", "reply", R"("display_text":"")");
    row("delta.message_done", "reply", R"("transcript":{"messages":[{"id":"assistant-msg-reply","role":"assistant",)"
        R"("content":[{"type":"text","text":"Draft answer"}]}]})");
    assert(s_turn.msgs[0].done && !s_turn.msgs[0].len && s_turn.msgs[0].tts == TTS_NONE && !s_turn.texts[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A row emptying a message without repeating its picker: a question from the message's text goes. */
static void emptied_row_without_widgets_clears_its_question() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("delta.message_done", "pick", CHOICES);
    row("message.assistant", "pick", R"("display_text":"")");
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !q.question[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...but a widget's own title isn't the message's text: it stays. */
static void emptied_row_keeps_a_widget_title() {
    muse_options_clear();
    begin();
    row("message.assistant", "pick", R"("display_text":"Which?",)"
        R"("widgets":[{"kind":"option","widget_id":"choices","title":"Pick a colour","data":{"options":["Red","Green"]}}])");
    row("message.assistant", "pick", R"("display_text":"")");
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Pick a colour"));
}
/* An empty transcript string empties the message for a picker too: its raw content is never the question. */
static void emptied_transcript_picker_question() {
    muse_options_clear();
    begin();
    row("message.assistant", "pick", R"("transcript":"","content":"Raw question?",)" CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !q.question[0]);
}
/* A row not ready yet (an empty display_text, display_text_ready false) leaves a picker's question as it was. */
static void unready_row_keeps_a_question() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("delta.message_done", "pick", CHOICES);
    row("message.assistant", "pick", R"("display_text":"","display_text_ready":false,)" CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Draft question?"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A transcript entry for the message with an empty content list empties it for a picker too: its raw content isn't
 * the question. */
static void emptied_entry_picker_question() {
    muse_options_clear();
    begin();
    row("message.assistant", "pick", R"("content":"Draft?","transcript":{"messages":[{"id":"assistant-msg-pick",)"
        R"("role":"assistant","content":[]}]},)" CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !q.question[0]);
}
/* A live done event after the row that emptied its message (its old transcript, the picker again) doesn't bring the
 * question back. */
static void late_done_event_keeps_the_question_empty() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("message.assistant", "pick", R"("display_text":"")");
    row("delta.message_done", "pick", R"("transcript":{"messages":[{"id":"assistant-msg-pick","role":"assistant",)"
        R"("content":[{"type":"text","text":"Draft question?"}]}]},)" CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !q.question[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A row not ready yet with an empty transcript string leaves a picker's question as it was. */
static void unready_row_with_empty_transcript_keeps_a_question() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("delta.message_done", "pick", CHOICES);
    row("message.assistant", "pick", R"("transcript":"","display_text_ready":false,)" CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Draft question?"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* An emptied message given text again after its caption was paced is paced again for that text. */
/* A row emptying the message a provider is speaking stops its fetch: what it buffered goes,
 * what played plays out, and a row restoring text later speaks afresh, never the old audio. */
static void retracted_reply_stops_the_provider() {
    static const uint8_t mp3[300] = {0xff, 0xfb};
    muse_tts_set_provider(&fake_tts);
    tts_reset(mp3, sizeof(mp3), MUSE_TTS_RUNNING, true);
    voice_reply({"Draft answer"});
    start_tts();
    assert(tts_starts == 1 && s_turn.spoken && !s_turn.silent && s_turn.tts_msg == 0);
    tts_pump();
    assert(s_turn.mp3_len == sizeof(mp3));
    s_turn.pcm_out += 480;   /* some of it already reached the speaker */
    row("message.assistant", "long", R"("display_text":"")");
    assert(tts_cancels == 1 && !s_turn.spoken && s_turn.tts_msg == -1);
    assert(!s_turn.mp3_len && s_turn.msgs[0].tts == TTS_FINISHED);
    assert(s_turn.msgs[0].pcm_end == s_turn.pcm_out);   /* what played plays out, no further */
    assert(s_turn.msgs[0].pcm_frames == 480);
    /* Restored with different text: spoken afresh, never the old audio. */
    tts_st = MUSE_TTS_RUNNING;
    row("message.assistant", "long", R"("display_text":"Final answer")");
    assert(s_turn.msgs[0].tts == TTS_QUEUED);
    s_turn.tts_msg = -1;
    start_tts();
    assert(tts_starts == 2 && !strcmp(tts_text, "Final answer") && s_turn.spoken);
    muse_tts_set_provider(nullptr);
    s_turn.texts = nullptr;
}
/* A typed turn's reply has no task draining its audio: the provider is never asked. */
static void typed_turn_is_never_spoken() {
    muse_tts_set_provider(&fake_tts);
    tts_reset(nullptr, 0, MUSE_TTS_RUNNING, true);
    s_turn.texts = s_texts;
    begin(true);
    event("delta.message_start", "typed", "note");
    event("delta.text_append", "typed", "", "A typed answer");
    event("delta.message_done", "typed");
    start_tts();
    assert(tts_starts == 0 && s_turn.tts_msg == -1 && !s_turn.spoken);
    muse_tts_set_provider(nullptr);
    s_turn.texts = nullptr;
}
static void message_given_text_again_is_paced_again() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    row("delta.message_done", "reply", "");
    s_turn.msgs[0].tts = TTS_FINISHED;
    row("message.assistant", "reply", R"("display_text":"")");
    row("message.assistant", "reply", R"("display_text":"Final answer")");
    assert(s_turn.msgs[0].len == 12 && s_turn.msgs[0].tts == TTS_QUEUED);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A turn that ends with Muse still working and a message emptied: that message wasn't played, so its row with text
 * later still plays. */
static void emptied_message_isnt_played() {
    pending_clear();
    begin();
    streamed("late", "Draft answer");
    row("message.assistant", "late", R"("display_text":"")");
    s_turn.agent_busy = true;
    pending_arm();
    s_turn.phase = P_IDLE;
    event("message.assistant", "late", "note", "Real answer");
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
}
/* A transcript longer than TEXT_MAX is read whole (its row's content is the same text). */
static void long_transcript_is_read_whole() {
    static char whole[TEXT_MAX + 500];
    memset(whole, 'a', sizeof(whole) - 1);
    whole[sizeof(whole) - 1] = '\0';
    cJSON *payload = cJSON_CreateObject(), *messages = cJSON_CreateArray(), *entry = cJSON_CreateObject();
    cJSON *blocks = cJSON_CreateArray(), *block = cJSON_CreateObject(), *transcript = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "content", whole);
    cJSON_AddStringToObject(block, "type", "text");
    cJSON_AddStringToObject(block, "text", whole);
    cJSON_AddItemToArray(blocks, block);
    cJSON_AddStringToObject(entry, "id", "assistant-msg-reply");
    cJSON_AddStringToObject(entry, "role", "assistant");
    cJSON_AddItemToObject(entry, "content", blocks);
    cJSON_AddItemToArray(messages, entry);
    cJSON_AddItemToObject(transcript, "messages", messages);
    cJSON_AddItemToObject(payload, "transcript", transcript);
    char *owned;
    const char *text = reply_text(payload, "reply", &owned);
    assert(text && strlen(text) == sizeof(whole) - 1);
    free(owned);
    cJSON_Delete(payload);
}
/* An emptied message given text again by a row whose text is only in its transcript: it finishes with that text, and
 * a picker on that row asks it. */
static void emptied_message_given_transcript_text_again() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("message.assistant", "pick", R"("display_text":"")");
    row("message.assistant", "pick", R"("transcript":{"messages":[{"id":"assistant-msg-pick","role":"assistant",)"
        R"("content":[{"type":"text","text":"Final question?"}]}]},)" CHOICES);
    muse_options_t q;
    assert(s_turn.msgs[0].len == 15 && muse_options_snapshot(&q) && !strcmp(q.question, "Final question?"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* After its turn ended, a live done event of an emptied message (its old transcript and picker) brings no question
 * back. */
static void idle_late_done_keeps_the_question_empty() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("delta.message_done", "pick", CHOICES);
    row("message.assistant", "pick", R"("display_text":"")");
    s_turn.phase = P_IDLE;   /* the turn ended */
    row("delta.message_done", "pick", R"("transcript":{"messages":[{"id":"assistant-msg-pick","role":"assistant",)"
        R"("content":[{"type":"text","text":"Draft question?"}]}]},)" CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !q.question[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A question the widget's title now gives, in the same words its message's text gave: emptying the message keeps it. */
static void question_in_the_same_words_from_a_title_stays() {
    muse_options_clear();
    begin();
    row("message.assistant", "pick", R"("display_text":"Pick one?",)" CHOICES);
    row("message.assistant", "pick", R"("display_text":"Pick one?",)"
        R"("widgets":[{"kind":"option","widget_id":"choices","title":"Pick one?","data":{"options":["Red","Green"]}}])");
    row("message.assistant", "pick", R"("display_text":"")");
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Pick one?"));
}
/* A transcript of four-byte characters longer than TEXT_MAX is read whole; one that fits stays, longer content or not. */
static void long_transcript_of_four_byte_characters_is_read_whole() {
    static char whole[TEXT_MAX + 400];
    size_t n = 0;
    while (n + 4 < sizeof(whole)) { memcpy(whole + n, "\xf0\x9f\x98\x80", 4); n += 4; }
    whole[n] = '\0';
    char fields[3 * TEXT_MAX];
    snprintf(fields, sizeof(fields), R"({"content":"%s","transcript":{"messages":[{"id":"assistant-msg-reply",)"
             R"("role":"assistant","content":[{"type":"text","text":"%s"}]}]}})", whole, whole);
    cJSON *payload = cJSON_Parse(fields);
    assert(payload);
    char *owned;
    const char *text = reply_text(payload, "reply", &owned);
    assert(text && strlen(text) == n);
    free(owned);
    cJSON_Delete(payload);
    static char fits[TEXT_MAX];
    memset(fits, 'a', TEXT_MAX - 1);
    fits[TEXT_MAX - 1] = '\0';
    snprintf(fields, sizeof(fields), R"({"content":"%s b","transcript":{"messages":[{"id":"assistant-msg-reply",)"
             R"("role":"assistant","content":[{"type":"text","text":"%s"}]}]}})", fits, fits);
    payload = cJSON_Parse(fields);
    assert(payload);
    text = reply_text(payload, "reply", &owned);
    assert(text && !strcmp(text, fits));
    free(owned);
    cJSON_Delete(payload);
}
/* An emptied message given text again while its old caption pacing still runs: a fresh pacing slot for that text. */
static void message_given_text_again_while_paced() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    row("delta.message_done", "reply", "");
    s_turn.msgs[0].tts = TTS_ACTIVE;
    s_turn.msgs[0].pcm_frames = 16000;
    s_turn.tts_msg = 0;
    s_turn.silent = true;
    row("message.assistant", "reply", R"("display_text":"")");
    s_turn.pcm_out += 800;
    row("message.assistant", "reply", R"("display_text":"Final answer")");
    assert(s_turn.msgs[0].pcm_start == s_turn.pcm_out && s_turn.msgs[0].pcm_frames == 12 * MIC_RATE / TEXT_CHARS_PER_S);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A message emptied in one turn: its late live done (its old transcript) in the next request's turn isn't that turn's
 * reply. */
static void late_done_of_an_emptied_message_isnt_the_next_reply() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("old", "Draft answer");
    row("message.assistant", "old", R"("display_text":"")");
    begin();
    event("delta.message_done", "old", "", "");
    row("delta.message_done", "old", R"("transcript":{"messages":[{"id":"assistant-msg-old","role":"assistant",)"
        R"("content":[{"type":"text","text":"Draft answer"}]}]})");
    assert(!s_turn.nmsgs);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* The only reply shown, emptied: the voice task's caption lookup says to show nothing (should the empty reply event be
 * lost on a full queue). */
static void caption_lookup_shows_nothing_once_taken_back() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    char page[64] = "stale";
    assert(muse_chat_turn_caption(0, page, sizeof(page)) && page[0]);
    row("message.assistant", "reply", R"("display_text":"")");
    assert(muse_chat_turn_caption(0, page, sizeof(page)) && !page[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A message given text again by its row, then a stale live done of it (an empty transcript): the row's text stays. */
static void stale_live_done_keeps_a_restored_message() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("reply", "Draft answer");
    row("message.assistant", "reply", R"("display_text":"")");
    row("message.assistant", "reply", R"("display_text":"Final answer")");
    row("delta.message_done", "reply", R"("transcript":"")");
    assert(s_turn.msgs[0].len == 12 && !strcmp(s_turn.texts, "Final answer"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A message given text again by its row (asking its picker's question), then a stale live done of it with an empty
 * transcript: the question stays. */
static void stale_live_done_keeps_a_restored_question() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("message.assistant", "pick", R"("display_text":"")");
    row("message.assistant", "pick", R"("display_text":"Final question?",)" CHOICES);
    row("delta.message_done", "pick", R"("transcript":"")");
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Final question?"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A transcript entry for the message that this can't read (its content isn't a list) doesn't empty it. */
static void unreadable_transcript_entry_keeps_the_reply() {
    begin();
    streamed("reply", "Draft answer");
    row("delta.message_done", "reply", R"("transcript":{"messages":[{"id":"assistant-msg-reply","role":"assistant",)"
        R"("content":"Draft answer"}]})");
    assert(s_turn.msgs[0].done && s_turn.msgs[0].len == 12 && s_turn.msgs[0].tts == TTS_QUEUED);
}
/* A transcript row longer than a message holds is read whole (the message keeps what it holds), never replaced by the
 * payload's content, which can carry what the row keeps out (commentary). */
static void a_long_transcript_row_is_read_not_replaced_by_content() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    size_t n = TEXT_MAX + 64;
    char *text = static_cast<char *>(malloc(n + 1));
    memset(text, 'A', n);
    text[n] = '\0';
    size_t cap = 2 * n + 512;
    char *json = static_cast<char *>(malloc(cap));
    snprintf(json, cap, R"({"type":"event","event":"delta.message_done","payload":{"message_id":"reply",)"
             R"("reply_to_message_id":"note","transcript":{"messages":[{"id":"assistant-msg-reply","role":"assistant",)"
             R"("content":[{"type":"text","text":"%s"}]}]},"content":"A hidden aside. %s"}})", text, text);
    cJSON *line = cJSON_Parse(json);
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    const char *kept = s_turn.texts;
    assert(s_turn.nmsgs == 1 && s_turn.msgs[0].done && s_turn.msgs[0].len);
    assert(!strncmp(kept, "AAAA", 4) && !strstr(kept, "hidden"));
    free(json);
    free(text);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* One case of protocols/test-vectors/reply-text-v1.json, its events one a line on stdin, in a spoken turn: prints
 * each message's text and whether it's done. */
static void reply_text_vector() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    static char line[16384];
    while (fgets(line, sizeof(line), stdin)) {
        cJSON *event = cJSON_Parse(line);
        assert(event);
        on_event(event);
        cJSON_Delete(event);
    }
    cJSON *replies = cJSON_CreateArray();
    for (int i = 0; i < s_turn.nmsgs; i++) {
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddStringToObject(reply, "text", s_turn.texts + i * TEXT_MAX);
        cJSON_AddBoolToObject(reply, "done", s_turn.msgs[i].done);
        cJSON_AddItemToArray(replies, reply);
    }
    char *json = cJSON_PrintUnformatted(replies);
    printf("REPLIES %s\n", json);
    cJSON_free(json);
    cJSON_Delete(replies);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A row naming the picker's message by its canonical id ("assistant-msg-<id>") empties it: the question from its text
 * goes. */
static void canonical_row_clears_a_picker_question() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Draft question?");
    row("delta.message_done", "pick", CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Draft question?"));
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"id":"assistant-msg-pick",)"
                              R"("reply_to_message_id":"note","display_text":""}})");
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    assert(muse_options_snapshot(&q) && !q.question[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A picker's answer chosen, then its message's row naming it by the canonical id with the same widget: one message,
 * one question, and the answer stays. */
static void canonical_row_keeps_a_pickers_answer() {
    muse_options_clear();
    begin();
    streamed("pick", "Pick one?");
    row("delta.message_done", "pick", CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && muse_options_request(q.generation, 1));
    uint32_t generation = q.generation;
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"id":"assistant-msg-pick",)"
                              R"("reply_to_message_id":"note","display_text":"Pick one?",)" CHOICES "}}");
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    assert(muse_options_snapshot(&q) && q.generation == generation && q.status == MUSE_OPTIONS_QUEUED && q.selected == 1);
}
/* A live done repeating the picker's widget after its message is done (an empty transcript string) leaves the
 * question shown. */
static void stale_done_repeating_the_widget_keeps_the_question() {
    muse_options_clear();
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("pick", "Pick one?");
    row("message.assistant", "pick", R"("display_text":"Pick one?",)" CHOICES);
    row("delta.message_done", "pick", R"("transcript":"",)" CHOICES);
    muse_options_t q;
    assert(muse_options_snapshot(&q) && !strcmp(q.question, "Pick one?"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A row named by the canonical prefix alone names no message: its widget gives no picker. */
static void prefix_alone_gives_no_picker() {
    muse_options_clear();
    begin();
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"message_id":"assistant-msg-",)"
                              R"("reply_to_message_id":"note","display_text":"Pick one?",)" CHOICES "}}");
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    muse_options_t q;
    assert(!muse_options_snapshot(&q));
}
/* A busy turn that ended after a textless done: that message's row with text, named by the canonical id, is held to
 * play (nothing of it played). */
static void late_row_for_a_textless_done_is_held() {
    pending_clear();
    begin();
    status("working");
    event("delta.message_start", "r1", "note");
    event("delta.message_done", "r1");
    clock_us += BUSY_HOLD_US + SETTLE_US + 1;
    check_turn();
    assert(s_turn.phase == P_IDLE && s_pending.active);
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"id":"assistant-msg-r1",)"
                              R"("reply_to_message_id":"note","display_text":"Four."}})");
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
}
/* A textless done, the next message shown, then the first's row with text: while the first plays after it, the
 * caption follows the first. */
static void message_given_text_after_another_is_the_caption() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    event("delta.message_start", "a", "note");
    event("delta.message_done", "a");
    streamed("b", "Second answer");
    row("delta.message_done", "b", "");
    s_turn.tts_msg = -1;
    start_tts();
    assert(s_turn.tts_msg == 1);
    s_turn.msgs[1].tts = TTS_FINISHED;
    s_turn.tts_msg = -1;
    s_turn.pcm_out = 48000;
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"id":"assistant-msg-a",)"
                              R"("reply_to_message_id":"note","display_text":"First answer"}})");
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    start_tts();
    assert(s_turn.tts_msg == 0);
    char page[64] = "";
    assert(muse_chat_turn_caption(48000 + 100, page, sizeof(page)) && !strncmp(page, "First", 5));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A message whose piece names only itself (skipped: the turn hasn't taken it), then its canonical row answering
 * another request: it isn't this turn's, so nothing of it is kept or spoken. */
static void self_named_piece_then_another_requests_row_keeps_nothing() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    event("delta.text_append", "r0", "r0", "Old");
    cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"id":"assistant-msg-r0",)"
                              R"("reply_to_message_id":"elsewhere","display_text":"Old"}})");
    assert(line);
    on_event(line);
    cJSON_Delete(line);
    event("delta.message_done", "r0");
    for (int i = 0; i < s_turn.nmsgs; i++) {
        assert(!s_turn.msgs[i].len && s_turn.msgs[i].tts == TTS_NONE && !s_turn.texts[i * TEXT_MAX]);
    }
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A piece arriving after its message's row finished it adds nothing. */
static void piece_after_the_row_adds_nothing() {
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    event("message.assistant", "r1", "note", "Four.");
    event("delta.text_append", "r1", "", "Four.");
    assert(s_turn.msgs[0].len == 5 && !strcmp(s_turn.texts, "Four."));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A held reply's row not ready yet (an empty display_text, display_text_ready false) says nothing: it still plays. */
static void unready_row_keeps_a_held_reply() {
    detach();
    event("message.assistant", "late", "note", "Held answer");
    row("message.assistant", "late", R"("display_text":"","display_text_ready":false)");
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
}
/* A reply to a message of the request that came emptied (a hidden aside, say) is still the request's. */
static void reply_to_an_emptied_message_is_held() {
    detach();
    event("message.assistant", "aside", "note", "");
    event("message.assistant", "child", "aside", "Real answer");
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
}
/* The last held reply emptied after the voice task was woken for it: the wake plays nothing, and a real answer after
 * is still waited for. */
static void wake_for_an_emptied_reply_keeps_waiting() {
    detach();
    event("message.assistant", "late", "note", "Held answer");
    event("message.assistant", "late", "note", "");
    incoming_play(s_turn.gen + 1);
    assert(s_pending.active && s_turn.phase == P_IDLE);
    event("message.assistant", "after", "note", "Real answer");
    assert(s_incoming && cJSON_GetArraySize(s_pending.replies) == 1);
}
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
/* An emptied reply never becomes the one read back: the last answer stays. */
static void emptied_reply_is_not_reviewed() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    reply("first", "Earlier answer");
    begin();
    streamed("draft", "Draft answer");
    row("message.assistant", "draft", R"("display_text":"")");
    assert(!strcmp(reviewed(), "Earlier answer"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...also when the reply after it ends with the same text: that one stays whole. */
static void later_emptied_reply_leaves_the_next_reviewed() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    streamed("a", "yes");
    row("delta.message_done", "a", "");
    streamed("b", "say yes");
    row("delta.message_done", "b", "");
    assert(!strcmp(reviewed(), "yes\n\nsay yes"));
    row("message.assistant", "a", R"("display_text":"")");
    assert(!strcmp(reviewed(), "say yes"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...also in a typed turn whose replies came whole: the other reply stays. */
static void later_emptied_whole_reply_leaves_the_other_reviewed() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin(true);
    row("message.assistant", "a", R"("display_text":"First answer")");
    row("message.assistant", "b", R"("display_text":"Second answer")");
    assert(!strcmp(reviewed(), "First answer\n\nSecond answer"));
    row("message.assistant", "b", R"("display_text":"")");
    assert(!strcmp(reviewed(), "First answer"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...and after its turn ended: the copy kept for review loses it. */
static void emptied_after_the_turn_is_unreviewed() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    reply("a", "Draft answer");
    assert(!strcmp(reviewed(), "Draft answer"));
    s_turn.phase = P_IDLE;   /* the turn ended */
    row("message.assistant", "a", R"("display_text":"")");
    assert(!reviewed()[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...also after the next turn started (before it stored a reply of its own). */
static void emptied_during_the_next_turn_is_unreviewed() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    reply("a", "Draft answer");
    assert(!strcmp(reviewed(), "Draft answer"));
    begin();
    event("message.assistant", "a", "earlier", "");
    assert(!reviewed()[0]);
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* A reply the next turn's replaced in the review copy, emptied after: a copy shown from before is told to reload. */
static void replaced_reply_emptied_reloads_a_copy() {
    assert(muse_review_init() == 0);
    muse_review_store_reply(muse_review_turn(), "a", "Draft answer", false);
    muse_review_store_reply(muse_review_turn(), "b", "Next answer", false);
    muse_review_snapshot_t before, after;
    muse_review_snapshot(nullptr, 0, &before);
    muse_review_drop("a");
    muse_review_snapshot(nullptr, 0, &after);
    assert(after.withdrawn != before.withdrawn && !strcmp(reviewed(), "Next answer"));
}
/* A reply shown from a copy, two newer turns stored since, emptied after: the copy is told to reload. */
static void shown_reply_emptied_after_two_newer_turns_reloads_a_copy() {
    assert(muse_review_init() == 0);
    char shown[64];
    muse_review_snapshot_t before, after;
    muse_review_store_reply(muse_review_turn(), "a", "Draft answer", false);
    muse_review_snapshot(shown, sizeof(shown), &before);
    muse_review_store_reply(muse_review_turn(), "b", "Next answer", false);
    muse_review_store_reply(muse_review_turn(), "c", "Third answer", false);
    muse_review_drop("a");
    muse_review_snapshot(nullptr, 0, &after);
    assert(!strcmp(shown, "Draft answer") && after.withdrawn != before.withdrawn);
}
/* A typed turn's final with text, then its row with the same text: the reply is kept for review once. */
static void typed_final_and_its_row_are_reviewed_once() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin(true);
    row("delta.message_done", "a", R"("display_text":"Four.")");
    row("message.assistant", "a", R"("display_text":"Four.")");
    assert(!strcmp(reviewed(), "Four."));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
/* ...also when a reply came after it while the copy was full (that one was never kept). */
static void dropped_cut_short_reply_leaves_room_after_a_lost_one() {
    assert(muse_review_init() == 0);
    static char whole[MUSE_REVIEW_CAP + 10];
    memset(whole, 'a', sizeof(whole) - 1);
    whole[sizeof(whole) - 1] = '\0';
    uint32_t turn = muse_review_turn();
    muse_review_store_reply(turn, "a", whole, false);
    muse_review_store_reply(turn, "b", "Second answer", false);
    muse_review_drop("a");
    muse_review_store_reply(turn, "c", "Third answer", false);
    assert(!strcmp(reviewed(), "Third answer"));
}
/* A reply cut short in the review copy, taken back: a reply stored after it is kept whole. */
static void dropped_cut_short_reply_leaves_room() {
    assert(muse_review_init() == 0);
    static char whole[MUSE_REVIEW_CAP + 10];
    memset(whole, 'a', sizeof(whole) - 1);
    whole[sizeof(whole) - 1] = '\0';
    uint32_t turn = muse_review_turn();
    muse_review_store_reply(turn, "a", whole, false);
    muse_review_drop("a");
    muse_review_store_reply(turn, "b", "Short answer", false);
    assert(!strcmp(reviewed(), "Short answer"));
}
/* ...nor when a later row empties it after it was stored. */
static void later_emptied_reply_is_unstored() {
    assert(muse_review_init() == 0);
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    begin();
    reply("first", "Earlier part");
    streamed("draft", "Draft answer");
    row("delta.message_done", "draft", "");
    assert(!strcmp(reviewed(), "Earlier part\n\nDraft answer"));
    row("message.assistant", "draft", R"("display_text":"")");
    assert(!strcmp(reviewed(), "Earlier part"));
    free(s_turn.texts);
    s_turn.texts = nullptr;
}
#endif
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 49: emptied_display_text_drops_the_streamed_reply(); break;
    case 50: final_without_display_text_falls_through(); break;
    case 51: emptied_transcript_drops_the_streamed_reply(); break;
    case 52: typed_emptied_reply_tells_the_reader(); break;
    case 53: emptied_row_drops_a_held_reply(); break;
    case 137: {   /* no memory to hold a late reply: no empty array left for the voice task to wake for */
        detach(); psram_fails = true;
        event("message.assistant", "late", "note", "Held answer");
        psram_fails = false;
        assert(!s_pending.replies && !s_incoming && s_pending.active);
        break; }
    case 55: emptied_row_drops_a_held_reply_during_a_turn(); break;
    case 56: later_emptied_row_drops_a_done_reply(); break;
    case 57: later_emptied_row_tells_the_reader(); break;
    case 58: emptied_row_picker_question(); break;
    case 60: later_emptied_row_clears_a_paced_reply(); break;
    case 62: later_emptied_whole_reply_tells_the_reader(); break;
    case 63: unready_row_keeps_a_held_reply(); break;
    case 64: reply_to_an_emptied_message_is_held(); break;
    case 65: wake_for_an_emptied_reply_keeps_waiting(); break;
    case 66: unreadable_transcript_entry_keeps_the_reply(); break;
    case 67: emptied_row_clears_a_picker_question(); break;
    case 68: picker_question_leaves_commentary_out(); break;
    case 69: emptied_message_given_text_again(); break;
    case 70: late_done_event_keeps_an_emptied_message_empty(); break;
    case 73: emptied_row_without_widgets_clears_its_question(); break;
    case 74: emptied_row_keeps_a_widget_title(); break;
    case 75: emptied_transcript_picker_question(); break;
    case 76: unready_row_keeps_a_question(); break;
    case 79: message_given_text_again_is_paced_again(); break;
    case 80: emptied_message_isnt_played(); break;
    case 81: emptied_entry_picker_question(); break;
    case 82: late_done_event_keeps_the_question_empty(); break;
    case 83: unready_row_with_empty_transcript_keeps_a_question(); break;
    case 84: long_transcript_is_read_whole(); break;
    case 85: emptied_message_given_transcript_text_again(); break;
    case 86: idle_late_done_keeps_the_question_empty(); break;
    case 87: question_in_the_same_words_from_a_title_stays(); break;
    case 89: long_transcript_of_four_byte_characters_is_read_whole(); break;
    case 90: message_given_text_again_while_paced(); break;
    case 91: late_done_of_an_emptied_message_isnt_the_next_reply(); break;
    case 92: caption_lookup_shows_nothing_once_taken_back(); break;
    case 93: stale_live_done_keeps_a_restored_message(); break;
    case 94: stale_live_done_keeps_a_restored_question(); break;
    case 96: reply_text_vector(); break;
    case 136: a_long_transcript_row_is_read_not_replaced_by_content(); break;
    case 97: canonical_row_clears_a_picker_question(); break;
    case 99: canonical_row_keeps_a_pickers_answer(); break;
    case 100: stale_done_repeating_the_widget_keeps_the_question(); break;
    case 101: prefix_alone_gives_no_picker(); break;
    case 102: late_row_for_a_textless_done_is_held(); break;
    case 104: message_given_text_after_another_is_the_caption(); break;
    case 105: self_named_piece_then_another_requests_row_keeps_nothing(); break;
    case 106: piece_after_the_row_adds_nothing(); break;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
    case 54: emptied_reply_is_not_reviewed(); break;
    case 59: later_emptied_reply_is_unstored(); break;
    case 61: later_emptied_reply_leaves_the_next_reviewed(); break;
    case 71: later_emptied_whole_reply_leaves_the_other_reviewed(); break;
    case 72: emptied_after_the_turn_is_unreviewed(); break;
    case 77: dropped_cut_short_reply_leaves_room(); break;
    case 78: emptied_during_the_next_turn_is_unreviewed(); break;
    case 88: replaced_reply_emptied_reloads_a_copy(); break;
    case 95: dropped_cut_short_reply_leaves_room_after_a_lost_one(); break;
    case 98: shown_reply_emptied_after_two_newer_turns_reloads_a_copy(); break;
    case 103: typed_final_and_its_row_are_reviewed_once(); break;
#endif
    case 43: presence_follows_the_main_chat(); break;
    case 36: canonical_late_progress_and_completion(); break;
    case 37: canonical_reply_during_notice(); break;
    case 38: canonical_reply_is_bounded_at_a_whole_character(); break;
    case 39: canonical_reply_reads_one_message_without_commentary(); break;
    case 40: canonical_reply_never_reads_another_message(); break;
    case 0: rejected_deltas(); break;
    case 1: valid_parents(); break;
    case 2: bounded_rejections(); break;
    case 3: cut_inside_a_character(); break;
    case 4: character_split_across_pieces(); break;
    case 5: paced_to_the_kept_text(); break;
    case 200: spoken_by_the_provider(); break;
    case 201: provider_declines_or_fails(); break;
    case 202: provider_must_be_whole(); break;
    case 203: retracted_reply_stops_the_provider(); break;
    case 204: typed_turn_is_never_spoken(); break;
    case 6: capped_voice(false); break;
    case 7: capped_voice(true); break;
    case 8: completed_voice(); break;
    case 9: capped_typed(); break;
    case 10: completed_voice_at_cap(false, 1000000); break;
    case 11: completed_voice_at_cap(true, 1000000); break;
    case 12: completed_voice_at_cap(true, 4000000); break;
    case 13: capped_voice_with_pending_playback(TTS_QUEUED); break;
    case 14: capped_voice_with_pending_playback(TTS_ACTIVE); break;
    case 15: typed_reply_at_cap(true, false); break;
    case 16: typed_reply_at_cap(true, true); break;
    case 17: typed_reply_at_cap(false, false); break;
    case 21: chat_request(true); break;
    case 22: chat_request(false); break;
    case 44: no_turn_without_a_node(true); break;
    case 45: no_turn_without_a_node(false); break;
    case 48: {
        /* A picker answer whose node can't be added to its body (out of memory): never posted without it, and
         * ready to give again. */
        muse_options_clear();
        s_turn.phase = P_IDLE;
        cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"message_id":"question","widgets":[{"kind":"option","widget_id":"choices","data":{"options":["Red","Green"]}}]}})");
        on_event(line); cJSON_Delete(line);
        muse_options_t q;
        static muse_options_t sending;
        assert(muse_options_snapshot(&q) && muse_options_request(q.generation, 1) && muse_options_take(&sending));
        cJSON *body = muse_options_chat_body(&sending, "interaction");
        assert(body);
        chat_body[0] = '\0';
        assert(turn_start(s_turn.gen + 1, false));
        s_option_send = &sending;
        s_option_sending = true;
        static cJSON_Hooks failing = { fail_one_malloc, free };
        cJSON_InitHooks(&failing);   /* the node's insertion is the next allocation */
        send_chat(sending.labels[sending.selected], "text", false, body);
        cJSON_InitHooks(nullptr);
        assert(!chat_body[0] && !s_option_sending && fail_events > 0);
        assert(muse_options_snapshot(&q) && q.status == MUSE_OPTIONS_READY && muse_options_request(q.generation, 0));
        break;
    }
    case 47: {
        /* A voice note with no node: nothing goes out and nothing is torn down (the question waiting for an
         * answer stays answerable), the turn fails. Then, with one, the note opens. */
        muse_options_clear();
        s_turn.phase = P_IDLE;
        cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"message_id":"question","widgets":[{"kind":"option","widget_id":"choices","data":{"options":["Red","Green"]}}]}})");
        on_event(line); cJSON_Delete(line);
        chat_node = "";
        int failed = fail_events;
        turn_begin(s_turn.gen + 1);
        assert(note_opens == 0 && disconnects == 0 && fail_events == failed + 1 && s_turn.phase != P_LISTEN);
        muse_options_t q;
        assert(muse_options_snapshot(&q) && q.status == MUSE_OPTIONS_READY && muse_options_request(q.generation, 0));
        chat_node = "gadget-0a1b2c";
        turn_begin(s_turn.gen + 1);
        assert(note_opens == 1 && disconnects == 0 && s_turn.phase == P_LISTEN);
        break;
    }
    case 46: {
        /* A picker answer with no node: never sent, so it can be given again (never "check the Muse app"). */
        muse_options_clear();
        s_turn.phase = P_IDLE;
        cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"message_id":"question","widgets":[{"kind":"option","widget_id":"choices","data":{"options":["Red","Green"]}}]}})");
        on_event(line); cJSON_Delete(line);
        muse_options_t q;
        static muse_options_t sending;
        assert(muse_options_snapshot(&q) && muse_options_request(q.generation, 1) && muse_options_take(&sending));
        chat_node = "";
        chat_body[0] = '\0';
        assert(turn_start(s_turn.gen + 1, false));
        s_option_send = &sending;
        s_option_sending = true;
        send_chat(sending.labels[sending.selected], "text", false, muse_options_chat_body(&sending, "interaction"));
        assert(!chat_body[0] && !s_option_sending);
        assert(muse_options_snapshot(&q) && q.status == MUSE_OPTIONS_READY && muse_options_request(q.generation, 0));
        break;
    }
    case 23: detaches_only_while_muse_works(); break;
    case 24: late_reply_matched_by_its_request(); break;
    case 25: pending_is_forgotten(); break;
    case 26: played_messages_are_not_replayed(); break;
    case 27: held_rows_outlive_a_newer_request(); break;
    case 28: others_status_and_late_play(); break;
    case 29: chained_and_mid_stream_replies(); break;
    case 30: late_rows_by_their_own_order_and_content(); break;
    case 127: user_row_leaves_the_reply_deltas(); break;
    case 128: late_row_after_a_newer_user_row(); break;
    case 129: another_clients_reply_while_waiting(); break;
    case 130: own_user_row_before_the_ack(); break;
    case 131: replayed_own_row_after_another_clients(); break;
    case 132: another_clients_start_before_the_ack(); break;
    case 133: a_declined_reply_named_ours_later(); break;
    case 134: every_foreign_start_before_the_ack(); break;
    case 135: self_named_pieces_after_another_clients_row(); break;
    case 107: a_start_named_ours_before_the_ack(); break;
    case 108: a_start_dropped_at_the_ack_named_ours_after_it(); break;
    case 109: a_declined_reply_stays_declined_after_our_row(); break;
    case 110: another_clients_text_before_the_ack(); break;
    case 114: a_finished_row_before_the_ack_after_held_text(); break;
    case 115: a_held_reply_judged_by_the_row_it_followed(); break;
    case 116: a_textless_finished_row_before_the_ack_after_held_text(); break;
    case 117: more_pieces_before_the_ack_than_held(); break;
    case 118: a_reply_bound_before_a_user_row_goes_on(); break;
    case 119: another_clients_textless_finished_row_before_the_ack(); break;
    case 120: a_held_reply_emptied_before_the_ack(); break;
    case 121: a_provisional_reply_named_anothers_later(); break;
    case 122: a_provisional_reply_paced_then_named_anothers(); break;
    case 123: a_typed_reply_after_a_rejected_one_keeps_its_own_index(); break;
    case 124: a_foreign_textless_row_before_the_ack_keeps_its_index(); break;
    case 125: a_reply_to_a_rejected_reply_isnt_ours(); break;
    case 126: a_rejected_reply_isnt_a_late_replys_request(); break;
    case 111: another_clients_named_reply_before_the_ack(); break;
    case 112: another_clients_row_while_recording(); break;
    case 113: another_clients_unfinished_row_before_the_ack(); break;
    case 31: {
        muse_options_clear();
        s_turn.phase = P_IDLE;
        cJSON *line = cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"message_id":"question","widgets":[{"kind":"option","widget_id":"choices","data":{"options":["Red","Green"]}}]}})");
        on_event(line); cJSON_Delete(line);
        muse_options_t q;
        assert(muse_options_snapshot(&q) && q.count == 2 && q.status == MUSE_OPTIONS_READY);
        assert(muse_options_request(q.generation,1));
        line = cJSON_Parse(R"({"type":"event","event":"widget.state_updated","payload":{"host_message_id":"question","widget_id":"choices","state":{"version":1,"data":{"selectedText":"Green"}}}})");
        on_event(line); cJSON_Delete(line);
        assert(muse_options_snapshot(&q) && q.selected == 1 && q.saved);
        break;
    }
    case 32: {
        s_turn.texts=static_cast<char *>(calloc(MAX_MSGS,TEXT_MAX));
        assert(s_turn.texts);
        for (bool typed : {false, true}) {
            muse_options_clear(); begin(typed);
            event("delta.message_start","lunch","note");
            event("delta.text_append","lunch","","What do you want for lunch?");
            event("delta.text_append","lunch","","\n\n[[hatch_widget:meal]]");
            if (!typed) {
                assert(strstr(last_caption, "What do you want for lunch?"));
                assert(!strstr(last_caption, "hatch_widget"));
            }
            cJSON *line=cJSON_Parse(R"({"type":"event","event":"delta.message_done","payload":{"message_id":"lunch","widgets":[{"kind":"option","widget_id":"meal","data":{"options":["Pasta","Salad"]}}]}})");
            on_event(line); cJSON_Delete(line);
            muse_options_t q;
            assert(muse_options_snapshot(&q) && !strcmp(q.question,"What do you want for lunch?"));
            /* Another message must not borrow the lunch question's streamed text. */
            line=cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"message_id":"other-question","widgets":[{"kind":"option","widget_id":"other-choices","data":{"options":["Yes","No"]}}]}})");
            on_event(line); cJSON_Delete(line);
            assert(muse_options_snapshot(&q) && !q.question[0]);
        }
        free(s_turn.texts); s_turn.texts=nullptr;
        break;
    }
    case 33: {
        muse_options_clear(); s_turn.phase=P_IDLE;
        cJSON *line=cJSON_Parse(R"({"type":"event","event":"message.assistant","payload":{"message_id":"lunch","transcript":{"messages":[{"role":"assistant","content":[{"type":"text","text":"What do you want for lunch?\n[[hatch_widget:meal]]"}]}]},"widgets":[{"kind":"option","widget_id":"meal","data":{"options":["Pasta","Salad"]}}]}})");
        on_event(line); cJSON_Delete(line);
        muse_options_t q;
        assert(muse_options_snapshot(&q) && !strcmp(q.question,"What do you want for lunch?"));
        break;
    }
    case 42: {
        s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
        begin(false);
        event("delta.message_start", "lunch", "note");
        event("delta.text_append", "lunch", "", "Lunch?");
        for (const char *p = "[[hatch_widget:very_long_lunch_selection_identifier_1234567890]]"; *p; p++) {
            char one[] = {*p, 0};
            event("delta.text_append", "lunch", "", one);
            assert(!strcmp(s_turn.texts, "Lunch?") && !strcmp(s_turn.msgs[0].tail, "Lunch?"));
        }
        event("delta.text_append", "lunch", "", " Pasta selected.");
        assert(!strcmp(s_turn.texts, "Lunch? Pasta selected."));
        begin(false);
        event("delta.message_start", "next", "note");
        event("delta.text_append", "next", "", "[");
        assert(!captions);
        event("delta.text_append", "next", "", "[hatch_widget:other]]Done");
        assert(captions == 1 && !strcmp(last_caption, "Done"));
        begin(true);
        event("delta.message_start", "typed", "note");
        event("delta.text_append", "typed", "", "[[hatch_widget:x]]OK");
        event("delta.message_done", "typed");
        assert(!strcmp(console_fields, R"("msg":0,"bytes":20)"));
        free(s_turn.texts);
        break;
    }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
    case 41: {
        assert(muse_review_init() == 0);
        s_turn.texts=static_cast<char *>(calloc(MAX_MSGS,TEXT_MAX));
        assert(s_turn.texts);
        begin(false);
        event("delta.message_start", "lunch", "note");
        event("delta.text_append", "lunch", "", "What do you want for lunch?\n\n[[hatch_widget:meal]]");
        event("message.assistant", "lunch", "note", "What do you want for lunch?\n\n[[hatch_widget:meal]]");
        assert(!strstr(reviewed(), "hatch_widget"));
        assert(strstr(reviewed(), "What do you want for lunch?"));
        free(s_turn.texts); s_turn.texts=nullptr;
        break;
    }
    case 18: typed_turns_replace_the_review(); break;
    case 19: review_keeps_the_whole_reply(); break;
    case 20: review_keeps_caption_pace(); break;
    case 35: detach_notice_keeps_the_review(); break;
#endif
    default: return 2;
    }
}
'''
        (out / 'session.cpp').write_text(code)
        flags = ['-Wall', '-Wextra', '-Werror', '-I', str(JSON),
                 '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                 '-I', str(ROOT / 'components/minimp3/include')]
        commands = [
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', *flags, '-pthread',
             '-I', str(ROOT / 'simulator/compat'), '-c', str(ROOT / 'components/muse/muse_options.c'), '-o', str(out / 'options.o')],
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', *flags,
             '-c', str(ROOT / 'components/muse/muse_options_json.c'), '-o', str(out / 'options-json.o')],
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', *flags,
             '-c', *cjson_source(JSON), '-o', str(out / 'cjson.o')],
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', *flags,
             str(out / 'session.cpp'), str(out / 'options.o'), str(out / 'options-json.o'), str(out / 'cjson.o'), '-o', str(out / 'session')],
            # The same handlers under the host sanitizers, for cases whose failure is a read of freed memory.
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', *flags, *sanitizer_flags('-fno-sanitize-recover=undefined'),
             str(out / 'session.cpp'), str(out / 'options.o'), str(out / 'options-json.o'), str(out / 'cjson.o'), '-o', str(out / 'session-asan')],
        ]
        # The Watcher keeps whole replies for review: the same handlers, with the
        # real review store and fake FreeRTOS/heap headers.
        stubs = out / 'watcher'
        (stubs / 'freertos').mkdir(parents=True)
        (stubs / 'esp_err.h').write_text('typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_NO_MEM 1\n')
        (stubs / 'esp_heap_caps.h').write_text(
            '#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n'
            '#define heap_caps_malloc(n, caps) malloc(n)\n')
        (stubs / 'freertos/FreeRTOS.h').write_text('#define portMAX_DELAY 0\n')
        (stubs / 'freertos/semphr.h').write_text(
            'typedef int SemaphoreHandle_t;\n#define xSemaphoreCreateMutex() 1\n'
            '#define xSemaphoreTake(lock, wait) ((void)0)\n#define xSemaphoreGive(lock) ((void)0)\n')
        watcher = ['-DCONFIG_MUSE_BOARD_SENSECAP_WATCHER=1', '-I', str(stubs), '-include', str(ROOT / 'tests/host_compat.h')]
        commands += [
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', *flags, *watcher,
             '-c', str(ROOT / 'components/muse/muse_review.c'), '-o', str(out / 'review.o')],
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', *flags, *watcher,
             str(out / 'session.cpp'), str(out / 'options.o'), str(out / 'options-json.o'), str(out / 'cjson.o'), str(out / 'review.o'), '-o', str(out / 'session-watcher')],
        ]
        latest = [flag.replace('CONFIG_MUSE_BOARD_SENSECAP_WATCHER', 'CONFIG_MUSE_LATEST_REPLY') for flag in watcher]
        commands += [
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', *flags, *latest,
             str(out / 'session.cpp'), str(out / 'options.o'), str(out / 'options-json.o'),
             str(out / 'cjson.o'), str(out / 'review.o'), '-o', str(out / 'session-latest')],
        ]
        for command in commands:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'session'
        cls.watcher_binary = out / 'session-watcher'
        cls.asan_binary = out / 'session-asan'

    def run_case(self, case, watcher=False, asan=False):
        binary = self.watcher_binary if watcher else self.asan_binary if asan else self.binary
        result = subprocess.run([str(binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_widget_split_at_every_byte(self):
        self.run_case(42)

    def test_idle_widget_and_phone_selection_use_the_real_adapter(self):
        self.run_case(31)

    def test_widget_done_uses_only_its_own_streamed_question(self):
        self.run_case(32)

    def test_idle_canonical_transcript_supplies_the_picker_question(self):
        self.run_case(33)

    def test_rejected_deltas_do_not_emit_or_complete_voice_or_typed_replies(self):
        self.run_case(0)

    def test_ack_parent_reply_chain_and_parentless_messages_still_work(self):
        self.run_case(1)

    def test_rejection_capacity_preserves_correlation(self):
        self.run_case(2)

    def test_long_reply_cut_inside_a_character_keeps_whole_characters(self):
        self.run_case(3)

    def test_long_reply_character_split_across_pieces_is_left_out(self):
        self.run_case(4)

    def test_long_reply_is_paced_to_the_text_kept(self):
        self.run_case(5)

    def test_tts_provider_speaks_the_reply(self):
        self.run_case(200)

    def test_tts_provider_declining_or_failing_falls_back_to_silence(self):
        self.run_case(201)

    def test_incomplete_or_missing_tts_provider_keeps_replies_text(self):
        self.run_case(202)

    def test_a_retracted_reply_stops_the_providers_audio_and_restores_speak_afresh(self):
        self.run_case(203)

    def test_a_typed_turns_reply_is_never_spoken(self):
        self.run_case(204)

    def test_busy_voice_without_messages_fails_at_cap(self):
        self.run_case(6)

    def test_partial_voice_reply_is_incomplete_at_cap(self):
        self.run_case(7)

    def test_completed_voice_reply_has_empty_done_text(self):
        self.run_case(8)

    def test_typed_cap_keeps_complete_false(self):
        self.run_case(9)

    def test_completed_voice_at_cap_is_complete_only_when_the_agent_is_idle(self):
        for name, case in [('idle settle', 10), ('busy settle', 11), ('busy hold', 12)]:
            with self.subTest(window=name):
                self.run_case(case)

    def test_capped_voice_with_queued_or_active_playback_is_incomplete(self):
        for name, case in [('queued', 13), ('active', 14)]:
            with self.subTest(playback=name):
                self.run_case(case)

    def test_typed_reply_at_cap_is_complete_only_when_finished_and_idle(self):
        for name, case in [('finished idle', 15), ('finished busy', 16), ('streaming', 17)]:
            with self.subTest(reply=name):
                self.run_case(case)

    def test_watcher_rejected_deltas_and_parents_are_unchanged(self):
        for case in (0, 1, 2):
            with self.subTest(case=case):
                self.run_case(case, watcher=True)

    def test_watcher_review_replaces_each_typed_or_spoken_turn(self):
        self.run_case(18, watcher=True)

    def test_watcher_review_keeps_full_final_and_long_streamed_reply(self):
        self.run_case(19, watcher=True)

    def test_watcher_review_keeps_the_caption_pace_inside_the_turn_cap(self):
        self.run_case(20, watcher=True)

    def test_review_keeps_the_last_answer_through_a_detach_notice(self):
        self.run_case(35, watcher=True)

    def test_dictated_turns_name_the_device_and_typed_turns_do_not(self):
        for watcher in (False, True):
            for name, case in [('dictated', 21), ('typed', 22)]:
                with self.subTest(turn=name, watcher=watcher):
                    self.run_case(case, watcher=watcher)

    def test_no_turn_without_a_node_id(self):
        for name, case in [('dictated', 44), ('typed', 45), ('picker answer', 46), ('voice note', 47),
                           ('picker answer, out of memory', 48)]:
            with self.subTest(turn=name):
                self.run_case(case)

    def test_slow_reply_detaches_only_while_muse_says_it_is_working(self):
        self.run_case(23)

    def test_the_main_chats_status_reaches_the_face(self):
        self.run_case(43)

    def test_transcript_only_progress_and_final_reply_play_after_detaching(self):
        self.run_case(36)

    def test_transcript_only_reply_arriving_during_the_notice_is_spoken(self):
        self.run_case(37)

    def test_long_transcript_only_late_reply_keeps_whole_utf8_characters(self):
        self.run_case(38)

    def test_transcript_only_reply_reads_its_own_message_without_commentary(self):
        self.run_case(39)

    def test_transcript_only_reply_never_reads_another_message_in_its_place(self):
        self.run_case(40)

    def test_late_reply_is_the_row_naming_the_request_and_plays_once(self):
        self.run_case(24)

    def test_pending_request_is_forgotten_when_muse_stops_or_after_the_cap(self):
        self.run_case(25)

    def test_messages_the_turn_played_are_not_announced_again(self):
        self.run_case(26)

    def test_held_rows_still_play_after_a_newer_request_is_remembered(self):
        self.run_case(27)

    def test_other_requests_status_and_overdue_rows_do_not_count(self):
        self.run_case(28)

    def test_late_reply_row_numbered_below_live_events_content_only_or_envelope_id_is_held(self):
        self.run_case(30)

    def test_the_users_own_row_never_hides_the_reply_deltas(self):
        self.run_case(127)

    def test_late_reply_row_numbered_below_a_newer_user_row_is_held(self):
        self.run_case(128)

    def test_another_clients_reply_while_the_note_waits_is_not_its_reply(self):
        self.run_case(129)

    def test_own_user_row_before_the_ack_keeps_the_reply(self):
        self.run_case(130)

    def test_a_replayed_own_row_doesnt_take_another_clients_reply(self):
        self.run_case(131)

    def test_another_clients_answer_started_before_the_ack_is_not_the_reply(self):
        self.run_case(132)

    def test_a_declined_reply_named_ours_later_is_the_reply(self):
        self.run_case(133)

    def test_every_foreign_start_before_the_ack_goes_at_the_ack(self):
        self.run_case(134)

    def test_self_named_pieces_after_another_clients_row_are_ours(self):
        self.run_case(135)

    def test_a_start_named_ours_before_the_ack_is_kept(self):
        self.run_case(107)

    def test_a_start_dropped_at_the_ack_named_ours_after_it_is_the_reply(self):
        self.run_case(108)

    def test_a_declined_reply_stays_declined_after_our_row(self):
        self.run_case(109)

    def test_another_clients_text_before_the_ack_never_shows(self):
        self.run_case(110)

    def test_a_finished_row_before_the_ack_after_held_text_shows_it_once(self):
        self.run_case(114)

    def test_a_held_reply_is_judged_by_the_row_it_followed(self):
        self.run_case(115)

    def test_a_textless_finished_row_before_the_ack_keeps_the_held_text(self):
        self.run_case(116)

    def test_more_pieces_before_the_ack_than_held_bind_none_half_finished(self):
        self.run_case(117)

    def test_a_reply_bound_before_a_user_row_goes_on_whole(self):
        self.run_case(118)

    def test_another_clients_textless_finished_row_before_the_ack_shows_nothing(self):
        self.run_case(119)

    def test_a_held_reply_emptied_before_the_ack_ends_emptied(self):
        self.run_case(120)

    def test_a_provisional_reply_named_anothers_later_isnt_ours(self):
        self.run_case(121)

    def test_a_provisional_reply_paced_then_named_anothers_doesnt_end_the_turn(self):
        self.run_case(122)

    def test_a_typed_reply_after_a_rejected_one_keeps_its_own_index(self):
        self.run_case(123)

    def test_a_foreign_textless_row_before_the_ack_keeps_its_console_index(self):
        self.run_case(124)

    def test_a_reply_to_a_rejected_reply_isnt_ours(self):
        self.run_case(125)

    def test_a_rejected_reply_isnt_a_late_replys_request(self):
        self.run_case(126)

    def test_another_clients_named_reply_before_the_ack_never_shows(self):
        self.run_case(111)

    def test_another_clients_row_while_recording_isnt_ours(self):
        self.run_case(112)

    def test_another_clients_unfinished_row_before_the_ack_never_shows(self):
        self.run_case(113)

    def test_late_turn_takes_chained_rows_and_never_half_a_message(self):
        self.run_case(29)

    def test_an_emptied_display_text_drops_the_streamed_reply(self):
        self.run_case(49)

    def test_a_final_without_display_text_falls_through(self):
        self.run_case(50)

    def test_an_emptied_transcript_drops_the_streamed_reply(self):
        self.run_case(51)

    def test_a_typed_emptied_reply_tells_the_console_reader(self):
        self.run_case(52)

    def test_an_emptied_row_drops_a_held_late_reply(self):
        self.run_case(53)

    def test_no_memory_for_a_late_reply_leaves_nothing_held(self):
        self.run_case(137)

    def test_an_emptied_reply_is_not_reviewed(self):
        self.run_case(54, watcher=True)

    def test_an_emptied_row_drops_a_held_late_reply_during_another_turn(self):
        self.run_case(55)

    def test_a_later_emptied_row_drops_a_done_reply_not_yet_spoken(self):
        self.run_case(56)

    def test_a_later_emptied_row_tells_the_console_reader(self):
        self.run_case(57)

    def test_an_emptied_row_never_gives_a_picker_the_draft_as_its_question(self):
        self.run_case(58)

    def test_a_later_emptied_reply_is_taken_back_from_review(self):
        self.run_case(59, watcher=True)

    def test_a_later_emptied_row_clears_a_reply_whose_caption_is_paced(self):
        self.run_case(60)

    def test_a_later_emptied_reply_leaves_the_next_one_reviewed_whole(self):
        self.run_case(61, watcher=True)

    def test_a_later_emptied_whole_typed_reply_tells_the_console_reader(self):
        self.run_case(62)

    def test_a_row_not_ready_yet_keeps_a_held_reply(self):
        self.run_case(63)

    def test_a_reply_to_an_emptied_message_is_held(self):
        self.run_case(64)

    def test_a_wake_for_an_emptied_reply_keeps_waiting_for_the_answer(self):
        self.run_case(65)

    def test_an_unreadable_transcript_entry_keeps_the_reply(self):
        self.run_case(66)

    def test_an_emptied_row_clears_a_picker_question_shown_before(self):
        self.run_case(67)

    def test_a_picker_question_from_a_transcript_leaves_commentary_out(self):
        self.run_case(68)

    def test_an_emptied_message_given_text_again_finishes_with_it(self):
        self.run_case(69)

    def test_a_late_done_event_keeps_an_emptied_message_empty(self):
        self.run_case(70)

    def test_a_later_emptied_whole_reply_leaves_the_other_reviewed(self):
        self.run_case(71, watcher=True)

    def test_a_reply_emptied_after_its_turn_leaves_review(self):
        self.run_case(72, watcher=True)

    def test_an_emptied_row_without_widgets_clears_its_question(self):
        self.run_case(73)

    def test_an_emptied_row_keeps_a_widget_title_as_the_question(self):
        self.run_case(74)

    def test_an_empty_transcript_string_never_gives_a_picker_raw_content(self):
        self.run_case(75)

    def test_a_row_not_ready_yet_keeps_a_picker_question(self):
        self.run_case(76)

    def test_a_dropped_cut_short_reply_leaves_room_in_review(self):
        self.run_case(77, watcher=True)

    def test_a_reply_emptied_during_the_next_turn_leaves_review(self):
        self.run_case(78, watcher=True)

    def test_a_message_given_text_again_is_paced_again(self):
        self.run_case(79)

    def test_an_emptied_message_of_a_busy_turn_still_plays_its_text_later(self):
        self.run_case(80)

    def test_an_emptied_transcript_entry_never_gives_a_picker_raw_content(self):
        self.run_case(81)

    def test_a_late_done_event_keeps_a_picker_question_empty(self):
        self.run_case(82)

    def test_a_row_not_ready_yet_with_an_empty_transcript_keeps_a_question(self):
        self.run_case(83)

    def test_a_transcript_longer_than_a_message_is_read_whole(self):
        self.run_case(84)

    def test_an_emptied_message_given_transcript_text_again_finishes_with_it(self):
        self.run_case(85, asan=True)

    def test_a_late_done_after_the_turn_keeps_a_picker_question_empty(self):
        self.run_case(86)

    def test_a_title_in_the_same_words_stays_when_the_message_is_emptied(self):
        self.run_case(87)

    def test_an_emptied_reply_replaced_in_review_reloads_a_shown_copy(self):
        self.run_case(88, watcher=True)

    def test_a_long_transcript_of_four_byte_characters_is_read_whole(self):
        self.run_case(89)

    def test_a_message_given_text_again_while_paced_gets_a_fresh_slot(self):
        self.run_case(90)

    def test_a_late_done_of_a_message_emptied_earlier_isnt_the_next_reply(self):
        self.run_case(91)

    def test_the_caption_lookup_shows_nothing_once_the_reply_is_taken_back(self):
        self.run_case(92)

    def test_a_stale_live_done_keeps_a_restored_message(self):
        self.run_case(93)

    def test_a_stale_live_done_keeps_a_restored_question(self):
        self.run_case(94)

    def test_a_dropped_cut_short_reply_leaves_room_after_a_lost_one(self):
        self.run_case(95, watcher=True)

    def test_replies_show_the_shared_reply_text_vectors(self):
        # protocols/test-vectors/reply-text-v1.json: the Linux client and the Home Link chat replay the same cases.
        cases = json.loads((ROOT.parent / 'protocols/test-vectors/reply-text-v1.json').read_text())['cases']
        for case in cases:
            with self.subTest(case['name']), tempfile.TemporaryFile('w+') as events:
                events.write(''.join(json.dumps({'type': 'event', **item}) + '\n' for item in case['events']))
                events.seek(0)
                result = subprocess.run([str(self.binary), '96'], stdin=events, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                line = [text for text in result.stdout.splitlines() if text.startswith('REPLIES ')][-1]
                replies = json.loads(line[len('REPLIES '):])
                self.assertEqual([reply['text'] for reply in replies], case['replies'])
                self.assertTrue(all(reply['done'] for reply in replies))

    def test_a_long_transcript_row_is_read_not_replaced_by_content(self):
        self.run_case(136)
        self.run_case(136, watcher=True)

    def test_a_canonical_row_emptying_the_pickers_message_clears_its_question(self):
        self.run_case(97)

    def test_a_canonical_row_repeating_the_pickers_widget_keeps_its_answer(self):
        self.run_case(99)

    def test_a_stale_done_repeating_the_pickers_widget_keeps_its_question(self):
        self.run_case(100)

    def test_the_canonical_prefix_alone_gives_no_picker(self):
        self.run_case(101)

    def test_a_late_row_for_a_textless_done_is_held_to_play(self):
        self.run_case(102)

    def test_a_message_given_text_after_another_started_is_the_caption(self):
        self.run_case(104)

    def test_a_self_named_piece_then_another_requests_row_keeps_nothing(self):
        self.run_case(105)

    def test_a_piece_after_the_row_adds_nothing(self):
        self.run_case(106)

    def test_a_typed_final_and_its_row_are_reviewed_once(self):
        result = subprocess.run([str(self.binary.parent / 'session-latest'), '103'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_latest_reply_reloads_a_shown_reply_emptied_after_two_newer_turns(self):
        result = subprocess.run([str(self.binary.parent / 'session-latest'), '98'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_latest_reply_capture_and_caption_pace(self):
        for case in (0, 1, 2, 18, 19, 20, 35, 41, 54, 59, 61, 71, 72, 77, 78, 88, 95):
            with self.subTest(case=case):
                result = subprocess.run([str(self.binary.parent / 'session-latest'), str(case)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class ChatSessionWebSocket(unittest.TestCase):
    """The production ws_recv against a scripted TLS stream."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        io = source[source.index('static bool write_all('):source.index('static bool ws_send_binary(')]
        recv = source[source.index('static ssize_t ws_recv('):source.index('/* Query escaping')]
        # Close frames report through the shared device-key WebSocket result.
        auth = (ROOT / 'components/noise_device_key_auth/include/noise_device_key_auth.h').read_text()
        closed = re.search(r'^#define NOISE_DEVICE_KEY_WS_RECV_CLOSED .*$', auth, re.M).group(0)
        close_state = re.search(r'^static uint16_t s_close_code;.*$', source, re.M).group(0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <sys/types.h>
typedef struct esp_tls esp_tls_t;
#define ESP_TLS_ERR_SSL_WANT_READ (-0x6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-0x6880)
#define IO_TIMEOUT_US (15 * 1000000LL)
static constexpr bool kNoNet = false;
static const char *TAG = "test", *last_error;
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, fmt, ...) ((void)(tag), last_error = (fmt))
static int64_t clock_us;
static int64_t now_us() { return clock_us; }
static void vTaskDelay(int) { clock_us += 1000000; }
static uint8_t in[2048], sent[2048];
static size_t in_len, in_pos, sent_len;
static ssize_t esp_tls_conn_read(esp_tls_t *, void *buf, size_t len) {
    if (in_pos == in_len) return ESP_TLS_ERR_SSL_WANT_READ;
    size_t n = in_len - in_pos < len ? in_len - in_pos : len;
    memcpy(buf, in + in_pos, n);
    in_pos += n;
    return (ssize_t)n;
}
static uint16_t noise_device_key_ws_close_code(const uint8_t *p, size_t len) {
    return len >= 2 ? (uint16_t)(p[0] << 8 | p[1]) : 0;
}
static ssize_t esp_tls_conn_write(esp_tls_t *, const void *buf, size_t len) {
    assert(sent_len + len <= sizeof(sent));
    memcpy(sent + sent_len, buf, len);
    sent_len += len;
    return (ssize_t)len;
}
''' + closed + '\n' + close_state + '\n' + io + recv + r'''
static void reset() { in_len = in_pos = sent_len = 0; last_error = nullptr; clock_us = 0; }
static void push(uint8_t b) { assert(in_len < sizeof(in)); in[in_len++] = b; }
/* A server frame with the shortest length form; masked if asked. */
static void frame(uint8_t opcode, const uint8_t *payload, size_t len, bool masked = false) {
    static const uint8_t key[4] = { 0x37, 0xfa, 0x21, 0x3d };
    push(0x80 | opcode);
    uint8_t m = masked ? 0x80 : 0;
    if (len < 126) {
        push(m | len);
    } else if (len <= 0xffff) {
        push(m | 126); push(len >> 8); push(len & 0xff);
    } else {
        push(m | 127);
        for (int i = 7; i >= 0; i--) push((uint64_t)len >> (8 * i));
    }
    if (masked) for (int i = 0; i < 4; i++) push(key[i]);
    for (size_t i = 0; i < len; i++) push(payload[i] ^ (masked ? key[i & 3] : 0));
}
static uint8_t payload[1024];
static void pings_get_exact_pongs() {
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(i * 7 + 1);
    static const uint8_t after[] = { 'a', 'f', 't', 'e', 'r' };
    for (size_t len : { 0, 1, 124, 125 }) {
        for (bool masked : { false, true }) {
            reset();
            frame(0x9, payload, len, masked);
            frame(0x2, after, sizeof(after), masked);
            uint8_t buf[256];
            assert(ws_recv(nullptr, buf, sizeof(buf), true) == -3);
            assert(sent_len == 6 + len);
            const uint8_t pong[6] = { 0x8A, (uint8_t)(0x80 | len), 0, 0, 0, 0 };
            assert(!memcmp(sent, pong, 6) && !memcmp(sent + 6, payload, len));
            assert(ws_recv(nullptr, buf, sizeof(buf), true) == (ssize_t)sizeof(after));
            assert(!memcmp(buf, after, sizeof(after)) && in_pos == in_len && !last_error);
        }
    }
}
static void long_control_frames_fail() {
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(i * 7 + 1);
    for (uint8_t opcode : { 0x9, 0xA, 0x8 }) {
        for (size_t len : { 126, 200, 1000 }) {
            reset();
            frame(opcode, payload, len);
            frame(0x2, payload, 5);
            uint8_t buf[1024];
            assert(ws_recv(nullptr, buf, sizeof(buf), true) == -1);
            assert(sent_len == 0 && last_error && strstr(last_error, "control frame"));
        }
    }
    /* Data frames of the same sizes still arrive whole. */
    for (size_t len : { 126, 200, 1000 }) {
        reset();
        frame(0x2, payload, len, true);
        uint8_t buf[1024];
        assert(ws_recv(nullptr, buf, sizeof(buf), true) == (ssize_t)len);
        assert(!memcmp(buf, payload, len) && sent_len == 0 && in_pos == in_len && !last_error);
    }
}
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: pings_get_exact_pongs(); return 0;
    case 1: long_control_frames_fail(); return 0;
    default: return 2;
    }
}
'''
        (out / 'ws.cpp').write_text(code)
        result = subprocess.run(
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', '-Wall', '-Wextra', '-Werror',
             *sanitizer_flags('-fno-sanitize-recover=undefined'),
             str(out / 'ws.cpp'), '-o', str(out / 'ws')],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'ws'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_pings_up_to_125_bytes_get_an_exact_pong_and_the_stream_stays_in_step(self):
        self.run_case(0)

    def test_control_frames_over_125_bytes_fail_the_connection_without_a_pong(self):
        self.run_case(1)


class ChatSessionStart(unittest.TestCase):
    """The production muse_chat_start() with allocations that can fail."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        constants = source[source.index('#define MIC_RATE'):source.index('/* ---- Voice task')]
        kinds = source.index('enum kind_t')
        kinds = source[kinds:source.index('\n', kinds) + 1]
        streams = source[source.index('struct stream_t {'):source.index('/* ---- The current turn')]
        start = source.index('extern "C" void muse_chat_start(void)')
        start = source[start:source.index('\n}\n', start) + 3]
        hooks = source.index('static bool s_keep_json_hooks;')
        hooks = source[hooks:source.index('\n}\n', source.index('static void json_hooks_install(void)')) + 3]
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#define CONFIG_MUSE_LATEST_REPLY 0
#define CONFIG_MUSE_REALTIME_VOICE 0
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define pdPASS 1
#define MINIMP3_MAX_SAMPLES_PER_FRAME (1152 * 2)
#define MUSE_CHAT_NOTE_TAIL "\"}]}"
static const char *TAG = "test", *last_error;
#define ESP_LOGE(tag, fmt, ...) ((void)(tag), last_error = (fmt))
typedef void *QueueHandle_t;
typedef void *StreamBufferHandle_t;
struct cmd_t { int unused; };
struct ev_t { int unused; };
struct cJSON_Hooks { void *(*malloc_fn)(size_t); void (*free_fn)(void *); };
static void cJSON_InitHooks(cJSON_Hooks *) {}
''' + constants + kinds + streams + r'''
static QueueHandle_t s_cmds, s_events;
static StreamBufferHandle_t s_in, s_out;
static struct { uint8_t *chunk, *mp3, *note; char *texts; int tts_msg; } s_turn;
static int16_t *s_pcm, *s_pcm16;
/* Stream line buffers are the only NDJSON_LINE_MAX allocations here. */
static int fail_line = -1, line_allocs, lines_live, tasks, task_result = pdPASS;
static void *psram_alloc(size_t n) {
    if (n != NDJSON_LINE_MAX) return malloc(n);
    if (line_allocs++ == fail_line) return nullptr;
    lines_live++;
    return malloc(n);
}
static void *json_alloc(size_t n) { return malloc(n); }
static void heap_caps_free(void *p) { if (p) lines_live--; free(p); }   /* only line buffers are freed */
''' + hooks + r'''
static char handles[8];
static int next_handle;
static QueueHandle_t xQueueCreateWithCaps(int, size_t, int) { return &handles[next_handle++]; }
static QueueHandle_t xQueueCreate(int, size_t) { return &handles[next_handle++]; }
static StreamBufferHandle_t xStreamBufferCreateWithCaps(size_t, size_t, int) { return &handles[next_handle++]; }
static void chat_task(void *) {}
static int xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *, int, void *, int, void *, int, int) {
    assert(fn == chat_task);
    tasks++;
    return task_result;
}
''' + start + r'''
static void started() {
    muse_chat_start();
    assert(tasks == 1 && !last_error && line_allocs == MAX_STREAMS && lines_live == MAX_STREAMS);
    for (const auto &s : s_streams) assert(s.line && s.cap == NDJSON_LINE_MAX);
}
static void failed() {
    muse_chat_start();
    assert(last_error && strstr(last_error, "start failed") && lines_live == 0);
    for (const auto &s : s_streams) assert(!s.line);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    int c = atoi(argv[1]);
    if (c == 0) {
        started();
    } else if (c <= MAX_STREAMS) {
        fail_line = c - 1;   /* that stream's line buffer */
        failed();
        assert(tasks == 0);
    } else if (c == MAX_STREAMS + 1) {
        task_result = 0;
        failed();
        assert(tasks == 1);
    } else {
        return 2;
    }
    return 0;
}
'''
        (out / 'start.cpp').write_text(code)
        result = subprocess.run(
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', '-Wall', '-Wextra', '-Werror',
             *sanitizer_flags('-fno-sanitize-recover=undefined'),
             str(out / 'start.cpp'), '-o', str(out / 'start')],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'start'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_start_with_every_buffer_starts_the_task(self):
        self.run_case(0)

    def test_a_missing_stream_line_buffer_fails_the_start_and_frees_the_others(self):
        for case in range(1, 7):
            with self.subTest(stream=case - 1):
                self.run_case(case)

    def test_a_failed_task_start_frees_the_stream_line_buffers(self):
        self.run_case(7)


class ChatSessionLineBuffers(unittest.TestCase):
    """The production feed_lines(): a long event line grows its stream's buffer, which goes back to
    NDJSON_LINE_MAX afterwards (#519)."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        constants = source[source.index('#define MIC_RATE'):source.index('/* ---- Voice task')]
        kinds = source.index('enum kind_t')
        kinds = source[kinds:source.index('\n', kinds) + 1]
        streams = source[source.index('struct stream_t {'):source.index('/* ---- The current turn')]
        helpers = source[source.index('static bool alive('):source.index('static void close_stream(')]
        feed = source.index('static void feed_lines(')
        feed = source[feed:source.index('\n}\n', feed) + 3]
        # open_stream()'s reuse of a slot and disconnect()'s release of every slot, as written there
        opened = source.index('static int64_t open_stream(')
        reuse = source.index('    slot->id = id;', opened)
        reuse = source[reuse:source.index('\n', source.index('shrink_line(slot);', reuse)) + 1]
        gone = source.index('static void disconnect(')
        gone = source.index('    for (auto &s : s_streams) {', gone)
        gone = source[gone:source.index('\n    }\n', gone) + 7]
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define CONFIG_MUSE_LATEST_REPLY 0
#define CONFIG_MUSE_REALTIME_VOICE 0
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MINIMP3_MAX_SAMPLES_PER_FRAME (1152 * 2)
#define MUSE_CHAT_NOTE_TAIL "\"}]}"
static const char *TAG = "test";
static int skipped;
#define ESP_LOGW(tag, fmt, ...) ((void)(tag), skipped++)
/* feed_lines() only parses a line and hands it on: a line is "parsed" into its length and ends. */
struct cJSON { size_t len; char first, last; };
static cJSON *cJSON_ParseWithLength(const char *p, size_t n) { return new cJSON{n, p[0], p[n - 1]}; }
static void cJSON_Delete(cJSON *j) { delete j; }
''' + constants + kinds + streams + r'''
static int fail_shrink, grows, shrinks;
/* Grows double a 16 KB buffer, so only a shrink asks for NDJSON_LINE_MAX. */
static void *heap_caps_realloc(void *p, size_t n, int caps) {
    assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    bool shrink = n == NDJSON_LINE_MAX;
    if (shrink && fail_shrink) return nullptr;
    (shrink ? shrinks : grows)++;
    return realloc(p, n);
}
''' + helpers + feed + r'''
static void reopen(stream_t *slot, int64_t id, kind_t kind) {
''' + reuse + r'''}
static void release_all() {
''' + gone + r'''}
static size_t got[8];
static int lines;
static stream_t *ending;
static void on_line(cJSON *j) {
    assert(lines < 8);
    got[lines++] = j->len;
    assert(j->first == '{' && j->last == '}');
    if (ending) ending->kind = K_NONE;   /* the handler ends its stream, as a turn's end can */
}
static stream_t *fresh() {
    stream_t *s = &s_streams[0];
    free(s->line);
    *s = {};
    s->id = 7;
    s->kind = K_SUB;
    s->line = static_cast<char *>(malloc(NDJSON_LINE_MAX));
    s->cap = NDJSON_LINE_MAX;
    lines = grows = shrinks = skipped = fail_shrink = 0;
    ending = nullptr;
    return s;
}
/* One NDJSON line of n bytes, newline included. */
static char *line_of(size_t n) {
    char *b = static_cast<char *>(malloc(n));
    memset(b, 'x', n);
    b[0] = '{';
    b[n - 2] = '}';
    b[n - 1] = '\n';
    return b;
}
static void feed(stream_t *s, const char *p, size_t n, size_t piece) {
    for (size_t at = 0; at < n; at += piece) feed_lines(s, reinterpret_cast<const uint8_t *>(p) + at, n - at < piece ? n - at : piece, on_line);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    const size_t big = 100 * 1024, short_line = 200;
    char *b = line_of(big), *sl = line_of(short_line), *huge = line_of(SUB_LINE_MAX + 10);
    stream_t *s = fresh();
    switch (atoi(argv[1])) {
    case 0:   /* short lines never grow the buffer */
        for (int i = 0; i < 3; i++) feed(s, sl, short_line, 64);
        assert(lines == 3 && got[2] == short_line - 1 && grows == 0 && shrinks == 0 && s->cap == NDJSON_LINE_MAX);
        break;
    case 1:   /* a long line arrives whole, then the buffer goes back, and the next line still parses */
        feed(s, b, big, 1024);
        assert(lines == 1 && got[0] == big - 1 && grows > 0 && shrinks == 1);
        assert(s->cap == NDJSON_LINE_MAX && s->len == 0);
        feed(s, sl, short_line, 1);
        assert(lines == 2 && got[1] == short_line - 1 && s->cap == NDJSON_LINE_MAX);
        break;
    case 2: {   /* a long line and a short one in the same piece: the short one lands in the shrunk buffer */
        char *both = static_cast<char *>(malloc(big + short_line));
        memcpy(both, b, big);
        memcpy(both + big, sl, short_line);
        feed(s, both, big + short_line, big + short_line);
        assert(lines == 2 && got[0] == big - 1 && got[1] == short_line - 1 && s->cap == NDJSON_LINE_MAX);
        free(both);
        break;
    }
    case 3:   /* a line over the cap is skipped, and the buffer still goes back */
        feed(s, huge, SUB_LINE_MAX + 10, 4096);
        assert(lines == 0 && skipped == 1 && s->cap == NDJSON_LINE_MAX && !s->overflow);
        feed(s, sl, short_line, 64);
        assert(lines == 1 && got[0] == short_line - 1);
        break;
    case 4:   /* a shrink that fails keeps the larger buffer working */
        fail_shrink = 1;
        feed(s, b, big, 1024);
        assert(lines == 1 && s->cap > NDJSON_LINE_MAX);
        feed(s, b, big, 1024);
        assert(lines == 2 && got[1] == big - 1);
        fail_shrink = 0;
        feed(s, sl, short_line, 64);
        assert(lines == 3 && s->cap == NDJSON_LINE_MAX);
        break;
    case 5:   /* a handler that ends the stream leaves the buffer to the slot's next open, which shrinks it */
        ending = s;
        feed(s, b, big, 1024);
        assert(lines == 1 && s->kind == K_NONE && s->cap > NDJSON_LINE_MAX);
        reopen(s, 8, K_DICT);
        assert(s->id == 8 && s->kind == K_DICT && s->len == 0 && s->cap == NDJSON_LINE_MAX);
        ending = nullptr;
        feed(s, sl, short_line, 64);
        assert(lines == 2 && got[1] == short_line - 1);
        break;
    case 6: {   /* a disconnect mid-line releases every grown buffer */
        feed(s, b, big / 2, 1024);   /* half a long line: grown, not yet ended */
        assert(lines == 0 && s->cap > NDJSON_LINE_MAX && s->len > 0);
        release_all();
        assert(s->kind == K_NONE && s->len == 0 && s->cap == NDJSON_LINE_MAX);
        for (const auto &o : s_streams) assert(o.kind == K_NONE);
        break;
    }
    default:
        return 2;
    }
    free(b); free(sl); free(huge); free(s->line);
    return 0;
}
'''
        (out / 'lines.cpp').write_text(code)
        result = subprocess.run(
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', '-Wall', '-Wextra', '-Werror',
             *sanitizer_flags('-fno-sanitize-recover=undefined'),
             str(out / 'lines.cpp'), '-o', str(out / 'lines')],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'lines'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_short_lines_never_grow_the_buffer(self):
        self.run_case(0)

    def test_a_long_line_arrives_whole_and_the_buffer_goes_back(self):
        self.run_case(1)

    def test_a_line_after_a_long_one_in_the_same_piece_parses(self):
        self.run_case(2)

    def test_a_line_over_the_cap_is_skipped_and_the_buffer_goes_back(self):
        self.run_case(3)

    def test_a_failed_shrink_keeps_the_larger_buffer_working(self):
        self.run_case(4)

    def test_a_stream_ended_by_its_handler_is_shrunk_when_reopened(self):
        self.run_case(5)

    def test_a_disconnect_mid_line_releases_the_grown_buffer(self):
        self.run_case(6)


class Mp3Decode(unittest.TestCase):
    """The production mp3_decode_buf() (sound.play and the bench MP3 test) on the real minimp3: test_reply.mp3, an
    8 kHz mixed-block frame it skips, and a file that's all near-headers."""

    @staticmethod
    def frame_8khz_mixed() -> bytes:
        # MPEG-2.5 Layer III, 8 kb/s, 8 kHz, stereo: 72 bytes. Both channels' side info asks for a mixed block
        # (window switching, block type 2, mixed), the case upstream minimp3 wrote past its buffers decoding.
        bits = '0' * 8 + '00'   # main_data_begin, private bits
        for _ in range(2):
            bits += '0' * 12 + '0' * 9 + format(150, '08b') + '0' * 9   # part2_3_length, big_values, gain, scf
            bits += '1' + '10' + '1' + '0' * 10 + '0' * 9   # window switching, short, mixed, tables, gains
            bits += '00'   # scalefac_scale, count1table_select
        bits += '0' * (-len(bits) % 8)
        side = int(bits, 2).to_bytes(len(bits) // 8, 'big')
        frame = bytes.fromhex('ffe31800') + side
        return frame + bytes(72 - len(frame))

    @staticmethod
    def near_headers() -> bytes:
        # 512 KB of free-format headers 112 bytes apart, cycling through the 21 kinds minimp3 tells apart, so no
        # two of a kind sit closer than its 2304-byte free-format search: every one is searched, none is a frame.
        kinds = [(b1, sr) for b1 in (0xFF, 0xFD, 0xFB, 0xF7, 0xF5, 0xF3, 0xE3) for sr in range(3)]
        out = bytearray(512 * 1024)
        for n, at in enumerate(range(0, len(out) - 4, 112)):
            b1, sr = kinds[n % len(kinds)]
            out[at:at + 4] = bytes((0xFF, b1, sr << 2, 0))
        return bytes(out)

    @classmethod
    def headers_then_8khz(cls) -> bytes:
        # 512 KB of 6,000-byte runs of near-headers, each followed by twelve 8 kHz frames (minimp3 takes a frame
        # once ten more headers match): every run is searched, and only the 8 kHz frames are found, which are never
        # decoded.
        junk = cls.near_headers()[:6000]
        block = junk + cls.frame_8khz_mixed() * 12
        out = block * (512 * 1024 // len(block))
        return out + bytes(512 * 1024 - len(out))

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        (out / '8khz.mp3').write_bytes(cls.frame_8khz_mixed())
        (out / 'headers.mp3').write_bytes(cls.near_headers())
        (out / 'headers8k.mp3').write_bytes(cls.headers_then_8khz())
        cls.files = out
        # A copy of minimp3 with 64 floats after its grbuf, set before each decode and counted after it.
        header = (ROOT / 'components/minimp3/include/minimp3.h').read_text()
        for old, new in (
            ('float grbuf[2][576], scf[40]', 'float grbuf[2][576], past_grbuf[64], scf[40]'),
            ('    memset(scratch.ist_pos, 0, sizeof(scratch.ist_pos));',
             '    for (int k_ = 0; k_ < 64; k_++) scratch.past_grbuf[k_] = 1000.0f + k_;\n'
             '    memset(scratch.ist_pos, 0, sizeof(scratch.ist_pos));'),
            ('    return success*hdr_frame_samples(dec->header);',
             '    { extern int written_past_grbuf; for (int k_ = 0; k_ < 64; k_++)'
             ' written_past_grbuf += scratch.past_grbuf[k_] != 1000.0f + k_; }\n'
             '    return success*hdr_frame_samples(dec->header);'),
        ):
            assert header.count(old) == 1, old
            header = header.replace(old, new)
        (out / 'canary').mkdir()
        (out / 'canary' / 'minimp3.h').write_text(header)
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        resampler = source[source.index('struct resampler_t {'):]
        resampler = resampler[:resampler.index('};') + 3]
        resample = source[source.index('static void resampler_init('):source.index('/* ---- Turn: dictation')]
        decode = source[source.index('/* An ID3v2 tag at p'):source.index('struct decode_t {')]
        defines = "\n".join(re.search(r'#define %s .*' % name, source).group(0)
                            for name in ('MP3_DECODE_SLICE_US', 'MP3_DECODE_WINDOW', 'MP3_DECODE_BACKUP',
                                         'MP3_DECODE_JUNK_MAX', 'MP3_DECODE_JUNK_TOTAL'))
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
extern "C" {
#include "minimp3.h"
int real_mp3dec_decode_frame(mp3dec_t *dec, const uint8_t *mp3, int mp3_bytes, mp3d_sample_t *pcm,
                             mp3dec_frame_info_t *info);
}
#define MIC_RATE 16000
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define ESP_LOGI(...) ((void)0)
''' + defines + r'''
static int64_t clock_us;
static int yields, allocs, fail_alloc;
static size_t shrunk_to;
static int64_t now_us() { return clock_us += 1000; }   /* each look at the clock: 1 ms of decoding */
static void vTaskDelay(int ticks) { assert(ticks == 1); yields++; }
static void *psram_alloc(size_t n) { return ++allocs == fail_alloc ? nullptr : malloc(n); }
static void *heap_caps_realloc(void *p, size_t n, int caps) {
    assert(caps & MALLOC_CAP_SPIRAM);
    shrunk_to = n;
    return realloc(p, n);
}
/* Every call into minimp3: how many, the most and the total it was given to search, and any 8 kHz frame it
 * decoded. */
static int calls, widest, decoded_8khz;
static long given, searched;   /* searched: bytes a header-only call went past without a frame, or before one */
static int skipped_8khz;       /* 8 kHz frames a header-only call found */
extern "C" { int written_past_grbuf; }
extern "C" int mp3dec_decode_frame(mp3dec_t *dec, const uint8_t *mp3, int mp3_bytes, mp3d_sample_t *pcm,
                                   mp3dec_frame_info_t *info) {
    calls++;
    given += mp3_bytes;
    if (mp3_bytes > widest) widest = mp3_bytes;
    int samples = real_mp3dec_decode_frame(dec, mp3, mp3_bytes, pcm, info);
    if (!pcm) searched += samples ? info->frame_offset : info->frame_bytes;
    if (!pcm && samples && info->hz == 8000) skipped_8khz++;
    if (pcm && info->frame_bytes && info->hz == 8000) decoded_8khz++;
    return samples;
}
''' + resampler + resample + decode + r'''
static size_t read_file(const char *path, uint8_t *buf, size_t cap) {
    FILE *f = fopen(path, "rb");
    assert(f);
    size_t len = fread(buf, 1, cap, f);
    fclose(f);
    return len;
}
/* n copies of the file's frames (its tag left out), each behind a tag of `tag` bytes (0: none), with `zeros`
 * zero bytes between copies. Returns the length. */
static size_t join(uint8_t *out, const uint8_t *mp3, size_t len, int n, size_t tag, size_t zeros) {
    size_t at = 0;
    for (int i = 0; i < n; i++) {
        if (i && zeros) {
            memset(out + at, 0, zeros);
            at += zeros;
        }
        if (tag) {
            memcpy(out + at, "ID3\x04\x00\x00", 6);
            size_t body = tag - 10;
            out[at + 6] = (uint8_t)((body >> 21) & 0x7f);
            out[at + 7] = (uint8_t)((body >> 14) & 0x7f);
            out[at + 8] = (uint8_t)((body >> 7) & 0x7f);
            out[at + 9] = (uint8_t)(body & 0x7f);
            memset(out + at + 10, 0, body);
            at += tag;
        }
        memcpy(out + at, mp3 + 45, len - 45);
        at += len - 45;
    }
    return at;
}

int main(int argc, char **argv) {
    assert(argc == 5);
    static uint8_t mp3[64 * 1024];
    size_t len = read_file(argv[1], mp3, sizeof(mp3));
    assert(len > 0 && len < sizeof(mp3));
    const size_t big = MIC_RATE * 10;
    int16_t *all, *pcm;
    bool cut;
    size_t n = mp3_decode_buf(mp3, len, big, &all, &cut);
    assert(all && n > 4 * 1152 && n < big && !cut);
    assert(shrunk_to == n * sizeof(int16_t));   /* the output kept is what was decoded */
    assert(yields > 0);                         /* a long decode gives up the core */
    /* Room for exactly all of it: all of it, not cut (no frame dropped for want of its estimate). */
    size_t got = mp3_decode_buf(mp3, len, n, &pcm, &cut);
    assert(pcm && got == n && !cut && !memcmp(pcm, all, n * sizeof(int16_t)));
    free(pcm);
    /* An ID3v1 tag after the last frame (128 bytes from "TAG"): the same sound as without it, not a frame short. */
    static uint8_t with_id3v1[sizeof(mp3) + 128];
    memcpy(with_id3v1, mp3, len);
    memset(with_id3v1 + len, ' ', 128);
    memcpy(with_id3v1 + len, "TAGA title", 10);
    got = mp3_decode_buf(with_id3v1, len + 128, big, &pcm, &cut);
    assert(pcm && got == n && !cut && !memcmp(pcm, all, n * sizeof(int16_t)));
    free(pcm);
    /* A cap whose bytes wrap: nothing, rather than a buffer too small. */
    got = mp3_decode_buf(mp3, len, SIZE_MAX / 2 + 2, &pcm, &cut);
    assert(!got && !pcm);
    /* One sample short, and a cap inside a frame: what fits, cut. */
    const size_t caps[] = {n - 1, n / 2 + 7, 1};
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        got = mp3_decode_buf(mp3, len, caps[i], &pcm, &cut);
        assert(pcm && got == caps[i] && cut && !memcmp(pcm, all, got * sizeof(int16_t)));
        free(pcm);
    }
    /* Not an MP3: a buffer, no samples. */
    static uint8_t junk[4096];
    memset(junk, 0x55, sizeof(junk));
    got = mp3_decode_buf(junk, sizeof(junk), big, &pcm, &cut);
    assert(pcm && !got && !cut);
    free(pcm);
    /* The 8 kHz frame: decoded directly, minimp3 (with its g_scf_mixed[1] fix) stays inside grbuf; through
     * mp3_decode_buf its header is read and the frame never decoded, so nothing lands past the 576 values. */
    static uint8_t one[72];
    assert(read_file(argv[2], one, sizeof(one)) == 72);
    static mp3dec_t raw;
    static mp3d_sample_t raw_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    mp3dec_frame_info_t raw_info;
    mp3dec_init(&raw);
    written_past_grbuf = 0;
    assert(real_mp3dec_decode_frame(&raw, one, sizeof(one), raw_pcm, &raw_info) == 576 && raw_info.hz == 8000);
    assert(!written_past_grbuf);
    calls = decoded_8khz = written_past_grbuf = 0;
    got = mp3_decode_buf(one, sizeof(one), big, &pcm, &cut);
    assert(pcm && !got && !cut && calls == 1 && !decoded_8khz && !written_past_grbuf);
    free(pcm);
    /* 512 KB of near-headers: searched a window at a time, never a call given more, and given up after
     * MP3_DECODE_JUNK_MAX bytes without a frame: three windows, not the whole file. */
    static uint8_t near[512 * 1024];
    assert(read_file(argv[3], near, sizeof(near)) == sizeof(near));
    calls = widest = 0;
    given = searched = 0;
    got = mp3_decode_buf(near, sizeof(near), big, &pcm, &cut);
    assert(pcm && !got && cut);
    assert(widest == MP3_DECODE_WINDOW && calls <= 4 && given <= 4L * MP3_DECODE_WINDOW);
    assert(searched <= MP3_DECODE_JUNK_MAX + MP3_DECODE_WINDOW);
    free(pcm);
    /* Near-headers with 8 kHz frames after every 6,000 bytes: what's before each 8 kHz frame counts, so the search
     * stops as soon. */
    assert(read_file(argv[4], near, sizeof(near)) == sizeof(near));
    calls = 0;
    searched = 0;
    int found_8khz = 0;
    for (size_t at = 0; at + 4 <= sizeof(near); at++) found_8khz += !memcmp(near + at, "\xff\xe3\x18\x00", 4);
    assert(found_8khz > 500);
    got = mp3_decode_buf(near, sizeof(near), big, &pcm, &cut);
    assert(pcm && !got && cut && !decoded_8khz && skipped_8khz > 0);
    assert(searched <= MP3_DECODE_JUNK_MAX + MP3_DECODE_WINDOW && calls <= 64);
    free(pcm);
    /* Contiguous frames that produce no samples count too: 512 KB of 8 kHz frames, and of Layer III
     * frames minimp3 refuses (11,025 Hz, side info it won't take), each stop at the junk limit. */
    for (int kind = 0; kind < 2; kind++) {
        size_t frame_len = kind ? 52 : 72;
        for (size_t at = 0; at < sizeof(near); at++) {
            near[at] = kind && at % frame_len == 5 ? 0xFF : kind && at % frame_len == 6 ? 0xFF : 0;
        }
        for (size_t at = 0; at + 4 <= sizeof(near); at += frame_len) {
            memcpy(near + at, kind ? "\xff\xe3\x10\xc0" : "\xff\xe3\x18\x00", 4);
        }
        calls = 0;
        got = mp3_decode_buf(near, sizeof(near), big, &pcm, &cut);
        assert(pcm && !got && cut && calls <= 1500);
        free(pcm);
    }
    static uint8_t joined[512 * 1024];
    const size_t room = 10 * MIC_RATE * 6;
    int16_t *ref;
    bool ref_cut;
    /* Twelve files joined, each behind a 6 KB tag (72 KB of tags, more than MP3_DECODE_JUNK_TOTAL): each tag is
     * skipped by its size, and all of it decodes as the files joined without tags do. */
    size_t plain = join(joined, mp3, len, 12, 0, 0);
    size_t want = mp3_decode_buf(joined, plain, room, &ref, &ref_cut);
    assert(ref && want > 11 * n && !ref_cut);
    size_t tagged = join(joined, mp3, len, 12, 6 * 1024, 0);
    got = mp3_decode_buf(joined, tagged, room, &pcm, &cut);
    assert(pcm && got == want && !cut && !memcmp(pcm, ref, want * sizeof(int16_t)));
    free(pcm);
    free(ref);
    /* 40 KB of zeros between two copies: the search stops at MP3_DECODE_JUNK_MAX, the second copy unread, cut.
     * (minimp3 takes a frame followed by zeros only at the end of what it's given: each copy before a gap is
     * short of its last frame, 384 samples here.) */
    const size_t last = 384;
    size_t gapped = join(joined, mp3, len, 2, 0, 40 * 1024);
    got = mp3_decode_buf(joined, gapped, room, &pcm, &cut);
    assert(pcm && cut && got == n - last);
    free(pcm);
    /* Six copies with 31 KB of zeros between: each gap is under MP3_DECODE_JUNK_MAX (the count starts again at
     * every frame), but three of them pass MP3_DECODE_JUNK_TOTAL: three copies, cut. */
    gapped = join(joined, mp3, len, 6, 0, 31 * 1024);
    got = mp3_decode_buf(joined, gapped, room, &pcm, &cut);
    assert(pcm && cut && got + 3 * last + 24 >= 3 * n && got <= 3 * n + 24);
    free(pcm);
    /* Ten bytes inside a frame's audio shaped like an ID3v2 header but with no real version (2.5.0): not a
     * tag, so nothing is skipped and every frame decodes. */
    memcpy(joined, mp3, len);
    memcpy(joined + 2005, "ID3\x05\x00\x00\x00\x01\x00\x00", 10);
    got = mp3_decode_buf(joined, len, room, &pcm, &cut);
    assert(pcm && !cut && got == n);
    free(pcm);
    /* A v2.3 tag with the flag v2.4 uses for a footer: no footer, so nothing of the first frame is skipped. */
    memcpy(joined, mp3, len);
    joined[3] = 3;
    joined[5] = 0x10;
    got = mp3_decode_buf(joined, len, big, &pcm, &cut);
    assert(pcm && got == n && !cut && !memcmp(pcm, all, n * sizeof(int16_t)));
    free(pcm);
    /* The file behind zeros that put its first frames across the first window's end: every sample, as without
     * them. The ID3 tag is behind the zeros too, so it's searched, not skipped. */
    static uint8_t padded[64 * 1024];
    for (size_t zeros = MP3_DECODE_WINDOW - 400; zeros <= MP3_DECODE_WINDOW + 16; zeros++) {
        memset(padded, 0, zeros);
        memcpy(padded + zeros, mp3, len);
        got = mp3_decode_buf(padded, zeros + len, big, &pcm, &cut);
        assert(pcm && got == n && !memcmp(pcm, all, n * sizeof(int16_t)));
        free(pcm);
    }
    /* Its first two frames alone (a 381-byte chime, tag included), likewise. */
    const size_t chime = 45 + 192 + 144;
    int16_t *alone;
    size_t two = mp3_decode_buf(mp3, chime, big, &alone, &cut);
    assert(alone && two > 0);
    for (size_t zeros = MP3_DECODE_WINDOW - 600; zeros <= MP3_DECODE_WINDOW + 16; zeros++) {
        memset(padded, 0, zeros);
        memcpy(padded + zeros, mp3, chime);
        got = mp3_decode_buf(padded, zeros + chime, big, &pcm, &cut);
        assert(pcm && got == two && !memcmp(pcm, alone, two * sizeof(int16_t)));
        free(pcm);
    }
    free(alone);
    /* An ID3v2 tag larger than MP3_DECODE_JUNK_MAX (cover art) is skipped by its size, not searched. */
    const size_t tag = 40 * 1024;
    memcpy(padded, mp3, 10);
    padded[6] = (uint8_t)(((tag - 10) >> 21) & 0x7f);
    padded[7] = (uint8_t)(((tag - 10) >> 14) & 0x7f);
    padded[8] = (uint8_t)(((tag - 10) >> 7) & 0x7f);
    padded[9] = (uint8_t)((tag - 10) & 0x7f);
    memcpy(padded + 10, mp3 + 10, 35);
    memset(padded + 45, 0, tag - 45);
    memcpy(padded + tag, mp3 + 45, len - 45);
    got = mp3_decode_buf(padded, tag + len - 45, big, &pcm, &cut);
    assert(pcm && got == n && !memcmp(pcm, all, n * sizeof(int16_t)));
    free(pcm);
    /* The real file again, all its calls inside the window too. */
    widest = 0;
    got = mp3_decode_buf(mp3, len, big, &pcm, &cut);
    assert(pcm && got == n && widest <= MP3_DECODE_WINDOW);
    free(pcm);
    /* A deadline stops it between frames, cut (the fake clock moves 1 ms a look). */
    got = mp3_decode_buf(mp3, len, big, &pcm, &cut, clock_us + 3000);
    assert(pcm && got < n && cut);
    free(pcm);
    /* Out of memory, any of its four allocations: no buffer at all. */
    for (fail_alloc = 1; fail_alloc <= 4; fail_alloc++) {
        allocs = 0;
        got = mp3_decode_buf(mp3, len, big, &pcm, &cut);
        assert(!pcm && !got);
    }
    free(all);
    puts("mp3 decode: ok");
    return 0;
}
'''
        (out / 'decode.cpp').write_text(code)
        cc = shlex.split(os.environ.get('CC', 'cc'))
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        sanitizers = sanitizer_flags('-fno-sanitize-recover=undefined')
        steps = [
            # minimp3's own decode_frame under another name, so the harness's wrapper sees every call.
            [*cc, '-std=c11', '-O1', '-w', *sanitizers, '-Dmp3dec_decode_frame=real_mp3dec_decode_frame',
             '-I', str(out / 'canary'),
             '-c', str(ROOT / 'components/minimp3/src/minimp3.c'), '-o', str(out / 'minimp3.o')],
            # The fake ESP_LOGI drops its arguments.
            [*cxx, '-std=gnu++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-but-set-variable', *sanitizers,
             '-I', str(ROOT / 'components/minimp3/include'),
             str(out / 'decode.cpp'), str(out / 'minimp3.o'), '-o', str(out / 'decode')],
        ]
        for step in steps:
            result = subprocess.run(step, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'decode'

    def test_the_8khz_frame_is_the_mixed_block_case(self):
        # MPEG-2.5 (version bits 00), Layer III, 8 kb/s at 8 kHz, stereo; each channel's side info sets window
        # switching, block type 2 (short) and the mixed-block flag.
        frame = self.frame_8khz_mixed()
        self.assertEqual((len(frame), frame[:4].hex()), (72, 'ffe31800'))
        bits = ''.join(format(b, '08b') for b in frame[4:21])
        at = 10
        for _ in range(2):
            at += 12 + 9 + 8 + 9
            self.assertEqual(bits[at:at + 4], '1101')
            at += 4 + 10 + 9 + 2

    def test_cut_only_when_samples_are_left_out_8khz_refused_and_each_search_bounded(self):
        # Also: test_reply.mp3 with an ID3v1 tag appended decodes to the same samples as without it.
        result = subprocess.run([str(self.binary), str(ROOT / 'components/muse/test_reply.mp3'),
                                 str(self.files / '8khz.mp3'), str(self.files / 'headers.mp3'),
                                 str(self.files / 'headers8k.mp3')],
                                capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('mp3 decode: ok', result.stdout)
