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
 * Chat and voice notes over the gadget's own VM session on the BK7258 (include/mg_chat.h, core/mgch_core.h):
 * the core under mg_lock (the same lock as the command path, so a request's frames never race its open), its
 * requests through the command path's daemon requests (mg_bk_req_*), a small task for its clock and the eyes'
 * captions (the reply at reading pace), and the console words chat <text>, chat?, chat cancel.
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "bk_private/bk_cli.h"

#include "aitoy_ui.h"
#include "mg_bk.h"
#include "mg_bk_cmd.h"
#include "mg_chat.h"
#include "mgch_core.h"
#include "mgcommands.h"

#ifndef MG_PSRAM_BSS
#define MG_PSRAM_BSS   /* the board build places this state in PSRAM (the component's CMakeLists): no DMA reads it */
#endif

#define TAG "mg.chat"
#define TASK_STACK 4096
#define TICK_MS 100
#define PAGE_CHARS 44             /* one caption on the right eye at most (a page is what it shows whole) */
#define PAGE_MS_MIN 2500
#define PAGE_MS_PER_CHAR 70       /* reading pace, about 14 chars a second */

void mg_lock(void);
void mg_unlock(void);
int mg_bk_setup_stored_node_id(char *out, size_t cap);
void mg_bk_ui_assistant_state(uint8_t state);
bool mg_bk_random(uint8_t *out, size_t n);

static beken_thread_t s_task;
static bool s_started;

/* the reply on the eyes (under mg_lock: the core's event runs there) */
static MG_PSRAM_BSS char s_reply[MGCH_TEXT_MAX];
static size_t s_shown;            /* bytes of s_reply already captioned */
static size_t s_page_at;          /* where the page captioned last starts */
static bool s_final;              /* the turn settled: idle once the pages are through */
static uint32_t s_next_page_at;
static bool s_err_owed;
static uint32_t s_turn_gen;       /* the setup's owner generation the turn began under: its reply is that owner's */
static bool s_caption_up;         /* a page of a reply was put on the eye since the last clear (s_shown is only where
                                   * the next page starts: a cover or an error rewinds it) */
static uint32_t s_caption_gen;    /* the owner generation of that page's turn */
static uint32_t s_caption_until;  /* when the eyes retire that page on their own (its time and the 300 ms after) */

static uint32_t now_ms(void *ctx)
{
	(void)ctx;
	return rtos_get_time();
}

static void frame(void *ctx, int status, const uint8_t *data, size_t len, bool end);

/* The request ids the core holds; the frame callback finds the request by its slot. */
#define SLOTS 4
static int64_t s_slot[SLOTS];

static int64_t req_open(void *ctx, const char *verb, const char *path, const char *const *headers, const char *body,
			bool end)
{
	(void)ctx;
	int slot = -1;
	for (int i = 0; i < SLOTS && slot < 0; i++) {
		if (!s_slot[i]) {
			slot = i;
		}
	}
	if (slot < 0) {
		return 0;
	}
	bool whole = body && end;
	int64_t id = mg_bk_req_open(verb, path, headers, whole ? false : end, frame, NULL, (void *)(intptr_t)(slot + 1));
	if (!id) {
		return 0;
	}
	s_slot[slot] = id;   /* under mg_lock (ours, recursive): no frame of it can come before this */
	if (whole && !mg_bk_req_send(id, body, strlen(body), true, 0)) {
		mg_bk_req_cancel(id);
		s_slot[slot] = 0;
		return 0;
	}
	return id;
}

static bool req_send(void *ctx, int64_t id, const void *data, size_t len, bool end)
{
	(void)ctx;
	return mg_bk_req_send(id, data, len, end, 0);   /* never waits under the lock: the worker drains it */
}

static void req_cancel(void *ctx, int64_t id)
{
	(void)ctx;
	for (int i = 0; i < SLOTS; i++) {
		if (s_slot[i] == id) {
			s_slot[i] = 0;
		}
	}
	mg_bk_req_cancel(id);
}

static void frame(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
	int slot = (int)(intptr_t)ctx - 1;
	if (slot < 0 || slot >= SLOTS || !s_slot[slot]) {
		return;
	}
	int64_t id = s_slot[slot];
	if (end || status < 0) {
		s_slot[slot] = 0;
	}
	mgch_on_frame(id, status, data, len, end || status < 0);
}

/* The node id the stored set names (under mg_lock, as the core's every call). */
static const char *node_id(void *ctx)
{
	static char id[40];
	(void)ctx;
	return mg_bk_setup_stored_node_id(id, sizeof(id)) < 0 ? "" : id;
}

static bool owner_reconcile(uint32_t now, bool settle_face);
static void clear_reply(uint32_t now);

static void on_event(void *ctx, mgch_ev_t ev, const char *text)
{
	(void)ctx;
	switch (ev) {
	case MGCH_EV_SENT:
		BK_LOGI(TAG, "@chat sent\r\n");
		owner_reconcile(rtos_get_time(), false);   /* before the stamp is replaced */
		mg_bk_ui_assistant_state(mg_assistant_state_thinking);
		s_reply[0] = 0;
		s_shown = 0;
		s_final = false;
		s_turn_gen = mg_bk_setup_owner_gen();
		break;
	case MGCH_EV_REPLY:
		if (!text[0]) {
			clear_reply(rtos_get_time());
			break;
		}
		if (strncmp(s_reply, text, strlen(s_reply)) != 0) {
			s_shown = 0;   /* a different message: from its start */
		}
		snprintf(s_reply, sizeof(s_reply), "%s", text);
		break;
	case MGCH_EV_DONE:
		if (text[0]) {
			snprintf(s_reply, sizeof(s_reply), "%s", text);
#if MG_BK_RELEASE
			BK_LOGI(TAG, "@chat reply %u chars\r\n", (unsigned)strlen(text));   /* the conversation stays off the log */
#else
			BK_LOGI(TAG, "@chat reply %u chars: %.160s\r\n", (unsigned)strlen(text), text);
#endif
		} else {
			BK_LOGI(TAG, "@chat done (no reply text)\r\n");
			clear_reply(rtos_get_time());
		}
		s_final = true;
		break;
	case MGCH_EV_ERROR:
		BK_LOGW(TAG, "@chat error: %s\r\n", text);
		snprintf(s_reply, sizeof(s_reply), "%s", text);
		s_shown = 0;
		s_final = true;
		s_err_owed = true;
		break;
	}
}

static void on_log(void *ctx, char level, const char *line)
{
	(void)ctx;
	if (level == 'W' || level == 'E') {
		BK_LOGW(TAG, "%s\r\n", line);
	} else {
		BK_LOGI(TAG, "%s\r\n", line);
	}
}

static void *x_alloc(size_t n)
{
	return psram_malloc(n);
}

static void x_free(void *p)
{
	psram_free(p);
}

static uint32_t random32(void *ctx)
{
	(void)ctx;
	uint32_t v = 0;
	(void)mg_bk_random((uint8_t *)&v, sizeof(v));
	return v;
}

static const mgch_ops_t s_ops = {
	.now_ms = now_ms,
	.open = req_open,
	.send = req_send,
	.cancel = req_cancel,
	.node_id = node_id,
	.event = on_event,
	.log = on_log,
	.alloc = x_alloc,
	.release = x_free,
	.random32 = random32,
};

/* The eyes draw no caption over the pair prompt or its done screen, nor while a hold's ring (a reset or power-off
 * gesture) or an update's install warning has the right eye: the reply waits, the page it covered shown again after.
 * (SAFE mode starts neither the eyes nor Wi-Fi.) */
static bool caption_covered(void)
{
	aitoy_ui_state_t st = aitoy_ui_get_state();
	return mg_bk_setup_prompt() || st == AITOY_UI_PAIR_CONFIRM || st == AITOY_UI_PAIRED || aitoy_ui_hold_shown() > 0 ||
	       aitoy_ui_warning_up();
}

/* An owner change: what is left of a former owner's turn goes (its unread pages, an error it owed, and its page on
 * the eye: shown, covered or rewound by an error, the reply buffer emptied or not). Called before every owner stamp is
 * replaced (a turn this side starts, Muse's ack of one) and on every caption pass, so nothing of it outlives the
 * change. settle_face: the face goes back to idle (not when a new turn takes it). True when something was dropped. */
static bool owner_reconcile(uint32_t now, bool settle_face)
{
	uint32_t gen = mg_bk_setup_owner_gen();
	if (s_caption_up && (int32_t)(now - s_caption_until) >= 0) {
		s_caption_up = false;   /* the eyes took it down themselves */
	}
	bool reply_stale = (s_reply[0] || s_err_owed) && s_turn_gen != gen;
	bool page_stale = s_caption_up && s_caption_gen != gen;
	if (!reply_stale && !page_stale) {
		return false;
	}
	if (page_stale) {
		aitoy_ui_caption(NULL, 0);
		s_caption_up = false;
	}
	if (reply_stale) {
		memset(s_reply, 0, sizeof(s_reply));
		s_shown = s_page_at = 0;
		s_final = s_err_owed = false;
	}
	s_next_page_at = now;   /* the next owner's first page waits for nothing of it */
	BK_LOGI(TAG, "@chat the reply was the former owner's: dropped\r\n");
	if (settle_face) {
		mg_bk_ui_assistant_state(mg_assistant_state_idle);
	}
	return true;
}

/* Blanks the reply buffer and clears any reply caption still on the eye. */
static void clear_reply(uint32_t now)
{
	memset(s_reply, 0, sizeof(s_reply));
	s_shown = s_page_at = 0;
	if (s_caption_up && (int32_t)(now - s_caption_until) >= 0) {
		s_caption_up = false;   /* the eyes took it down themselves */
	}
	if (s_caption_up) {
		aitoy_ui_caption(NULL, 0);
		s_caption_up = false;
	}
	s_next_page_at = now;
}

/* The reply at reading pace on the right eye; the face settles once the pages are through. */
static void captions(uint32_t now)
{
	if (owner_reconcile(now, true)) {
		return;
	}
	if (s_err_owed) {
		s_err_owed = false;
		mg_bk_ui_assistant_state(mg_assistant_state_error);
	}
	if (!s_reply[0]) {
		if (s_final) {
			clear_reply(now);
			s_final = false;
			mg_bk_ui_assistant_state(mg_assistant_state_idle);
		}
		return;
	}
	if (caption_covered()) {
		if (s_page_at < s_shown) {
			s_shown = s_page_at;   /* the page it covered shows again once it can */
		}
		s_next_page_at = now;
		return;
	}
	if ((int32_t)(now - s_next_page_at) < 0) {
		return;
	}
	char page[PAGE_CHARS + 1];
	size_t at = s_shown;
	if (mgch_page(s_reply, &at, page, sizeof(page), aitoy_ui_caption_fits)) {
		uint32_t ms = PAGE_MS_MIN > strlen(page) * PAGE_MS_PER_CHAR ? PAGE_MS_MIN : (uint32_t)strlen(page) * PAGE_MS_PER_CHAR;
		if (!aitoy_ui_screen_is_on()) {
			aitoy_ui_screen(true);
		}
		aitoy_ui_caption(page, ms + 300);
		s_caption_up = true;
		s_caption_gen = s_turn_gen;
		s_caption_until = now + ms + 300;
		s_page_at = s_shown;
		s_shown = at;
		s_next_page_at = now + ms;
	} else if (s_final) {
		s_reply[0] = 0;
		s_shown = 0;
		s_final = false;   /* the last page stays this owner's until the eyes take it down (s_caption_until) */
		mg_bk_ui_assistant_state(mg_assistant_state_idle);
	}
}

static void task(void *arg)
{
	(void)arg;
	for (;;) {
		rtos_delay_milliseconds(TICK_MS);
		mg_lock();
		mgch_tick();
		captions(rtos_get_time());
		mg_unlock();
	}
}

bool mg_chat_ready(void)
{
	return s_started && mg_bk_cmd_wifi_session();
}

/* A turn this side starts: its reply is the owner's of the moment. Under mg_lock. */
static void turn_begin(void)
{
	owner_reconcile(rtos_get_time(), false);   /* before the stamp is replaced */
	s_reply[0] = 0;
	s_shown = 0;
	s_final = false;
	s_turn_gen = mg_bk_setup_owner_gen();
}

bool mg_chat_note_begin(void)
{
	mg_lock();
	turn_begin();
	bool ok = mgch_note_begin();
	mg_unlock();
	return ok;
}

bool mg_chat_note_audio(const int16_t *pcm, size_t n)
{
	mg_lock();
	bool ok = mgch_note_audio(pcm, n);
	mg_unlock();
	return ok;
}

void mg_chat_note_end(bool keep)
{
	mg_lock();
	mgch_note_end(keep);
	mg_unlock();
	if (keep) {
		mg_bk_ui_assistant_state(mg_assistant_state_thinking);
	}
}

static void cli_chat(char *buf, int len, int argc, char **argv)
{
	(void)buf;
	(void)len;
	char line[300];
	size_t n = 0;
	line[0] = 0;
	for (int i = 1; i < argc && n < sizeof(line) - 1; i++) {
		n += (size_t)snprintf(line + n, sizeof(line) - n, "%s%s", i > 1 ? " " : "", argv[i]);
	}
	if (!strcmp(argv[0], "chat?") || (argc == 1)) {
		char s[240];
		mg_lock();
		mgch_status(s, sizeof(s));
		mg_unlock();
		BK_LOGI(TAG, "@chat? %s; Wi-Fi route %s\r\n", s, mg_chat_ready() ? "ready" : "not ready");
	} else if (!strcmp(line, "cancel")) {
		mg_lock();
		mgch_cancel();
		mg_unlock();
		BK_LOGI(TAG, "@chat canceled\r\n");
	} else {
		mg_lock();
		turn_begin();
		bool ok = mgch_text(line);
		mg_unlock();
		BK_LOGI(TAG, "@chat %s\r\n", ok ? "posted (the reply follows)" : "couldn't start");
	}
}

static const struct cli_command s_words[] = {
	{"chat", "chat <text>: a typed turn to the agent over the VM session; chat cancel", cli_chat},
	{"chat?", "the chat session: the turn, its counts, the subscription", cli_chat},
};

void mg_chat_start(void)
{
	if (s_started) {
		return;
	}
	mg_lock();
	mgch_init(&s_ops);
	mg_unlock();
	if (rtos_create_thread(&s_task, BEKEN_APPLICATION_PRIORITY, "mg_chat", task, TASK_STACK, NULL) != BK_OK) {
		BK_LOGE(TAG, "the chat task didn't start\r\n");
		return;
	}
	cli_register_commands(s_words, sizeof(s_words) / sizeof(s_words[0]));
	s_started = true;
}
