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
 * test_motion: aitoy_motion.c's console words that write the owner's axis map (motion map, motion cal face) across an
 * owner change: a Nordic UART line whose owner changed since it came writes nothing, checked and written in one hold
 * of the owner lock (every owner change takes it); the owner's own line and the wired console save it as before. The
 * file under test is included whole; the board records what it's asked. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../aitoy_motion.c"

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
static bool line_ok = true;   /* the line's owner still holds (mg_bk_console_owner_ok) */
static int owner_held, map_writes, writes_unlocked;
static mg_bk_motion_settings_t settings;
static am_vec_t reading;

void mg_bk_setup_owner_lock(void) { owner_held++; }
void mg_bk_setup_owner_unlock(void) { owner_held--; }
bool mg_bk_console_owner_ok(void) { return line_ok; }
void mg_bk_motion_settings(mg_bk_motion_settings_t *out) { *out = settings; }
void mg_bk_set_motion_settings(const mg_bk_motion_settings_t *s)
{
	map_writes += s->motion_map != settings.motion_map;
	writes_unlocked += !owner_held;
	settings = *s;
}
bool gs_read(am_vec_t *g)
{
	*g = reading;
	return true;
}
void mg_bk_console_set_ext(bool (*line)(const char *line)) { (void)line; }
uint32_t mg_now_ms(void) { return 0; }
int gs_init(void (*isr)(void)) { (void)isr; return -1; }
unsigned gs_events(void) { return 0; }
bool gs_int_active(void) { return false; }
void gs_set_tap(uint8_t ths) { (void)ths; }
uint8_t gs_tap(void) { return 0; }
int gs_regs(char *out, size_t n) { return snprintf(out, n, "-"); }
int aitoy_haptics_init(void) { return 0; }
uint32_t aitoy_haptics_service(uint32_t now) { (void)now; return AM_NEVER; }
void aitoy_haptics_console(const char *line, char *out, size_t n) { (void)line; snprintf(out, n, "-"); }
void aitoy_leds_init(void) {}
uint32_t aitoy_leds_service(uint32_t now) { (void)now; return AM_NEVER; }
void aitoy_leds_status(char *out, size_t n) { snprintf(out, n, "-"); }
void aitoy_motion_read_answer(uint32_t call) { (void)call; }
void aitoy_power_off(uint32_t wake_s) { (void)wake_s; }
void aitoy_power_service(void) {}
void aitoy_ui_bounce(void) {}
void aitoy_ui_screen(bool on) { (void)on; }
bool aitoy_ui_screen_is_on(void) { return true; }
void aitoy_ui_set_gaze(float x, float y) { (void)x, (void)y; }
int cli_register_commands(const struct cli_command *c, int n) { (void)c, (void)n; return 0; }
bk_err_t rtos_init_mutex(beken_mutex_t *m) { *m = (beken_mutex_t)1; return BK_OK; }
bk_err_t rtos_lock_mutex(beken_mutex_t *m) { (void)m; return BK_OK; }
bk_err_t rtos_unlock_mutex(beken_mutex_t *m) { (void)m; return BK_OK; }
bk_err_t rtos_init_semaphore(beken_semaphore_t *s, int max) { (void)max; *s = (beken_semaphore_t)1; return BK_OK; }
bk_err_t rtos_get_semaphore(beken_semaphore_t *s, uint32_t ms) { (void)s, (void)ms; return BK_OK; }
bk_err_t rtos_set_semaphore(beken_semaphore_t *s) { (void)s; return BK_OK; }
bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg)
{
	(void)t, (void)prio, (void)name, (void)fn, (void)stack, (void)arg;
	return -1;
}
void rtos_delay_milliseconds(uint32_t ms) { (void)ms; }
uint32_t rtos_enter_critical(void) { return 0; }
void rtos_exit_critical(uint32_t irq) { (void)irq; }

int main(void)
{
	uint16_t yx = 0, identity = 0;
	bool parsed = am_map_parse("+y+x+z", &yx);
	parsed = am_map_parse("+x+y+z", &identity) && parsed;
	CHECK(parsed, "(the maps)");
	s_map = settings.motion_map = identity;

	line_ok = false;   /* a Nordic UART line admitted under the former owner, run after the change */
	CHECK(console_line("motion map +y+x+z") && !map_writes && s_map == identity,
	      "motion map from a former owner's line: nothing written");
	line_ok = true;
	CHECK(console_line("motion map +y+x+z") && map_writes == 1 && settings.motion_map == yx && s_map == yx &&
		      !writes_unlocked,
	      "the owner's own line: saved, in the owner lock's hold");

	reading = (am_vec_t){0, 1, 0};   /* upright */
	CHECK(console_line("motion cal up") && map_writes == 1, "cal up: RAM only");
	reading = (am_vec_t){0, 0, 1};   /* face up */
	line_ok = false;
	CHECK(console_line("motion cal face") && map_writes == 1 && settings.motion_map == yx && s_map == yx,
	      "cal face from a former owner's line: nothing written");
	line_ok = true;
	CHECK(console_line("motion cal face") && map_writes == 2 && settings.motion_map == identity && s_map == identity &&
		      !writes_unlocked && !owner_held,
	      "the owner's own: saved, in the owner lock's hold");

	printf("%s motion map writes across an owner change: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks,
	       fails);
	return fails ? 1 : 0;
}
