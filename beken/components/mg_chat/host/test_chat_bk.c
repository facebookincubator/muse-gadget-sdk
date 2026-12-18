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
 * test_chat_bk: mg_chat_bk.c's reply on the eyes across an owner change. A reply paged at reading pace stops at the
 * change: the page on the eye goes (shown, covered by a prompt, rewound by a late error, its reply emptied by a later
 * turn, or a next owner's turn starting before any caption pass), the unread pages and an error owed by the former
 * owner's turn are dropped, and the face settles; a turn under the new owner pages as before, one typed on the wired
 * console too. Every page goes to the eyes' own scene code, which lays it out as the right eye draws it: each reply of
 * a prose corpus (the path the first argument) pages whole, no page drawn cut and its words shown once each, in order.
 * The files under test are included whole (their state is static); the core's events are given to it directly. V=1
 * shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../mg_chat_bk.c"
#include "ait_scene.c"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

void host_log(const char *fmt, ...)
{
	if (getenv("V")) {
		va_list ap;
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
}

bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg)
{
	(void)t, (void)prio, (void)name, (void)fn, (void)stack, (void)arg;
	return -1;
}
void rtos_delay_milliseconds(uint32_t ms) { (void)ms; }
uint32_t rtos_get_time(void) { return 0; }
int cli_register_commands(const struct cli_command *c, int n) { (void)c, (void)n; return 0; }

/* ---- the board: the eyes record what they're shown ---- */
static uint32_t owner_gen = 1;
static char caption[64];
static int captions_shown, caption_clears, last_state = -1, covered;

uint32_t mg_bk_setup_owner_gen(void) { return owner_gen; }
void mg_lock(void) {}
void mg_unlock(void) {}
int mg_bk_setup_stored_node_id(char *out, size_t cap) { return snprintf(out, cap, "gadget-040506"); }
void mg_bk_ui_assistant_state(uint8_t state) { last_state = state; }
bool mg_bk_random(uint8_t *out, size_t n) { memset(out, 7, n); return true; }
bool mg_bk_setup_prompt(void) { return false; }
bool mg_bk_cmd_wifi_session(void) { return true; }
int64_t mg_bk_req_open(const char *verb, const char *path, const char *const *headers, bool end_body, mgc_sreq_cb cb,
		       mgc_sreq_hdr_cb hdr_cb, void *ctx)
{
	(void)verb, (void)path, (void)headers, (void)end_body, (void)cb, (void)hdr_cb, (void)ctx;
	return 0;
}
bool mg_bk_req_send(int64_t id, const void *data, size_t len, bool end_body, int wait_ms)
{
	(void)id, (void)data, (void)len, (void)end_body, (void)wait_ms;
	return false;
}
void mg_bk_req_cancel(int64_t id) { (void)id; }
aitoy_ui_state_t aitoy_ui_get_state(void) { return AITOY_UI_IDLE; }
int aitoy_ui_hold_shown(void) { return covered; }
bool aitoy_ui_warning_up(void) { return false; }
bool aitoy_ui_screen_is_on(void) { return true; }
void aitoy_ui_screen(bool on) { (void)on; }
bool aitoy_ui_caption_fits(const char *text) { return ait_scene_caption_fits(text); }

/* What the right eye drew of every page since drawn_clear(): its lines, a space between, and the pages drawn cut. */
static char drawn[2 * MGCH_TEXT_MAX];
static size_t drawn_len;
static int drawn_cut;
static uint32_t scene_now;

static void drawn_clear(void)
{
	drawn[0] = 0;
	drawn_len = 0;
	drawn_cut = 0;
}

void aitoy_ui_caption(const char *text, uint32_t ms)
{
	if (!text) {
		caption_clears++;
		caption[0] = 0;
		return;
	}
	captions_shown++;
	snprintf(caption, sizeof(caption), "%s", text);
	scene_now += 100;
	ait_scene_caption(text, ms, scene_now);
	ait_scene_step(scene_now, NULL);
	const desc_t *d = &S.cur[1];
	bool cut = false;
	for (int i = 0; i < d->nlines && drawn_len < sizeof(drawn); i++) {
		cut |= strstr(d->line[i].s, "\xE2\x80\xA6") != NULL;
		drawn_len += (size_t)snprintf(drawn + drawn_len, sizeof(drawn) - drawn_len, " %s", d->line[i].s);
	}
	drawn_cut += cut;
}

/* A reply of several pages, the first page on the eye. */
static void reply(uint32_t now, const char *text)
{
	on_event(NULL, MGCH_EV_SENT, "");
	on_event(NULL, MGCH_EV_DONE, text);
	captions(now);
}

/* The words of a and b (runs between spaces and line ends) are the same, in the same order. */
static bool same_words(const char *a, const char *b)
{
	for (;;) {
		a += strspn(a, " \n");
		b += strspn(b, " \n");
		size_t na = strcspn(a, " \n"), nb = strcspn(b, " \n");
		if (na != nb || memcmp(a, b, na)) {
			return false;
		}
		if (!na) {
			return true;
		}
		a += na;
		b += nb;
	}
}

/* Each reply of the corpus (one a line) through to its end: every page drawn whole, every word shown once, in order. */
static void corpus(const char *path, uint32_t now)
{
	FILE *f = fopen(path, "r");
	CHECK(f, "the corpus reads");
	if (!f) {
		return;
	}
	static char line[MGCH_TEXT_MAX];
	int replies = 0, pages = 0, cut = 0, lost = 0;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = 0;
		if (!line[0]) {
			continue;
		}
		replies++;
		drawn_clear();
		int shown = captions_shown;
		now += 10000;
		reply(now, line);
		for (int i = 0; i < 100 && s_reply[0]; i++) {
			now += 10000;   /* past any page's time */
			captions(now);
		}
		pages += captions_shown - shown;
		cut += drawn_cut;
		if (!same_words(line, drawn)) {
			if (lost++ < 3) {
				printf("  shown \"%s\"\n  of    \"%s\"\n", drawn + (drawn[0] == ' '), line);
			}
		}
	}
	fclose(f);
	printf("  corpus: %d replies, %d pages, %d drawn cut, %d replies not shown word for word\n", replies, pages, cut,
	       lost);
	CHECK(replies >= 160 && cut == 0 && lost == 0, "every reply of the corpus shows whole, page after page");
}

int main(int argc, char **argv)
{
	static const char long_reply[] = "The former owner's reply runs over several pages of the right eye, read at "
					 "its own pace, one page after another until it is all through.";
	uint32_t now = 1000;
	ait_scene_init(scene_now);
	reply(now, long_reply);
	CHECK(captions_shown == 1 && caption[0] && s_reply[0], "the first page on the eye");
	owner_gen++;
	now += 100;   /* the next caption pass, the page still up */
	captions(now);
	CHECK(caption_clears == 1 && !caption[0] && !s_reply[0] && captions_shown == 1 &&
		      last_state == mg_assistant_state_idle,
	      "an owner change: the page goes, the unread pages are dropped, the face settles");
	now += 10000;
	captions(now);
	CHECK(captions_shown == 1, "and none of them comes back");

	/* the former owner's turn ends with an error after the change (its session ended): nothing of it shows, and its
	 * page already on the eye goes */
	reply(now, long_reply);
	CHECK(caption[0], "the former owner's first page on the eye");
	int clears = caption_clears;
	owner_gen++;
	on_event(NULL, MGCH_EV_ERROR, "CAN'T REACH MUSE");
	int shown = captions_shown;
	last_state = -1;
	now += 100;
	captions(now);
	CHECK(captions_shown == shown && !s_reply[0] && !s_err_owed && last_state != mg_assistant_state_error,
	      "an error owed by the former owner's turn: dropped, never shown");
	CHECK(caption_clears == clears + 1 && !caption[0], "and the page it had on the eye is gone");

	/* a hold's ring covers the first page (it would show again after), then the owner changes */
	now += 10000;
	reply(now, long_reply);
	shown = captions_shown;
	clears = caption_clears;
	covered = 1;
	now += 100;
	captions(now);
	owner_gen++;
	now += 100;
	captions(now);
	CHECK(caption_clears == clears + 1 && !caption[0] && !s_reply[0], "a covered first page: gone at the owner change");
	covered = 0;
	now += 10000;
	captions(now);
	CHECK(captions_shown == shown && !caption[0], "nothing of it shows once the cover leaves");

	/* a turn typed on the wired console is the owner's of the moment: its own error shows */
	mg_chat_start();
	char w0[] = "chat", w1[] = "hello";
	char *words[] = {w0, w1};
	last_state = -1;
	cli_chat(NULL, 0, 2, words);
	now += 100;
	captions(now);
	CHECK(last_state == mg_assistant_state_error && s_turn_gen == owner_gen,
	      "a typed turn's error under its owner: shown");
	for (int i = 0; i < 4; i++) {
		now += 5000;
		captions(now);
	}

	/* a page on the eye, an owner change, then the next owner's turn takes mg_lock before any caption pass */
	now += 10000;
	reply(now, long_reply);
	clears = caption_clears;
	owner_gen++;
	cli_chat(NULL, 0, 2, argv);   /* typed */
	CHECK(caption_clears == clears + 1 && !caption[0],
	      "a typed turn after the change: the former owner's page goes first");
	for (int i = 0; i < 4; i++) {
		now += 5000;
		captions(now);
	}
	now += 10000;
	reply(now, long_reply);
	clears = caption_clears;
	owner_gen++;
	on_event(NULL, MGCH_EV_SENT, "");   /* Muse's ack of a voice note */
	CHECK(caption_clears == clears + 1 && !caption[0], "a voice turn after the change: the same");

	/* the page stays up while a turn of the same owner empties the reply, then the owner changes */
	now += 10000;
	reply(now, long_reply);
	on_event(NULL, MGCH_EV_SENT, "");
	CHECK(caption[0] && !s_reply[0], "the same owner's next turn: its page still up, the reply emptied");
	clears = caption_clears;
	owner_gen++;
	now += 100;
	captions(now);
	CHECK(caption_clears == clears + 1 && !caption[0], "an owner change with the reply emptied: the page goes too");

	/* a short last page, the turn finished as usual, then an owner change before the eyes take the page down */
	now += 10000;
	reply(now, "Short.");
	uint32_t page_ms = PAGE_MS_MIN > 6 * PAGE_MS_PER_CHAR ? PAGE_MS_MIN : 6 * PAGE_MS_PER_CHAR;
	now += page_ms + 50;
	captions(now);
	CHECK(!s_reply[0] && last_state == mg_assistant_state_idle && caption[0], "finished: the last page still on the eye");
	clears = caption_clears;
	owner_gen++;
	now += 100;   /* still inside its 300 ms */
	captions(now);
	CHECK(caption_clears == clears + 1 && !caption[0], "an owner change before the eyes take it down: the page goes");
	/* once the eyes took it down, an owner change clears nothing (the eye may show something else by then) */
	now += 10000;
	reply(now, "Short.");
	now += page_ms + 50;
	captions(now);
	now += 400;
	captions(now);
	clears = caption_clears;
	owner_gen++;
	now += 100;
	captions(now);
	CHECK(caption_clears == clears, "after the eyes took it down: no clear");
	shown = captions_shown;

	/* the new owner's turn pages as before, through to its end */
	reply(now, "Short.");
	CHECK(captions_shown == shown + 1 && !strcmp(caption, "Short."), "a turn under the new owner shows");
	for (int i = 0; i < 3; i++) {
		now += 5000;
		captions(now);
	}
	CHECK(!s_reply[0] && last_state == mg_assistant_state_idle, "and ends as before");

	/* a shown reply blanked by the final row: the drawn caption clears at once, and the empty completion settles the
	 * face to idle */
	now += 10000;
	on_event(NULL, MGCH_EV_SENT, "");
	on_event(NULL, MGCH_EV_REPLY, "Streamed draft.");
	captions(now);
	CHECK(!strcmp(caption, "Streamed draft.") && s_caption_up && last_state == mg_assistant_state_thinking,
	      "a streamed reply's caption page is on the eye");
	clears = caption_clears;
	now += 100;
	on_event(NULL, MGCH_EV_REPLY, "");
	CHECK(caption_clears == clears + 1 && !caption[0] && !s_caption_up && !s_reply[0],
	      "blanked by the final row: the drawn caption clears at once");
	now += 100;
	captions(now);
	CHECK(last_state == mg_assistant_state_thinking && !caption[0],
	      "before completion: the caption stays cleared while the turn settles");
	on_event(NULL, MGCH_EV_DONE, "");
	now += 100;
	captions(now);
	CHECK(caption_clears == clears + 1 && !caption[0] && !s_caption_up && !s_final &&
		      last_state == mg_assistant_state_idle,
	      "and the empty completion settles the face to idle");

	corpus(argc > 1 ? argv[1] : "", now);

	printf("%s chat's reply on the eyes across an owner change: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks,
	       fails);
	return fails ? 1 : 0;
}
