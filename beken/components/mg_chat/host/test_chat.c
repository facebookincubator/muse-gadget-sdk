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

/* Host check for core/mgch_core.c: voice notes and typed turns against fake daemon requests. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "mgch_core.h"

static int fails;
#define CHECK(c, what)                                                                     \
	do {                                                                               \
		if (!(c)) {                                                                \
			printf("FAIL %s:%d %s (%s)\n", __FILE__, __LINE__, #c, what);      \
			fails++;                                                           \
		} else {                                                                   \
			printf("  %-90s ok\n", what);                                      \
		}                                                                          \
	} while (0)

static uint32_t T = 1000;
typedef struct {
	int64_t id;
	char verb[8], path[64];
	char *body;
	size_t len;
	bool end, canceled;
	bool app_id, request_id;   /* the headers carried x-app-id: hatch-web and an x-request-id */
} req_t;
static req_t R[64];
static int nr;
static bool SEND_FAIL;
static int ev_n[8];
static char ev_text[8][2048];

static uint32_t f_now(void *c) { (void)c; return T; }
static int64_t f_open(void *c, const char *verb, const char *path, const char *const *h, const char *body, bool end)
{
	(void)c;
	req_t *r = &R[nr];
	memset(r, 0, sizeof(*r));
	for (; h && h[0] && h[1]; h += 2) {
		r->app_id |= !strcmp(h[0], "x-app-id") && !strcmp(h[1], "hatch-web");
		r->request_id |= !strcmp(h[0], "x-request-id") && !strncmp(h[1], "muse-", 5) && strlen(h[1]) == 22;
	}
	r->id = 100 + nr;
	snprintf(r->verb, sizeof(r->verb), "%s", verb);
	snprintf(r->path, sizeof(r->path), "%s", path);
	r->body = calloc(1, 2 << 20);
	if (body) { r->len = strlen(body); memcpy(r->body, body, r->len); }
	r->end = end;
	nr++;
	return r->id;
}
static req_t *by_id(int64_t id) { for (int i = 0; i < nr; i++) if (R[i].id == id) return &R[i]; return NULL; }
static req_t *by_path(const char *p) { for (int i = nr - 1; i >= 0; i--) if (!strcmp(R[i].path, p)) return &R[i]; return NULL; }
static bool f_send(void *c, int64_t id, const void *d, size_t n, bool end)
{
	(void)c;
	req_t *r = by_id(id);
	if (!r || SEND_FAIL || r->end) return false;
	memcpy(r->body + r->len, d, n);
	r->len += n;
	r->end = end;
	return true;
}
static void f_cancel(void *c, int64_t id) { (void)c; req_t *r = by_id(id); if (r) r->canceled = true; }
static const char *NODE = "gadget-9f5383";
static const char *f_node(void *c) { (void)c; return NODE; }
static void f_event(void *c, mgch_ev_t ev, const char *text) { (void)c; ev_n[ev]++; snprintf(ev_text[ev], sizeof(ev_text[ev]), "%s", text); }
static void f_log(void *c, char l, const char *line) { (void)c; if (getenv("V")) printf("    [%c] %s\n", l, line); }

static void line(int64_t id, const char *json)
{
	char b[4096];
	int n = snprintf(b, sizeof(b), "%s\n", json);
	mgch_on_frame(id, 0, (const uint8_t *)b, (size_t)n, false);
}
static void reset_events(void) { memset(ev_n, 0, sizeof(ev_n)); memset(ev_text, 0, sizeof(ev_text)); }

static size_t b64dec(const char *in, size_t n, uint8_t *out)
{
	static int8_t T6[256];
	static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	for (int i = 0; i < 256; i++) T6[i] = -1;
	for (int i = 0; i < 64; i++) T6[(uint8_t)A[i]] = (int8_t)i;
	size_t o = 0;
	uint32_t v = 0;
	int bits = 0;
	for (size_t i = 0; i < n && in[i] != '='; i++) {
		int8_t x = T6[(uint8_t)in[i]];
		if (x < 0) continue;
		v = v << 6 | (uint32_t)x;
		bits += 6;
		if (bits >= 8) { bits -= 8; out[o++] = (uint8_t)(v >> bits); }
	}
	return o;
}

int main(void)
{
	mgch_ops_t ops = {NULL, f_now, f_open, f_send, f_cancel, f_node, f_event, f_log, malloc, free, NULL};
	mgch_init(&ops);

	/* no node id: neither a voice note nor a typed turn opens a request (not even /chat/subscribe), and an open
	 * subscription stays */
	char head[256];
	CHECK(!mgch_note_head(head, sizeof(head), "") && !mgch_note_head(head, sizeof(head), NULL) &&
		      !mgch_note_head(head, sizeof(head), "\"\\"),
	      "note head refuses an empty or invalid node id");
	NODE = "";
	reset_events();
	int reqs_before = nr;
	CHECK(!mgch_note_begin() && !mgch_text("hi") && nr == reqs_before && ev_n[MGCH_EV_ERROR] == 2 &&
		      !strcmp(ev_text[MGCH_EV_ERROR], "CAN'T REACH MUSE") && !mgch_busy(),
	      "no node id with no subscription: nothing goes out, both turns fail CAN'T REACH MUSE");
	NODE = "gadget-9f5383";

	/* a voice note: 1.23 s of audio in 10 ms frames */
	CHECK(mgch_note_begin(), "note begin: the subscription and the chat request open");
	req_t *sub = by_path("/chat/subscribe"), *chat = by_path("/chat/stream");
	CHECK(sub && sub->end && !strcmp(sub->body, "{}") && chat && !chat->end, "POST /chat/subscribe {} (whole), POST /chat/stream left open");
	static int16_t pcm[160];
	static uint8_t all[MGCH_NOTE_MAX_BYTES];
	size_t alln = 0;
	for (int f = 0; f < 123; f++) {
		for (int i = 0; i < 160; i++) pcm[i] = (int16_t)(f * 160 + i);
		memcpy(all + alln, pcm, sizeof(pcm));
		alln += sizeof(pcm);
		mgch_note_audio(pcm, 160);
	}
	size_t before = chat->len;
	mgch_note_end(true);
	CHECK(chat->end && chat->len > before, "the release: the rest and the tail, end_body");
	/* the body: the head, base64 of a WAV, the tail; valid JSON */
	size_t hl = mgch_note_head(head, sizeof(head), "gadget-9f5383");
	cJSON *j = cJSON_ParseWithLength(chat->body, chat->len);
	const cJSON *items = cJSON_GetObjectItem(j, "items");
	const cJSON *it = cJSON_GetArrayItem(items, 0);
	const char *b64 = cJSON_GetStringValue(cJSON_GetObjectItem(it, "data_base64"));
	CHECK(!memcmp(chat->body, head, hl) && j && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "node_id")), "gadget-9f5383") &&
		      !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "message")), "") &&
		      !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(it, "mime_type")), "audio/wav") && b64,
	      "the body is the phone app's voice note: node_id at the top, an empty message, a WAV file item");
	static uint8_t wav[MGCH_NOTE_MAX_BYTES + 64];
	size_t wn = b64 ? b64dec(b64, strlen(b64), wav) : 0;
	uint8_t hdr[MGCH_WAV_HEADER];
	mgch_wav_header(hdr, 16000);
	CHECK(wn == MGCH_WAV_HEADER + alln && !memcmp(wav, hdr, MGCH_WAV_HEADER) && !memcmp(wav + MGCH_WAV_HEADER, all, alln) &&
		      !memcmp(wav, "RIFF", 4) && wav[24] == 0x80 && wav[25] == 0x3e,
	      "...its base64 decodes to the streaming WAV header (16 kHz mono 16-bit) and every sample, in order");
	cJSON_Delete(j);
	/* the ack, then the reply on the subscription */
	reset_events();
	const char *ack = "{\"result\":{\"message_id\":\"u1\",\"reply_to_message_id\":\"\"}}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	CHECK(ev_n[MGCH_EV_SENT] == 1, "the chat/stream ack: sent");
	line(sub->id, "{\"type\":\"ack\"}");
	line(sub->id, "{\"type\":\"event\",\"seq\":5,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"x9\",\"reply_to_message_id\":\"other\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":6,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"x9\",\"text\":\"not ours\"}}");
	CHECK(ev_n[MGCH_EV_REPLY] == 0, "a reply to someone else's message: not this turn's");
	line(sub->id, "{\"type\":\"event\",\"seq\":7,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"a1\",\"reply_to_message_id\":\"u1\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":8,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"a1\",\"text\":\"Hello \"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":8,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"a1\",\"text\":\"Hello \"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":9,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"a1\",\"text\":\"there.\"}}");
	CHECK(ev_n[MGCH_EV_REPLY] == 2 && !strcmp(ev_text[MGCH_EV_REPLY], "Hello there."), "our reply's text, a repeated seq dropped");
	line(sub->id, "{\"type\":\"event\",\"seq\":10,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"a1\",\"display_text\":\"Hello there.\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "Hello there.") && !mgch_busy(), "...settled: done with the whole text");
	NODE = "";
	reset_events();
	reqs_before = nr;
	CHECK(!mgch_note_begin() && !mgch_text("hi") && nr == reqs_before && !sub->canceled && ev_n[MGCH_EV_ERROR] == 2,
	      "no node id with a subscription open: nothing goes out, subscription stays");
	NODE = "gadget-9f5383";

	/* a typed turn: one whole JSON body; the reply split in an event line across frames */
	reset_events();
	CHECK(mgch_text("what's the weather"), "a typed turn");
	chat = by_path("/chat/stream");
	j = cJSON_ParseWithLength(chat->body, chat->len);
	CHECK(chat->end && j && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "message")), "what's the weather") &&
		      !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "output_modality")), "text") && !cJSON_GetObjectItem(j, "chat_context") &&
		      by_path("/chat/subscribe") == sub,
	      "...POST /chat/stream {node_id, message, output_modality} whole; the same subscription");
	cJSON_Delete(j);
	ack = "{\"message_id\":\"u2\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":11,\"event\":\"message.assistant\",\"payload\":{\"id\":\"a2\",\"reply_to_message_id\":"
		      "\"u2\",\"content\":\"deep\",\"x\":[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]}}");
	CHECK(ev_n[MGCH_EV_REPLY] == 0, "an event line nested 18 deep: skipped before the parse");
	const char *ev = "{\"type\":\"event\",\"seq\":11,\"event\":\"message.assistant\",\"payload\":{\"id\":\"a2\",\"reply_to_message_id\":\"u2\",\"content\":\"Sunny, 21 degrees.\"}}\n";
	mgch_on_frame(sub->id, 0, (const uint8_t *)ev, 40, false);
	mgch_on_frame(sub->id, 0, (const uint8_t *)ev + 40, strlen(ev) - 40, false);
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "Sunny, 21 degrees."), "...message.assistant whole, across two frames: done");

	/* two turns overlap: the first one's reply comes before the second one's ack */
	reset_events();
	mgch_text("first");
	mgch_text("second");
	chat = by_path("/chat/stream");
	line(sub->id, "{\"type\":\"event\",\"seq\":12,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"a5\",\"reply_to_message_id\":\"u3\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":13,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"a5\",\"text\":\"Old answer.\"}}");
	CHECK(ev_n[MGCH_EV_REPLY] == 0, "two turns: the first one's reply, before the second one's ack: held");
	ack = "{\"message_id\":\"u4\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":14,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"a5\",\"text\":\" More.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":15,\"event\":\"message.assistant\",\"payload\":{\"id\":\"a6\",\"reply_to_message_id\":\"u4\",\"content\":\"New answer.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "New answer.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "New answer."),
	      "...its ack names another message: that reply rejected, its later piece too; the second one's shown and done");
	/* this turn's own reply racing its ack: held, shown at the ack */
	reset_events();
	mgch_text("third");
	chat = by_path("/chat/stream");
	line(sub->id, "{\"type\":\"event\",\"seq\":16,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"a7\",\"reply_to_message_id\":\"u5\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":17,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"a7\",\"text\":\"Quick.\"}}");
	int held = ev_n[MGCH_EV_REPLY];
	ack = "{\"message_id\":\"u5\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	CHECK(held == 0 && ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Quick."), "a reply that races its own ack: held, then shown at the ack");
	mgch_cancel();
	/* a reply already known from the turn before: its late pieces, naming no parent, aren't the next turn's */
	reset_events();
	mgch_text("fifth");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u7\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":40,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"b1\",\"reply_to_message_id\":\"u7\"}}");
	mgch_text("sixth");
	chat = by_path("/chat/stream");
	line(sub->id, "{\"type\":\"event\",\"seq\":41,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"b1\",\"text\":\"Late.\"}}");
	/* one first seen naming no parent, held; a later event names another message: rejected at the ack */
	line(sub->id, "{\"type\":\"event\",\"seq\":42,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"b2\",\"text\":\"Stray.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":43,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"b2\",\"reply_to_message_id\":\"u7\"}}");
	ack = "{\"message_id\":\"u8\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	/* after the ack: one taken naming no parent, and a whole reply to it; then the first named as someone else's:
	 * both out of the turn, the reply shown cleared, and nothing of them settles it */
	line(sub->id, "{\"type\":\"event\",\"seq\":44,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"b3\",\"text\":\"Odd.\"}}");
	int odd = ev_n[MGCH_EV_REPLY];
	line(sub->id, "{\"type\":\"event\",\"seq\":45,\"event\":\"message.assistant\",\"payload\":{\"id\":\"b5\",\"reply_to_message_id\":\"b3\",\"content\":\"Follow-up.\"}}");
	int follow = ev_n[MGCH_EV_REPLY];
	line(sub->id, "{\"type\":\"event\",\"seq\":46,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"b3\",\"reply_to_message_id\":\"u7\"}}");
	CHECK(odd == 1 && follow == 2 && ev_n[MGCH_EV_REPLY] == 3 && !strcmp(ev_text[MGCH_EV_REPLY], ""),
	      "a reply taken naming no parent, a reply to it, then the first named another's: both out, reply cleared");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_DONE] == 0 && mgch_busy(), "...the reply to it doesn't settle the turn");
	line(sub->id, "{\"type\":\"event\",\"seq\":47,\"event\":\"message.assistant\",\"payload\":{\"id\":\"b4\",\"reply_to_message_id\":\"u8\",\"content\":\"Right one.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 4 && ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "Right one."),
	      "the turn before's reply, a held one and a taken one later named another's: none is this turn's answer");
	/* the reject list full: a piece naming no parent, of a message not seen, isn't taken */
	reset_events();
	mgch_text("fourth");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u6\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	char ln[256];
	for (int i = 0; i < 9; i++) {
		snprintf(ln, sizeof(ln), "{\"type\":\"event\",\"seq\":%d,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"x%d\","
			 "\"reply_to_message_id\":\"elsewhere\"}}", 48 + i, i);
		line(sub->id, ln);
	}
	line(sub->id, "{\"type\":\"event\",\"seq\":57,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"y1\",\"text\":\"stray\"}}");
	CHECK(ev_n[MGCH_EV_REPLY] == 0, "nine replies to other messages, then a parentless piece of an unseen one: not this turn's");
	line(sub->id, "{\"type\":\"event\",\"seq\":58,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"y2\",\"reply_to_message_id\":\"u6\",\"text\":\"Ours.\"}}");
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Ours."), "...a reply naming this turn's message still is");
	mgch_cancel();
	/* before the ack: one held naming no parent, a reply naming the message the ack will name, and a reply to the
	 * first; then the first names a parent too long to keep: it goes with the reply to it, nothing shows before the
	 * ack, and the reply to this turn's message stays held and is its answer */
	reset_events();
	mgch_text("seventh");
	chat = by_path("/chat/stream");
	line(sub->id, "{\"type\":\"event\",\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"c1\",\"text\":\"Held.\"}}");
	line(sub->id, "{\"type\":\"event\",\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"c2\",\"reply_to_message_id\":"
		      "\"u10\",\"text\":\"Answer.\"}}");
	line(sub->id, "{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"id\":\"c3\",\"reply_to_message_id\":\"c1\","
		      "\"content\":\"Aside.\"}}");
	char longp[81], ev80[256];
	memset(longp, 'p', 80);
	longp[80] = 0;
	snprintf(ev80, sizeof(ev80), "{\"type\":\"event\",\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"c1\","
		 "\"reply_to_message_id\":\"%s\"}}", longp);
	line(sub->id, ev80);
	CHECK(ev_n[MGCH_EV_REPLY] == 0, "before the ack, a held reply names a parent too long to keep: nothing shown");
	ack = "{\"message_id\":\"u10\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Answer."),
	      "...at the ack, the reply naming this turn's message shows; the dropped one and the reply to it don't");
	line(sub->id, "{\"type\":\"event\",\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"c2\",\"display_text\":\"Answer.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "Answer."), "...and settles the turn");

	/* failures */
	reset_events();
	mgch_note_begin();
	chat = by_path("/chat/stream");
	mgch_note_audio(pcm, 160);
	mgch_note_end(true);
	CHECK(ev_n[MGCH_EV_ERROR] == 1 && !strcmp(ev_text[MGCH_EV_ERROR], "DIDN'T CATCH THAT") && chat->canceled, "a 10 ms note: didn't catch that, its request canceled");
	reset_events();
	mgch_text("hi");
	chat = by_path("/chat/stream");
	mgch_on_frame(chat->id, -1, NULL, 0, true);
	CHECK(ev_n[MGCH_EV_ERROR] == 1 && !strcmp(ev_text[MGCH_EV_ERROR], "CAN'T REACH MUSE"), "the session ends under it: can't reach Muse");
	/* the subscription ends mid-turn, a reply part way: it can't come, the turn ends at once */
	reset_events();
	mgch_text("hi");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u9\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":59,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"a9\",\"reply_to_message_id\":\"u9\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":60,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"a9\",\"text\":\"Part\"}}");
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Part"), "a reply part way");
	mgch_on_frame(sub->id, -1, NULL, 0, true);
	CHECK(ev_n[MGCH_EV_ERROR] == 1 && !strcmp(ev_text[MGCH_EV_ERROR], "CAN'T REACH MUSE") && !mgch_busy(),
	      "the subscription ends mid-turn, a reply part way: can't reach Muse at once");
	/* the subscription ends: the next turn opens another */
	mgch_on_frame(sub->id, -1, NULL, 0, true);
	int before_n = nr;
	mgch_text("again");
	CHECK(by_path("/chat/subscribe") != sub && nr == before_n + 2, "the subscription ended: the next turn opens a new one");
	mgch_cancel();
	/* interleaved numbering on the reopened subscription: message rows keep the chat's own sequence, apart
	 * from live status and delta events, and both counters reset on ensure_sub */
	sub = by_path("/chat/subscribe");
	reset_events();
	mgch_text("row below live");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u11\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":10,\"event\":\"agent.status\",\"payload\":{\"activity_code\":\"idle\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":7,\"event\":\"message.assistant\",\"payload\":{\"id\":\"r1\","
		      "\"reply_to_message_id\":\"u11\",\"content\":\"Row below live.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":7,\"event\":\"message.assistant\",\"payload\":{\"id\":\"r1dup\","
		      "\"reply_to_message_id\":\"u11\",\"content\":\"Duplicate row.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":6,\"event\":\"message.assistant\",\"payload\":{\"id\":\"r1old\","
		      "\"reply_to_message_id\":\"u11\",\"content\":\"Older row.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "Row below live.") &&
		      !mgch_busy(),
	      "interleaved seq: message.assistant at seq 7 after live seq 10 completes; replay/older row dropped");
	reset_events();
	mgch_text("row above live");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u12\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":99,\"event\":\"message.user\",\"payload\":{\"id\":\"u12\",\"content\":\"row above live\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":100,\"event\":\"message.assistant\",\"payload\":{\"id\":\"r2\","
		      "\"reply_to_message_id\":\"u12\",\"content\":\"First.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":11,\"event\":\"agent.status\",\"payload\":{\"activity_code\":\"thinking\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "interleaved seq: row at seq 100 still lets agent.status at seq 11 hold the turn open");
	line(sub->id, "{\"type\":\"event\",\"seq\":12,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"r3\",\"reply_to_message_id\":\"u12\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":13,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"r3\",\"text\":\"Second \"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":13,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"r3\",\"text\":\"Second \"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":14,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"r3\",\"text\":\"part.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":15,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"r3\",\"display_text\":\"Second part.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":16,\"event\":\"agent.status\",\"payload\":{\"activity_code\":\"idle\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 3 && ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "Second part.") &&
		      !mgch_busy(),
	      "interleaved seq: live deltas at seq 12-15 after row seq 100 stream and finish the reply");
	/* another client's message.user at seq 7 arrives first, then our reply's message.assistant at seq 6 */
	mgch_on_frame(sub->id, -1, NULL, 0, true);
	reset_events();
	mgch_text("other client message.user first");
	sub = by_path("/chat/subscribe");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u13\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":7,\"event\":\"message.user\",\"payload\":{\"id\":\"other-u\",\"content\":\"elsewhere\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":6,\"event\":\"message.assistant\",\"payload\":{\"id\":\"r4\","
		      "\"reply_to_message_id\":\"u13\",\"content\":\"Our reply.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Our reply.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Our reply.") && !mgch_busy(),
	      "message.user at seq 7 before reply message.assistant at seq 6: reply shown and completes");
	/* another device's message.user while an acknowledged note waits: parentless deltas for a new id aren't
	 * taken, then the note's own reply naming the note plays and completes */
	reset_events();
	CHECK(mgch_note_begin(), "note waiting alongside another device's message");
	chat = by_path("/chat/stream");
	for (int f = 0; f < 40; f++) {
		mgch_note_audio(pcm, 160);
	}
	mgch_note_end(true);
	ack = "{\"message_id\":\"u14\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":8,\"event\":\"message.user\",\"payload\":{\"id\":\"other-u2\",\"content\":\"elsewhere\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":20,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"other-a1\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":21,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"other-a1\",\"text\":\"Other answer.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":22,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"other-a1\",\"display_text\":\"Other answer.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "after another message's message.user, parentless deltas for a new id: no reply taken");
	line(sub->id, "{\"type\":\"event\",\"seq\":23,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"r5\",\"reply_to_message_id\":\"u14\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":24,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"r5\",\"text\":\"Note answer.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":25,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"r5\",\"display_text\":\"Note answer.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Note answer.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Note answer.") && !mgch_busy(),
	      "...then the note's own reply naming the note: shown and completes");
	/* same race when the other device's message.user arrives before the ack */
	reset_events();
	CHECK(mgch_note_begin(), "note waiting when another device's message.user arrives before the ack");
	chat = by_path("/chat/stream");
	for (int f = 0; f < 40; f++) {
		mgch_note_audio(pcm, 160);
	}
	mgch_note_end(true);
	line(sub->id, "{\"type\":\"event\",\"seq\":9,\"event\":\"message.user\",\"payload\":{\"id\":\"other-u3\",\"content\":\"elsewhere\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":26,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"other-a2\",\"text\":\"Early other.\"}}");
	ack = "{\"message_id\":\"u15\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":27,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"other-a3\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":28,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"other-a3\",\"text\":\"Other answer.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":29,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"other-a3\",\"display_text\":\"Other answer.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":30,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"other-a2\",\"display_text\":\"Early other.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "pre-ack other message.user, then parentless deltas before and after ack: no reply taken");
	line(sub->id, "{\"type\":\"event\",\"seq\":31,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"r6\",\"reply_to_message_id\":\"u15\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":32,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"r6\",\"text\":\"Second note answer.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":33,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"r6\",\"display_text\":\"Second note answer.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Second note answer.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Second note answer.") && !mgch_busy(),
	      "...then the note's own reply naming the note: shown and completes");
	/* user-row sequence dedupe: a replay of our own earlier message.user after another device's row must not
	 * reopen parentless binding, and user-row seq must not move the assistant-row or live counters */
	reset_events();
	mgch_text("replayed own user row");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u16\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":90,\"event\":\"message.user\",\"payload\":{\"id\":\"u16\",\"content\":\"replayed own user row\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":100,\"event\":\"agent.status\",\"payload\":{\"activity_code\":\"thinking\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":91,\"event\":\"message.user\",\"payload\":{\"id\":\"other-u4\",\"content\":\"elsewhere\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":90,\"event\":\"message.user\",\"payload\":{\"id\":\"u16\",\"content\":\"replayed own user row\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":40,\"event\":\"message.assistant\",\"payload\":{\"id\":\"other-a4\",\"display_text\":\"For the other device.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "replayed own message.user after another device's row: parentless reply stays gated");
	line(sub->id, "{\"type\":\"event\",\"seq\":50,\"event\":\"message.assistant\",\"payload\":{\"id\":\"r7\","
		      "\"reply_to_message_id\":\"u16\",\"display_text\":\"Our named reply.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":101,\"event\":\"agent.status\",\"payload\":{\"activity_code\":\"idle\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Our named reply.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Our named reply.") && !mgch_busy(),
	      "...and our named assistant row below user seq completes");
	/* same replay before the ack: pre_user stays on the other device's row */
	reset_events();
	mgch_text("pre-ack replayed user row");
	chat = by_path("/chat/stream");
	line(sub->id, "{\"type\":\"event\",\"seq\":95,\"event\":\"message.user\",\"payload\":{\"id\":\"u17\",\"content\":\"pre-ack replayed user row\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":96,\"event\":\"message.user\",\"payload\":{\"id\":\"other-u5\",\"content\":\"elsewhere\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":95,\"event\":\"message.user\",\"payload\":{\"id\":\"u17\",\"content\":\"pre-ack replayed user row\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":102,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"other-a5\",\"text\":\"Other pre-ack.\"}}");
	ack = "{\"message_id\":\"u17\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":102,\"event\":\"message.assistant\",\"payload\":{\"id\":\"other-a6\",\"display_text\":\"Other post-ack.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "pre-ack replayed own message.user after another device's row: parentless replies stay gated");
	mgch_cancel();
	/* reopening the subscription resets last_user_seq alongside the other counters */
	mgch_on_frame(sub->id, -1, NULL, 0, true);
	reset_events();
	mgch_text("user seq reset");
	sub = by_path("/chat/subscribe");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u18\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":1,\"event\":\"message.user\",\"payload\":{\"id\":\"other-u6\",\"content\":\"elsewhere\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":2,\"event\":\"message.assistant\",\"payload\":{\"id\":\"other-a7\",\"display_text\":\"Stray after reopen.\"}}");
	T += MGCH_SETTLE_MS + 10;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "reopened subscription resets user-row seq: low-seq other message.user gates parentless reply");
	mgch_cancel();
	/* final-row authority: a populated message.assistant after an empty delta.message_done fills in the reply
	 * (linux/tests/test_send_and_wait.py:220-233) */
	reset_events();
	mgch_text("empty done then late row");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u19\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":10,\"event\":\"message.user\",\"payload\":{\"id\":\"u19\",\"content\":\"empty done then late row\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":10,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"fr1\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":11,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"fr1\",\"display_text\":\"\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":12,\"event\":\"task.status\",\"payload\":{\"status\":\"completed\"}}");
	T += 300;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "empty delta.message_done and task completed: turn stays open for late final row");
	line(sub->id, "{\"type\":\"event\",\"seq\":11,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"fr1\",\"display_text\":\"Late text.\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Late text.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Late text.") && !mgch_busy(),
	      "...populated message.assistant after empty done sets reply and completes");
	/* final-row authority: structured transcript fallback reads only this message's assistant text
	 * (linux/tests/test_muse_turn.py:231-238) */
	reset_events();
	mgch_text("structured transcript");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u20\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":13,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"tr1\","
		      "\"reply_to_message_id\":\"u20\",\"transcript\":{\"messages\":["
		      "{\"id\":\"tr0\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"Prior answer\"}]},"
		      "{\"id\":\"tr1\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"Current answer\"}]}]}}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Current answer") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Current answer") && !mgch_busy(),
	      "transcript-only delta.message_done reads this message's own assistant text");
	/* final-row authority: same-byte-length correction on done and on a later message.assistant;
	 * stale delta.text_append after done is ignored */
	reset_events();
	mgch_text("same length correction");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u21\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":14,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"cr1\",\"reply_to_message_id\":\"u21\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":15,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"cr1\",\"text\":\"Foar.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":16,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"cr1\",\"display_text\":\"Four.\"}}");
	int after_done = ev_n[MGCH_EV_REPLY];
	bool done_corrected = !strcmp(ev_text[MGCH_EV_REPLY], "Four.");
	line(sub->id, "{\"type\":\"event\",\"seq\":12,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"cr1\",\"display_text\":\"Five.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":17,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"cr1\",\"text\":\" extra\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(after_done == 2 && done_corrected && ev_n[MGCH_EV_REPLY] == 3 && !strcmp(ev_text[MGCH_EV_REPLY], "Five.") &&
		      ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "Five.") && !mgch_busy(),
	      "same-byte-length corrections on done and message.assistant replace text; post-done delta ignored");
	/* transcript filtering (assistant role, text blocks joined with newline, non-matching id ignored),
	 * string transcript fallback, display_text_ready: false gate, and MGCH_TEXT_MAX bound */
	reset_events();
	mgch_text("transcript filtering");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u22\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":13,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"tf1\","
		      "\"reply_to_message_id\":\"u22\",\"display_text\":\"Draft\",\"display_text_ready\":false}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "unready message.assistant does not complete or show draft text");
	line(sub->id, "{\"type\":\"event\",\"seq\":14,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"tf1\","
		      "\"reply_to_message_id\":\"u22\",\"transcript\":{\"messages\":["
		      "{\"id\":\"tf1\",\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"Question\"}]},"
		      "{\"id\":\"tf1\",\"role\":\"tool\",\"content\":[{\"type\":\"text\",\"text\":\"Tool data\"}]},"
		      "{\"id\":\"tf0\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"Other\"}]},"
		      "{\"id\":\"tf1\",\"role\":\"assistant\",\"content\":["
		      "{\"type\":\"text\",\"text\":\"Hello.\"},"
		      "{\"type\":\"image\",\"text\":\"Do not read\"},"
		      "{\"type\":\"text\",\"text\":\"Goodbye.\"}]}]}}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Hello.\nGoodbye.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Hello.\nGoodbye.") && !mgch_busy(),
	      "structured transcript ignores user/tool/image/other-id blocks and joins assistant text");
	reset_events();
	mgch_text("transcript mismatch and string fallback");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u23\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":15,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"tm1\","
		      "\"reply_to_message_id\":\"u23\",\"transcript\":{\"messages\":["
		      "{\"id\":\"other-id\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"Not ours\"}]}]}}}");
	int after_mismatch = ev_n[MGCH_EV_REPLY];
	line(sub->id, "{\"type\":\"event\",\"seq\":16,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"tm1\","
		      "\"reply_to_message_id\":\"u23\",\"transcript\":\"String transcript.\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(after_mismatch == 0 && ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "String transcript.") &&
		      ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "String transcript.") && !mgch_busy(),
	      "structured transcript with no matching message id reads nothing; string transcript fills reply");
	reset_events();
	mgch_text("bounded transcript");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u24\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	char a1500[1501], b1500[1501], big_ev[3600];
	memset(a1500, 'a', 1500);
	a1500[1500] = 0;
	memset(b1500, 'b', 1500);
	b1500[1500] = 0;
	snprintf(big_ev, sizeof(big_ev),
		 "{\"type\":\"event\",\"seq\":17,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"tb1\","
		 "\"reply_to_message_id\":\"u24\",\"transcript\":{\"messages\":[{\"id\":\"tb1\",\"role\":\"assistant\","
		 "\"content\":[{\"type\":\"text\",\"text\":\"%s\"},{\"type\":\"text\",\"text\":\"%s\"}]}]}}}",
		 a1500, b1500);
	line(sub->id, big_ev);
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && ev_n[MGCH_EV_DONE] == 1 && strlen(ev_text[MGCH_EV_DONE]) == MGCH_TEXT_MAX - 1 &&
		      !memcmp(ev_text[MGCH_EV_DONE], a1500, 1500) && ev_text[MGCH_EV_DONE][1500] == '\n' &&
		      ev_text[MGCH_EV_DONE][MGCH_TEXT_MAX - 2] == 'b' && !mgch_busy(),
	      "oversized structured transcript is bounded to MGCH_TEXT_MAX - 1 bytes");
	/* canonical transcript rows: assistant-msg- row-id prefix stripped, commentary blocks skipped */
	reset_events();
	mgch_text("canonical reply without commentary");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u25\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":18,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"final\","
		      "\"reply_to_message_id\":\"u25\",\"transcript\":{\"messages\":["
		      "{\"id\":\"assistant-msg-early\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"Already said\"}]},"
		      "{\"id\":\"assistant-msg-final\",\"role\":\"assistant\",\"content\":["
		      "{\"type\":\"text\",\"recipient\":\"commentary\",\"text\":\"Hidden aside\"},"
		      "{\"type\":\"text\",\"recipient\":\"Commentary\",\"text\":\"Hidden mixed-case aside\"},"
		      "{\"type\":\"text\",\"text\":\"Final answer\"}]},"
		      "{\"id\":\"assistant-msg-after\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"Not this row\"}]}]}}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Final answer") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Final answer") && !mgch_busy(),
	      "canonical prefixed transcript reads only its own row without commentary");
	reset_events();
	mgch_text("canonical commentary only prefixed");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u26\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":19,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"tool\","
		      "\"reply_to_message_id\":\"u26\",\"transcript\":{\"messages\":["
		      "{\"id\":\"assistant-msg-early\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"Already said\"}]},"
		      "{\"id\":\"assistant-msg-tool\",\"role\":\"assistant\",\"content\":["
		      "{\"type\":\"text\",\"recipient\":\"commentary\",\"text\":\"Hidden aside\"}]}]}}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "") && !mgch_busy(),
	      "canonical commentary-only prefixed row displays nothing and never reads another row");
	reset_events();
	mgch_text("commentary only bare id");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u27\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":20,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"tool2\","
		      "\"reply_to_message_id\":\"u27\",\"transcript\":{\"messages\":["
		      "{\"id\":\"tool2\",\"role\":\"assistant\",\"content\":["
		      "{\"type\":\"text\",\"recipient\":\"Commentary\",\"text\":\"Hidden aside\"}]}]}}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 1 && !strcmp(ev_text[MGCH_EV_DONE], "") && !mgch_busy(),
	      "commentary-only bare-id transcript block never displays");
	/* empty-string display_text or transcript blanks kept text without falling through; absent fields fall through */
	reset_events();
	mgch_text("empty display_text blanks reply");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u28\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":18,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"ed1\",\"reply_to_message_id\":\"u28\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":19,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"ed1\",\"text\":\"Streamed draft.\"}}");
	int ed_before = ev_n[MGCH_EV_REPLY];
	line(sub->id, "{\"type\":\"event\",\"seq\":20,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"ed1\","
		      "\"reply_to_message_id\":\"u28\",\"display_text\":\"\",\"transcript\":\"Fallback transcript.\",\"content\":\"Fallback content.\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ed_before == 1 && ev_n[MGCH_EV_REPLY] == 2 && !strcmp(ev_text[MGCH_EV_REPLY], "") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "") && !mgch_busy(),
	      "empty-string display_text blanks kept reply without falling through and completes empty");
	reset_events();
	mgch_text("empty transcript blanks reply");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u29\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":21,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"et1\",\"reply_to_message_id\":\"u29\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":22,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"et1\",\"text\":\"Streamed text.\"}}");
	int et_before = ev_n[MGCH_EV_REPLY];
	line(sub->id, "{\"type\":\"event\",\"seq\":21,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"et1\","
		      "\"reply_to_message_id\":\"u29\",\"transcript\":\"\",\"content\":\"Fallback content.\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(et_before == 1 && ev_n[MGCH_EV_REPLY] == 2 && !strcmp(ev_text[MGCH_EV_REPLY], "") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "") && !mgch_busy(),
	      "empty-string transcript blanks kept reply without falling through and completes empty");
	reset_events();
	mgch_text("absent final fields keep streamed deltas");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u30\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":23,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"af1\",\"reply_to_message_id\":\"u30\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":24,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"af1\",\"text\":\"Streamed answer.\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":25,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"af1\",\"reply_to_message_id\":\"u30\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Streamed answer.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Streamed answer.") && !mgch_busy(),
	      "absent display_text, transcript and content keep streamed deltas");
	reset_events();
	mgch_text("null display_text falls through to prefixed transcript");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u31\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":22,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"af2\","
		      "\"reply_to_message_id\":\"u31\",\"display_text\":null,\"transcript\":{\"messages\":["
		      "{\"id\":\"assistant-msg-af2\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"Null falls through\"}]}]},"
		      "\"content\":\"Ignored content\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Null falls through") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Null falls through") && !mgch_busy(),
	      "null display_text falls through to prefixed transcript");
	reset_events();
	mgch_text("absent display_text and transcript fall through to content");
	chat = by_path("/chat/stream");
	ack = "{\"message_id\":\"u32\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":23,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"af3\","
		      "\"reply_to_message_id\":\"u32\",\"content\":\"Content fallback.\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Content fallback.") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Content fallback.") && !mgch_busy(),
	      "absent display_text and transcript fall through to content");
	/* another client's row, then a reply's start naming no parent, before the ack: the ack declines it, and its
	 * finished row naming our message after the ack still makes it ours (esp32/tests/test_muse_chat_session.py,
	 * a_start_dropped_at_the_ack_named_ours_after_it) */
	mgch_on_frame(sub->id, -1, NULL, 0, true);
	reset_events();
	mgch_text("declined at the ack, named ours after it");
	sub = by_path("/chat/subscribe");
	chat = by_path("/chat/stream");
	line(sub->id, "{\"type\":\"event\",\"seq\":981,\"event\":\"message.user\",\"payload\":{\"message_id\":\"phone\",\"content\":\"Sent from the app\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":5,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"r\",\"text\":\"\"}}");
	ack = "{\"message_id\":\"note\",\"reply_to_message_id\":\"parent\"}";
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":980,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"r\","
		      "\"reply_to_message_id\":\"note\",\"content\":\"Noon\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 1 && !strcmp(ev_text[MGCH_EV_REPLY], "Noon") && ev_n[MGCH_EV_DONE] == 1 &&
		      !strcmp(ev_text[MGCH_EV_DONE], "Noon") && !mgch_busy(),
	      "a start after another client's row, declined at the ack: its row naming our message shows and completes");
	/* after the ack, another client's row and two starts naming no parent, then our own row: their later pieces
	 * naming none are still the other message's (a_declined_reply_stays_declined_after_our_row) */
	mgch_on_frame(sub->id, -1, NULL, 0, true);
	reset_events();
	mgch_text("declined stays declined after our row");
	sub = by_path("/chat/subscribe");
	chat = by_path("/chat/stream");
	mgch_on_frame(chat->id, 200, (const uint8_t *)ack, strlen(ack), true);
	line(sub->id, "{\"type\":\"event\",\"seq\":981,\"event\":\"message.user\",\"payload\":{\"message_id\":\"phone\",\"content\":\"Sent from the app\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":5,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"r\",\"text\":\"\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":6,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"q\",\"text\":\"\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":982,\"event\":\"message.user\",\"payload\":{\"message_id\":\"note\",\"content\":\"What time is it?\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":7,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"r\",\"text\":\"Phone answer\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":8,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"r\",\"text\":\"\"}}");
	line(sub->id, "{\"type\":\"event\",\"seq\":9,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"q\",\"text\":\"Another\"}}");
	T += MGCH_SETTLE_MS;
	mgch_tick();
	CHECK(ev_n[MGCH_EV_REPLY] == 0 && ev_n[MGCH_EV_DONE] == 0 && mgch_busy(),
	      "starts declined after another client's row: their pieces after our own row show nothing");
	mgch_cancel();
	bool hdrs = nr > 0;
	for (int i = 0; i < nr; i++) {
		hdrs &= R[i].app_id && R[i].request_id;
	}
	CHECK(hdrs, "every request carries x-app-id: hatch-web and an x-request-id");
	if (fails) {
		printf("%d checks failed\n", fails);
		return 1;
	}
	printf("PASS chat core\n");
	return 0;
}
