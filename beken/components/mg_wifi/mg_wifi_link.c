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
 * The gadget's own session to its Muse VM over Wi-Fi (docs/wifi.md). While Wi-Fi is up (not on a Link setup's trial
 * network) and the gadget is set up, this task asks Muse for the VM (fetch_vms with the device token, refreshed on a refusal), opens TLS to the
 * Noise host (hatch.metaaivm.com), and runs the Noise session (link/mg_link_session.c: the WebSocket upgrade with the
 * VM's token, the Noise XX handshake through noise_core). Once it is up, the command path (components/mg_cmd) runs
 * the VM session over it through the bridge (link/mg_link_carrier.c): its control stream, link.register with the
 * gadget's command table, link.invoke, its own requests, while the device session over BLE carries credentials only.
 * Once link.register is acknowledged, the home-network tunnel's stream rides the same session (mg_wifi_tunnel.c).
 * Then it tries again: 1, 2, 4 ... 15 s, 60 s after a refusal; a session up 30 s resets the backoff. Each try is
 * bound to the setup it started under (ops->setup_gen): a re-setup or a Forget ends it, and a fetch or handshake
 * that finishes after one is dropped. No try starts while a Link setup session is open (ops->setup_open: fetch_vms
 * would ask with the pair a re-setup's app revokes); a session already up stays.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "mg_link_carrier.h"
#include "mg_link_session.h"
#include "mg_noise.h"
#include "mg_wifi.h"
#include "mg_wifi_priv.h"
#include "mg_wifi_tls.h"

#define TAG "mg.link"

#define TASK_STACK (14 * 1024)
#define IO_TIMEOUT_MS 15000
#define KEEPALIVE_MS 60000
#define RX_TIMEOUT_MS 150000     /* the ESP32's RX_IDLE_TIMEOUT_MS: two keepalive pings unanswered */
#define BACKOFF_MIN_MS 1000
#define BACKOFF_MAX_MS 15000
#define BACKOFF_REFUSED_MS 60000
#define STABLE_MS 30000          /* a session up this long resets the backoff */
#define OUT_Q (24 * 1024)        /* the command path's messages waiting to go (three 8 KB body chunks) */
#define IN_Q (32 * 1024)         /* the VM's messages waiting for the command path (two at the 16 KB most) */

_Static_assert(MG_WIFI_VM_MAX_MESSAGE == MGN_RAW_MAX, "the carrier's max message is the Noise session's");

static beken_thread_t s_task;
static beken_semaphore_t s_kick;
static beken_mutex_t s_mtx, s_lc_mtx;
static volatile bool s_enabled = true;
static volatile bool s_broken;   /* a crypto self-test failed at boot: never on */
static mgl_state_t s_st;         /* the running session's (mgl_run writes it; read as a hint) */
static mg_wifi_link_t s_l;       /* under s_mtx */
static uint32_t s_next_at, s_backoff;
static mglc_t s_lc;
static bool s_lc_ok;
static uint32_t s_gen;           /* the setup the running try started under (the task's own) */

static uint32_t now_ms(void)
{
	return rtos_get_time();
}

static bool after(uint32_t t, uint32_t now)
{
	return (int32_t)(now - t) >= 0;
}

/* ---- the bridge to the command path ---- */

static uint32_t setup_gen(void)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	return ops && ops->setup_gen ? ops->setup_gen() : 0;
}

static void lc_lock(void *ctx)
{
	(void)ctx;
	rtos_lock_mutex(&s_lc_mtx);
}

static void lc_unlock(void *ctx)
{
	(void)ctx;
	rtos_unlock_mutex(&s_lc_mtx);
}

static void lc_kick(void *ctx)
{
	(void)ctx;
	const mg_wifi_ops_t *ops = mgw_ops();
	if (ops && ops->kick) {
		ops->kick();
	}
}

/* Asked by the command path in the hold of the setup's lock that every owner change takes: a session opened for an
 * owner that has changed since (its try began before the change and its stop check came first) never reaches it. */
uint32_t mg_wifi_vm_session(void)
{
	return s_lc_ok ? mglc_session_id(&s_lc, setup_gen()) : 0;
}

size_t mg_wifi_vm_room(void)
{
	return s_lc_ok ? mglc_room(&s_lc) : 0;
}

bool mg_wifi_vm_send(uint32_t sid, const uint8_t *msg, size_t len)
{
	return s_lc_ok && mglc_send(&s_lc, sid, msg, len);
}

uint32_t mg_wifi_vm_next_len(uint32_t sid)
{
	return s_lc_ok ? mglc_next_len(&s_lc, sid) : 0;
}

size_t mg_wifi_vm_take(uint32_t sid, uint8_t *out, size_t cap)
{
	return s_lc_ok ? mglc_take(&s_lc, sid, out, cap) : 0;
}

void mg_wifi_vm_registered(uint32_t sid, bool acked)
{
	if (s_lc_ok) {
		mglc_set_registered(&s_lc, sid, acked);
	}
}

void mg_wifi_vm_end(uint32_t sid)
{
	if (s_lc_ok) {
		mglc_end(&s_lc, sid);
		if (s_kick) {
			rtos_set_semaphore(&s_kick);
		}
	}
}

/* ---- the session's io over TLS ---- */

static int io_write(void *ctx, const uint8_t *buf, size_t len)
{
	return mgw_tls_write(ctx, buf, len);
}

static int io_read(void *ctx, uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
	return mgw_tls_read(ctx, buf, cap, timeout_ms);
}

static int io_random(uint8_t *out, size_t n)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	return ops && ops->random ? ops->random(out, n) : -1;
}

/* The session's buffers (about 130 KB) go in PSRAM: nothing DMA reads them. */
static void *io_alloc(size_t n)
{
	return psram_malloc(n);
}

static void io_release(void *p)
{
	os_free(p);   /* psram_free is os_free */
}

static void io_log(int level, const char *line)
{
	if (level >= 2) {
		BK_LOGE(TAG, "%s\r\n", line);
	} else if (level == 1) {
		BK_LOGW(TAG, "%s\r\n", line);
	} else {
		BK_LOGI(TAG, "%s\r\n", line);
	}
}

static void io_sleep(uint32_t ms)
{
	rtos_delay_milliseconds(ms);
}

/* Never on a Link setup's trial network: a re-setup's network isn't the running owner's yet. */
static bool can_run(void)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	mg_wifi_status_t ws;
	mg_wifi_status(&ws);
	return s_enabled && ws.state == MG_WIFI_UP && !ws.trial && ops && ops->set_up && ops->set_up();
}

/* The stored set's node id (ops->node_id: > 0 named, -2 a set that names none, -1 none to be read): no session runs
 * under a guessed one. */
static int node_named(void)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	char node[40];   /* a node id of up to 32 bytes (MGLS_ID_MAX) */
	return ops && ops->node_id ? ops->node_id(node, sizeof(node)) : -1;
}

static bool setup_open(void)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	return ops && ops->setup_open && ops->setup_open();
}

static bool io_stop(void *ctx)
{
	(void)ctx;
	return !can_run() || setup_gen() != s_gen;
}

/* ---- status ---- */

static void set_why(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_why(const char *fmt, ...)
{
	va_list ap;
	rtos_lock_mutex(&s_mtx);
	va_start(ap, fmt);
	vsnprintf(s_l.why, sizeof(s_l.why), fmt, ap);
	va_end(ap);
	rtos_unlock_mutex(&s_mtx);
}

void mg_wifi_link_status(mg_wifi_link_t *out)
{
	if (!s_mtx) {
		memset(out, 0, sizeof(*out));
		out->enabled = s_enabled;
		out->last_result = -1;
		return;
	}
	rtos_lock_mutex(&s_mtx);
	*out = s_l;
	rtos_unlock_mutex(&s_mtx);
	uint32_t now = now_ms();
	out->enabled = s_enabled;
	out->phase = s_st.phase;
	out->up_ms = s_st.phase == MGL_PH_UP ? now - s_st.up_at : 0;
	out->msgs_in = s_st.msgs_in;
	out->msgs_out = s_st.msgs_out;
	out->pings = s_st.pings;
	out->pongs = s_st.pongs;
	out->next_ms = s_st.phase == MGL_PH_IDLE && !after(s_next_at, now) ? s_next_at - now : 0;
}

bool mg_wifi_link_enabled(void)
{
	return s_enabled;
}

uint32_t mg_wifi_link_gen(void)
{
	return s_gen;
}

void mg_wifi_link_kick(void)
{
	if (s_kick) {
		s_next_at = now_ms();
		rtos_set_semaphore(&s_kick);
	}
}

void mg_wifi_link_enable(bool on)
{
	if (on && s_broken) {
		BK_LOGW(TAG, "VM session stays off: a crypto self-test failed at boot\r\n");
		return;
	}
	s_enabled = on;
	BK_LOGI(TAG, "VM session over Wi-Fi %s\r\n", on ? "on" : "off (this boot)");
	mg_wifi_link_kick();
}

/* ---- one try ---- */

static void schedule(int result, uint32_t up_ms)
{
	if (up_ms >= STABLE_MS) {
		s_backoff = 0;
	}
	if (result == MGL_AUTH_REFUSED) {
		s_backoff = BACKOFF_REFUSED_MS;
	} else if (result == MGL_STOPPED) {
		s_backoff = 0;
	} else {
		s_backoff = s_backoff < BACKOFF_MIN_MS ? BACKOFF_MIN_MS : s_backoff * 2;
		if (s_backoff > BACKOFF_MAX_MS) {
			s_backoff = BACKOFF_MAX_MS;
		}
	}
	s_next_at = now_ms() + s_backoff;
	if (s_backoff) {
		BK_LOGI(TAG, "next try in %u s\r\n", (unsigned)(s_backoff / 1000));
	}
}

static void attempt(void)
{
	char nh[MGW_URL_MAX + 1], host[64];
	uint16_t port = 443;
	mgw_vm_t vm;
	uint32_t up_ms = 0;

	rtos_lock_mutex(&s_mtx);
	s_l.attempts++;
	rtos_unlock_mutex(&s_mtx);
	s_gen = setup_gen();   /* before the token is read: a setup that commits after this ends the try */
	int fr = mgw_fetch_vm(&vm);
	if (fr == MG_MUSE_OK && io_stop(NULL)) {
		set_why("the setup changed during fetch_vms");
		mgw_vm_free(&vm);
		schedule(MGL_STOPPED, 0);
		return;
	}
	if (fr != MG_MUSE_OK || !vm.token || !vm.id[0]) {
		bool no_id = fr == MG_MUSE_OK && vm.token && !vm.id[0];
		set_why("fetch_vms: %s", fr == MG_MUSE_AUTH_REFUSED ? "the device token was refused"
					 : fr == MG_MUSE_NO_SETUP  ? "not set up"
					 : fr == MG_MUSE_WAITING   ? "not while a Link setup session is open"
					 : no_id                    ? "the VM picked has no id to take"
					 : fr == MG_MUSE_OK         ? "no VM with a token"
								    : "failed");
		mgw_vm_free(&vm);
		/* a VM with no id backs off like any failure, as the other clients do; a setup session's end is waited for
		 * below */
		schedule(fr == MG_MUSE_WAITING                                      ? MGL_STOPPED
			 : !no_id && (fr == MG_MUSE_AUTH_REFUSED || fr == MG_MUSE_OK) ? MGL_AUTH_REFUSED
										: MGL_FAILED,
			 0);
		return;
	}
	mg_wifi_endpoints(nh, sizeof(nh), NULL, 0);
	if (mgl_host_parse(nh[0] ? nh : MGL_DEFAULT_NOISE_HOST, host, sizeof(host), &port) != 0) {
		snprintf(host, sizeof(host), "%s", MGL_DEFAULT_NOISE_HOST);
		port = 443;
	}
	rtos_lock_mutex(&s_mtx);
	snprintf(s_l.host, sizeof(s_l.host), "%s", host);
	snprintf(s_l.vm_name, sizeof(s_l.vm_name), "%s", vm.name);
	rtos_unlock_mutex(&s_mtx);
	BK_LOGI(TAG, "connecting to %s:%u for VM \"%s\"\r\n", host, (unsigned)port, vm.name);
	mgw_tls_t *tls = mgw_tls_open(host, port, IO_TIMEOUT_MS, io_random);
	if (!tls) {
		set_why("no TLS connection to %s", host);
		mgw_vm_free(&vm);
		schedule(MGL_FAILED, 0);
		return;
	}
	mgl_io_t io = {
		.ctx = tls,
		.write = io_write,
		.read = io_read,
		.now_ms = now_ms,
		.random = io_random,
		.alloc = io_alloc,
		.release = io_release,
		.log = io_log,
		.stop = io_stop,
		.sleep_ms = io_sleep,
	};
	mgl_params_t p = {
		.host = host,
		.vm_id = vm.id,
		.vm_token = vm.token,
		.carrier = &s_lc,
		.owner = s_gen,
		.tunnel = mg_wifi_tunnel_ensure(),
		.keepalive_ms = KEEPALIVE_MS,
		.rx_timeout_ms = RX_TIMEOUT_MS,
		.io_timeout_ms = IO_TIMEOUT_MS,
	};
	enum mgl_result r = mgl_run(&io, &p, &s_st);
	bool came_up = s_st.up_at != 0;
	if (came_up) {
		up_ms = now_ms() - s_st.up_at;
	}
	mgw_tls_close(tls);
	mgw_vm_free(&vm);
	rtos_lock_mutex(&s_mtx);
	s_l.last_result = r;
	s_l.sessions += came_up;
	snprintf(s_l.why, sizeof(s_l.why), "%s", s_st.why);
	rtos_unlock_mutex(&s_mtx);
	schedule(r, up_ms);
}

static void task(void *arg)
{
	(void)arg;
	uint32_t t0 = now_ms();
	int st = mgn_x25519_selftest();
	BK_LOGI(TAG, "X25519 self-test (RFC 7748): %s in %u ms\r\n", st ? "FAILED" : "ok", (unsigned)(now_ms() - t0));
	if (st) {
		set_why("X25519 self-test failed (step %d): no VM session", -st);
		s_enabled = false;
		s_broken = true;
	}
	uint8_t *probe = psram_malloc(64);
	int gp = probe ? mgn_gcm_selftest(probe) : -9;
	if (probe) {
		psram_free(probe);
	}
	BK_LOGI(TAG, "AES-GCM self-test: %s\r\n", gp ? "FAILED" : "ok");
	if (gp) {
		set_why("AES-GCM self-test failed: no VM session");
		s_enabled = false;
		s_broken = true;
	}
	for (;;) {
		uint32_t now = now_ms();
		uint32_t wait = after(s_next_at, now) ? 1000 : s_next_at - now;
		rtos_get_semaphore(&s_kick, wait > 1000 ? 1000 : wait);
		if (!can_run()) {
			s_backoff = 0;
			continue;
		}
		if (setup_open()) {
			set_why("waiting: a Link setup session is open");
			continue;
		}
		int named = node_named();
		if (named <= 0) {
			set_why(named == -2 ? "the setup names no node id: no session (set it up again)"
					    : "the setup can't be read or proves nothing: no session");
			continue;
		}
		if (after(s_next_at, now_ms())) {
			attempt();
		}
	}
}

int mg_wifi_link_start(void)
{
	if (s_task) {
		return 0;
	}
	if (rtos_init_mutex(&s_mtx) != BK_OK || rtos_init_mutex(&s_lc_mtx) != BK_OK || rtos_init_semaphore(&s_kick, 1) != BK_OK) {
		return -1;
	}
	uint8_t *oq = psram_malloc(OUT_Q), *iq = psram_malloc(IN_Q);
	if (!oq || !iq) {
		BK_LOGE(TAG, "no memory for the command path's queues\r\n");
		if (oq) {
			psram_free(oq);
		}
		if (iq) {
			psram_free(iq);
		}
		return -2;
	}
	mglc_ops_t lops = {NULL, lc_lock, lc_unlock, lc_kick};
	mglc_init(&s_lc, &lops, oq, OUT_Q, iq, IN_Q);
	s_lc_ok = true;
	s_l.last_result = -1;
	if (rtos_create_thread(&s_task, BEKEN_APPLICATION_PRIORITY, "mg_link", task, TASK_STACK, NULL) != BK_OK) {
		BK_LOGE(TAG, "no memory for the task\r\n");
		s_task = NULL;
		return -2;
	}
	return 0;
}
