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
 * test_cmd_bk: mg_cmd_bk.c's session credentials glue (op_credentials): an unreadable stored credential on a set-up
 * device returns false with c->unreadable set and wiped buffers, so mg_session's update_fits() refuses busy rather
 * than accepting a credential update unchecked; an unset device or a legacy set without a node id leaves unreadable
 * false. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../mg_cmd_bk.c"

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

/* ---- board stubs ---- */
static mg_proto_t stub_proto;
static bool stub_set_up;
static int stub_fail_access, stub_fail_refresh;
static const char *stub_node = "gadget-040506";

uint32_t rtos_get_time(void) { return 0; }
void rtos_delay_milliseconds(uint32_t ms) { (void)ms; }
size_t rtos_get_free_heap_size(void) { return 0; }
size_t rtos_get_psram_free_heap_size(void) { return 0; }
int bk_gpio_get_input(int id) { (void)id; return 0; }
int cli_register_commands(const struct cli_command *c, int n) { (void)c, (void)n; return 0; }

void mg_lock(void) {}
void mg_unlock(void) {}
uint32_t mg_now_ms(void) { return 0; }
void mg_ble_kick(void) {}
mg_proto_t *mg_proto_get(void) { return &stub_proto; }
uint32_t mg_proto_session_id(const mg_proto_t *p) { (void)p; return 0; }
uint32_t mg_proto_session_client_max(const mg_proto_t *p) { (void)p; return 0; }
size_t mg_proto_session_room(const mg_proto_t *p) { (void)p; return 0; }
bool mg_proto_session_send(mg_proto_t *p, uint32_t s, const uint8_t *m, size_t n) { (void)p, (void)s, (void)m, (void)n; return false; }
size_t mg_proto_session_take(mg_proto_t *p, uint32_t s, uint8_t *o, size_t c) { (void)p, (void)s, (void)o, (void)c; return 0; }
void mg_proto_session_request(mg_proto_t *p, bool open) { (void)p, (void)open; }
void mg_proto_session_reask_marks(const mg_proto_t *p, uint32_t *h, uint32_t *s) { (void)p; *h = *s = 0; }
bool mg_proto_session_take_update(mg_proto_t *p, char **a, char **r, uint64_t *e, uint32_t *g) { (void)p, (void)a, (void)r, (void)e, (void)g; return false; }
void mg_proto_session_update_saved(mg_proto_t *p, uint32_t g, bool ok) { (void)p, (void)g, (void)ok; }
bool mg_proto_output_ok(const mg_proto_t *p) { (void)p; return false; }
bool mg_proto_proof_matched(const mg_proto_t *p) { (void)p; return false; }

bool mg_bk_connected(void) { return false; }
const char *mg_bk_name(void) { return "MuseGadget-AIT1-040506"; }
bool mg_bk_set_up(void) { return stub_set_up; }
bool mg_bk_battery_status(mg_battery_status_t *out) { (void)out; return false; }
void mg_bk_audio_phone_state(uint8_t state) { (void)state; }

int mg_bk_setup_stored_node_id(char *out, size_t cap)
{
	if (!stub_node || !stub_node[0]) {
		if (cap) {
			out[0] = 0;
		}
		return -2;
	}
	return snprintf(out, cap, "%s", stub_node);
}
bool mg_bk_setup_proof_key(uint8_t k[32]) { (void)k; return false; }
uint32_t mg_bk_setup_seq(void) { return 1; }
uint32_t mg_bk_setup_owner_gen(void) { return 1; }
int mg_bk_setup_read_token(bool refresh, char *out, size_t cap, size_t *len)
{
	if ((!refresh && stub_fail_access) || (refresh && stub_fail_refresh)) {
		return -1;
	}
	const char *t = refresh ? "refresh-tok" : "access-tok";
	size_t n = strlen(t);
	if (n > cap) {
		return -1;
	}
	memcpy(out, t, n);
	*len = n;
	return 0;
}
int mg_bk_setup_store_pair(const char *a, const char *r, uint32_t seq) { (void)a, (void)r, (void)seq; return -1; }
bool mg_bk_setup_open(void) { return false; }
int mg_bk_setup_unpaired(uint32_t gen) { (void)gen; return 1; }

uint32_t mg_bk_store_setup_slot(int i) { return (uint32_t)i * 4096u; }
int mg_bk_flash_read(uint32_t addr, void *data, uint32_t len) { (void)addr, (void)data, (void)len; return -1; }
int mg_bk_flash_erase(uint32_t addr, uint32_t len) { (void)addr, (void)len; return -1; }
int mg_bk_flash_write(uint32_t addr, const void *data, uint32_t len) { (void)addr, (void)data, (void)len; return -1; }
uint32_t mg_bk_crc32(const void *data, size_t len) { (void)data, (void)len; return 0; }

void mg_bk_console_set_ext(bool (*fn)(const char *)) { (void)fn; }
bool mg_bk_console_from_nus(void) { return false; }
bool mg_bk_console_owner_ok(void) { return true; }

uint32_t mg_wifi_vm_session(void) { return 0; }
size_t mg_wifi_vm_room(void) { return 0; }
bool mg_wifi_vm_send(uint32_t s, const uint8_t *m, size_t n) { (void)s, (void)m, (void)n; return false; }
uint32_t mg_wifi_vm_next_len(uint32_t s) { (void)s; return 0; }
size_t mg_wifi_vm_take(uint32_t s, uint8_t *o, size_t c) { (void)s, (void)o, (void)c; return 0; }
void mg_wifi_vm_end(uint32_t s) { (void)s; }
void mg_wifi_vm_registered(uint32_t s, bool acked) { (void)s, (void)acked; }
void mg_wifi_status(mg_wifi_status_t *out) { memset(out, 0, sizeof(*out)); }

int mglsc_sha256(const uint8_t *d, size_t n, uint8_t out[32]) { (void)d, (void)n; memset(out, 0, 32); return 0; }
void mglsc_wipe(void *p, size_t n) { memset(p, 0, n); }

int main(void)
{
	mg_session_creds_t c;

	stub_set_up = false;
	stub_fail_access = stub_fail_refresh = 0;
	CHECK(!op_credentials(NULL, &c) && !c.unreadable, "unset device: false, not unreadable");

	stub_set_up = true;
	CHECK(op_credentials(NULL, &c) && !c.unreadable && !strcmp(c.node_id, "gadget-040506") &&
		      !strcmp(c.access_token, "access-tok") && !strcmp(c.refresh_token, "refresh-tok"),
	      "set up and readable: true, credentials filled");

	stub_fail_access = 1;
	CHECK(!op_credentials(NULL, &c) && c.unreadable && !c.access_token[0] && !c.refresh_token[0],
	      "set up, access token unreadable: false with c->unreadable set");

	stub_fail_access = 0;
	stub_fail_refresh = 1;
	CHECK(!op_credentials(NULL, &c) && c.unreadable && !c.access_token[0] && !c.refresh_token[0],
	      "set up, refresh token unreadable: false with c->unreadable set and access token wiped");

	stub_fail_refresh = 0;
	stub_node = "";
	CHECK(!op_credentials(NULL, &c) && !c.unreadable && !c.access_token[0] && !c.refresh_token[0],
	      "set up without a node id: false, tokens wiped, not unreadable");

	printf("%s command path credentials glue: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
