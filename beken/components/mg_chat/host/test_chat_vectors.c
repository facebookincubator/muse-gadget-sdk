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
 * test_chat_vectors: the chat core against the shared protocols/test-vectors/reply-text-v1.json (its path the first
 * argument), as the Linux and ESP32 clients replay it. Each case runs as a typed turn and as a voice note, acked as the
 * user message "note", its events on the subscription: every message's text (in the order first seen) and done
 * state, the caption the eyes are given (each non-empty reply in that order, then left on the last of them, "" none),
 * and the turn settling on that text (no reply: it doesn't). The file under test is included whole (its state is
 * static). V=1 shows the log.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/mgch_core.c"

static int fails;
static uint32_t T = 1000;
static int64_t next_id, sub_id, chat_id;
static int reply_n, done_n;
#define CAPTIONS_MAX 32
static char replied[CAPTIONS_MAX][MGCH_TEXT_MAX], done_text[MGCH_TEXT_MAX];   /* each caption the core gave, in order */

static uint32_t f_now(void *c) { (void)c; return T; }
static int64_t f_open(void *c, const char *verb, const char *path, const char *const *h, const char *body, bool end)
{
	(void)c, (void)verb, (void)h, (void)body, (void)end;
	int64_t id = ++next_id;
	if (!strcmp(path, "/chat/subscribe")) {
		sub_id = id;
	} else {
		chat_id = id;
	}
	return id;
}
static bool f_send(void *c, int64_t id, const void *d, size_t n, bool end) { (void)c, (void)id, (void)d, (void)n, (void)end; return true; }
static void f_cancel(void *c, int64_t id) { (void)c, (void)id; }
static const char *f_node(void *c) { (void)c; return "gadget-0a0b0c"; }
static void f_event(void *c, mgch_ev_t ev, const char *text)
{
	(void)c;
	if (ev == MGCH_EV_REPLY) {
		if (reply_n < CAPTIONS_MAX) {
			snprintf(replied[reply_n], sizeof(replied[0]), "%s", text);
		}
		reply_n++;
	} else if (ev == MGCH_EV_DONE) {
		done_n++;
		snprintf(done_text, sizeof(done_text), "%s", text);
	}
}
static void f_log(void *c, char l, const char *line) { (void)c; if (getenv("V")) printf("    [%c] %s\n", l, line); }

/* A turn acked as the user message "note": typed, or a half-second voice note. */
static bool start_turn(bool voice)
{
	static const int16_t pcm[MGCH_RATE / 2];
	if (voice) {
		if (!mgch_note_begin()) {
			return false;
		}
		mgch_note_audio(pcm, sizeof(pcm) / sizeof(pcm[0]));
		mgch_note_end(true);
	} else if (!mgch_text("note")) {
		return false;
	}
	static const char ack[] = "{\"result\":{\"message_id\":\"note\"}}";
	mgch_on_frame(chat_id, 200, (const uint8_t *)ack, sizeof(ack) - 1, true);
	return C.acked;
}

/* The case's events as subscription lines ({"type": "event", "event": ..., "payload": ...}). */
static void feed_events(const cJSON *events)
{
	const cJSON *e;
	cJSON_ArrayForEach(e, events) {
		cJSON *ln = cJSON_CreateObject();
		cJSON_AddStringToObject(ln, "type", "event");
		cJSON_AddItemToObject(ln, "event", cJSON_Duplicate(cJSON_GetObjectItem(e, "event"), true));
		cJSON_AddItemToObject(ln, "payload", cJSON_Duplicate(cJSON_GetObjectItem(e, "payload"), true));
		char *json = cJSON_PrintUnformatted(ln);
		size_t n = strlen(json);
		char *b = malloc(n + 1);
		memcpy(b, json, n);
		b[n] = '\n';
		mgch_on_frame(sub_id, 0, (const uint8_t *)b, n + 1, false);
		free(b);
		cJSON_free(json);
		cJSON_Delete(ln);
	}
}

static void quoted(char *out, size_t cap, const char *s)
{
	size_t o = strlen(out);
	snprintf(out + o, o < cap ? cap - o : 0, "%s\"%s\"", o > 1 ? ", " : "", s);
}

/* One case, typed or voiced; false (with why) on any difference. */
static bool run_case(const cJSON *c, bool voice, char *why, size_t cap)
{
	mgch_ops_t ops = {NULL, f_now, f_open, f_send, f_cancel, f_node, f_event, f_log, malloc, free, NULL};
	mgch_init(&ops);
	reply_n = done_n = 0;
	done_text[0] = 0;
	if (!start_turn(voice)) {
		snprintf(why, cap, "the turn didn't start");
		return false;
	}
	feed_events(cJSON_GetObjectItem(c, "events"));
	const cJSON *want = cJSON_GetObjectItem(c, "replies"), *r;
	const char *shown = "";   /* the last non-empty reply: what one caption ends on */
	int n = 0;
	bool ok = cJSON_IsArray(want);
	cJSON_ArrayForEach(r, want) {
		const char *t = cJSON_GetStringValue(r);
		ok &= t && n < C.nmsgs && !strcmp(C.msgs[n].text, t) && C.msgs[n].done;
		shown = t && t[0] ? t : shown;
		n++;
	}
	ok &= n == C.nmsgs;
	char got[512] = "[", exp[512] = "[";
	for (int i = 0; i < C.nmsgs; i++) {
		quoted(got, sizeof(got), C.msgs[i].text);
		if (!C.msgs[i].done) {
			strncat(got, " (not done)", sizeof(got) - strlen(got) - 1);
		}
	}
	cJSON_ArrayForEach(r, want) {
		quoted(exp, sizeof(exp), cJSON_GetStringValue(r) ? cJSON_GetStringValue(r) : "?");
	}
	strncat(got, "]", sizeof(got) - strlen(got) - 1);
	strncat(exp, "]", sizeof(exp) - strlen(exp) - 1);
	if (!ok) {
		snprintf(why, cap, "replies %s, want %s", got, exp);
		return false;
	}
	/* the captions: each non-empty reply in order (a draft or a reply emptied later may show between them), the last
	 * of them the one the eyes are left on */
	if (reply_n > CAPTIONS_MAX) {
		snprintf(why, cap, "%d captions, more than the %d this test keeps", reply_n, CAPTIONS_MAX);
		return false;
	}
	int seen = reply_n, at = 0;
	const char *missed = NULL;
	cJSON_ArrayForEach(r, want) {
		const char *t = cJSON_GetStringValue(r);
		if (!missed && t && t[0]) {
			while (at < seen && strcmp(replied[at], t)) {
				at++;
			}
			missed = at < seen ? NULL : t;
			at++;
		}
	}
	char captions[512] = "[";
	for (int i = 0; i < seen; i++) {
		quoted(captions, sizeof(captions), replied[i]);
	}
	strncat(captions, "]", sizeof(captions) - strlen(captions) - 1);
	if (missed) {
		snprintf(why, cap, "the captions %.400s don't show \"%.200s\" in its place among %.400s", captions, missed, exp);
		return false;
	}
	if (strcmp(seen ? replied[seen - 1] : "", shown)) {
		snprintf(why, cap, "the captions %.400s leave the eyes on \"%.300s\", want \"%.300s\"", captions,
			 seen ? replied[seen - 1] : "", shown);
		return false;
	}
	T += MGCH_SETTLE_MS;
	mgch_tick();
	if (n ? done_n != 1 || strcmp(done_text, shown) || mgch_busy() : done_n != 0) {
		snprintf(why, cap, "settled %d times on \"%.300s\", want %s", done_n, done_text, n ? "once on the last reply" : "never");
		return false;
	}
	mgch_cancel();
	return true;
}

int main(int argc, char **argv)
{
	FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
	if (!f) {
		printf("FAIL reply-text-v1: can't read %s\n", argc > 1 ? argv[1] : "(no path given)");
		return 1;
	}
	static char buf[1 << 16];
	size_t len = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[len] = 0;
	cJSON *root = cJSON_Parse(buf), *c;
	int count = 0;
	cJSON_ArrayForEach(c, cJSON_GetObjectItem(root, "cases")) {
		const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(c, "name"));
		count++;
		for (int voice = 0; voice < 2; voice++) {
			char why[1200];
			bool ok = name && run_case(c, voice, why, sizeof(why));
			if (ok) {
				printf("  ok   case %2d %-5s %s\n", count, voice ? "voice" : "typed", name);
			} else {
				printf("FAIL reply-text-v1 case %d %s: %s: %s\n", count, voice ? "voice" : "typed",
				       name ? name : "(a case without a name)", name ? why : "");
				fails++;
			}
		}
	}
	cJSON_Delete(root);
	if (count < 17) {
		printf("FAIL reply-text-v1: %d cases (17 or more expected)\n", count);
		fails++;
	}
	if (fails) {
		printf("reply-text-v1: %d of %d case runs failed\n", fails, count * 2);
		return 1;
	}
	printf("PASS reply-text-v1: %d cases, typed and voiced\n", count);
	return 0;
}
