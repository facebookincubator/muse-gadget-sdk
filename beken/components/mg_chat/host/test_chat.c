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
static req_t R[32];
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
static const char *f_node(void *c) { (void)c; return "gadget-9f5383"; }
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
	char head[256];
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
