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
 * The Muse account API over the gadget's own Wi-Fi (docs/wifi.md):
 * - GET {api_url_v2}/fetch_vms with the device access token from Link setup, as the ESP32 Home Link's vm_api.c
 *   does: the account's VMs, and the picked one's id, name and auth token: the VM the phone was on at setup while
 *   the list has it, else the account's default, else the first, as the ESP32's vm_select_unbound() (`wifi vm`; the
 *   VM session, mg_wifi_link.c, before each connection).
 * - When fetch_vms refuses the access token, POST {api_url_v2}/device_token/refresh with the refresh token
 *   (core/mg_token_core.c: when, and what), store the new pair in the Link setup store, and ask again once. A 401
 *   from the refresh endpoint is final, as on the ESP32: the gadget unpairs (ops->revoke_pair: the refused pair only;
 *   every saved network goes with it). A 403, a 5xx, a timeout or no answer keeps the pair, and so does a 401 to a
 *   refresh sent without the node id saved with the setup.
 * - While a Link setup session is open (ops->setup_open), neither asks Muse with the stored pair, and a 401 already on
 *   its way unpairs nothing (ops->revoke_pair holds it): a re-setup's app revokes the old pair once it has minted the
 *   new one. A commit replaces the pair; after a session without one, the next refused refresh unpairs as above.
 * Tokens never reach a log; buffers that held one are wiped.
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "cJSON.h"

#include "mg_https_core.h"
#include "mg_token_core.h"
#include "mg_wifi.h"
#include "mg_wifi_priv.h"
#include "mg_wifi_tls.h"

#define TAG "mg.muse"

#define TASK_STACK (12 * 1024)
#define TOKEN_CAP (MGT_ACCESS_MAX + 1)
#define REQ_CAP (MGT_REFRESH_MAX + 1024)
#define RESP_CAP (32 * 1024)
#define IO_TIMEOUT_MS 15000
#define AUTO_GAP_MS 60000

static beken_thread_t s_task;
static beken_semaphore_t s_go;
static beken_mutex_t s_mtx;   /* s_m */
static beken_mutex_t s_api;   /* one API flow at a time (the VM session, `wifi vm`, `wifi refresh`) */
static mg_wifi_muse_t s_m;
static mgt_state_t s_tok = {.last = -1};
static uint32_t s_last_auto;
static bool s_started_once;
static volatile bool s_want_refresh;

static void wipe(void *p, size_t n)
{
	mgt_wipe(p, n);
}

/* The locks, made once by mg_wifi_start before any of its tasks runs (none in SAFE mode: nothing here runs then). */
int mg_wifi_muse_init(void)
{
	if (!s_mtx && (rtos_init_mutex(&s_mtx) != BK_OK || rtos_init_mutex(&s_api) != BK_OK)) {
		return -1;
	}
	return 0;
}

static bool lock(void)
{
	if (!s_mtx) {
		return false;
	}
	rtos_lock_mutex(&s_mtx);
	return true;
}

static void unlock(bool locked)
{
	if (locked) {
		rtos_unlock_mutex(&s_mtx);
	}
}

static void set(int state, int http, const char *note)
{
	bool l = lock();
	s_m.state = state;
	s_m.http = http;
	s_m.at_ms = rtos_get_time();
	snprintf(s_m.note, sizeof(s_m.note), "%s", note ? note : "");
	unlock(l);
}

void mg_wifi_muse_status(mg_wifi_muse_t *out)
{
	bool l = lock();
	*out = s_m;
	out->refreshes = s_tok.refreshes;
	out->refresh_refused = s_tok.refused;
	out->refresh_failed = s_tok.failed;
	out->refresh_last = s_tok.last;
	out->refresh_ago_ms = s_tok.last >= 0 ? rtos_get_time() - s_tok.last_ms : 0;
	unlock(l);
}

const char *mg_wifi_muse_state_name(int st)
{
	static const char *const n[] = {"not tried", "asking", "reached",   "token refused",
					"failed",    "not set up", "waiting"};
	return (unsigned)st < sizeof(n) / sizeof(n[0]) ? n[st] : "?";
}

const char *mg_wifi_refresh_result_name(int r)
{
	return mgt_result_name(r);
}

/* A Link setup session is open: nothing asks Muse with the stored pair until it ends. */
static bool setup_open(void)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	return ops && ops->setup_open && ops->setup_open();
}

static int random_bytes(uint8_t *out, size_t n)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	return ops && ops->random ? ops->random(out, n) : -1;
}

/* One request; the whole response (the server closes) into resp. 0, or < 0 (logged). */
static int https(const char *host, uint16_t port, const char *req, size_t req_len, char *resp, size_t cap, size_t *got)
{
	*got = 0;
	bool answered = false;
	mgw_tls_t *t = mgw_tls_open(host, port, IO_TIMEOUT_MS, random_bytes);
	if (!t) {
		return -1;
	}
	uint32_t link = mgw_link_now();   /* the link the connection was made over (0: the station isn't up) */
	int rc = mgw_tls_write(t, (const uint8_t *)req, req_len);
	while (rc == 0) {
		if (*got >= cap - 1) {
			BK_LOGE(TAG, "response over %u B\r\n", (unsigned)cap);
			rc = -1;
			break;
		}
		int r = mgw_tls_read(t, (uint8_t *)resp + *got, cap - 1 - *got, IO_TIMEOUT_MS);
		mgh_head_t h;
		if (r > 0) {
			*got += (size_t)r;
			resp[*got] = 0;
			bool head = mgh_head(resp, *got, &h) == 0;
			if (head && !answered) {
				answered = true;
				mgw_muse_answered(link);   /* Muse's status, as it arrives (a setup's network on trial is kept) */
			}
			if (head && !h.chunked && h.content_length >= 0 && *got >= h.head_len + (size_t)h.content_length) {
				break;
			}
			continue;
		}
		resp[*got] = 0;
		if (r < 0 && mgh_head(resp, *got, &h) == 0) {
			break;   /* the server closed after the response: the parse says whether it's whole */
		}
		BK_LOGE(TAG, "%s after %u B\r\n", r == 0 ? "no answer" : "the connection ended", (unsigned)*got);
		rc = -1;
	}
	mgw_tls_close(t);
	return rc;
}

/* An API response: resp holds it all; body points into it (NUL-terminated, dechunked). */
typedef struct {
	char *resp;
	size_t got;
	char *body;
	long body_len;
	int status;
	int64_t date_s;   /* the Date header, 0 none */
} api_resp_t;

static void api_free(api_resp_t *r)
{
	if (r->resp) {
		wipe(r->resp, r->got < RESP_CAP ? r->got + 1 : RESP_CAP);
		psram_free(r->resp);
	}
	memset(r, 0, sizeof(*r));
}

/* {api_url_v2}<rel> with an optional bearer value and JSON body. The HTTP status (> 0), or < 0 (logged). */
static int api_call(const char *method, const char *rel, const char *bearer, const char *json, api_resp_t *r)
{
	char api[MGW_URL_MAX + 1], host[128], base[160], path[200];
	uint16_t port;
	memset(r, 0, sizeof(*r));
	mg_wifi_endpoints(NULL, 0, api, sizeof(api));
	if (mgh_url_parse(api, host, sizeof(host), &port, base, sizeof(base)) != 0) {
		BK_LOGE(TAG, "api_url_v2 isn't an https URL\r\n");
		return -1;
	}
	snprintf(path, sizeof(path), "%s%s", base, rel);
	char *req = os_malloc(REQ_CAP);
	r->resp = psram_malloc(RESP_CAP);
	if (!req || !r->resp) {
		BK_LOGE(TAG, "%s: no memory\r\n", rel);
		if (req) {
			os_free(req);
		}
		api_free(r);
		return -1;
	}
	int rl = mgh_request(req, REQ_CAP, method, host, path, bearer, json);
	if (rl < 0) {
		BK_LOGE(TAG, "%s: request too long\r\n", rel);
		wipe(req, REQ_CAP);
		os_free(req);
		api_free(r);
		return -1;
	}
	BK_LOGI(TAG, "%s https://%s%s\r\n", method, host, path);
	int rc = https(host, port, req, (size_t)rl, r->resp, RESP_CAP, &r->got);
	wipe(req, REQ_CAP);
	os_free(req);
	mgh_head_t h;
	if (rc != 0 || mgh_head(r->resp, r->got, &h) != 0) {
		if (rc == 0) {
			BK_LOGE(TAG, "%s: no HTTP response head in %u B\r\n", rel, (unsigned)r->got);
		}
		api_free(r);
		return -1;
	}
	r->status = h.status;
	r->date_s = h.date_s;
	r->body = r->resp + h.head_len;
	r->body_len = (long)(r->got - h.head_len);
	if (h.chunked) {
		r->body_len = mgh_dechunk(r->body, (size_t)r->body_len);
	} else if (h.content_length >= 0 && h.content_length < r->body_len) {
		r->body_len = h.content_length;
	}
	if (r->body_len < 0) {
		BK_LOGE(TAG, "%s: HTTP %d with a bad body\r\n", rel, h.status);
		api_free(r);
		return -1;
	}
	r->body[r->body_len] = 0;
	return h.status;
}

/* ---- the device token refresh's ops ---- */

static int t_read(void *ctx, char *access, size_t acap, char *refresh, size_t rcap)
{
	(void)ctx;
	const mg_wifi_ops_t *ops = mgw_ops();
	return ops && ops->read_pair ? ops->read_pair(access, acap, refresh, rcap) : -1;
}

#define CLOCK_SET_AFTER 1704067200LL   /* 2024-01-01: an earlier clock isn't set (app.c WALL_CLOCK_SET_AFTER) */

/* access_expires_at from expires_in: the gadget's clock if it's set, else the answer's Date (app.c
 * access_expires_from); 0 when neither is known. */
static uint64_t expires_from(const mgt_pair_t *p)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	if (p->expires_in_s <= 0) {
		return 0;
	}
	int64_t now = ops && ops->unix_now ? (int64_t)ops->unix_now() : 0;
	if (now >= CLOCK_SET_AFTER) {
		return (uint64_t)(now + p->expires_in_s);
	}
	return p->date_s >= CLOCK_SET_AFTER ? (uint64_t)(p->date_s + p->expires_in_s) : 0;
}

static int t_store(void *ctx, const mgt_pair_t *pair, const char *replaces)
{
	(void)ctx;
	const mg_wifi_ops_t *ops = mgw_ops();
	uint64_t exp = expires_from(pair);
	int rc = ops && ops->store_pair ? ops->store_pair(pair->access, pair->refresh, exp, replaces) : -1;
	BK_LOGI(TAG, "the refreshed pair %s (%s expiry)\r\n",
		rc == 0 ? "is saved in the Link setup store" : rc == 1 ? "isn't saved: the store holds a newer pair"
								       : "was NOT saved",
		exp ? "with" : "no");
	return rc;
}

static int t_revoke(void *ctx, const char *refresh)
{
	(void)ctx;
	const mg_wifi_ops_t *ops = mgw_ops();
	int rc = ops && ops->revoke_pair ? ops->revoke_pair(refresh) : -1;
	BK_LOGW(TAG, "refresh: the refresh token was revoked: %s\r\n",
		rc == 0   ? "unpaired, its saved networks forgotten"
		: rc == 1 ? "the store holds a newer pair: kept"
		: rc == 2 ? "kept while a Link setup session is open (a commit replaces it; without one, the next refusal "
			    "unpairs)"
			  : "NOT unpaired");
	return rc;
}

static int t_post(void *ctx, const char *bearer, const char *body, mgt_pair_t *pair)
{
	(void)ctx;
	api_resp_t r;
	int st = api_call("POST", MGT_REFRESH_PATH, bearer, body, &r);
	if (st == 200) {
		int pr = mgt_parse_pair(r.body, (size_t)r.body_len, pair);
		pair->date_s = r.date_s;
		if (pr != 0) {
			BK_LOGW(TAG, "refresh: HTTP 200 without a usable pair (%s)\r\n",
				pr == -2 ? "a token too long" : pr == -3 ? "a token byte the device session can't hand back" : "missing");
			st = -1;
		} else {
			BK_LOGI(TAG, "refresh: HTTP 200, a new pair (access lifetime %u s)\r\n", (unsigned)pair->expires_in_s);
		}
	} else if (st > 0) {
		BK_LOGW(TAG, "refresh: HTTP %d\r\n", st);
	}
	api_free(&r);
	return st;
}

static uint32_t t_now(void *ctx)
{
	(void)ctx;
	return rtos_get_time();
}

static void t_log(void *ctx, int level, const char *line)
{
	(void)ctx;
	if (level) {
		BK_LOGW(TAG, "%s\r\n", line);
	} else {
		BK_LOGI(TAG, "%s\r\n", line);
	}
}

static void *t_alloc(size_t n)
{
	return os_malloc(n);
}

static void t_release(void *p)
{
	os_free(p);
}

static const mgt_ops_t s_tops = {NULL, t_read, t_store, t_revoke, t_post, t_now, t_log, t_alloc, t_release};

/* The refresh with the node id and SDK token; refused_access NULL: a refresh nothing asked for (`wifi refresh`: the
 * pair stored now, never unpaired). The device_id is the node id saved with the setup, as the ESP32 sends the one it
 * stored; a setup saved without one (by an image that didn't keep it) goes by the id its set names, and then a 401
 * can't be told from a request the pair doesn't take: it never unpairs. A set that names none: no refresh. Under
 * s_api. */
static int refresh(const char *refused_access)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	if (setup_open()) {
		BK_LOGI(TAG, "device token refresh: not while a Link setup session is open\r\n");
		return MGT_HELD;
	}
	char node[MGW_NODE_MAX + 1];
	int named = ops && ops->node_id ? ops->node_id(node, sizeof(node)) : -1;
	if (named <= 0) {
		/* the stored set first: a Wi-Fi record that kept an id from an earlier image doesn't stand in for it */
		BK_LOGW(TAG, "device token refresh: %s: no refresh (never under a guessed id)\r\n",
			named == -2 ? "the setup names no node id" : "the setup can't be read or proves nothing");
		return MGT_FAILED;
	}
	bool known = mg_wifi_setup_node_id(node, sizeof(node));
	if (!known) {
		ops->node_id(node, sizeof(node));
		BK_LOGW(TAG, "device token refresh: no node id saved with this setup's record: its set's %s, and a 401 keeps "
			     "the pairing\r\n",
			node);
	}
	char sdk[128] = "";
	if (ops && ops->sdk_token) {
		ops->sdk_token(sdk, sizeof(sdk));
	}
	int r = mgt_refresh(&s_tops, &s_tok, refused_access, node, known, sdk[0] ? sdk : NULL);
	if (r == MGT_TOO_SOON) {
		BK_LOGI(TAG, "device token refresh: too soon after the last try\r\n");
	}
	wipe(sdk, sizeof(sdk));
	return r;
}

/* ---- fetch_vms ---- */

/* GET /fetch_vms with this access token: the HTTP status (or < 0); a 200's VMs into vm. */
static int fetch_once(const char *access, mgw_vm_t *vm)
{
	api_resp_t r;
	int st = api_call("GET", "/fetch_vms", access, NULL, &r);
	if (st != 200) {
		if (st > 0) {
			BK_LOGW(TAG, "fetch_vms: HTTP %d%s\r\n", st, st == 401 || st == 403 ? ": the device token was refused" : "");
		}
		api_free(&r);
		return st;
	}
	cJSON *root = cJSON_ParseWithLength(r.body, (size_t)r.body_len);
	cJSON *list = root ? cJSON_GetObjectItem(root, "vm_list") : NULL;
	if (!cJSON_IsArray(list)) {
		cJSON *t = root ? cJSON_GetObjectItem(root, "error_title") : NULL;
		BK_LOGW(TAG, "fetch_vms: HTTP 200 without a vm_list (%ld B)%s%s\r\n", r.body_len, cJSON_IsString(t) ? ": " : "",
			cJSON_IsString(t) ? t->valuestring : "");
		cJSON_Delete(root);
		api_free(&r);
		return -2;
	}
	char want[MGW_VM_ID_MAX + 1];
	int n = 0;
	const cJSON *pick = mgt_vm_pick(list, mgw_preferred_vm(want, sizeof(want)) ? want : NULL, &n), *e;
	const cJSON *nm = pick ? cJSON_GetObjectItem(pick, "vm_name") : NULL;
	const cJSON *tok = pick ? cJSON_GetObjectItem(pick, "vm_auth_token") : NULL;
	vm->count = n;
	snprintf(vm->name, sizeof(vm->name), "%s", cJSON_IsString(nm) ? nm->valuestring : "");
	(void)mgt_vm_session_id(pick, vm->id, sizeof(vm->id));   /* "": none to take, no session names it */
	if (cJSON_IsString(tok) && tok->valuestring[0]) {
		size_t l = strlen(tok->valuestring);
		vm->token = os_malloc(l + 1);
		if (vm->token) {
			memcpy(vm->token, tok->valuestring, l + 1);
		}
	}
	cJSON_ArrayForEach(e, list) {
		cJSON *tk = cJSON_GetObjectItem(e, "vm_auth_token");
		if (cJSON_IsString(tk)) {
			wipe(tk->valuestring, strlen(tk->valuestring));
		}
	}
	cJSON_Delete(root);
	api_free(&r);
	return 200;
}

static void fetched(mgw_vm_t *vm)
{
	bool l = lock();
	s_m.vms = vm->count;
	snprintf(s_m.vm_name, sizeof(s_m.vm_name), "%s", vm->name);
	snprintf(s_m.vm_id, sizeof(s_m.vm_id), "%s", vm->id);
	s_m.vm_token = vm->token != NULL;
	unlock(l);
	set(MG_MUSE_OK, 200, NULL);
	BK_LOGI(TAG, "fetch_vms: reached Muse: %d VM%s, picked \"%s\" id %s%s\r\n", vm->count, vm->count == 1 ? "" : "s",
		vm->name, vm->id[0] ? vm->id : "-", vm->token ? ", its auth token received" : "");
}

int mgw_fetch_vm(mgw_vm_t *vm)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	int ret = MG_MUSE_FAILED;

	memset(vm, 0, sizeof(*vm));
	mg_wifi_status_t ws;
	mg_wifi_status(&ws);
	if (ws.state != MG_WIFI_UP || !s_api) {
		set(MG_MUSE_FAILED, 0, "Wi-Fi is not up");
		return MG_MUSE_FAILED;
	}
	if (setup_open()) {
		set(MG_MUSE_WAITING, 0, "a Link setup session is open: asked once it ends");
		return MG_MUSE_WAITING;
	}
	char node[40];   /* a node id of up to 32 bytes (MGLS_ID_MAX) */
	int named = ops && ops->node_id ? ops->node_id(node, sizeof(node)) : -1;
	if (named == -2) {
		set(MG_MUSE_NO_SETUP, 0, "the setup names no node id: set it up again");
		return MG_MUSE_NO_SETUP;
	}
	/* no set, or one that proves nothing: the access token below isn't there either, and says so as before */
	char *token = os_malloc(TOKEN_CAP);
	if (!token) {
		set(MG_MUSE_FAILED, 0, "no memory");
		return MG_MUSE_FAILED;
	}
	rtos_lock_mutex(&s_api);
	int tl = ops && ops->access_token ? ops->access_token(token, TOKEN_CAP) : -1;
	if (tl <= 0) {
		set(MG_MUSE_NO_SETUP, 0, "no device token");
		BK_LOGI(TAG, "fetch_vms: no device token (set the gadget up in the Muse app)\r\n");
		ret = MG_MUSE_NO_SETUP;
		goto done;
	}
	set(MG_MUSE_ASKING, 0, NULL);
	int st = fetch_once(token, vm);
	if (st == 401 || st == 403) {
		int r = refresh(token);
		if (r == MGT_REVOKED) {
			set(MG_MUSE_NO_SETUP, 401, "unpaired: the refresh token was refused for good");
			ret = MG_MUSE_NO_SETUP;
			goto done;
		}
		if (r == MGT_REFRESHED || r == MGT_PAIR_CHANGED) {
			wipe(token, TOKEN_CAP);
			tl = ops->access_token(token, TOKEN_CAP);
			st = tl > 0 ? fetch_once(token, vm) : -1;
			if ((st == 401 || st == 403) && r == MGT_REFRESHED) {
				mgt_new_pair_refused(&s_tops, &s_tok);
			}
		}
		if (st == 401 || st == 403) {
			char note[64];
			snprintf(note, sizeof(note), "the device token was refused (refresh: %s)", mgt_result_name(r));
			set(MG_MUSE_AUTH_REFUSED, st, note);
			ret = MG_MUSE_AUTH_REFUSED;
			goto done;
		}
	}
	if (st == 200) {
		fetched(vm);
		ret = MG_MUSE_OK;
	} else {
		set(MG_MUSE_FAILED, st > 0 ? st : 0, st > 0 ? "HTTP error" : "no answer");
	}
done:
	rtos_unlock_mutex(&s_api);
	wipe(token, TOKEN_CAP);
	os_free(token);
	return ret;
}

void mgw_vm_free(mgw_vm_t *vm)
{
	if (vm->token) {
		wipe(vm->token, strlen(vm->token));
		os_free(vm->token);
	}
	memset(vm, 0, sizeof(*vm));
}

static void task(void *arg)
{
	(void)arg;
	for (;;) {
		if (rtos_get_semaphore(&s_go, BEKEN_WAIT_FOREVER) != BK_OK) {
			continue;
		}
		if (s_want_refresh) {
			s_want_refresh = false;
			mg_wifi_status_t ws;
			mg_wifi_status(&ws);
			if (ws.state != MG_WIFI_UP) {
				BK_LOGI(TAG, "device token refresh: Wi-Fi is not up\r\n");
				continue;
			}
			rtos_lock_mutex(&s_api);
			refresh(NULL);
			rtos_unlock_mutex(&s_api);
			continue;
		}
		mgw_vm_t vm;
		mgw_fetch_vm(&vm);
		mgw_vm_free(&vm);
	}
}

static int kick(void)
{
	if (!s_api) {
		return -1;   /* Wi-Fi isn't started */
	}
	if (!s_go && rtos_init_semaphore(&s_go, 1) != BK_OK) {
		return -1;
	}
	if (!s_task && rtos_create_thread(&s_task, BEKEN_APPLICATION_PRIORITY, "mg_muse", task, TASK_STACK, NULL) != BK_OK) {
		BK_LOGE(TAG, "no memory for the task\r\n");
		s_task = NULL;
		return -2;
	}
	rtos_set_semaphore(&s_go);
	return 0;
}

int mg_wifi_muse_check(void)
{
	s_started_once = true;
	return kick();
}

int mg_wifi_muse_refresh(void)
{
	s_want_refresh = true;
	return kick();
}

void mg_wifi_muse_auto(void)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	uint32_t now = rtos_get_time();
	if (!ops || !ops->set_up || !ops->set_up()) {
		return;
	}
	mg_wifi_link_kick();   /* the VM session fetches its own VM first: no separate check */
	if (mg_wifi_link_enabled()) {
		return;
	}
	if (s_started_once && now - s_last_auto < AUTO_GAP_MS) {
		return;
	}
	s_last_auto = now;
	mg_wifi_muse_check();
}
