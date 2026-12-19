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
 * The command path on the BK7258 (AIT1): the device session's credential and its refreshed pair, the
 * VM session over it (core/mgc_core.c) on the mg worker under mg_lock, the command table's public API
 * (mg_bk_cmd.h), device.health, and the console words. The VM session runs over the gadget's own Wi-Fi whenever
 * that has a Noise session up (components/mg_wifi, mgc_set_wifi): the same table, the same handlers, and the
 * device session over BLE carries credentials only meanwhile (docs/wifi.md).
 *   vm?              the session: open or not, registered, task, counters
 *   vm.credit?       what the client granted: its max_message and window, the credit left now, the out queue
 *   vm.req?          the streamed requests: counts, the gadget route, the max reply body
 *   cmd?             the command table
 *   cmd <name> [json]  run a command here, as link.invoke would; its answer stays on the device (a summary). Over
 *                    the Nordic UART, a release build runs it only for a central that passed the token proof on a
 *                    set-up gadget. A wired console's call is trusted as the owner's and runs on across an owner
 *                    change; a Nordic UART line's ends with the owner it came under, as Muse's calls do.
 * Bench builds (CONFIG_MG_AUTOMATION) also take, and release builds answer as bench words:
 *   vm.open          ask the phone for the session now (as a user action)
 *   vm.close         close it (open_request [0])
 *   vm.ping          one link.heartbeat on the open, registered session
 *   vm.req <verb> <path> [json]  a request to the VM with the device's session, its answer logged
 *
 * The refreshed pair goes into the Link setup store (one token set, K and the flags kept,
 * mg_bk_setup_store_pair), its access_expires_at into usr_config sectors 9 and 10 (two copies, the newer
 * valid one wins), bound to that setup set by its sequence and a hash of K. Both go under mg_lock, and only into
 * the set the pair came from: a pair the phone refreshed is dropped once a re-setup, a Forget or the gadget's own
 * refresh has changed the set since its credentials went out.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <driver/gpio.h>
#include <os/mem.h>
#include <os/os.h>

#include "bk_private/bk_cli.h"
#include "mgls_config.h"
#include "mgls_crypto.h"
#include "partitions_gen.h"

#include "mg_bk.h"
#include "mg_bk_cmd.h"
#include "mg_bk_priv.h"
#include "mg_session.h"
#include "mg_wifi.h"

#define TAG "mg.session"

#define SECTOR 4096u
#define EXP_SECTOR0 9u
#define EXP_MAGIC 0x5853474Du   /* "MGSX" */
#define MG_CMD_OUT_MAX (32 * 1024)   /* the device session's out queue: four 8 KB body chunks */

_Static_assert(CONFIG_USR_CONFIG_PARTITION_SIZE >= (EXP_SECTOR0 + 2) * SECTOR, "usr_config holds sectors 9 and 10");

static mg_session_config_t s_cfg;
static bool s_init;
static char s_node_id[40];   /* MGLS_ID_MAX and its NUL fit */
static mgc_identity_t s_id;

/* The node id the stored set names, read at each use under mg_lock ("": none, so no session and no credentials). */
static const char *node_id(void)
{
	if (mg_bk_setup_stored_node_id(s_node_id, sizeof(s_node_id)) < 0) {
		s_node_id[0] = 0;
	}
	return s_node_id;
}

/* ---- memory: PSRAM first ---- */

void *mg_bk_cmd_alloc(size_t n)
{
	void *p = psram_malloc(n);
	return p ? p : os_malloc(n);
}

void mg_bk_cmd_free(void *p)
{
	if (p) {
		os_free(p);
	}
}

static void *ring_alloc(size_t n)
{
	void *p = mg_bk_cmd_alloc(n);
	BK_LOGI(TAG, "session: ring of %u bytes %s\r\n", (unsigned)n, p ? "taken" : "not available");
	return p;
}

/* ---- the core's platform ---- */

static uint32_t p_now(void *c)
{
	(void)c;
	return mg_now_ms();
}

static uint32_t p_sid(void *c)
{
	(void)c;
	return mg_proto_session_id(mg_proto_get());
}

static uint32_t p_cmax(void *c)
{
	(void)c;
	return mg_bk_connected() ? mg_proto_session_client_max(mg_proto_get()) : 0;
}

static size_t p_room(void *c)
{
	(void)c;
	return mg_proto_session_room(mg_proto_get());
}

static bool p_send(void *c, uint32_t s, const uint8_t *m, size_t n)
{
	(void)c;
	return mg_proto_session_send(mg_proto_get(), s, m, n);
}

static uint32_t p_next(void *c, uint32_t s)
{
	(void)c;
	/* 0: nothing to take; otherwise a whole message waits (its size comes with the take) */
	const mg_proto_t *p = mg_proto_get();
	return s && mg_proto_session_id(p) == s && p->session.in_count ? 1u : 0u;
}

static size_t p_take(void *c, uint32_t s, uint8_t *out, size_t cap)
{
	(void)c;
	return mg_proto_session_take(mg_proto_get(), s, out, cap);
}

static void p_request(void *c, bool open)
{
	(void)c;
	mg_proto_session_request(mg_proto_get(), open);
}

static void p_marks(void *c, uint32_t *h, uint32_t *s)
{
	(void)c;
	mg_proto_session_reask_marks(mg_proto_get(), h, s);
}

/* ops.quiet: nothing was part way in or out of the device session just before any of the client's Control writes
 * since the worker's last pass (mg_cmd_before_write, called by the BLE glue before each one: a state report empties
 * the device session's queues). Bytes found in flight count until that pass has looked, whatever later writes find. */
static volatile bool s_quiet = true;

void mg_cmd_before_write(void)
{
	const mg_session_t *s = &mg_proto_get()->session;
	if (s->out_head != NULL || s->in_total != 0) {
		s_quiet = false;
	}
}

static bool p_quiet(void *c)
{
	(void)c;
	return s_quiet;
}

static void p_log(void *c, char lvl, const char *line)
{
	(void)c;
	if (lvl == 'E') {
		BK_LOGE(TAG, "%s\r\n", line);
	} else if (lvl == 'W') {
		BK_LOGW(TAG, "%s\r\n", line);
	} else {
		BK_LOGI(TAG, "%s\r\n", line);
	}
}

/* The VM said Muse unpaired the gadget (mg_cmd_worker clears the setup after the pass), and the setup owner the pass
 * served then: an unpair held while a Link setup session is open goes only to that owner. */
static bool s_unpair_owed, s_unpair_held;
static uint32_t s_unpair_gen;

static void p_unpaired(void *c)
{
	(void)c;
	s_unpair_owed = true;
	s_unpair_gen = mg_bk_setup_owner_gen();
}

static const mgc_ops_t s_ops = {
	.now_ms = p_now,
	.session_id = p_sid,
	.client_max = p_cmax,
	.room = p_room,
	.send = p_send,
	.next_len = p_next,
	.take = p_take,
	.request = p_request,
	.marks = p_marks,
	.log = p_log,
	.alloc = mg_bk_cmd_alloc,
	.release = mg_bk_cmd_free,
	.quiet = p_quiet,
	.unpaired = p_unpaired,
};

/* ---- the Wi-Fi carrier (components/mg_wifi's bridge; never blocks) ---- */

static uint32_t w_sid(void *c)
{
	(void)c;
	return mg_wifi_vm_session();
}

static size_t w_room(void *c)
{
	(void)c;
	return mg_wifi_vm_room();
}

static bool w_send(void *c, uint32_t s, const uint8_t *m, size_t n)
{
	(void)c;
	return mg_wifi_vm_send(s, m, n);
}

static uint32_t w_next(void *c, uint32_t s)
{
	(void)c;
	return mg_wifi_vm_next_len(s);
}

static size_t w_take(void *c, uint32_t s, uint8_t *out, size_t cap)
{
	(void)c;
	return mg_wifi_vm_take(s, out, cap);
}

static void w_end(void *c, uint32_t s)
{
	(void)c;
	mg_wifi_vm_end(s);
}

static void w_registered(void *c, uint32_t s, bool acked)
{
	(void)c;
	mg_wifi_vm_registered(s, acked);
}

static const mgc_carrier_t s_wifi = {
	.session_id = w_sid,
	.max_message = MG_WIFI_VM_MAX_MESSAGE,
	.room = w_room,
	.send = w_send,
	.next_len = w_next,
	.take = w_take,
	.end = w_end,
	.registered = w_registered,
};

static void health_cmd(uint32_t call, const cJSON *params, void *arg);
static const mg_bk_cmd_t HEALTH = {
	.name = "device.health",
	.description = "Report basic Link health, including battery level (percent), voltage, and whether it is "
		       "charging; each is null when the device can't measure it",
	.fn = health_cmd,
};

static void ensure_init(void)
{
	if (s_init) {
		return;
	}
	s_init = true;
	mgc_init(&s_ops);
	mgc_set_wifi(&s_wifi);
	mgc_register(&HEALTH);
}

/* ---- the credential ---- */

typedef struct {
	uint32_t magic;
	uint32_t seq;          /* this record's, higher wins */
	uint32_t setup_seq;    /* the Link setup set it belongs to */
	uint8_t khash[8];      /* SHA-256(K)[0:8] of that set */
	uint64_t expires;      /* access_expires_at, unix seconds (0: none) */
	uint32_t crc;
} exp_rec_t;

static uint32_t exp_addr(int i)
{
	return mg_bk_store_setup_slot(0) + (EXP_SECTOR0 + (unsigned)i) * SECTOR;
}

static bool khash(uint8_t out[8])
{
	uint8_t k[32], h[32];
	if (!mg_bk_setup_proof_key(k)) {
		return false;
	}
	mglsc_sha256(k, sizeof(k), h);
	mglsc_wipe(k, sizeof(k));
	memcpy(out, h, 8);
	return true;
}

/* The newest valid record (slot in *slot), or false. */
static bool exp_load(exp_rec_t *out, int *slot)
{
	bool have = false;
	for (int i = 0; i < 2; i++) {
		exp_rec_t r;
		if (mg_bk_flash_read(exp_addr(i), &r, sizeof(r)) || r.magic != EXP_MAGIC ||
		    r.crc != mg_bk_crc32(&r, offsetof(exp_rec_t, crc))) {
			continue;
		}
		if (!have || (int32_t)(r.seq - out->seq) > 0) {
			*out = r;
			*slot = i;
			have = true;
		}
	}
	return have;
}

/* access_expires_at for the current setup set, or 0 (not known: the app refreshes the pair). */
static uint64_t exp_current(void)
{
	exp_rec_t r;
	int slot;
	uint8_t h[8];
	if (!exp_load(&r, &slot) || !khash(h) || r.setup_seq != mg_bk_setup_seq() || memcmp(r.khash, h, 8)) {
		return 0;
	}
	return r.expires;
}

static bool exp_store(uint64_t expires)
{
	exp_rec_t old, r;
	int slot = 1;
	bool have = exp_load(&old, &slot);
	memset(&r, 0, sizeof(r));
	r.magic = EXP_MAGIC;
	r.seq = have ? old.seq + 1 : 1;
	r.setup_seq = mg_bk_setup_seq();
	r.expires = expires;
	if (!khash(r.khash)) {
		return false;
	}
	r.crc = mg_bk_crc32(&r, offsetof(exp_rec_t, crc));
	uint32_t a = exp_addr(have ? 1 - slot : 0);
	return mg_bk_flash_erase(a, SECTOR) == 0 && mg_bk_flash_write(a, &r, sizeof(r)) == 0;
}

/* The setup set each recent credentials read came from, by the device session's hello_gen at the read: the store's
 * sequence (mg_bk_setup_seq: every commit to the store moves it on, a token refresh too) and the setup's owner
 * generation (mg_bk_setup_owner_gen: the sequence starts again after an erase, the generation never repeats). A hello
 * reads before it is checked and moves hello_gen on once accepted, so the read at gen g is what the hello that took
 * the session to g + 1 handed the phone; a refused hello and an update's size check read at the session's own gen and
 * leave that one alone. Under mg_lock. */
#define READS_KEPT 4
static struct {
	uint32_t gen, seq, owner;
	bool used;
} s_reads[READS_KEPT];
static unsigned s_reads_next;

static void read_note(uint32_t gen, uint32_t seq)
{
	int k = -1;
	for (int i = 0; i < READS_KEPT && k < 0; i++) {
		if (s_reads[i].used && s_reads[i].gen == gen) {
			k = i;
		}
	}
	if (k < 0) {
		k = (int)(s_reads_next++ % READS_KEPT);
	}
	s_reads[k].gen = gen;
	s_reads[k].seq = seq;
	s_reads[k].owner = mg_bk_setup_owner_gen();
	s_reads[k].used = true;
}

/* The set the phone of the session at hello_gen gen holds: false when that hello's read isn't known, or was made under
 * another owner than the gadget's now. */
static bool issued_seq(uint32_t gen, uint32_t *seq)
{
	for (int i = 0; i < READS_KEPT; i++) {
		if (s_reads[i].used && s_reads[i].gen == gen - 1) {
			*seq = s_reads[i].seq;
			return s_reads[i].owner == mg_bk_setup_owner_gen();
		}
	}
	return false;
}

static bool op_credentials(void *ctx, mg_session_creds_t *c)
{
	(void)ctx;
	size_t n;
	memset(c, 0, sizeof(*c));
	bool set_up = mg_bk_set_up();
	/* the store's tokens aren't NUL-terminated: one byte short of the buffers, which start zeroed */
	if (!set_up || mg_bk_setup_read_token(false, c->access_token, sizeof(c->access_token) - 1, &n) ||
	    mg_bk_setup_read_token(true, c->refresh_token, sizeof(c->refresh_token) - 1, &n)) {
		mglsc_wipe(c, sizeof(*c));
		/* set up (or unreadable), yet a stored token couldn't be read now: update_fits() refuses busy rather than
		 * accepting an update unchecked (mg_ble.h) */
		c->unreadable = set_up;
		return false;
	}
	if (!node_id()[0] || strlen(s_node_id) >= sizeof(c->node_id)) {
		BK_LOGW(TAG, "session: the setup names no node id: no credentials handed over (never under a guessed id)\r\n");
		mglsc_wipe(c, sizeof(*c));
		return false;
	}
	snprintf(c->node_id, sizeof(c->node_id), "%s", s_node_id);
	c->access_expires_at = exp_current();
	read_note(mg_proto_get()->session.hello_gen, mg_bk_setup_seq());
	BK_LOGI(TAG, "session: credentials for %s (%s expiry)\r\n", c->node_id, c->access_expires_at ? "with" : "no");
	return true;
}

/* The refreshed pair, into the setup set whose sequence is seq: one commit in the setup store, then its expiry, under
 * mg_lock (no reset or other writer between them). 0 stored, 1 the set changed (nothing stored), < 0 failed. */
static int store_pair(const char *access, const char *refresh, uint64_t expires, uint32_t seq)
{
	mg_lock();
	int rc = mg_bk_setup_store_pair(access, refresh, seq);
	bool exp_ok = rc == 0 && exp_store(expires);
	mg_unlock();
	BK_LOGI(TAG, "session: refreshed tokens %s (%s expiry%s)\r\n",
		rc == 0 ? "saved" : rc == 1 ? "not saved: the setup set changed" : "not saved", expires ? "with" : "no",
		rc == 0 && !exp_ok ? ", expiry not kept" : "");
	return rc;
}

/* A pair the phone of the session at hello_gen gen refreshed from the credentials it was handed; stored only into
 * that set (1: the set changed since, or that hello's read isn't known: nothing stored). Once stored, that phone holds
 * the new set. */
static int store_phone_pair(const char *access, const char *refresh, uint64_t expires, uint32_t gen)
{
	uint32_t seq;
	mg_lock();
	/* not while a Link setup session is open: nothing acts on the stored pair then (credentials_saved 0: the phone
	 * sends it again on its next connection) */
	bool held = mg_bk_setup_open();
	int rc = held ? 1 : issued_seq(gen, &seq) ? store_pair(access, refresh, expires, seq) : 1;
	if (held) {
		BK_LOGW(TAG, "session: refreshed tokens not saved: a Link setup session is open\r\n");
	}
	if (rc == 0) {
		read_note(gen - 1, mg_bk_setup_seq());
	}
	mg_unlock();
	return rc;
}

int mg_cmd_store_pair(const char *access, const char *refresh, uint64_t expires_at, const char *replaces)
{
	size_t cap = MGLS_REFRESH_TOKEN_MAX + 1, n = 0;
	char *cur = mg_bk_cmd_alloc(cap);
	if (!cur) {
		return -1;
	}
	mg_lock();
	uint32_t seq = mg_bk_setup_seq();
	int rc = mg_bk_setup_read_token(true, cur, cap - 1, &n);
	if (rc == 0) {
		cur[n] = 0;
		rc = strcmp(cur, replaces) ? 1 : store_pair(access, refresh, expires_at, seq) == 0 ? 0 : -1;
	}
	mg_unlock();
	mglsc_wipe(cur, cap);
	mg_bk_cmd_free(cur);
	return rc;
}

/* The session core's own store (a pair still waiting when a hello comes): the session's gen is the update's. */
static bool op_store_tokens(void *ctx, const char *access, const char *refresh, uint64_t expires)
{
	(void)ctx;
	return store_phone_pair(access, refresh, expires, mg_proto_get()->session.hello_gen) == 0;
}

static void store_pending(void)
{
	char *access = NULL, *refresh = NULL;
	uint64_t expires = 0;
	uint32_t gen = 0;
	mg_lock();
	bool have = mg_proto_session_take_update(mg_proto_get(), &access, &refresh, &expires, &gen);
	mg_unlock();
	if (!have) {
		return;
	}
	int rc = store_phone_pair(access, refresh, expires, gen);
	mglsc_wipe(access, strlen(access));
	mglsc_wipe(refresh, strlen(refresh));
	mg_bk_cmd_free(access);   /* the session's msg_alloc (mg_session.h, take_update) */
	mg_bk_cmd_free(refresh);
	mg_lock();
	mg_proto_session_update_saved(mg_proto_get(), gen, rc == 0);   /* 1, the set changed: dropped */
	mg_unlock();
}

/* ---- the owner ---- */

/* The owner the command path serves: the setup's owner generation (mg_bk_setup_owner_gen), which every setup commit,
 * clear and unpair moves on, a failed or uncertain one too, and a token refresh never. */
static uint32_t s_owner_gen;
static bool s_owner_known;

/* Under mg_lock: a new owner ends the former owner's session and work (mgc_owner_changed). */
static void owner_check(void)
{
	uint32_t g = mg_bk_setup_owner_gen();
	if (s_owner_known && g == s_owner_gen) {
		return;
	}
	bool changed = s_owner_known;
	s_owner_gen = g;
	s_owner_known = true;
	if (changed) {
		mgc_owner_changed();
		mg_ble_kick();
	}
}

/* ---- the session's reports ---- */

/* The phone's no_network on this link and when it came; any other state clears it at once (and so does every
 * link change). */
static bool s_phone_have;
static uint8_t s_phone_state;
static uint32_t s_phone_at;

bool mg_bk_phone_session_state(uint8_t *state, uint32_t *age_ms)
{
	mg_lock();
	bool have = s_phone_have;
	*state = s_phone_state;
	*age_ms = rtos_get_time() - s_phone_at;
	mg_unlock();
	return have;
}

static void op_state(void *ctx, uint8_t state, uint16_t epoch)
{
	(void)ctx;
	static const char *const names[] = {"closed", "connecting", "open", "no_network", "auth_failed", "not_enrolled", "too_large"};
	BK_LOGI(TAG, "session: state %s, epoch %u\r\n", state < 7 ? names[state] : "?", epoch);
	mg_lock();
	s_phone_have = state == mg_session_state_no_network;   /* connecting, open, closed...: back online or not known */
	s_phone_state = state;
	s_phone_at = rtos_get_time();
	mg_unlock();
	ensure_init();
	mgc_state(state, epoch);
	mg_ble_kick();
	mg_bk_audio_phone_state(state);
}

static void op_message(void *ctx)
{
	(void)ctx;
	mg_ble_kick();
}

static void op_data_refused(void *ctx, const char *why, uint32_t len)
{
	(void)ctx;
	BK_LOGW(TAG, "refused a data message (%u bytes): %s\r\n", (unsigned)len, why);
}

/* mg_proto ops.client_refreshes, asked at each request_status: the app refreshes the pair only while the gadget
 * can't, i.e. while it has no Wi-Fi up (with Wi-Fi it refreshes its own). */
static bool op_client_refreshes(void *ctx)
{
	(void)ctx;
	mg_wifi_status_t ws;
	mg_wifi_status(&ws);
	return ws.state != MG_WIFI_UP;
}

/* ---- the hooks muse_gadget calls (mg_bk_priv.h) ---- */

static void mg_cmd_console_init(void);

void mg_cmd_proto_setup(mg_proto_config_t *cfg, mg_proto_ops_t *ops)
{
	ensure_init();
	s_id = (mgc_identity_t){
		.node_id = node_id(),   /* refreshed at each worker pass, before link.register is built */
		.display_name = mg_bk_name(),
		.platform = "bk7258",
		.version = MG_BK_FW_VERSION,
		.device_family = "gadget",
		.model_id = "muse-gadget-bk7258-ai-toy",   /* protocols/DEVICE.md: AIT1 only in the advertised name */
		.model_name = "AI Toy",
		.wakeup = false,
	};
	mgc_set_identity(&s_id);
	s_cfg = (mg_session_config_t){
		.buf = NULL,
		.alloc = ring_alloc,
		.release = mg_bk_cmd_free,
		.msg_alloc = mg_bk_cmd_alloc,
		.msg_release = mg_bk_cmd_free,
		.max_message = MGC_RX_MAX,
		.window = MGC_RX_MAX,
		.out_max = MG_CMD_OUT_MAX,
		.store_later = true,
		.client_refreshes = true,   /* no Wi-Fi: the app refreshes the pair and writes it back */
	};
	cfg->session = &s_cfg;
	ops->session_credentials = op_credentials;
	ops->session_store_tokens = op_store_tokens;
	ops->session_state = op_state;
	ops->session_message = op_message;
	ops->session_data_refused = op_data_refused;
	ops->client_refreshes = op_client_refreshes;
	mg_cmd_console_init();
}

void mg_cmd_link(bool up)
{
	mg_lock();
	s_phone_have = false;   /* a new link (or none) knows nothing of the phone's network yet */
	ensure_init();
	mgc_link(up);
	mg_unlock();
}

static bool s_busy;

void mg_cmd_worker(void)
{
	store_pending();
	mg_lock();
	ensure_init();
	node_id();
	owner_check();
	s_busy = mgc_poll();
	s_quiet = true;   /* the pass has followed every write before it */
	if (s_unpair_owed) {
		/* a server unpair, as the ESP32 takes it: the setup goes through Link setup's forget (every saved network and
		 * the card's files go), only for the owner the session served then; while a Link setup session is open it waits
		 * (a re-setup's app unpairs the old pairing once it has the new one), and a commit drops it */
		int rc = mg_bk_setup_unpaired(s_unpair_gen);
		if (rc == 2) {
			if (!s_unpair_held) {
				BK_LOGW(TAG, "Muse unpaired the gadget: held until the Link setup session ends\r\n");
			}
			s_unpair_held = true;
		} else {
			if (rc == 0) {
				BK_LOGW(TAG, "Muse unpaired the gadget: its setup and saved networks are cleared\r\n");
			} else if (rc == -1) {
				BK_LOGE(TAG, "Muse unpaired the gadget: the unpair is recorded and isn't done yet (the set proves "
					"nothing; it finishes on its own)\r\n");
			} else if (rc < 0) {
				BK_LOGE(TAG, "Muse unpaired the gadget: its set is still stored (an earlier commit's journal or the "
					"unpair's record didn't take, or whether an unpair is under way can't be read)\r\n");
			} else if (s_unpair_held) {
				BK_LOGI(TAG, "Muse's unpair dropped: the gadget's setup changed meanwhile\r\n");
			}
			s_unpair_owed = s_unpair_held = false;
			owner_check();
		}
	}
	mg_unlock();
}

bool mg_cmd_busy(void)
{
	return s_busy;
}

void mg_cmd_user_action(void)
{
	mg_lock();
	ensure_init();
	mgc_hold(MGC_TASK_USER, MGC_USER_TASK_MS);
	mg_unlock();
	mg_ble_kick();
}

/* ---- the public API ---- */

int mg_bk_cmd_register(const mg_bk_cmd_t *cmd)
{
	mg_lock();
	ensure_init();
	int rc = mgc_register(cmd);
	mg_unlock();
	if (rc) {
		BK_LOGE(TAG, "command %s not added (%d)\r\n", cmd && cmd->name ? cmd->name : "?", rc);
	}
	mg_ble_kick();
	return rc;
}

void mg_bk_cmd_ok(uint32_t call, char *payload)
{
	mg_lock();
	mgc_answer(call, true, payload, NULL);
	mg_unlock();
	mg_ble_kick();
}

void mg_bk_cmd_ok_copy(uint32_t call, const char *payload)
{
	char *p = NULL;
	if (payload) {
		size_t n = strlen(payload) + 1;
		p = mg_bk_cmd_alloc(n);
		if (!p) {
			mg_bk_cmd_error(call, "out of memory");
			return;
		}
		memcpy(p, payload, n);
	}
	mg_bk_cmd_ok(call, p);
}

void mg_bk_cmd_error(uint32_t call, const char *message)
{
	mg_lock();
	mgc_answer(call, false, NULL, message);
	mg_unlock();
	mg_ble_kick();
}

bool mg_bk_cmd_central_ok(void)
{
	mg_lock();
	bool ok = mg_bk_connected() && mg_proto_output_ok(mg_proto_get());
	mg_unlock();
	return ok;
}

bool mg_bk_cmd_output_ok(void)
{
	mg_lock();
	/* over the gadget's own Wi-Fi the output goes to its owner's VM on a session its device token opened (the ESP32
	 * SDK's camera.capture); the token proof is about a BLE central */
	ensure_init();
	owner_check();   /* a session the former owner's credentials opened isn't this owner's */
	bool ok = mgc_on_wifi() || mg_bk_cmd_central_ok();
	mg_unlock();
	return ok;
}

int mg_bk_cmd_request(const char *verb, const char *path, const char *const *hdrs, int nh, const uint8_t *body, size_t len,
		      uint32_t wait_ms, mgc_req_fn done, void *arg)
{
	mg_lock();
	ensure_init();
	int id = mgc_request(verb, path, hdrs, nh, body, len, wait_ms, done, arg);
	mg_unlock();
	mg_ble_kick();
	return id;
}

int mg_bk_cmd_call_request(uint32_t call, const char *verb, const char *path, const char *const *hdrs, int nh,
			   const uint8_t *body, size_t len, uint32_t wait_ms, mgc_req_fn done, void *arg)
{
	mg_lock();
	ensure_init();
	owner_check();   /* a re-setup or Forget committed since the worker's last pass counts now */
	int id = mgc_call_request(call, verb, path, hdrs, nh, body, len, wait_ms, done, arg);
	mg_unlock();
	mg_ble_kick();
	return id;
}

bool mg_bk_cmd_call_current(uint32_t call)
{
	mg_lock();
	ensure_init();
	owner_check();
	bool cur = mgc_call_current(call);
	mg_unlock();
	return cur;
}

uint32_t mg_bk_cmd_left_ms(uint32_t call)
{
	mg_lock();
	ensure_init();
	owner_check();   /* a call that ends with its owner has no time left once the owner changed */
	uint32_t left = mgc_call_left_ms(call);
	mg_unlock();
	return left;
}

int64_t mg_bk_req_open(const char *verb, const char *path, const char *const *headers, bool end_body, mgc_sreq_cb cb,
		       mgc_sreq_hdr_cb hdr_cb, void *ctx)
{
	mg_lock();
	ensure_init();
	int64_t id = mgc_req_open(verb, path, headers, end_body, cb, hdr_cb, ctx);
	mg_unlock();
	mg_ble_kick();
	return id;
}

bool mg_bk_req_send(int64_t id, const void *data, size_t len, bool end_body, int wait_ms)
{
	uint32_t until = rtos_get_time() + (uint32_t)(wait_ms > 0 ? wait_ms : 0);
	for (;;) {
		mg_lock();
		bool ok = mgc_req_send(id, data, len, end_body);
		mg_unlock();
		mg_ble_kick();
		if (ok) {
			return true;
		}
		if ((int32_t)(rtos_get_time() - until) >= 0) {
			return false;
		}
		rtos_delay_milliseconds(5);
	}
}

void mg_bk_req_cancel(int64_t id)
{
	mg_lock();
	mgc_req_cancel(id);
	mg_unlock();
	mg_ble_kick();
}

size_t mg_bk_req_max_body(void)
{
	mg_lock();
	size_t n = mgc_req_max_body();
	mg_unlock();
	return n;
}

bool mg_bk_gadget_route_ok(void)
{
	mg_lock();
	bool ok = mgc_gadget_route_ok();
	mg_unlock();
	return ok;
}

#if !MG_BK_RELEASE
/* vm.req: a streamed request from the console (bench), its answer logged: the status, the headers' count, the
 * bytes, and the first 160 bytes of the body (printable). */
static struct {
	int64_t id;
	int status, hdrs;
	uint32_t bytes, t0;
	char head[161];
	size_t head_n;
} s_vreq;

static void vreq_hdr(void *ctx, const char *k, size_t kl, const char *v, size_t vl)
{
	(void)ctx;
	(void)k;
	(void)kl;
	(void)v;
	(void)vl;
	s_vreq.hdrs++;
}

static void vreq_cb(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
	(void)ctx;
	if (status) {
		s_vreq.status = status;
	}
	s_vreq.bytes += (uint32_t)len;
	for (size_t i = 0; i < len && s_vreq.head_n < sizeof(s_vreq.head) - 1; i++) {
		char c = (char)data[i];
		s_vreq.head[s_vreq.head_n++] = c >= 0x20 && c < 0x7F ? c : '.';
	}
	s_vreq.head[s_vreq.head_n] = 0;
	if (end) {
		BK_LOGI("mg.con", "@vm.req %s %d, %d headers, %u bytes in %u ms: %s\r\n", status < 0 ? "failed" : "HTTP",
			s_vreq.status, s_vreq.hdrs, (unsigned)s_vreq.bytes, (unsigned)(rtos_get_time() - s_vreq.t0), s_vreq.head);
		s_vreq.id = 0;
	}
}
#endif

void mg_bk_cmd_request_cancel(int id)
{
	mg_lock();
	mgc_request_cancel(id);
	mg_unlock();
}

bool mg_bk_cmd_wifi_session(void)
{
	mg_lock();
	bool up = mgc_wifi_up();
	mg_unlock();
	return up;
}

bool mg_bk_cmd_session_open(void)
{
	mg_lock();
	bool open = mgc_on_wifi() || (mg_bk_connected() && mg_proto_session_id(mg_proto_get()) != 0);
	mg_unlock();
	return open;
}

bool mg_bk_cmd_local(uint32_t call)
{
	mg_lock();
	bool l = mgc_call_local(call);
	mg_unlock();
	return l;
}

/* ---- device.health ---- */

#define GPIO_5V_DET GPIO_51   /* USB power present (the charger's 5V_DET, as mg_bk_battery.c reads it) */

static void health_cmd(uint32_t call, const cJSON *params, void *arg)
{
	(void)params;
	(void)arg;
	mg_battery_status_t b;
	bool have = mg_bk_battery_status(&b);
	char s[520];
	char pct[8] = "null", mv[8] = "null";
	if (have) {
		snprintf(pct, sizeof(pct), "%u", b.soc_percent);
		snprintf(mv, sizeof(mv), "%u", b.voltage_mv);
	}
	snprintf(s, sizeof(s),
		 "{\"overall\":\"ok\",\"levels\":{},\"critical\":[],\"warnings\":[],\"metrics\":{\"uptime_seconds\":%u,"
		 "\"heap_free_internal\":%u,\"heap_free_psram\":%u,\"battery_pct\":%s,\"battery_mv\":%s,\"charging\":%s,"
		 "\"usb_power\":%s}}",
		 (unsigned)(mg_now_ms() / 1000), (unsigned)rtos_get_free_heap_size(), (unsigned)rtos_get_psram_free_heap_size(),
		 pct, mv, !have ? "null" : (b.flags & mg_battery_status_flag_charging) ? "true" : "false",
		 bk_gpio_get_input(GPIO_5V_DET) ? "true" : "false");
	/* the network fields, as the ESP32 Home Link's send_device_health: network_ssid (when there is one), version */
	size_t n = strlen(s) - 1;   /* before the closing brace */
	mg_wifi_status_t ws;
	mg_wifi_status(&ws);
	if (ws.ssid[0]) {
		cJSON *j = cJSON_CreateString(ws.ssid);
		char *q = j ? cJSON_PrintUnformatted(j) : NULL;
		if (q && n + strlen(q) + 20 < sizeof(s)) {
			n += (size_t)snprintf(s + n, sizeof(s) - n, ",\"network_ssid\":%s", q);
		}
		cJSON_free(q);
		cJSON_Delete(j);
	}
	snprintf(s + n, sizeof(s) - n, ",\"version\":\"%s\"}", MG_BK_FW_VERSION);
	mg_bk_cmd_ok_copy(call, s);
}

/* ---- console ---- */

/* A console call's answer: release builds log its size only (a payload or an error can carry the owner's data). */
static void local_done(bool ok, const char *payload, const char *error, uint32_t ms, void *arg)
{
	(void)arg;
#if MG_BK_RELEASE
	BK_LOGI("mg.con", "@cmd %s in %u ms: %u bytes\r\n", ok ? "ok" : "error", (unsigned)ms,
		(unsigned)strlen(ok ? payload : error));
#else
	if (!ok) {
		BK_LOGI("mg.con", "@cmd error in %u ms: %s\r\n", (unsigned)ms, error);
		return;
	}
	size_t n = strlen(payload);
	char head[100];
	snprintf(head, sizeof(head), "%.96s", payload);
	for (char *p = head; *p; p++) {
		if (*p == '\r' || *p == '\n') {
			*p = ' ';
		}
	}
	BK_LOGI("mg.con", "@cmd ok in %u ms: %u bytes: %s%s\r\n", (unsigned)ms, (unsigned)n, head, n > 96 ? "..." : "");
#endif
}

#if MG_BK_RELEASE
/* A Nordic UART line runs a Muse command only for a central that passed this set-up gadget's token proof: the
 * command runs as a console call, which handlers trust as the owner's. */
static bool nus_cmd_ok(void)
{
	if (!mg_bk_console_from_nus()) {
		return true;
	}
	mg_lock();
	bool ok = mg_bk_set_up() && mg_bk_connected() && mg_proto_proof_matched(mg_proto_get());
	mg_unlock();
	return ok;
}

static bool bench_word(const char *l)
{
	return !strncmp(l, "vm.req ", 7) || !strcmp(l, "vm.open") || !strcmp(l, "vm.close") || !strcmp(l, "vm.ping") ||
	       !strcmp(l, "session.ping");
}
#endif

static bool line(const char *l)
{
	if (!strcmp(l, "vm?") || !strcmp(l, "vm")) {
		char s[360];
		mg_lock();
		ensure_init();
		mgc_status(s, sizeof(s));
		char node[sizeof(s_node_id)];
		int named = mg_bk_setup_stored_node_id(node, sizeof(node));
		mg_unlock();
		BK_LOGI("mg.con", "@vm %s, node %s\r\n", s,
			named > 0 ? node : named == -2 ? "none (the setup names no id: set it up again)" : "none");
	} else if (!strcmp(l, "vm.req?")) {
		char s[200];
		mg_lock();
		ensure_init();
		mgc_sreq_status(s, sizeof(s));
		mg_unlock();
		BK_LOGI("mg.con", "@vm.req? %s, max body %u\r\n", s, (unsigned)mg_bk_req_max_body());
#if !MG_BK_RELEASE
	} else if (!strncmp(l, "vm.req ", 7)) {
		char verb[8] = "", path[160] = "";
		const char *p = l + 7, *body = NULL;
		if (sscanf(p, "%7s %159s", verb, path) != 2) {
			BK_LOGI("mg.con", "@vm.req <verb> <path> [body]\r\n");
			return true;
		}
		body = strstr(p, path) + strlen(path);
		while (*body == ' ') {
			body++;
		}
		if (s_vreq.id) {
			mg_bk_req_cancel(s_vreq.id);
		}
		memset(&s_vreq, 0, sizeof(s_vreq));
		s_vreq.t0 = rtos_get_time();
		static const char *const json[] = {"content-type", "application/json", NULL};
		s_vreq.id = mg_bk_req_open(verb, path, *body ? json : NULL, !*body, vreq_cb, vreq_hdr, NULL);
		if (s_vreq.id && *body) {
			mg_bk_req_send(s_vreq.id, body, strlen(body), true, 1000);
		}
		BK_LOGI("mg.con", "@vm.req %s %s: %s\r\n", verb, path, s_vreq.id ? "opened (the answer follows)" : "refused");
#endif
	} else if (!strcmp(l, "vm.credit?") || !strcmp(l, "vm.credit")) {
		mg_lock();
		const mg_session_t *s = &mg_proto_get()->session;
		BK_LOGI("mg.con",
			"@vm.credit hello %s, open %s (epoch %u, opened %u), sealed %s, mtu %u; the client: max_message %u, window %u, "
			"credit left %u; out queue %u of %u bytes; ours: max_message %u, window %u, credit given %u\r\n",
			s->hello ? "yes" : "no", s->open ? "yes" : "no", s->epoch, (unsigned)s->opened, s->sealed ? "yes" : "no",
			s->mtu, (unsigned)s->client_max, (unsigned)s->client_window, (unsigned)s->send_credit,
			(unsigned)s->out_bytes, (unsigned)MG_CMD_OUT_MAX, (unsigned)s->cfg.max_message, (unsigned)s->cfg.window,
			(unsigned)s->rx_credit);
		mg_unlock();
#if !MG_BK_RELEASE
	} else if (!strcmp(l, "vm.open")) {
		mg_lock();
		mgc_bench_open();
		mg_unlock();
		mg_ble_kick();
		BK_LOGI("mg.con", "@vm.open asked\r\n");
	} else if (!strcmp(l, "vm.close")) {
		mg_lock();
		mgc_bench_close();
		mg_unlock();
		mg_ble_kick();
		BK_LOGI("mg.con", "@vm.close asked\r\n");
	} else if (!strcmp(l, "vm.ping") || !strcmp(l, "session.ping")) {
		mg_lock();
		mgc_bench_ping();
		mg_unlock();
		mg_ble_kick();
		BK_LOGI("mg.con", "@vm.ping queued\r\n");
#else
	} else if (bench_word(l)) {
		BK_LOGI("mg.con", "@%.*s: a bench build word (tools/build.sh --bench)\r\n", (int)strcspn(l, " "), l);
#endif
	} else if (!strcmp(l, "cmd?")) {
		mg_lock();
		ensure_init();
		int n = mgc_count();
		for (int i = 0; i < n; i++) {
			const mgc_cmd_t *c = mgc_get(i);
			BK_LOGI("mg.con", "@cmd %s (timeout %u ms)\r\n", c->name,
				(unsigned)(c->timeout_ms ? c->timeout_ms : MGC_DEFAULT_TIMEOUT_MS));
		}
		mg_unlock();
		BK_LOGI("mg.con", "@cmd? %d commands\r\n", n);
	} else if (!strncmp(l, "cmd ", 4)) {
#if MG_BK_RELEASE
		if (!nus_cmd_ok()) {
			BK_LOGI("mg.con", "@cmd needs this connection's token proof on a set-up gadget (or the UART)\r\n");
			return true;
		}
#endif
		char name[40];
		const char *p = l + 4;
		size_t k = 0;
		while (*p && *p != ' ' && k < sizeof(name) - 1) {
			name[k++] = *p++;
		}
		name[k] = 0;
		while (*p == ' ') {
			p++;
		}
		char params[256];
		if (mgc_params_words(p, params, sizeof(params))) {
			BK_LOGI("mg.con", "@cmd error: params are a JSON object or name=value words (cmd %s width=480 quality=40)\r\n",
				name);
			return true;
		}
		mg_lock();
		ensure_init();
		owner_check();
		bool owner = mg_bk_console_owner_ok();   /* a Nordic UART line: its owner is still the gadget's */
		/* a Nordic UART line's call ends with that owner, wherever it is queued; a wired console's runs on */
		int rc = owner ? mgc_invoke_local(name, params, mg_bk_console_from_nus(), local_done, NULL) : 0;
		mg_unlock();
		if (!owner) {
			BK_LOGI("mg.con", "@cmd: the gadget's owner changed since this line came: refused\r\n");
		} else if (rc) {
			BK_LOGI("mg.con", "@cmd error: the params aren't a JSON object\r\n");
		}
		mg_ble_kick();
	} else {
		return false;
	}
	return true;
}

static void cli_word(char *buf, int len, int argc, char **argv)
{
	(void)buf;
	(void)len;
	char l[200];
	size_t n = 0;
	l[0] = 0;
	for (int i = 0; i < argc && n < sizeof(l) - 1; i++) {
		n += (size_t)snprintf(l + n, sizeof(l) - n, "%s%s", i ? " " : "", argv[i]);
	}
	if (!line(l)) {
		BK_LOGI("mg.con", "@? %s\r\n", l);
	}
}

static const struct cli_command s_words[] = {
	{"vm?", "the device session: vm? (bench builds: vm.open | vm.close | vm.ping)", cli_word},
	{"vm.open", "bench builds: ask the phone for the device session now", cli_word},
	{"vm.close", "bench builds: close the device session", cli_word},
	{"vm.ping", "bench builds: one link.heartbeat", cli_word},
	{"vm.credit?", "what the phone granted the device session (max message, window, credit)", cli_word},
	{"vm.req", "bench builds: vm.req <verb> <path> [json body]: a daemon request (streamed), its answer logged", cli_word},
	{"vm.req?", "the streamed requests: counts, the gadget route, the max reply body", cli_word},
	{"cmd?", "the Muse command table", cli_word},
	{"cmd", "cmd <name> [json]: run a Muse command here", cli_word},
};

static void mg_cmd_console_init(void)
{
	cli_register_commands(s_words, sizeof(s_words) / sizeof(s_words[0]));
	mg_bk_console_set_ext(line);
}
