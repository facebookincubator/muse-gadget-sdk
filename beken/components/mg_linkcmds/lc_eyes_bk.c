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
 * display.* on the AI Toy's eyes (lc_img.h for where a picture goes): display.draw_url (a URL over the gadget's
 * Wi-Fi), display.show_image (a file on Muse's VM, for duration_ms), display.show_animation (back to the drawn
 * eyes), and display.draw_file (a VM file as draw_url draws a URL: built, but registered only with LC_DRAW_FILE,
 * as the ESP32 Home Link offers only show_image when it has both).
 *
 * A picture stands in for the resting eyes through aitoy_ui_set_face_source (aitoy_storage's hook; an eyes.play
 * animation is stopped first, and the picture set in the same hold of the card's player, so no card play starts
 * between; each clears only its own face): the status line and the mic dot draw over it, and a voice turn or a prompt
 * shows the drawn eyes meanwhile. It is decoded aside and shown only once whole, so a failed download leaves the eyes
 * as they were. It goes at display.show_animation, a talk turn (as the ESP32 Home Link's talk press), the end of
 * show_image's duration_ms, or the next picture. display.show_animation, a talk turn, `dsp clear` or a change of the
 * gadget's owner (a re-setup, a Forget, an unpair) also dismiss a picture still downloading: its download stops at once
 * (lc_fetch's waits look for it at least every half second) and it is never shown (its call answers "cancelled"). A
 * change of owner also takes the picture on show off. A call's picture has, in all, what the invoke has left of its
 * time when it starts (DRAW_TOTAL_MS / SHOW_TOTAL_MS at most), and it never shows once that is up.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "aitoy_storage.h"
#include "aitoy_ui.h"
#include "lc_bk.h"
#include "lc_cmds.h"
#include "lc_http.h"
#include "lc_img.h"
#include "mg_bk.h"

#include "FreeRTOS.h"
#include "task.h"

#define TAG "mg.image"
#define DRAW_TOTAL_MS 55000   /* within display.draw_url's 60 s, the decode included */
#define SHOW_TOTAL_MS 80000   /* within display.show_image's 90 s */
/* PSRAM (as every task here: CONFIG_TASK_STACK_IN_PSRAM). The TLS handshake runs on it, then the decode; each job
 * logs how much it took. */
#define TASK_STACK (24 * 1024)

enum { K_URL = 0, K_FILE, K_SHOW };
static const char *const KIND[] = {"display.draw_url", "display.draw_file", "display.show_image"};

typedef struct {
	uint32_t call;   /* 0: a console word, answered on the log */
	uint32_t gen;    /* s_gen when it started */
	uint32_t owner;  /* the setup's owner then (a console line's: read before the line's own check) */
	uint32_t total_ms;   /* the whole job's time: DRAW_TOTAL_MS / SHOW_TOTAL_MS, never more than its call has left */
	uint32_t until;  /* a call's: when Muse stops waiting for it (rtos_get_time; 0 none) */
	int kind;
	char target[LC_URL_PATH_MAX + 16];
	int row;
	int duration_ms;
} job_t;

static beken_mutex_t s_mtx;
static volatile bool s_busy;        /* a job runs (set under s_mtx: the console and the mg worker both start them) */
static volatile uint32_t s_gen;     /* under s_mtx: one more at each dismissal; a job from before it isn't shown */
static bool s_talking;
static uint16_t *s_left, *s_right;   /* the picture on show (PSRAM), or NULL */
static volatile bool s_showing;
static uint32_t s_hide_at;          /* 0: until dismissed */
static char s_what[64];
static uint32_t s_shown, s_failed;
static char s_last[240];
static unsigned s_stack_used;   /* the last job's deepest stack */
static unsigned s_psram_free, s_psram_peak, s_psram_low;   /* KB: free before it, its peak, the lowest since boot */
static beken_timer_t s_tick;
static uint32_t s_owner;            /* the setup's owner the tick last saw */

static uint32_t fill(uint16_t *left, uint16_t *right, void *arg)
{
	(void)arg;
	rtos_lock_mutex(&s_mtx);
	if (s_left && s_right) {
		memcpy(left, s_left, LC_EYE_PIXELS * 2);
		memcpy(right, s_right, LC_EYE_PIXELS * 2);
	}
	rtos_unlock_mutex(&s_mtx);
	return AITOY_UI_FACE_STILL;
}

/* The picture goes; dismiss: a picture still downloading won't show either. */
static void clear(const char *why, bool dismiss)
{
	rtos_lock_mutex(&s_mtx);
	if (dismiss) {
		s_gen++;
	}
	bool was = s_showing;
	uint16_t *l = s_left, *r = s_right;
	if (was) {
		aitoy_ui_clear_face_source(fill);   /* unless an eyes.play animation took the eyes since */
	}
	s_left = s_right = NULL;
	s_showing = false;
	s_hide_at = 0;
	rtos_unlock_mutex(&s_mtx);
	os_free(l);
	os_free(r);
	if (was) {
		BK_LOGI(TAG, "picture off: %s\r\n", why);
	}
}

typedef struct {
	uint16_t *left, *right;   /* the new picture; on the way out the old one's buffers */
	int duration_ms;
	const char *what;
	uint32_t gen, until;
	uint32_t call, owner;     /* its job's call (0 a console's) and the setup's owner it came under */
	bool shown, late, gone;
} put_t;

/* A call's time is up (until: rtos_get_time, 0 none). */
static bool past(uint32_t until)
{
	return until && (int32_t)(rtos_get_time() - until) >= 0;
}

/* Under aitoy_storage's player hold, right after its stop (which may have waited for an animation): the picture goes
 * up unless it was dismissed meanwhile, its call's time ran out (Muse stopped waiting for it), or its call ended or the
 * gadget's owner changed, checked in one hold of the lock every owner change takes (the player's hold, then that lock,
 * then the picture's): an owner change that came first always stops it. */
static void put(void *arg)
{
	put_t *p = arg;
	mg_bk_setup_owner_lock();
	p->gone = mg_bk_setup_owner_gen() != p->owner || (p->call && !mg_bk_cmd_call_current(p->call));
	rtos_lock_mutex(&s_mtx);
	p->late = past(p->until);
	if (s_gen == p->gen && !p->late && !p->gone) {
		uint16_t *l = s_left, *r = s_right;
		s_left = p->left;
		s_right = p->right;
		p->left = l;
		p->right = r;
		s_showing = true;
		s_hide_at = p->duration_ms ? rtos_get_time() + (uint32_t)p->duration_ms : 0;
		lc_url_shown(p->what, s_what, sizeof(s_what));   /* never a URL's query: it may carry an access token */
		aitoy_ui_set_face_source(fill, NULL);   /* set again: the UI redraws with the new picture */
		p->shown = true;
	}
	rtos_unlock_mutex(&s_mtx);
	mg_bk_setup_owner_unlock();
}

/* The new picture goes up and the old one's buffers go: NULL. Else why not, with *code (the caller keeps left and
 * right): it was dismissed since its job started, its call's time ran out, its call ended or the gadget's owner
 * changed, or an eyes.play animation didn't stop (its task still owns the face source). The stop and the new face are
 * one step for aitoy_storage's player: no card play starts between. */
static const char *show(const job_t *job, uint16_t *left, uint16_t *right, int duration_ms, const char **code)
{
	*code = "cancelled";
	if (s_gen != job->gen) {
		return "dismissed before it was shown";
	}
	put_t p = {.left = left, .right = right, .duration_ms = duration_ms, .what = job->target, .gen = job->gen,
		   .until = job->until, .call = job->call, .owner = job->owner};
	if (!aitoy_eyes_stop_and(put, &p)) {   /* an eyes.play animation gives way */
		*code = "busy";
		return "the animation playing didn't stop; try again";
	}
	if (!p.shown) {
		return p.gone ? "the call ended or the gadget's owner changed before it was shown"
			      : p.late ? "the call's time ran out before it was shown" : "dismissed before it was shown";
	}
	os_free(p.left);
	os_free(p.right);
	if (!aitoy_ui_screen_is_on()) {
		aitoy_ui_screen(true);
	}
	return NULL;
}

/* Every 200 ms: another owner, a talk turn (both also dismiss a picture still downloading), or a picture's time. */
static void tick(void *arg)
{
	(void)arg;
	uint32_t owner = mg_bk_setup_owner_gen();
	if (owner != s_owner) {
		s_owner = owner;
		clear("the gadget's owner changed", true);
	}
	bool talk = aitoy_ui_get_state() == AITOY_UI_LISTENING;
	bool turn = talk && !s_talking;
	s_talking = talk;
	if (turn && s_busy) {   /* whatever happens to a picture on show this tick */
		rtos_lock_mutex(&s_mtx);
		s_gen++;
		rtos_unlock_mutex(&s_mtx);
		BK_LOGI(TAG, "a talk turn: the picture downloading won't show\r\n");
	}
	if (!s_showing) {
		return;
	}
	if (s_hide_at && (int32_t)(rtos_get_time() - s_hide_at) >= 0) {
		clear("its time is up", false);
	} else if (talk) {
		clear("a talk turn", true);
	}
}

/* The decode's memory, PSRAM, counted: its peak goes in the log beside the free PSRAM (how much the rest of the toy
 * leaves, for the reserve below). One job at a time. */
static size_t s_now_bytes, s_peak_bytes;

static void *img_alloc(void *ctx, size_t n)
{
	(void)ctx;
	size_t *p = psram_malloc(n + sizeof(size_t) * 2);
	if (!p) {
		return NULL;
	}
	p[0] = n;
	s_now_bytes += n;
	s_peak_bytes = s_now_bytes > s_peak_bytes ? s_now_bytes : s_peak_bytes;
	return p + 2;   /* 8-byte aligned, as psram_malloc's */
}

static void img_free(void *ctx, void *q)
{
	(void)ctx;
	if (q) {
		size_t *p = (size_t *)q - 2;
		s_now_bytes -= p[0];
		os_free(p);
	}
}

static const lc_img_mem_t s_mem = {img_alloc, img_free, NULL};

/* What the rest of the toy may need of PSRAM while a picture decodes: a camera capture at its default size takes
 * 3 frames of 100 KB and won't start below them plus 512 KB free (aitoy_camera.c); a Wi-Fi session's queues and a
 * TLS connection about 100 KB more. The decode takes no more than free less this (at a smaller scale until it fits,
 * else the picture is refused). */
#define PSRAM_RESERVE (1024u * 1024u)

/* The job's picture was dismissed since it started, or the gadget's owner changed: lc_fetch's stop. */
static bool dismissed(void *arg)
{
	const job_t *job = arg;
	return s_gen != job->gen || mg_bk_setup_owner_gen() != job->owner;
}

typedef struct {
	lc_fetch_t *f;
	uint32_t ended_at;   /* when the stream ended: the download's time */
	job_t *job;
	bool dismissed;      /* the picture was dismissed meanwhile: the download stopped */
} rd_t;

static int read_fetch(void *ctx, uint8_t *buf, size_t len)
{
	rd_t *r = ctx;
	if (dismissed(r->job)) {
		r->dismissed = true;
		return -1;
	}
	int n = lc_fetch_read(r->f, buf, len);
	if (n >= 0 && (size_t)n < len && !r->ended_at) {
		r->ended_at = rtos_get_time();
	}
	return n;
}

typedef struct {
	const char *code;
	char why[160];
	char said[100];   /* what an error page said: the call's answer only */
	int tries;
	size_t bytes;
	uint32_t dl_ms;
} run_t;

/* The picture, decoded as it downloads; once more when the connection let it down (a drop, a timeout, a 5xx),
 * within the time. */
static bool fetch_and_draw(job_t *job, uint16_t *left, uint16_t *right, lc_img_result_t *res, run_t *run, uint32_t t0,
			   uint32_t total_ms)
{
	for (int attempt = 1; attempt <= 2; attempt++) {
		uint32_t used = rtos_get_time() - t0, left_ms = used < total_ms ? total_ms - used : 0;
		const char *code = NULL, *message = NULL;
		lc_fetch_t *f = job->kind == K_URL ? lc_fetch_url(job->target, left_ms, dismissed, job, &code, &message)
						   : lc_fetch_vm(job->target, job->call, left_ms, dismissed, job, &code, &message);
		run->tries = attempt;
		if (!f) {
			run->code = code;
			snprintf(run->why, sizeof(run->why), "%s", message);
			return false;
		}
		bool again = false;
		const char *why = lc_fetch_error(f, &code);
		if (why) {
			run->code = code;
			snprintf(run->why, sizeof(run->why), "%s", why);
			snprintf(run->said, sizeof(run->said), "%s", lc_fetch_said(f));
			again = lc_fetch_retryable(f);
		} else {
			size_t free_ps = rtos_get_psram_free_heap_size();
			size_t budget = free_ps > PSRAM_RESERVE ? free_ps - PSRAM_RESERVE : 0;
			rd_t rd = {.f = f, .job = job};
			lc_img_decode(read_fetch, &rd, job->kind == K_SHOW ? LC_IMG_CENTER : job->row, &s_mem, budget, left,
				      right, res);
			run->bytes = lc_fetch_bytes(f);
			run->dl_ms = (rd.ended_at ? rd.ended_at : rtos_get_time()) - t0;
			if (rd.dismissed) {
				run->code = "cancelled";
				snprintf(run->why, sizeof(run->why), "dismissed before it was shown");
				lc_fetch_close(f);
				return false;
			}
			if (res->ok) {
				lc_fetch_close(f);
				return true;
			}
			if (res->transport && (why = lc_fetch_error(f, &code))) {
				run->code = code;   /* the transport's own reason */
				snprintf(run->why, sizeof(run->why), "%s", why);
				snprintf(run->said, sizeof(run->said), "%s", lc_fetch_said(f));
				again = lc_fetch_retryable(f);
			} else {
				run->code = res->code;
				snprintf(run->why, sizeof(run->why), "%s", res->message ? res->message : "failed");
			}
		}
		lc_fetch_close(f);
		if (!again || attempt == 2 || rtos_get_time() - t0 + 10000 >= total_ms || dismissed(job)) {
			return false;
		}
		BK_LOGW(TAG, "%s: %s; trying once more\r\n", KIND[job->kind], run->why);
		rtos_delay_milliseconds(500);
		if (dismissed(job)) {
			return false;
		}
	}
	return false;
}

static void job_task(beken_thread_arg_t arg)
{
	job_t *job = arg;
	uint32_t t0 = rtos_get_time();
	run_t run = {0};
	lc_img_result_t res = {0};
	size_t free_before = rtos_get_psram_free_heap_size();
	s_now_bytes = s_peak_bytes = 0;
	uint16_t *left = psram_malloc(LC_EYE_PIXELS * 2), *right = psram_malloc(LC_EYE_PIXELS * 2);
	bool ok = left && right && fetch_and_draw(job, left, right, &res, &run, t0, job->total_ms);
	if (!left || !right) {
		run.code = "out_of_memory";
		snprintf(run.why, sizeof(run.why), "not enough memory for the picture");
	}
	uint32_t ms = rtos_get_time() - t0;
	const char *why = NULL;
	if (dismissed(job)) {   /* whatever the download's own reason: it stopped for this */
		ok = false;
		run.code = "cancelled";
		snprintf(run.why, sizeof(run.why), "dismissed before it was shown");
		run.said[0] = 0;
	} else if (ok && job->call && !mg_bk_cmd_call_current(job->call)) {   /* gone, or another owner's now */
		ok = false;
		run.code = "cancelled";
		snprintf(run.why, sizeof(run.why), "the call ended before it was shown");
	} else if (ok && (why = show(job, left, right, job->kind == K_SHOW ? job->duration_ms : 0, &run.code))) {
		ok = false;
		snprintf(run.why, sizeof(run.why), "%s", why);
	}
	cJSON *result = NULL;
	if (ok) {
		result = cJSON_CreateObject();
		left = right = NULL;
		s_shown++;
		cJSON_AddBoolToObject(result, "ok", true);
		cJSON *p = cJSON_AddObjectToObject(result, "payload");
		if (job->kind == K_SHOW) {
			/* the ESP32 Home Link's display.show_image result */
			cJSON_AddNumberToObject(p, "shown_for_ms", job->duration_ms);
			cJSON_AddNumberToObject(p, "width", res.width);
			cJSON_AddNumberToObject(p, "height", res.height);
			cJSON_AddNumberToObject(p, "scale", res.scale);
			cJSON_AddNumberToObject(p, "bytes", (double)run.bytes);
			cJSON_AddNumberToObject(p, "download_ms", run.dl_ms);
		} else {
			/* display.draw_url's */
			cJSON_AddStringToObject(p, "format", res.format);
			cJSON_AddNumberToObject(p, "width", res.width);
			cJSON_AddNumberToObject(p, "height", res.height);
			cJSON_AddNumberToObject(p, "scale", res.scale);
			cJSON_AddNumberToObject(p, "bytes", (double)run.bytes);
			cJSON_AddNumberToObject(p, "ms", ms);
		}
		cJSON_AddStringToObject(p, "eyes", res.across ? "across both" : "both the same");
		snprintf(s_last, sizeof(s_last), "%s ok: %s%s %dx%d of %dx%d (1/%d), %u bytes in %u ms%s, %s", KIND[job->kind],
			 res.progressive ? "progressive " : "", res.format, res.width, res.height, res.src_w, res.src_h,
			 res.scale, (unsigned)run.bytes, (unsigned)ms, run.tries > 1 ? ", the 2nd try" : "",
			 res.across ? "across both eyes" : "on both eyes");
		BK_LOGI(TAG, "on screen: %s\r\n", s_last);
	} else {
		s_failed++;
		snprintf(s_last, sizeof(s_last), "%s failed: %s (%u bytes in %u ms%s)", KIND[job->kind],
			 run.why[0] ? run.why : "failed", (unsigned)run.bytes, (unsigned)ms, run.tries > 1 ? ", 2 tries" : "");
		BK_LOGW(TAG, "not shown: %s (%s)\r\n", s_last, run.code ? run.code : "download_failed");
		if (job->call) {
			/* an error page's words go to Muse only, never to the log (they may echo what its URL carried) */
			char msg[sizeof(run.why) + sizeof(run.said) + 2];
			snprintf(msg, sizeof(msg), "%s%s%s", run.why[0] ? run.why : "failed", run.said[0] ? ": " : "", run.said);
			mg_bk_cmd_error(job->call, msg);
		}
	}
	os_free(left);
	os_free(right);
	if (ok) {
		lc_answer(job->call, KIND[job->kind], result, ms);   /* a NULL result (no memory) answers that */
	}
	/* the deepest this job went (the download's TLS or the decode), and its memory beside what was free */
	unsigned spare = (unsigned)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
	s_stack_used = TASK_STACK - spare;
	s_psram_free = (unsigned)(free_before / 1024);
	s_psram_peak = (unsigned)(s_peak_bytes / 1024);
	s_psram_low = (unsigned)(rtos_get_psram_minimum_free_heap_size() / 1024);
	BK_LOGI(TAG, "%s: %u of %u bytes of stack; PSRAM %u KB free before, the decode's peak %u KB, the lowest free since "
		"boot %u KB\r\n", KIND[job->kind], s_stack_used, (unsigned)TASK_STACK, s_psram_free, s_psram_peak, s_psram_low);
	os_free(job);
	s_busy = false;
	rtos_delete_thread(NULL);
}

/* A job (heap: its target is 784 bytes, too much for the callers' stacks), or NULL. */
static job_t *new_job(uint32_t call, int kind)
{
	job_t *job = os_zalloc(sizeof(*job));
	if (job) {
		job->call = call;
		job->kind = kind;
		job->row = -1;
	}
	return job;
}

/* Takes the job: NULL when it started, else why not (and the job is freed). A call's job has what the invoke has left
 * (its own timeout_ms, else the command's) at most, in all: it never shows after Muse was told it timed out. */
static const char *start(job_t *job, const char **code)
{
	*code = "busy";
	job->total_ms = job->kind == K_SHOW ? SHOW_TOTAL_MS : DRAW_TOTAL_MS;
	if (job->call) {
		job->owner = mg_bk_setup_owner_gen();   /* before the call's check (it ends with its owner), as a line's */
		uint32_t left = mg_bk_cmd_left_ms(job->call);
		if (!left) {
			os_free(job);
			*code = "cancelled";
			return "the call's time ran out";
		}
		job->total_ms = left < job->total_ms ? left : job->total_ms;
		job->until = (rtos_get_time() + left) | 1u;
	}
	rtos_lock_mutex(&s_mtx);
	bool busy = s_busy;
	if (!busy) {
		s_busy = true;
		job->gen = s_gen;
	}
	rtos_unlock_mutex(&s_mtx);
	if (busy) {
		os_free(job);
		return "another image is still downloading";
	}
	beken_thread_t t;
	if (rtos_create_psram_thread(&t, BEKEN_APPLICATION_PRIORITY + 1, "lc_img", job_task, TASK_STACK, job) != BK_OK) {
		os_free(job);
		s_busy = false;
		*code = "out_of_memory";
		return "failed to start the download task";
	}
	return NULL;
}

/* ---- the commands (the mg worker: never waits) ---- */

static void draw_cmd(uint32_t call, const cJSON *params, void *arg)
{
	int kind = (int)(intptr_t)arg;
	job_t *job = new_job(call, kind);
	const char *code, *message;
	if (!job) {
		mg_bk_cmd_error(call, "failed to allocate");
		return;
	}
	if (!lc_draw_parse(params, kind == K_FILE, job->target, kind == K_FILE ? LC_PATH_MAX + 1 : sizeof(job->target),
			   &job->row, &code, &message)) {
		os_free(job);
		mg_bk_cmd_error(call, message);
		return;
	}
	if (job->row != -1 && (job->row < 0 || job->row >= LC_EYE_H)) {
		os_free(job);
		mg_bk_cmd_error(call, "row is off the screen");
		return;
	}
	if ((message = start(job, &code))) {
		mg_bk_cmd_error(call, message);
	}
}

static void show_cmd(uint32_t call, const cJSON *params, void *arg)
{
	(void)arg;
	job_t *job = new_job(call, K_SHOW);
	const char *code, *message;
	if (!job) {
		mg_bk_cmd_error(call, "failed to allocate");
		return;
	}
	if (!lc_show_parse(params, job->target, sizeof(job->target), &job->duration_ms, &code, &message)) {
		os_free(job);
		BK_LOGW(TAG, "display.show_image: %s\r\n", message);
		mg_bk_cmd_error(call, message);
		return;
	}
	BK_LOGI(TAG, "display.show_image: %s for %d ms\r\n", job->target, job->duration_ms);
	if ((message = start(job, &code))) {
		mg_bk_cmd_error(call, message);
	}
}

static void animation_cmd(uint32_t call, const cJSON *params, void *arg)
{
	(void)params;
	(void)arg;
	clear("display.show_animation", true);
	mg_bk_cmd_ok_copy(call, "{}");
}

static mg_bk_cmd_t s_reg[4];

static void reg(int i, const lc_cmd_desc_t *d, mgc_fn fn, int kind)
{
	s_reg[i] = (mg_bk_cmd_t){.name = d->name, .description = d->description, .params = d->params,
				 .timeout_ms = d->timeout_ms, .fn = fn, .arg = (void *)(intptr_t)kind};
	lc_register(&s_reg[i]);
}

void lc_eyes_bk_start(void)
{
	if (rtos_init_mutex(&s_mtx) != BK_OK) {
		BK_LOGE(TAG, "no memory: display.* stay unregistered\r\n");
		return;
	}
	s_owner = mg_bk_setup_owner_gen();
	if (rtos_init_timer(&s_tick, 200, tick, NULL) == BK_OK) {
		rtos_start_timer(&s_tick);
	}
	reg(0, &lc_cmd_draw_url, draw_cmd, K_URL);
	reg(1, &lc_cmd_show_image, show_cmd, K_SHOW);
	reg(2, &lc_cmd_show_animation, animation_cmd, 0);
#if LC_DRAW_FILE
	reg(3, &lc_cmd_draw_file, draw_cmd, K_FILE);
#endif
}

const char *lc_eyes_bk_last(void)
{
	return s_last;
}

size_t lc_eyes_bk_status(char *out, size_t cap)
{
	rtos_lock_mutex(&s_mtx);   /* what's shown, as show() and clear() leave it */
	bool showing = s_showing;
	uint32_t hide_at = s_hide_at;
	char what[sizeof(s_what)];
	memcpy(what, s_what, sizeof(what));
	rtos_unlock_mutex(&s_mtx);
	int32_t left = showing && hide_at ? (int32_t)(hide_at - rtos_get_time()) : 0;
	int n = snprintf(out, cap,
			 "%s%s%s, %s, shown %u, failed %u; the last job: stack %u of %u, PSRAM %u KB free before, peak %u KB, "
			 "lowest free since boot %u KB",
			 showing ? "showing " : "eyes", showing ? what : "", showing ? (hide_at ? "" : " until dismissed") : "",
			 s_busy ? "downloading" : "idle", (unsigned)s_shown, (unsigned)s_failed, s_stack_used, (unsigned)TASK_STACK,
			 s_psram_free, s_psram_peak, s_psram_low);
	if (showing && hide_at && n > 0 && (size_t)n < cap) {
		n += snprintf(out + n, cap - (size_t)n, "; %d ms left", (int)(left > 0 ? left : 0));
	}
	return n > 0 ? (size_t)n : 0;
}

bool lc_eyes_console(const char *l)
{
	if (strncmp(l, "dsp", 3) || (l[3] && l[3] != ' ' && l[3] != '?')) {
		return false;
	}
	char s[400];
	if (!strcmp(l, "dsp?") || !strcmp(l, "dsp")) {
		lc_eyes_bk_status(s, sizeof(s));
		BK_LOGI("mg.con", "@dsp %s\r\n", s);
		if (s_last[0]) {
			BK_LOGI("mg.con", "@dsp last: %s\r\n", s_last);
		}
		return true;
	}
	if (!strcmp(l, "dsp clear")) {
		clear("the console", true);
		BK_LOGI("mg.con", "@dsp cleared\r\n");
		return true;
	}
	/* dsp url <url> [row] | dsp file <path> [ms]: as display.draw_url / display.show_image would, without Muse */
	const char *rest;
	int kind;
	if (!strncmp(l, "dsp url ", 8)) {
		kind = K_URL;
		rest = l + 8;
	} else if (!strncmp(l, "dsp file ", 9)) {
		kind = K_SHOW;
		rest = l + 9;
	} else {
		BK_LOGI("mg.con", "@dsp? | dsp url <url> [row] | dsp file <path> [ms] | dsp clear\r\n");
		return true;
	}
	/* The owner read before the line's check (a Nordic UART line's, on the BLE worker): a change after the check
	 * leaves the job's stale, and its picture is dismissed at once. */
	uint32_t owner = mg_bk_setup_owner_gen();
	if (!mg_bk_console_owner_ok()) {
		BK_LOGI("mg.con", "@dsp: the gadget's owner changed since this line came: refused\r\n");
		return true;
	}
	job_t *job = new_job(0, kind);
	size_t n = strcspn(rest, " ");
	if (!job || !n || n >= sizeof(job->target) || (kind == K_SHOW && n > LC_PATH_MAX)) {
		os_free(job);
		BK_LOGI("mg.con", "@dsp error: %s\r\n", job ? "what to show?" : "no memory");
		return true;
	}
	job->owner = owner;
	job->duration_ms = LC_SHOW_DEFAULT_MS;
	memcpy(job->target, rest, n);
	job->target[n] = 0;
	if (rest[n] == ' ') {
		int v = atoi(rest + n + 1);
		if (kind == K_URL) {
			job->row = v;
		} else {
			job->duration_ms = v == 0 ? 0 : v < LC_SHOW_MIN_MS ? LC_SHOW_MIN_MS : v > LC_SHOW_MAX_MS ? LC_SHOW_MAX_MS : v;
		}
	}
	char shown[48];
	lc_url_shown(job->target, shown, sizeof(shown));
	const char *code, *why = start(job, &code);   /* the job is the task's (or freed) from here */
	BK_LOGI("mg.con", "@dsp %s%s\r\n", why ? "error: " : "started ", why ? why : shown);
	return true;
}
