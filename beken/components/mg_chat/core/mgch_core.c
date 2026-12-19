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

/* Chat and voice notes over the gadget's own VM session (mgch_core.h). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "mgc_json.h"
#include "mgch_core.h"

#ifndef MG_PSRAM_BSS
#define MG_PSRAM_BSS   /* the board build places this state in PSRAM (the component's CMakeLists): no DMA reads it */
#endif

enum { P_IDLE = 0, P_RECORD, P_WAIT_ACK, P_WAIT_REPLY };

#define ID_MAX 80   /* a message id kept, with its NUL (the ESP32's) */

typedef struct {
	char id[ID_MAX];
	char parent[ID_MAX];     /* the message it replies to, as its first event named it ("" none) */
	bool pre_user_seen;      /* bound before the ack after a message.user (pre_user names which) */
	char pre_user[ID_MAX];
	bool done;
	size_t len;
	char *text;   /* MGCH_TEXT_MAX (into the turn's texts) */
} msg_t;

typedef struct {
	int64_t id;
	char *line;
	size_t len;
	bool overflow;
	int status;
} stream_t;

static struct {
	mgch_ops_t ops;
	bool inited;
	/* the subscription */
	stream_t sub;
	int64_t last_seq;
	int64_t last_row_seq;   /* message rows are numbered in the chat's own order, apart from live events */
	int64_t last_user_seq;  /* user rows keep their own order so a replay neither reopens parentless binding nor drops assistant rows */
	uint32_t sub_last_use;
	uint32_t subs_opened;
	/* the turn */
	int phase;
	bool typed;
	stream_t chat;
	uint8_t part[MGCH_PART_RAW + 4];   /* staged PCM (a multiple of 3 goes out; the rest carries) */
	size_t part_len;
	char *b64;                         /* one body chunk */
	uint32_t pcm_bytes, body_sent;
	bool chat_end_sent, acked;
	char user_ids[2][ID_MAX];
	char rejected[8][ID_MAX];   /* messages seen as someone else's (muse_chat_reject): their later events too */
	unsigned nrejected;
	/* messages taken for another's by the user row they followed (the ESP32's declined): their pieces naming no
	 * parent too, while an event naming our message still makes one ours */
	char declined[8][ID_MAX];
	unsigned ndeclined;
	bool rejected_full;      /* one more didn't fit either list: a message naming no parent is no longer taken (the ESP32's) */
	bool other_user;         /* another message's message.user arrived: a new message naming no parent isn't taken */
	bool pre_user_seen;      /* a message.user arrived before the ack: pre_user holds the newest one's id */
	char pre_user[ID_MAX];
	/* the earlier turns' messages on this subscription, theirs, rejected and declined (a ring that holds a whole
	 * turn's): their late events are never a later turn's */
	char retired[MGCH_MSGS_MAX + 16][ID_MAX];
	unsigned retired_at;
	msg_t msgs[MGCH_MSGS_MAX];
	int nmsgs;
	char *texts;
	bool agent_busy;
	uint32_t start_at, sent_at, last_event_at, last_content_at;
	/* counters */
	uint32_t turns, notes, texts_sent, replies, fails;
	char last_err[40];
} C MG_PSRAM_BSS;

static uint32_t now(void)
{
	return C.ops.now_ms ? C.ops.now_ms(C.ops.ctx) : 0;
}

static void say(char lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(char lvl, const char *fmt, ...)
{
	char line[200];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (C.ops.log) {
		C.ops.log(C.ops.ctx, lvl, line);
	}
}

static void *xalloc(size_t n)
{
	return C.ops.alloc ? C.ops.alloc(n) : malloc(n);
}

static void xfree(void *p)
{
	if (p) {
		if (C.ops.release) {
			C.ops.release(p);
		} else {
			free(p);
		}
	}
}

static void emit(mgch_ev_t ev, const char *text)
{
	if (C.ops.event) {
		C.ops.event(C.ops.ctx, ev, text ? text : "");
	}
}

static bool after(uint32_t at, uint32_t t)
{
	return (int32_t)(t - at) >= 0;
}

/* ---- the note's pieces ---- */

static void put_le(uint8_t *p, uint32_t v, int n)
{
	for (int i = 0; i < n; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}

void mgch_wav_header(uint8_t h[MGCH_WAV_HEADER], uint32_t rate)
{
	memcpy(h, "RIFF", 4);
	put_le(h + 4, 0xFFFFFFFFu, 4);
	memcpy(h + 8, "WAVEfmt ", 8);
	put_le(h + 16, 16, 4);
	put_le(h + 20, 1, 2);   /* PCM */
	put_le(h + 22, 1, 2);   /* mono */
	put_le(h + 24, rate, 4);
	put_le(h + 28, rate * 2, 4);
	put_le(h + 32, 2, 2);
	put_le(h + 34, 16, 2);
	memcpy(h + 36, "data", 4);
	put_le(h + 40, 0xFFFFFFFFu, 4);
}

size_t mgch_base64(const uint8_t *in, size_t n, char *out)
{
	static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char *o = out;
	size_t i = 0;
	for (; i + 2 < n; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8 | in[i + 2];
		*o++ = A[v >> 18];
		*o++ = A[v >> 12 & 63];
		*o++ = A[v >> 6 & 63];
		*o++ = A[v & 63];
	}
	if (i < n) {
		uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0);
		*o++ = A[v >> 18];
		*o++ = A[v >> 12 & 63];
		*o++ = i + 1 < n ? A[v >> 6 & 63] : '=';
		*o++ = '=';
	}
	return (size_t)(o - out);
}

#define NOTE_FIELDS                                                                                           \
	"\"message\":\"\",\"output_modality\":\"text\",\"items\":[{\"type\":\"file\",\"mime_type\":\"audio/wav\"," \
	"\"filename\":\"voice_note.wav\",\"data_base64\":\""

size_t mgch_note_head(char *out, size_t cap, const char *node)
{
	/* {"node_id":"<only a node id's own characters>", then the fields (the ESP32's muse_note_head) */
	size_t o = 0;
	const char *h = "{\"node_id\":\"";
	size_t hl = strlen(h), fl = sizeof(NOTE_FIELDS) - 1;
	if (cap < hl + 64 + 2 + fl + 1) {
		return 0;
	}
	memcpy(out, h, hl);
	o = hl;
	size_t k = 0;
	for (const char *c = node ? node : ""; *c && k < 64; c++) {
		char ch = *c;
		if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
		    ch == '.' || ch == ':') {
			out[o++] = ch;
			k++;
		}
	}
	if (!k) {
		return 0;   /* no node id: no turn goes under none */
	}
	out[o++] = '"';
	out[o++] = ',';
	memcpy(out + o, NOTE_FIELDS, fl);
	o += fl;
	out[o] = 0;
	return o;
}

bool mgch_page(const char *text, size_t *at, char *out, size_t cap, bool (*fits)(const char *page))
{
	size_t n = strlen(text), i = *at;
	while (i < n && (text[i] == ' ' || text[i] == '\n')) {
		i++;
	}
	if (i >= n || cap < 2) {
		*at = n;
		return false;
	}
	size_t max = cap - 1, take = n - i < max ? n - i : max;
	if (i + take < n) {
		size_t sp = take;
		while (sp > max / 2 && text[i + sp] != ' ' && text[i + sp] != '\n') {
			sp--;
		}
		if (sp > max / 2) {
			take = sp;   /* break at the space (else mid-word: a very long word) */
		}
	}
	size_t o = 0;
	for (size_t k = 0; k < take; k++) {
		char ch = text[i + k];
		out[o++] = ch == '\n' ? ' ' : ch;
	}
	out[o] = 0;
	while (fits && !fits(out)) {
		/* the eyes would cut it: a word less, or in a word too wide alone a character less (never inside one) */
		size_t k = o;
		while (k > 0 && out[k - 1] != ' ') {
			k--;
		}
		while (k > 0 && out[k - 1] == ' ') {
			k--;
		}
		if (k == 0) {
			k = o - 1;
			while (k > 0 && ((unsigned char)out[k] & 0xC0) == 0x80) {
				k--;
			}
			if (k == 0) {
				break;   /* its first character: as it is */
			}
		}
		o = k;
		out[o] = 0;
	}
	*at = i + o;
	return true;
}

/* ---- streams ---- */

static void stream_free(stream_t *s)
{
	xfree(s->line);
	memset(s, 0, sizeof(*s));
}

static bool stream_new(stream_t *s, int64_t id)
{
	stream_free(s);
	s->line = xalloc(MGCH_LINE_MAX);
	if (!s->line) {
		return false;
	}
	s->id = id;
	return true;
}

static bool retired(const char *id)
{
	for (size_t k = 0; k < sizeof(C.retired) / sizeof(C.retired[0]); k++) {
		if (C.retired[k][0] && !strcmp(C.retired[k], id)) {
			return true;
		}
	}
	return false;
}

static void retire(const char *id)
{
	if (id[0] && !retired(id)) {
		snprintf(C.retired[C.retired_at++ % (sizeof(C.retired) / sizeof(C.retired[0]))], ID_MAX, "%s", id);
	}
}

/* The turn's state (the buffers stay). Its messages are retired: their later events aren't the next turn's. */
static void turn_clear(void)
{
	if (C.chat.id && C.ops.cancel) {
		C.ops.cancel(C.ops.ctx, C.chat.id);
	}
	for (int i = 0; i < C.nmsgs; i++) {
		retire(C.msgs[i].id);
	}
	for (unsigned k = 0; k < C.nrejected; k++) {
		retire(C.rejected[k]);
	}
	for (unsigned k = 0; k < C.ndeclined; k++) {
		retire(C.declined[k]);
	}
	stream_free(&C.chat);
	C.phase = P_IDLE;
	C.typed = false;
	C.part_len = 0;
	C.pcm_bytes = C.body_sent = 0;
	C.chat_end_sent = C.acked = false;
	memset(C.user_ids, 0, sizeof(C.user_ids));
	memset(C.rejected, 0, sizeof(C.rejected));
	C.nrejected = 0;
	memset(C.declined, 0, sizeof(C.declined));
	C.ndeclined = 0;
	C.rejected_full = false;
	C.other_user = false;
	C.pre_user_seen = false;
	C.pre_user[0] = 0;
	memset(C.msgs, 0, sizeof(C.msgs));
	C.nmsgs = 0;
	C.agent_busy = false;
}

static void turn_fail(const char *why)
{
	say('W', "chat: turn failed: %s", why);
	snprintf(C.last_err, sizeof(C.last_err), "%s", why);
	C.fails++;
	turn_clear();
	emit(MGCH_EV_ERROR, why);
}

static const char *last_text(void);

static void turn_done(void)
{
	const char *last = last_text();
	say('I', "chat: turn done (%d messages, %u ms)", C.nmsgs, (unsigned)(now() - C.start_at));
	C.replies += C.nmsgs > 0;
	static MG_PSRAM_BSS char copy[MGCH_TEXT_MAX];
	snprintf(copy, sizeof(copy), "%s", last);
	turn_clear();
	emit(MGCH_EV_DONE, copy);
}

void mgch_init(const mgch_ops_t *ops)
{
	stream_free(&C.sub);
	stream_free(&C.chat);
	xfree(C.b64);
	xfree(C.texts);
	memset(&C, 0, sizeof(C));
	C.ops = *ops;
	C.inited = true;
}

static bool buffers(void)
{
	if (!C.b64) {
		C.b64 = xalloc(MGCH_PART_RAW / 3 * 4 + 64);
	}
	if (!C.texts) {
		C.texts = xalloc(MGCH_MSGS_MAX * MGCH_TEXT_MAX);
	}
	return C.b64 && C.texts;
}

/* Every request carries a fresh x-request-id and the app id the Muse server requires, as the ESP32's
 * muse_chat_link.c sends them. */
#define APP_ID "hatch-web"

static const char *request_id(char out[40])
{
	static uint32_t seq;
	uint32_t a = C.ops.random32 ? C.ops.random32(C.ops.ctx) : now(), b = C.ops.random32 ? C.ops.random32(C.ops.ctx) : ++seq;
	snprintf(out, 40, "muse-%08lx-%08lx", (unsigned long)a, (unsigned long)b);
	return out;
}

static bool ensure_sub(void)
{
	C.sub_last_use = now();
	if (C.sub.id) {
		return true;
	}
	char rid[40];
	const char *h[] = {"x-request-id", request_id(rid), "x-app-id", APP_ID, "content-type", "application/json",
			   "accept", "application/x-ndjson", NULL};
	int64_t id = C.ops.open(C.ops.ctx, "POST", "/chat/subscribe", h, "{}", true);
	if (!id) {
		return false;
	}
	if (!stream_new(&C.sub, id)) {
		C.ops.cancel(C.ops.ctx, id);
		return false;
	}
	C.last_seq = C.last_row_seq = C.last_user_seq = 0;
	memset(C.retired, 0, sizeof(C.retired));   /* a new subscription: the old one's messages don't come on it */
	C.retired_at = 0;
	C.subs_opened++;
	say('I', "chat: subscription open (request %lld)", (long long)id);
	return true;
}

static bool turn_start(bool typed, bool has_node)
{
	if (!C.inited) {
		return false;
	}
	if (C.phase != P_IDLE) {
		turn_clear();
	}
	if (!buffers()) {
		turn_fail("NO MEMORY");
		return false;
	}
	C.typed = typed;
	C.turns++;
	C.start_at = C.last_event_at = now();
	if (!has_node || !ensure_sub()) {
		turn_fail("CAN'T REACH MUSE");
		return false;
	}
	return true;
}

/* ---- the voice note ---- */

bool mgch_note_begin(void)
{
	if (!C.inited) {
		return false;
	}
	char head[256];
	size_t hl = mgch_note_head(head, sizeof(head), C.ops.node_id ? C.ops.node_id(C.ops.ctx) : "");
	if (!turn_start(false, hl != 0)) {
		return false;
	}
	char rid[40];
	const char *h[] = {"x-request-id", request_id(rid), "x-app-id", APP_ID, "content-type", "application/json",
			   "accept", "application/json", NULL};
	int64_t id = C.ops.open(C.ops.ctx, "POST", "/chat/stream", h, NULL, false);
	if (!id || !stream_new(&C.chat, id)) {
		if (id) {
			C.ops.cancel(C.ops.ctx, id);
		}
		turn_fail("CAN'T REACH MUSE");
		return false;
	}
	if (!C.ops.send(C.ops.ctx, id, head, hl, false)) {
		turn_fail("CAN'T REACH MUSE");
		return false;
	}
	C.body_sent = (uint32_t)hl;
	mgch_wav_header(C.part, MGCH_RATE);
	C.part_len = MGCH_WAV_HEADER;
	C.phase = P_RECORD;
	C.notes++;
	say('I', "chat: voice note: recording (request %lld)", (long long)id);
	return true;
}

/* Base64s the staged bytes (a multiple of 3 unless last) into one body chunk. */
static bool send_part(bool last)
{
	size_t n = last ? C.part_len : C.part_len / 3 * 3;
	size_t o = mgch_base64(C.part, n, C.b64);
	if (last) {
		memcpy(C.b64 + o, MGCH_NOTE_TAIL, sizeof(MGCH_NOTE_TAIL) - 1);
		o += sizeof(MGCH_NOTE_TAIL) - 1;
	}
	if (!C.ops.send(C.ops.ctx, C.chat.id, C.b64, o, last)) {
		return false;
	}
	C.body_sent += (uint32_t)o;
	memmove(C.part, C.part + n, C.part_len - n);
	C.part_len -= n;
	return true;
}

bool mgch_note_audio(const int16_t *pcm, size_t n)
{
	if (C.phase != P_RECORD) {
		return false;
	}
	const uint8_t *p = (const uint8_t *)pcm;
	size_t bytes = n * 2;
	while (bytes && C.pcm_bytes < MGCH_NOTE_MAX_BYTES) {
		size_t room = MGCH_PART_RAW - C.part_len, left = MGCH_NOTE_MAX_BYTES - C.pcm_bytes;
		size_t take = bytes < room ? bytes : room;
		take = take < left ? take : left;
		memcpy(C.part + C.part_len, p, take);
		C.part_len += take;
		C.pcm_bytes += (uint32_t)take;
		p += take;
		bytes -= take;
		if (C.part_len == MGCH_PART_RAW && !send_part(false)) {
			turn_fail("CAN'T REACH MUSE");
			return false;
		}
	}
	return C.pcm_bytes < MGCH_NOTE_MAX_BYTES;   /* full: the caller ends the turn, mgch_note_end sends it */
}

void mgch_note_end(bool keep)
{
	if (C.phase != P_RECORD) {
		return;
	}
	if (!keep) {
		say('I', "chat: voice note dropped (a tap or a cancel)");
		turn_clear();
		return;
	}
	if (C.pcm_bytes < MGCH_NOTE_MIN_BYTES) {
		turn_fail("DIDN'T CATCH THAT");   /* resets the half-sent request */
		return;
	}
	if (!send_part(true)) {
		turn_fail("CAN'T REACH MUSE");
		return;
	}
	C.chat_end_sent = true;
	C.sent_at = C.last_event_at = now();
	C.phase = P_WAIT_ACK;
	say('I', "chat: voice note: %u.%02u s, %u byte request", (unsigned)(C.pcm_bytes / (MGCH_RATE * 2)),
	    (unsigned)(C.pcm_bytes % (MGCH_RATE * 2) * 100 / (MGCH_RATE * 2)), (unsigned)C.body_sent);
}

/* ---- the typed turn ---- */

bool mgch_text(const char *text)
{
	if (!C.inited || !text || !*text) {
		return false;
	}
	const char *node = C.ops.node_id ? C.ops.node_id(C.ops.ctx) : "";
	if (!turn_start(true, node && node[0])) {
		return false;
	}
	cJSON *b = cJSON_CreateObject();
	char *json = NULL;
	if (b && cJSON_AddStringToObject(b, "node_id", node) && cJSON_AddStringToObject(b, "message", text) &&
	    cJSON_AddStringToObject(b, "output_modality", "text")) {
		json = cJSON_PrintUnformatted(b);
	}
	cJSON_Delete(b);
	char rid[40];
	const char *h[] = {"x-request-id", request_id(rid), "x-app-id", APP_ID, "content-type", "application/json",
			   "accept", "application/json", NULL};
	int64_t id = json ? C.ops.open(C.ops.ctx, "POST", "/chat/stream", h, json, true) : 0;
	size_t len = json ? strlen(json) : 0;
	cJSON_free(json);
	if (!id || !stream_new(&C.chat, id)) {
		if (id) {
			C.ops.cancel(C.ops.ctx, id);
		}
		turn_fail("CAN'T REACH MUSE");
		return false;
	}
	C.body_sent = (uint32_t)len;
	C.chat_end_sent = true;
	C.sent_at = C.last_event_at = now();
	C.phase = P_WAIT_ACK;
	C.texts_sent++;
	say('I', "chat: typed turn: %u bytes", (unsigned)len);
	return true;
}

void mgch_cancel(void)
{
	if (C.phase != P_IDLE) {
		say('I', "chat: turn canceled");
		turn_clear();
	}
}

/* ---- the reply ---- */

/* Muse's canonical transcript rows name an assistant message "assistant-msg-<id>", and an event's own id can carry
 * that form too: both name message <id>. The id a message is known by, whichever form names it (finding, binding,
 * finishing, rejecting and retiring it all use it); NULL for none (the prefix alone names no message). The ESP32's
 * muse_chat_message_key(). */
#define ROW_PREFIX "assistant-msg-"
static const char *message_key(const char *id)
{
	if (!id || !id[0]) {
		return NULL;
	}
	if (strncmp(id, ROW_PREFIX, sizeof(ROW_PREFIX) - 1)) {
		return id;
	}
	return id[sizeof(ROW_PREFIX) - 1] ? id + sizeof(ROW_PREFIX) - 1 : NULL;
}

/* The message a piece replies to, by its key ("" and the prefix alone as given: no parent, and no message). */
static const char *parent_of(const cJSON *payload)
{
	const char *parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "reply_to_message_id"));
	if (!parent) {
		parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "parent_message_id"));
	}
	const char *key = message_key(parent);
	return key ? key : parent;
}

static int find_msg(const char *id)
{
	for (int i = 0; i < C.nmsgs; i++) {
		if (!strcmp(C.msgs[i].id, id)) {
			return i;
		}
	}
	return -1;
}

static bool is_user_id(const char *id)
{
	return id && id[0] && (!strcmp(id, C.user_ids[0]) || !strcmp(id, C.user_ids[1]));
}

static bool listed(char (*ids)[ID_MAX], unsigned n, const char *id)
{
	for (unsigned k = 0; k < n; k++) {
		if (!strcmp(ids[k], id)) {
			return true;
		}
	}
	return false;
}

static void list_add(char (*ids)[ID_MAX], unsigned *n, const char *id)
{
	if (listed(ids, *n, id)) {
		return;
	}
	if (*n == 8 || strlen(id) >= ID_MAX) {
		C.rejected_full = true;
		return;
	}
	strcpy(ids[(*n)++], id);
}

static bool rejected(const char *id)
{
	return listed(C.rejected, C.nrejected, id);
}

static void reject(const char *id)
{
	list_add(C.rejected, &C.nrejected, id);
}

static bool declined(const char *id)
{
	return listed(C.declined, C.ndeclined, id);
}

/* Not rejected: a later event naming our message still makes it ours. */
static void decline(const char *id)
{
	list_add(C.declined, &C.ndeclined, id);
}

/* A reply to parent belongs to this turn: it names no parent, this turn's message, or one of the first n replies. */
static bool parent_ours(const char *parent, int n)
{
	if (!parent || !parent[0] || is_user_id(parent)) {
		return true;
	}
	for (int i = 0; i < n; i++) {
		if (!strcmp(C.msgs[i].id, parent)) {
			return true;
		}
	}
	return false;
}

/* Drops message drop (-1 none) with the replies to it, and the replies to those, each rejected with its later events;
 * with all (the ack named this turn's message) also every message whose parent isn't ours as bind_msg would take it
 * now (among the ones kept before it), or that followed another message's user row naming none: what came before the
 * ack judged it, so it is declined, and an event naming our message after the ack still makes it ours. The kept ones
 * move down in their order, their texts with them. Whether a dropped one had text. */
static bool keep_ours(int drop, bool all)
{
	bool text = false, gone[MGCH_MSGS_MAX] = {false};
	if (drop >= 0) {
		gone[drop] = true;
	}
	for (bool more = drop >= 0; more;) {   /* a reply may have come before the message it names */
		more = false;
		for (int i = 0; i < C.nmsgs; i++) {
			for (int j = 0; j < C.nmsgs && !gone[i] && C.msgs[i].parent[0]; j++) {
				if (gone[j] && !strcmp(C.msgs[i].parent, C.msgs[j].id)) {
					gone[i] = more = true;
				}
			}
		}
	}
	int k = 0;
	for (int i = 0; i < C.nmsgs; i++) {
		msg_t *m = &C.msgs[i];
		bool other_pre = !m->parent[0] && m->pre_user_seen && !is_user_id(m->pre_user);
		if (gone[i] || (all && (other_pre || !parent_ours(m->parent, k)))) {
			if (gone[i]) {
				reject(m->id);
			} else {
				decline(m->id);
			}
			text |= m->len > 0;
			continue;
		}
		if (k != i) {
			char *t = C.texts + k * MGCH_TEXT_MAX;
			memmove(t, m->text, MGCH_TEXT_MAX);
			C.msgs[k] = *m;
			C.msgs[k].text = t;
		}
		k++;
	}
	C.nmsgs = k;
	return text;
}

/* The last message with text, or "". */
static const char *last_text(void)
{
	for (int i = C.nmsgs - 1; i >= 0; i--) {
		if (C.msgs[i].len && C.msgs[i].text) {
			return C.msgs[i].text;
		}
	}
	return "";
}

/* Message i turned out someone else's after it was bound: out of the turn with the replies bound to it. After the ack,
 * when any of them was shown, the reply shown becomes what is left ("" none); before it nothing was shown, and the
 * others stay held for the ack to check (their parents may name the message it names). */
static void unbind(int i)
{
	say('I', "chat: a reply names another message after all: not this turn's");
	if (keep_ours(i, C.acked) && C.acked) {
		emit(MGCH_EV_REPLY, last_text());
	}
}

/* The message's index if it belongs to this turn, bound on first sight (bind_msg); else -1. Before the ack nothing
 * says which turn a reply is for: it is bound but held, and the ack keeps it or declines it (on_ack). An earlier
 * turn's message is never bound; one bound without a parent takes the first one a later event names, checked as the
 * first would have been. */
static int bind_msg(const char *id, const cJSON *payload)
{
	if (rejected(id) || retired(id)) {
		return -1;
	}
	const char *parent = parent_of(payload);
	int i = find_msg(id);
	if (parent && !strcmp(parent, id)) {
		/* a piece naming its own message as its parent continues one already taken; otherwise it's skipped (not
		 * rejected), and the message's later events decide whose it is */
		if (i < 0) {
			return -1;
		}
		parent = NULL;
	}
	if (i >= 0 && !C.msgs[i].parent[0] && parent && parent[0]) {
		msg_t *m = &C.msgs[i];
		if (strlen(parent) >= sizeof(m->parent) || (C.acked && !parent_ours(parent, i))) {
			unbind(i);
			return -1;
		}
		snprintf(m->parent, sizeof(m->parent), "%s", parent);   /* held: the ack checks it */
	}
	if (i >= 0 || (C.phase != P_WAIT_REPLY && C.phase != P_WAIT_ACK)) {
		return i;
	}
	if (strlen(id) >= sizeof(C.msgs[0].id)) {
		return -1;   /* it couldn't be found again */
	}
	if (C.acked && !parent_ours(parent, C.nmsgs)) {
		reject(id);
		return -1;   /* once the ack names our message, replies to anything else are someone else's */
	}
	if (!parent || !parent[0]) {
		if (C.rejected_full || declined(id)) {
			return -1;
		}
		if (C.other_user) {
			decline(id);   /* its later pieces naming none, after our own row too, are another message's */
			return -1;
		}
	}
	if (C.nmsgs == MGCH_MSGS_MAX) {
		return -1;
	}
	msg_t *m = &C.msgs[C.nmsgs];
	memset(m, 0, sizeof(*m));
	snprintf(m->id, sizeof(m->id), "%s", id);
	snprintf(m->parent, sizeof(m->parent), "%s", parent ? parent : "");
	if (!C.acked && C.pre_user_seen) {
		m->pre_user_seen = true;
		snprintf(m->pre_user, sizeof(m->pre_user), "%s", C.pre_user);
	}
	m->text = C.texts + C.nmsgs * MGCH_TEXT_MAX;
	m->text[0] = 0;
	return C.nmsgs++;
}

static void append_text(msg_t *m, const char *text)
{
	size_t have = strlen(m->text), add = strlen(text);
	if (have + 1 < MGCH_TEXT_MAX) {
		size_t k = MGCH_TEXT_MAX - 1 - have < add ? MGCH_TEXT_MAX - 1 - have : add;
		memcpy(m->text + have, text, k);
		m->text[have + k] = 0;
	}
	m->len += add;
}

/* Replaces m->text with text (bounded to MGCH_TEXT_MAX - 1 bytes); true if the kept text changed. */
static bool replace_text(msg_t *m, const char *text)
{
	size_t add = strlen(text);
	size_t keep = add < MGCH_TEXT_MAX - 1 ? add : MGCH_TEXT_MAX - 1;
	size_t have = strlen(m->text);
	if (have == keep && !memcmp(m->text, text, keep)) {
		return false;
	}
	memcpy(m->text, text, keep);
	m->text[keep] = 0;
	m->len = add;
	return true;
}

/* The reply text of message id's own assistant row in a structured transcript (the last, should it have two; its row
 * id in either form, message_key()): its text blocks but commentary, joined by newlines and bounded to cap bytes (NUL
 * included), "" for a row with none. NULL when the transcript has no row of the message it can read (rows without an
 * id never are). */
static const char *transcript_text(const cJSON *transcript, const char *id, char *out, size_t cap)
{
	if (!cap || !id || !id[0] || !cJSON_IsObject(transcript)) {
		return NULL;
	}
	const cJSON *messages = cJSON_GetObjectItem(transcript, "messages");
	if (!cJSON_IsArray(messages)) {
		return NULL;
	}
	const cJSON *row = NULL, *match = NULL;
	cJSON_ArrayForEach(row, messages) {
		if (!cJSON_IsObject(row)) {
			continue;
		}
		const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(row, "role"));
		if (!role || strcmp(role, "assistant") != 0) {
			continue;
		}
		const char *own = message_key(cJSON_GetStringValue(cJSON_GetObjectItem(row, "id")));
		if (own && !strcmp(own, id)) {
			match = row;
		}
	}
	if (!match) {
		return NULL;
	}
	const cJSON *content = cJSON_GetObjectItem(match, "content");
	if (!cJSON_IsArray(content)) {
		return NULL;
	}
	size_t used = 0;
	bool any = false;
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, content) {
		if (!cJSON_IsObject(item)) {
			continue;
		}
		const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(item, "type"));
		const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(item, "text"));
		const char *to = cJSON_GetStringValue(cJSON_GetObjectItem(item, "recipient"));
		if (!type || strcmp(type, "text") != 0 || !text || !text[0] || (to && !strcasecmp(to, "commentary"))) {
			continue;
		}
		if (any && used + 1 < cap) {
			out[used++] = '\n';
		}
		any = true;
		size_t add = strlen(text);
		size_t room = cap - 1 - used;
		size_t take = add < room ? add : room;
		memcpy(out + used, text, take);
		used += take;
		if (used + 1 >= cap) {
			break;
		}
	}
	out[used] = 0;
	return out;
}

/* A finished message's text, or NULL when the event doesn't say: display_text, else its transcript (a transcript
 * string, or the message's own row's reply text), else content, only when the transcript has no row for the message
 * (an empty content says nothing). An empty display_text or transcript (an own row with no reply text) is Muse
 * emptying the reply on purpose: it blanks kept text, never other text in its place. */
static const char *final_text(const cJSON *payload, const char *id, char *buf, size_t cap)
{
	const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text"));
	if (text) {
		return text;
	}
	const cJSON *transcript = cJSON_GetObjectItem(payload, "transcript");
	text = cJSON_GetStringValue(transcript);
	if (text) {
		return text;
	}
	text = transcript_text(transcript, id, buf, cap);
	if (text) {
		return text;
	}
	text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
	return text && text[0] ? text : NULL;
}

/* The message the event is about, by its key (message_key()); NULL none. */
static const char *msg_id(const cJSON *payload, const cJSON *line)
{
	const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "message_id"));
	if (!id || !id[0]) {
		id = cJSON_GetStringValue(cJSON_GetObjectItem(line, "message_id"));
	}
	if (!id || !id[0]) {
		id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "id"));
	}
	return message_key(id);
}

static void on_event(const cJSON *line)
{
	const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(line, "type"));
	if (!type || strcmp(type, "event") != 0) {
		return;   /* the subscription's ack */
	}
	const char *event = cJSON_GetStringValue(cJSON_GetObjectItem(line, "event"));
	if (!event) {
		return;
	}
	const cJSON *seq = cJSON_GetObjectItem(line, "seq");
	if (cJSON_IsNumber(seq)) {
		int64_t *last = !strcmp(event, "message.user")      ? &C.last_user_seq
			      : !strcmp(event, "message.assistant") ? &C.last_row_seq
			      : &C.last_seq;
		int64_t v = (int64_t)seq->valuedouble;
		if (v > 0 && v <= *last) {
			return;
		}
		*last = v > *last ? v : *last;
	}
	if (!strcmp(event, "message.user")) {
		if (C.phase != P_IDLE) {
			const cJSON *payload = cJSON_GetObjectItem(line, "payload");
			const char *id = msg_id(payload, line);
			if (C.acked) {
				C.other_user = !is_user_id(id);
			} else {
				C.pre_user_seen = true;
				if (id && strlen(id) < sizeof(C.pre_user)) {
					strcpy(C.pre_user, id);
				} else {
					C.pre_user[0] = 0;
				}
			}
		}
		return;
	}
	if (C.phase != P_WAIT_REPLY && C.phase != P_WAIT_ACK) {
		return;
	}
	const cJSON *payload = cJSON_GetObjectItem(line, "payload");
	if (!strcmp(event, "agent.status") || !strcmp(event, "task.status")) {
		const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "activity_code"));
		const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "status"));
		if (code) {
			C.agent_busy = code[0] && strcmp(code, "online") && strcmp(code, "idle");
		} else if (status) {
			C.agent_busy = status[0] && strcmp(status, "completed") && strcmp(status, "failed");
		}
		C.last_event_at = now();
		return;
	}
	bool start = !strcmp(event, "delta.message_start"), append = !strcmp(event, "delta.text_append");
	bool done = !strcmp(event, "delta.message_done"), full = !strcmp(event, "message.assistant");
	if (!start && !append && !done && !full) {
		return;
	}
	const char *id = msg_id(payload, line);
	int i = id ? bind_msg(id, payload) : -1;
	if (i < 0) {
		return;
	}
	C.last_event_at = C.last_content_at = now();
	msg_t *m = &C.msgs[i];
	bool show = C.acked;   /* a reply that raced the ack shows once the ack keeps it */
	if (append) {
		const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "text"));
		if (!m->done && text && text[0]) {
			append_text(m, text);
			if (show) {
				emit(MGCH_EV_REPLY, m->text);
			}
		}
	} else if (done || full) {
		/* Once a message is done, only its row (message.assistant, upserted by id) changes it: a live done after
		 * that is a stale copy, so it neither brings back text a row emptied nor empties text a row gave. A row not
		 * ready yet (display_text_ready false) says nothing final. */
		bool final = full ? !cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready")) : !m->done;
		if (final) {
			static MG_PSRAM_BSS char tbuf[MGCH_TEXT_MAX];
			const char *text = final_text(payload, m->id, tbuf, sizeof(tbuf));
			bool was_done = m->done;
			m->done = true;
			bool changed = text && replace_text(m, text);
			if (changed && show) {
				emit(MGCH_EV_REPLY, m->len ? m->text : last_text());   /* emptied: the reply left to show */
			}
			if (!was_done || changed) {
				say('I', "chat: message %d done (%u chars)", i, (unsigned)m->len);
			}
		}
	}
}

static void on_ack(void)
{
	C.chat.line[C.chat.len] = 0;
	cJSON *root = mgc_json_depth_ok(C.chat.line, C.chat.len) ? cJSON_Parse(C.chat.line) : NULL;
	const cJSON *result = cJSON_GetObjectItem(root, "result");
	const cJSON *obj = cJSON_IsObject(result) ? result : root;
	static const char *const keys[] = {"message_id", "reply_to_message_id"};
	for (int k = 0; k < 2; k++) {
		const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(obj, keys[k]));
		if (id) {
			snprintf(C.user_ids[k], sizeof(C.user_ids[k]), "%s", id);
		}
	}
	cJSON_Delete(root);
	C.acked = true;
	if (C.phase == P_WAIT_ACK) {
		C.phase = P_WAIT_REPLY;
	}
	if (C.pre_user_seen) {
		C.other_user = !is_user_id(C.pre_user);
	}
	C.last_event_at = now();
	say('I', "chat: chat/stream ack: user message %s", C.user_ids[0][0] ? C.user_ids[0] : "(none named)");
	emit(MGCH_EV_SENT, NULL);
	/* the replies that came before the ack, held: kept as bind_msg would take them now (in their order), the rest
	 * declined with their later pieces naming no parent (keep_ours) */
	int held = C.nmsgs;
	(void)keep_ours(-1, true);
	if (C.nmsgs < held) {
		say('I', "chat: %d replies from before the ack answer another message: not this turn's",
		    held - C.nmsgs);
	}
	for (int i = 0; i < C.nmsgs; i++) {
		if (C.msgs[i].len) {
			emit(MGCH_EV_REPLY, C.msgs[i].text);
		}
	}
}

static void feed_lines(stream_t *s, const uint8_t *data, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		char ch = (char)data[i];
		if (ch != '\n') {
			if (s->len < MGCH_LINE_MAX - 1) {
				s->line[s->len++] = ch;
			} else {
				s->overflow = true;
			}
			continue;
		}
		if (s->overflow) {
			say('W', "chat: skipped an event line over %u bytes", (unsigned)MGCH_LINE_MAX);
		} else if (s->len && !mgc_json_depth_ok(s->line, s->len)) {
			say('W', "chat: skipped an event line nested over %d levels", MGC_JSON_DEPTH_MAX);
		} else if (s->len) {
			cJSON *j = cJSON_ParseWithLength(s->line, s->len);
			if (j) {
				on_event(j);
				cJSON_Delete(j);
			}
		}
		s->len = 0;
		s->overflow = false;
		if (!s->id) {
			return;
		}
	}
}

void mgch_on_frame(int64_t id, int status, const uint8_t *data, size_t len, bool end)
{
	if (id && id == C.sub.id) {
		if (status < 0 || (status >= 400)) {
			say('W', "chat: subscription ended (%d)", status);
			stream_free(&C.sub);   /* the next turn opens it again */
		} else {
			if (len) {
				feed_lines(&C.sub, data, len);
			}
			if (!end || !C.sub.id) {
				return;
			}
			say('W', "chat: subscription ended by the VM");
			stream_free(&C.sub);
		}
		if (C.phase != P_IDLE) {
			turn_fail("CAN'T REACH MUSE");   /* its reply would come on the subscription (the ESP32's turn ends too) */
		}
		return;
	}
	if (!id || id != C.chat.id) {
		return;
	}
	if (status < 0) {
		C.chat.id = 0;   /* gone: nothing to cancel */
		turn_fail("CAN'T REACH MUSE");
		return;
	}
	if (status) {
		C.chat.status = status;
	}
	size_t take = len < MGCH_LINE_MAX - 1 - C.chat.len ? len : MGCH_LINE_MAX - 1 - C.chat.len;
	memcpy(C.chat.line + C.chat.len, data, take);
	C.chat.len += take;
	if (!end) {
		return;
	}
	int st = C.chat.status;
	if (st < 200 || st >= 300) {
		say('W', "chat: chat/stream HTTP %d (%u bytes of body)", st, (unsigned)C.chat.len);   /* the body may echo the turn */
		C.chat.id = 0;
		turn_fail("MUSE DIDN'T TAKE IT");
		return;
	}
	on_ack();
	stream_free(&C.chat);   /* the request is over; the reply comes on the subscription */
}

void mgch_tick(void)
{
	uint32_t t = now();
	if (C.phase == P_WAIT_ACK && !after(C.sent_at + MGCH_ACK_MS, t)) {
		/* waiting */
	} else if (C.phase == P_WAIT_ACK) {
		turn_fail("NO ANSWER");
	} else if (C.phase == P_WAIT_REPLY) {
		bool all_done = C.nmsgs > 0;
		for (int i = 0; i < C.nmsgs; i++) {
			all_done &= C.msgs[i].done;
		}
		uint32_t reply_ms = C.typed ? MGCH_TEXT_REPLY_MS : MGCH_REPLY_MS;
		if (all_done && after(C.last_event_at + MGCH_SETTLE_MS, t) &&
		    (!C.agent_busy || after(C.last_event_at + MGCH_BUSY_HOLD_MS, t))) {
			turn_done();
		} else if (!C.nmsgs && after(C.sent_at + reply_ms, t) &&
			   (!C.agent_busy || after(C.last_event_at + MGCH_BUSY_HOLD_MS, t))) {
			turn_fail("NO REPLY");
		} else if (!C.typed && after(C.start_at + MGCH_TURN_CAP_MS, t)) {
			if (C.nmsgs) {
				turn_done();
			} else {
				turn_fail("NO REPLY");
			}
		}
	}
	if (C.phase == P_IDLE && C.sub.id && after(C.sub_last_use + MGCH_SUB_IDLE_MS, t)) {
		say('I', "chat: subscription closed (idle %u min)", (unsigned)(MGCH_SUB_IDLE_MS / 60000));
		C.ops.cancel(C.ops.ctx, C.sub.id);
		stream_free(&C.sub);
	}
	if (C.phase != P_IDLE) {
		C.sub_last_use = t;
	}
}

bool mgch_busy(void)
{
	return C.phase != P_IDLE;
}

size_t mgch_status(char *out, size_t cap)
{
	static const char *const ph[] = {"idle", "recording", "waiting for the ack", "waiting for the reply"};
	return (size_t)snprintf(out, cap,
				"%s; turns %u (notes %u, typed %u), replies %u, failed %u%s%s; subscription %s (opened %u)",
				ph[C.phase], (unsigned)C.turns, (unsigned)C.notes, (unsigned)C.texts_sent, (unsigned)C.replies,
				(unsigned)C.fails, C.last_err[0] ? ", last error " : "", C.last_err, C.sub.id ? "open" : "closed",
				(unsigned)C.subs_opened);
}
