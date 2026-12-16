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
 * test_console: mg_bk_console.c's words that store the owner's settings, from a Nordic UART line whose owner changed
 * since it came (a Forget, an unpair, a revocation or a re-setup between the line's admission and its word): the
 * speaker level isn't stored for the next owner, nor is the set forgotten; the owner's own line and the wired console
 * change it as before. The file under test is included whole; the board records what it's asked. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../mg_bk_console.c"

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
static beken_thread_t task = (beken_thread_t)1;
static uint32_t owner_gen = 1;
static uint8_t volume = 50;
static int volume_saves, forgets, reports;
static char reply[256];

beken_thread_t *rtos_get_current_thread(void) { return &task; }
void rtos_delay_milliseconds(uint32_t ms) { (void)ms; }
void bk_reboot(void) {}
int cli_register_commands(const struct cli_command *c, int n) { (void)c, (void)n; return 0; }
void mg_lock(void) {}
void mg_unlock(void) {}
uint32_t mg_bk_setup_owner_gen(void) { return owner_gen; }
uint8_t mg_bk_speaker_volume(void) { return volume; }
bool mg_bk_setup_storage_fault(void)
{
	return false;
}

void mg_bk_store_flush(void)
{
}

void mg_bk_set_speaker_volume(uint8_t v, bool save)
{
	volume = v;
	volume_saves += save;
}
mg_proto_t *mg_proto_get(void) { return NULL; }
void mg_proto_report_setting(mg_proto_t *p, uint8_t param) { (void)p, (void)param; reports++; }
int mg_bk_setup_forget(void) { forgets++; return 0; }
int mg_bk_ble_status(char *out, size_t cap) { snprintf(out, cap, "-"); return 0; }
const char *mg_bk_store_sdk_token(size_t *len) { *len = 0; return NULL; }
int mg_bk_store_set_sdk_token(const char *tok, size_t len) { (void)tok, (void)len; return 0; }
int mg_bk_smp_status(char *out, size_t cap) { snprintf(out, cap, "-"); return 0; }
bool mg_bk_setup_simulated_press(void) { return false; }
void mg_bk_ble_pause(uint32_t secs) { (void)secs; }
bool mg_bk_ble_pause_waiting(void) { return false; }
bool mg_bk_wifi_console(const char *line, void (*out)(const char *s, void *ctx), void *ctx)
{
	(void)line, (void)out, (void)ctx;
	return false;
}
void mg_bk_wifi_brief(void (*out)(const char *s, void *ctx), void *ctx) { (void)out, (void)ctx; }
size_t mg_bk_line_join(char *out, size_t cap, int argc, char *const argv[])
{
	(void)argc, (void)argv;
	if (cap) {
		out[0] = 0;
	}
	return 0;
}
void mg_smp_sha256_init(void *ctx) { (void)ctx; }
void mg_smp_sha256_update(void *ctx, const uint8_t *data, uint32_t len) { (void)ctx, (void)data, (void)len; }
void mg_smp_sha256_final(void *ctx, uint8_t out[32]) { (void)ctx; memset(out, 0, 32); }

static void out(const char *s, void *ctx)
{
	(void)ctx;
	snprintf(reply, sizeof(reply), "%s", s);
}

int main(void)
{
	/* a line admitted under the former owner, its word run after the change */
	uint32_t admitted = owner_gen++;
	mg_bk_console_nus_line("vol 20", true, admitted, out, NULL);
	CHECK(volume == 50 && !volume_saves && !reports && strstr(reply, "refused"),
	      "a former owner's line: the level isn't stored for the next owner");
	mg_bk_console_nus_line("mg.clear", true, admitted, out, NULL);
	CHECK(!forgets && strstr(reply, "refused"), "nor is the set forgotten");
	mg_bk_console_nus_line("vol", true, admitted, out, NULL);
	CHECK(!strncmp(reply, "@vol 50", 7), "reading the level isn't a change");

	mg_bk_console_nus_line("vol 20", true, owner_gen, out, NULL);
	CHECK(volume == 20 && volume_saves == 1 && reports == 1 && !strncmp(reply, "@vol 20", 7), "the owner's own line: stored");
	mg_bk_console_line("vol 30", out, NULL);
	CHECK(volume == 30 && volume_saves == 2 && !strncmp(reply, "@vol 30", 7), "the wired console: stored");

	printf("%s console words across an owner change: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
