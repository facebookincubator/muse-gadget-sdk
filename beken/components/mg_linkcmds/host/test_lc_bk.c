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
 * test_lc_bk: lc_bk.c's voice.configure volume across an owner change. A call queued for one owner that runs once
 * the owner changed (in the queue, or between its start and its write) writes no volume into the next owner's
 * settings: the job's owner is checked and the volume written in one hold of the owner lock (every owner change takes
 * it). The owner's own call, and a job bound to no owner (the wired console's), write as before. The file under test is
 * included whole; the board records what it's asked. A former owner's call answers owner_changed whatever it asked:
 * the level already set, or none (the report), tells it nothing of the next owner's. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../lc_bk.c"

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

/* ---- the board ---- */
static uint32_t owner_gen = 1;
static int owner_held, volume_writes, writes_unlocked;
static uint8_t volume = 50;

uint32_t mg_bk_setup_owner_gen(void) { return owner_gen; }
void mg_bk_setup_owner_lock(void) { owner_held++; }
void mg_bk_setup_owner_unlock(void) { owner_held--; }
uint8_t mg_bk_speaker_volume(void) { return volume; }
void mg_bk_volume_changed(uint8_t v)
{
	volume = v;
	volume_writes++;
	writes_unlocked += !owner_held;
}
void aitoy_ui_caption(const char *text, uint32_t ms) { (void)text, (void)ms; }
bool mg_bk_console_from_nus(void) { return false; }
bool mg_bk_console_owner_ok(void) { return true; }
void mg_bk_console_set_ext(bool (*line)(const char *line)) { (void)line; }
void mg_bk_cmd_error(uint32_t call, const char *message) { (void)call, (void)message; }
void mg_bk_cmd_ok(uint32_t call, char *payload) { (void)call; free(payload); }
void *mg_bk_cmd_alloc(size_t n) { return malloc(n); }
bool mg_bk_cmd_central_ok(void) { return true; }
uint32_t mg_bk_cmd_left_ms(uint32_t call) { (void)call; return 1000; }
bool mg_bk_cmd_local(uint32_t call) { (void)call; return false; }
int mg_bk_cmd_register(const mg_bk_cmd_t *cmd) { (void)cmd; return 0; }
void lc_ble_bk_close(const char *why) { (void)why; }
void lc_ble_bk_start(void) {}
size_t lc_ble_bk_status(char *out, size_t cap) { return (size_t)snprintf(out, cap, "-"); }
bool lc_ble_console(const char *line) { (void)line; return false; }
void lc_eyes_bk_start(void) {}
size_t lc_eyes_bk_status(char *out, size_t cap) { return (size_t)snprintf(out, cap, "-"); }
bool lc_eyes_console(const char *line) { (void)line; return false; }
const char *lc_eyes_bk_last(void) { return ""; }
void lc_net_bk_start(void) {}
size_t lc_net_bk_status(char *out, size_t cap) { return (size_t)snprintf(out, cap, "-"); }
bool lc_net_console(const char *line) { (void)line; return false; }
uint32_t rtos_get_time(void) { return 0; }
bk_err_t rtos_init_queue(beken_queue_t *q, const char *name, uint32_t size, int count)
{
	(void)q, (void)name, (void)size, (void)count;
	return -1;
}
bk_err_t rtos_push_to_queue(beken_queue_t *q, void *item, uint32_t ms) { (void)q, (void)item, (void)ms; return -1; }
bk_err_t rtos_pop_from_queue(beken_queue_t *q, void *item, uint32_t ms) { (void)q, (void)item, (void)ms; return -1; }
bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg)
{
	(void)t, (void)prio, (void)name, (void)fn, (void)stack, (void)arg;
	return -1;
}
int cli_register_commands(const struct cli_command *c, int n) { (void)c, (void)n; return 0; }

static bool answered_ok(cJSON *r)
{
	bool ok = cJSON_IsTrue(cJSON_GetObjectItem(r, "ok"));
	cJSON_Delete(r);
	return ok;
}

int main(void)
{
	cJSON *p = cJSON_Parse("{\"volume\":30}");
	/* a call that came under owner 1, running (as the command task runs it: s_run) once the owner changed */
	s_run = (job_t){.call = 7, .owner = 1, .bound = true};
	owner_gen = 2;
	CHECK(!answered_ok(voice_run("voice.configure", p)) && volume == 50 && !volume_writes,
	      "a former owner's call: no volume written into the next owner's settings");
	owner_gen = 1;
	CHECK(answered_ok(voice_run("voice.configure", p)) && volume == 30 && volume_writes == 1 && !writes_unlocked &&
		      !owner_held,
	      "the owner's own call: written, in the owner lock's hold");
	/* a former owner's call for the level already set, or for none (the report): owner_changed, nothing told */
	s_run = (job_t){.call = 8, .owner = 1, .bound = true};
	owner_gen = 2;
	cJSON *same = cJSON_Parse("{\"volume\":30}"), *none = cJSON_Parse("{}");
	cJSON *r = voice_run("voice.configure", same);
	cJSON *e = cJSON_GetObjectItem(r, "error");
	CHECK(!cJSON_IsTrue(cJSON_GetObjectItem(r, "ok")) && e &&
		      !strcmp(cJSON_GetObjectItem(e, "code")->valuestring, "owner_changed") && volume_writes == 1,
	      "the level already set: owner_changed, not ok");
	cJSON_Delete(r);
	CHECK(!answered_ok(voice_run("voice.configure", none)), "no level (the report): owner_changed");
	cJSON_Delete(same);
	cJSON_Delete(none);
	/* a job bound to no owner (the wired console's): written whatever the owner */
	cJSON_Delete(p);
	p = cJSON_Parse("{\"volume\":40}");
	s_run = (job_t){.owner = 1, .bound = false};
	owner_gen = 3;
	CHECK(answered_ok(voice_run("voice.configure", p)) && volume == 40 && volume_writes == 2,
	      "a job bound to no owner: written");
	cJSON_Delete(p);
	memset(&s_run, 0, sizeof(s_run));

	printf("%s voice.configure across an owner change: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
