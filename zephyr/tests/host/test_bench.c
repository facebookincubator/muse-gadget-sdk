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

/* The bench console (src/mg_bench.c) on a release build: its d and u go to
 * the app work queue in order (a d at a waiting setup is refused there),
 * and none is ever lost. The console's thread is run here on a scripted
 * console; the button and the rest of the app are stand-ins. */

#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/console/console.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>

#include "check.h"
#include "mg_app.h"
#include "mg_audio.h"
#include "mg_button.h"
#include "mg_connparam.h"
#include "mg_core.h"
#include "mg_health.h"
#include "mg_psa.h"
#include "mg_session.h"
#include "mg_settings.h"
#include "mg_setup.h"
#include "mg_setup_store.h"
#include "mg_token_proof.h"

/* The console: the script's keys, typed 1 ms apart from when type() is
 * called, into the console's input buffer (CONFIG_CONSOLE_GETCHAR_BUFSIZE,
 * 16): what arrives while it holds 16 unread is dropped, as the UART's
 * handler drops it; then the test takes over again. */
#define TTY_RING 16
static const char *script;
static size_t script_len, read_i, skip_from, skip_to;
static int64_t script_t0;
static jmp_buf script_done;

int console_init(void)
{
	return 0;
}

int console_getchar(void)
{
	if (read_i == skip_from) {
		read_i = skip_to; /* those arrived with the buffer full */
	}
	if (read_i >= script_len) {
		longjmp(script_done, 1);
	}
	if (host_now_ms < script_t0 + (int64_t)read_i) {
		host_now_ms = script_t0 + (int64_t)read_i; /* waits for the next key */
	}
	size_t arrived = MIN(script_len, (size_t)(host_now_ms - script_t0) + 1);

	if (arrived - read_i > TTY_RING && skip_to <= read_i) {
		skip_from = read_i + TTY_RING;
		skip_to = arrived;
	}
	return script[read_i++];
}

/* The app work queue busy for ms from now: its work waits. */
static void busy(int ms)
{
	host_hold_work = true;
	host_busy_until = host_now_ms + ms;
}

static k_thread_entry_t bench_entry;

k_tid_t k_thread_create(struct k_thread *new_thread, k_thread_stack_t *stack, size_t stack_size,
			k_thread_entry_t entry, void *p1, void *p2, void *p3, int prio,
			uint32_t options, k_timeout_t delay)
{
	(void)stack, (void)stack_size, (void)p1, (void)p2, (void)p3, (void)prio, (void)options,
		(void)delay;
	bench_entry = entry;
	return new_thread;
}

int k_thread_name_set(k_tid_t thread, const char *name)
{
	(void)thread, (void)name;
	return 0;
}

/* The console's thread reads the script. */
static void type(const char *keys)
{
	script = keys;
	script_len = strlen(keys);
	script_t0 = host_now_ms;
	read_i = 0;
	skip_from = skip_to = 0;
	if (setjmp(script_done) == 0) {
		bench_entry(NULL, NULL, NULL);
	}
}

/* The button: what the console's d and u gave it. */
static int injected;
static bool held;

void mg_button_inject(bool pressed)
{
	injected++;
	held = pressed;
}

static bool pending; /* a setup waits for its press */

bool mg_setup_confirm_pending(void)
{
	return pending;
}

/* The rest of the app, as the console's status and lines read it. */
const struct mg_settings *mg_settings_get(void)
{
	static struct mg_settings st;

	return &st;
}
bool mg_core_is_connected(void)
{
	return false;
}
bool mg_core_is_ready(void)
{
	return false;
}
size_t mg_core_client_line(char *out, size_t cap, bool with_name)
{
	(void)with_name;
	return (size_t)snprintf(out, cap, "no client");
}
int mg_core_set_bench(bool on, const char *who, bool wired)
{
	(void)on, (void)who, (void)wired;
	return -ENOTCONN;
}
unsigned int mg_session_replies_dropped(void)
{
	return 0;
}
int mg_app_battery_mv(void)
{
	return -1;
}
uint8_t mg_app_battery_percent(void)
{
	return 0;
}
int mg_app_usb_present(void)
{
	return -1;
}
void mg_audio_gate_stats(struct mg_audio_gate_stats *st)
{
	memset(st, 0, sizeof(*st));
}
size_t mg_audio_levels(struct mg_cap_record *out, size_t max)
{
	(void)out, (void)max;
	return 0;
}
size_t mg_health_status(char *buf, size_t len)
{
	return (size_t)snprintf(buf, len, "healthy");
}
void mg_health_bench_request(uint8_t req)
{
	(void)req;
}
void mg_connparam_client_mode(uint8_t mode)
{
	(void)mode;
}
void mg_connparam_switch_listen(bool on)
{
	(void)on;
}
int mg_ble_reach_test(void)
{
	return -EPERM;
}
int mg_ble_tx_dead_test(void)
{
	return -EPERM;
}
int mg_ble_att_dead_test(void)
{
	return -EPERM;
}
void mg_setup_set_device_key_auth(int v)
{
	(void)v;
}
bool mg_setup_store_complete(void)
{
	return false;
}
int mg_setup_store_get_tokens(char *access, size_t access_cap, size_t *access_len, char *refresh,
			      size_t refresh_cap, size_t *refresh_len)
{
	(void)access, (void)access_cap, (void)access_len, (void)refresh, (void)refresh_cap,
		(void)refresh_len;
	return -ENOENT;
}
int mg_setup_store_update_tokens_exp(const char *access, size_t access_len, const char *refresh,
				     size_t refresh_len, uint64_t exp)
{
	(void)access, (void)access_len, (void)refresh, (void)refresh_len, (void)exp;
	return -ENOENT;
}
bool mg_token_proof_matched(void)
{
	return false;
}
void mg_psa_wipe(void *buf, size_t len)
{
	memset(buf, 0, len);
}
void sys_reboot(int type)
{
	(void)type;
}

/* The talk key held, then quick taps while the app work queue is busy, more
 * than its queue holds: the last u still ends the press (the turn and the
 * mic don't stay open). A key left out of the full queue costs a tap; the
 * console never waits for room meanwhile, so its own input buffer never
 * fills and drops what's typed after (the last u with it). */
static void test_keys_never_lost(void)
{
	printf("  bench: a release build's last u always ends the press, the app work queue busy\n");
	mg_bench_init();
	type("d");
	CHECK(injected == 1 && held);
	busy(1000);
	type("udududud" "u");
	host_release_work();
	CHECK(injected == 10 && !held);

	/* A longer burst, more than the queue and the console's buffer hold
	 * while the app is busy (a setup's crypto, a flash write). */
	type("d");
	CHECK(held);
	busy(1000);
	type("d" "udududududududududududududud" "u");
	host_now_ms = host_busy_until;
	host_release_work();
	CHECK(!held);

	/* A d at a waiting setup is still refused; its u releases nothing of
	 * the console's (the button's merge holds none). */
	int was = injected;

	pending = true;
	type("d");
	CHECK(injected == was);
	pending = false;
	type("u");
	CHECK(injected == was + 1 && !held);
}

HOST_MAIN(test_keys_never_lost)
