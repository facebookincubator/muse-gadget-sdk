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

/* The gadget's VM session over the device session, and its command table (mgc_core.h). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mgc_core.h"
#include "mgc_json.h"
#include "mgc_wire.h"

#ifndef MG_PSRAM_BSS
#define MG_PSRAM_BSS   /* the board build places this state in PSRAM (the component's CMakeLists): no DMA reads it */
#endif

enum { ST_CLOSED = 0, ST_CONNECTING, ST_OPEN, ST_NO_NETWORK, ST_AUTH_FAILED, ST_NOT_ENROLLED, ST_TOO_LARGE };
enum { ASK_CLOSED = 0, ASK_NO_NETWORK, ASK_KINDS };
#define MGC_CLOSE_WAIT_MS 5000
#define CALL_GRACE_MS 5000   /* past a call's timeout the device answers "timed out" itself, this much later */
static const uint32_t ASK_CAP_MS[ASK_KINDS] = {60000, 15000};

/* A control message going out on the control stream as body chunks: the 4-byte length, then its pieces. */
typedef struct {
	bool on;
	uint8_t hdr[4];
	const char *seg[3];
	size_t len[3];
	size_t total, off;
	char *own[2];            /* released when it's gone (ops.release) */
	char what[40];           /* for the log */
	bool is_reg;
	struct result *r;        /* a result being sent (owned): back in the queue if none of it went */
} tx_t;

typedef struct result {
	struct result *next;
	char *id;                /* in the result's own block */
	char *payload;           /* owned */
	char *error;             /* in the result's own block, or NULL */
	bool ok;
	uint32_t at;
	char cmd[32];
} result_t;

typedef struct {
	int id;                  /* 0: free */
	int64_t stream;          /* 0: not started */
	char verb[8], path[MGC_REQ_PATH_MAX];
	char hk[4][32], hv[4][96];
	int nh;
	const uint8_t *body;     /* the caller's */
	size_t len, off;
	bool head_sent, end_sent;
	uint32_t wait_until, deadline;
	int status;
	uint8_t *resp;
	size_t resp_len;
	bool resp_cut;
	bool resent;             /* sent again once after the client closed its session unasked (mgcommands.h) */
	mgc_req_fn done;
	void *arg;
} req_t;

/* A streamed request (mgc_req_open). */
typedef struct {
	int64_t id;              /* 0: free */
	int64_t stream;          /* 0: not started */
	char *blob;              /* verb, path, then name, value ... each NUL-terminated (owned) */
	int nh;
	bool gadget, open_end, head_sent, end_sent, end_queued, cancel_owed;
	uint8_t *q;              /* body bytes queued (owned) */
	size_t q_len;
	uint32_t wait_until;
	uint32_t in_bytes;
	mgc_sreq_cb cb;
	mgc_sreq_hdr_cb hcb;
	void *ctx;
} sreq_t;

typedef struct {
	uint32_t token;          /* 0: free */
	char *id;                /* the invoke's id (owned), NULL for a local call */
	char cmd[32];
	uint32_t at, deadline;
	uint32_t owner;          /* S.owner when it came */
	bool bound;              /* a local call that ends with its owner (mgc_invoke_local) */
	mgc_local_fn local;
	void *local_arg;
} call_t;

static MG_PSRAM_BSS struct {
	mgc_ops_t ops;
	const mgc_identity_t *id;
	const mgc_cmd_t *cmds[MGC_CMDS_MAX];
	int ncmds;
	uint32_t cmds_ver;       /* bumped by every mgc_register */
	/* the session being run */
	uint32_t sid;
	uint32_t gone_sid;       /* a session this side ended (or couldn't start): not begun again */
	uint32_t opened_at;
	bool ctrl_ok;
	uint8_t *rx, *out, *chunk, *ctl;
	size_t ctl_len, skip;
	uint32_t last_sent;
	tx_t tx;
	/* registration */
	char reg_id[28];
	uint32_t reg_seq;
	bool reg_queued, reg_sent, reg_answered, registered;
	uint32_t reg_sent_at, reg_sent_ver;
	uint32_t acked_ver;      /* the command list version the VM last acknowledged (0: none) */
	uint32_t rejected_ver;
	bool hb_owed, ping_owed;
	/* calls and results */
	call_t calls[MGC_CALLS_MAX];
	uint32_t next_token;
	uint32_t owner;          /* moves on at every owner change: a call stamped with an older one is the former owner's */
	result_t *rq, *rq_tail;
	int nresults;            /* in rq */
	uint32_t dropped;
	/* the task and the asks */
	uint32_t hold_until[MGC_TASK_KINDS];
	bool hold_on[MGC_TASK_KINDS];
	bool task_on;
	uint32_t idle_at;
	bool idle_closed, closing;
	uint32_t closing_at;     /* our open_request [0], unanswered: no ask meanwhile (MGC_CLOSE_WAIT_MS at most) */
	bool linked;
	uint32_t hellos, saved;
	bool marks_seen;
	bool no_reask;
	bool ended;
	int ended_kind;
	bool unasked_end;        /* the client reported the open BLE session closed or no_network, not after our own
	                          * close: that session's end alone puts a cut GET or HEAD back (session_end_as) */
	uint32_t delay[ASK_KINDS], sent_at[ASK_KINDS];
	bool ask_on;
	uint32_t ask_at;
	int ask_kind;
	uint32_t asks;
	/* requests of the device's own */
	req_t reqs[MGC_REQS_MAX];
	int next_req;
	int64_t next_stream;
	sreq_t sreqs[MGC_SREQS_MAX];
	int64_t next_sreq;
	bool gadget_off;         /* a gadget-route request was Reset or refused this boot */
	uint32_t sreqs_opened, sreqs_ok, sreqs_failed;
	/* the client's open reports and the hello */
	uint16_t rep_epoch, sid_epoch;
	bool rep_open;
	bool hello_was, reask_after_close;
	uint32_t hello_at;
	/* counters */
	uint32_t sessions, invokes, results_sent, keepalives, reopens_kept, reopens_reset, requests;
	uint8_t last_state;
	/* the Wi-Fi carrier (mgc_set_wifi) */
	mgc_carrier_t wifi;
	bool has_wifi;
	bool via_wifi;           /* the session running now goes over Wi-Fi (S.sid carries WIFI_SID) */
	uint32_t ble_shut;       /* the phone's session closed because Wi-Fi carries the VM session */
	uint32_t hb_at;          /* the last link.heartbeat owed on a Wi-Fi session */
	uint32_t wifi_sessions, ble_shuts;
} S;

#define WIFI_SID 0x80000000u   /* marks a Wi-Fi session id in S.sid (the BLE ones stay below) */

/* ---- small things ---- */

static uint32_t now(void)
{
	return S.ops.now_ms(S.ops.ctx);
}

static bool due(uint32_t at, uint32_t t)
{
	return (int32_t)(t - at) >= 0;
}

static void say(char lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void say(char lvl, const char *fmt, ...)
{
	if (!S.ops.log) {
		return;
	}
	char line[200];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	S.ops.log(S.ops.ctx, lvl, line);
}

static void *xalloc(size_t n)
{
	return S.ops.alloc ? S.ops.alloc(n) : malloc(n);
}

static void xfree(void *p)
{
	if (!p) {
		return;
	}
	if (S.ops.release) {
		S.ops.release(p);
	} else {
		free(p);
	}
}

static char *xstrdup(const char *s)
{
	size_t n = strlen(s) + 1;
	char *d = xalloc(n);
	if (d) {
		memcpy(d, s, n);
	}
	return d;
}

/* ---- the carrier the running session uses ---- */

static uint32_t wifi_sid(void)
{
	uint32_t w = S.has_wifi ? S.wifi.session_id(S.wifi.ctx) : 0;
	return w & ~WIFI_SID;
}

bool mgc_wifi_up(void)
{
	return wifi_sid() != 0;
}

bool mgc_on_wifi(void)
{
	return S.sid && S.via_wifi;
}

static size_t c_room(void)
{
	return S.via_wifi ? S.wifi.room(S.wifi.ctx) : S.ops.room(S.ops.ctx);
}

static uint32_t c_cmax(void)
{
	return S.via_wifi ? S.wifi.max_message : S.ops.client_max(S.ops.ctx);
}

static bool c_send(const uint8_t *m, size_t n)
{
	return S.via_wifi ? S.wifi.send(S.wifi.ctx, S.sid & ~WIFI_SID, m, n) : S.ops.send(S.ops.ctx, S.sid, m, n);
}

static uint32_t c_next(void)
{
	return S.via_wifi ? S.wifi.next_len(S.wifi.ctx, S.sid & ~WIFI_SID) : S.ops.next_len(S.ops.ctx, S.sid);
}

static size_t c_take(uint8_t *out, size_t cap)
{
	return S.via_wifi ? S.wifi.take(S.wifi.ctx, S.sid & ~WIFI_SID, out, cap) : S.ops.take(S.ops.ctx, S.sid, out, cap);
}

void mgc_set_wifi(const mgc_carrier_t *c)
{
	S.has_wifi = c && c->session_id && c->room && c->send && c->next_len && c->take && c->end;
	if (S.has_wifi) {
		S.wifi = *c;
	}
}

/* A log-safe name: [A-Za-z0-9._:-], at most 32 characters, "-" when absent, "?" otherwise. */
static const char *log_name(const cJSON *j, char out[34])
{
	if (!cJSON_IsString(j) || !j->valuestring) {
		return "-";
	}
	size_t n = strlen(j->valuestring);
	if (!n || n > 32) {
		return "?";
	}
	for (size_t i = 0; i < n; i++) {
		char c = j->valuestring[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
		      c == ':' || c == '-')) {
			return "?";
		}
	}
	memcpy(out, j->valuestring, n + 1);
	return out;
}

/* JSON string contents for s (no quotes); returns the length written (cap includes the NUL). */
static size_t json_esc(char *out, size_t cap, const char *s)
{
	size_t n = 0;
	for (; *s && n + 7 < cap; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') {
			out[n++] = '\\';
			out[n++] = (char)c;
		} else if (c < 0x20) {
			n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c);
		} else {
			out[n++] = (char)c;
		}
	}
	out[n] = 0;
	return n;
}

/* ---- the command table ---- */

void mgc_init(const mgc_ops_t *ops)
{
	memset(&S, 0, sizeof(S));
	S.ops = *ops;
	S.cmds_ver = 1;
	S.ended_kind = ASK_CLOSED;
}

void mgc_set_identity(const mgc_identity_t *id)
{
	S.id = id;
}

static const mgc_cmd_t *find(const char *name)
{
	for (int i = 0; i < S.ncmds; i++) {
		if (!strcmp(S.cmds[i]->name, name)) {
			return S.cmds[i];
		}
	}
	return NULL;
}

int mgc_register(const mgc_cmd_t *cmd)
{
	if (!cmd || !cmd->name || !cmd->name[0] || strlen(cmd->name) >= 32 || !cmd->description || !cmd->fn ||
	    find(cmd->name)) {
		return -2;
	}
	if (cmd->params) {
		cJSON *p = cJSON_Parse(cmd->params);
		bool ok = cJSON_IsObject(p);
		cJSON_Delete(p);
		if (!ok) {
			say('E', "command %s: its params aren't a JSON object: not added", cmd->name);
			return -2;
		}
	}
	if (S.ncmds >= MGC_CMDS_MAX) {
		return -1;
	}
	S.cmds[S.ncmds++] = cmd;
	S.cmds_ver++;
	return 0;
}

int mgc_count(void)
{
	return S.ncmds;
}

const mgc_cmd_t *mgc_get(int i)
{
	return i >= 0 && i < S.ncmds ? S.cmds[i] : NULL;
}

/* link.register's JSON (printed, owned) for the current table; NULL if it can't be built or is too big. */
static char *build_register(void)
{
	const mgc_identity_t *id = S.id;
	if (!id) {
		return NULL;
	}
	cJSON *root = cJSON_CreateObject();
	cJSON *params = cJSON_CreateObject();
	cJSON *cmds = cJSON_CreateObject();
	S.reg_seq++;
	snprintf(S.reg_id, sizeof(S.reg_id), "reg-%08x-%u", (unsigned)now(), (unsigned)S.reg_seq);
	cJSON_AddStringToObject(root, "type", "req");
	cJSON_AddStringToObject(root, "id", S.reg_id);
	cJSON_AddStringToObject(root, "method", "link.register");
	cJSON_AddStringToObject(params, "node_id", id->node_id);
	cJSON_AddStringToObject(params, "display_name", id->display_name);
	cJSON_AddStringToObject(params, "platform", id->platform);
	cJSON_AddStringToObject(params, "version", id->version);
	cJSON_AddStringToObject(params, "device_family", id->device_family);
	cJSON_AddStringToObject(params, "model_id", id->model_id);
	cJSON_AddBoolToObject(params, "is_wakeup_supported", id->wakeup);
	if (id->model_name && id->model_name[0]) {
		cJSON *meta = cJSON_AddObjectToObject(params, "metadata");
		cJSON_AddStringToObject(meta, "model_name", id->model_name);
	}
	for (int i = 0; i < S.ncmds; i++) {
		const mgc_cmd_t *c = S.cmds[i];
		cJSON *e = cJSON_CreateObject();
		cJSON *p = c->params ? cJSON_Parse(c->params) : NULL;
		cJSON *req = p ? cJSON_DetachItemFromObject(p, "required") : NULL;
		cJSON *opt = p ? cJSON_DetachItemFromObject(p, "optional") : NULL;
		cJSON_Delete(p);
		cJSON_AddStringToObject(e, "description", c->description);
		cJSON_AddItemToObject(e, "required", req ? req : cJSON_CreateObject());
		cJSON_AddItemToObject(e, "optional", opt ? opt : cJSON_CreateObject());
		if (c->timeout_ms && c->timeout_ms != MGC_DEFAULT_TIMEOUT_MS) {
			cJSON_AddNumberToObject(e, "timeout_ms", c->timeout_ms);
		}
		cJSON_AddItemToObject(cmds, c->name, e);
	}
	cJSON_AddItemToObject(params, "commands_v2", cmds);
	cJSON_AddItemToObject(root, "params", params);
	char *s = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (!s) {
		return NULL;
	}
	size_t n = strlen(s);
	if (n > MGC_REGISTER_MAX) {
		say('E', "link.register is %u bytes (over %u): not sent; trim the command descriptions", (unsigned)n,
		    (unsigned)MGC_REGISTER_MAX);
		cJSON_free(s);
		return NULL;
	}
	/* into our allocator, so every owned piece is freed the same way */
	char *d = xstrdup(s);
	cJSON_free(s);
	return d;
}

/* ---- calls and results ---- */

static call_t *call_find(uint32_t token)
{
	for (int i = 0; i < MGC_CALLS_MAX; i++) {
		if (S.calls[i].token && S.calls[i].token == token) {
			return &S.calls[i];
		}
	}
	return NULL;
}

static int calls_waiting(void)
{
	int n = 0;
	for (int i = 0; i < MGC_CALLS_MAX; i++) {
		n += S.calls[i].token != 0 && S.calls[i].id != NULL;
	}
	return n;
}

/* Queues a result (payload owned). The id and the error are copied into the result's own block, so it is queued
 * whole or not at all. */
static void result_push(const char *id, const char *cmd, bool ok, char *payload, const char *error)
{
	const char *e = ok ? NULL : error ? error : "failed";
	size_t il = strlen(id) + 1, el = e ? strlen(e) + 1 : 0;
	result_t *r = xalloc(sizeof(*r) + il + el);
	if (!r) {
		say('E', "no memory for %s's result: dropped", cmd);
		S.dropped++;
		xfree(payload);
		return;
	}
	memset(r, 0, sizeof(*r));
	r->id = (char *)(r + 1);
	memcpy(r->id, id, il);
	if (e) {
		r->error = r->id + il;
		memcpy(r->error, e, el);
	}
	r->ok = ok;
	r->payload = payload;
	r->at = now();
	snprintf(r->cmd, sizeof(r->cmd), "%s", cmd);
	if (S.rq_tail) {
		S.rq_tail->next = r;
	} else {
		S.rq = r;
	}
	S.rq_tail = r;
	S.nresults++;
}

static void result_free(result_t *r)
{
	xfree(r->payload);
	xfree(r);
}

static result_t *result_pop(void)
{
	result_t *r = S.rq;
	if (r) {
		S.rq = r->next;
		if (!S.rq) {
			S.rq_tail = NULL;
		}
		r->next = NULL;
		S.nresults--;
	}
	return r;
}

/* Results not yet gone: the queue and the one going out. */
static int results_waiting(void)
{
	return S.nresults + (S.tx.r != NULL);
}

bool mgc_call_local(uint32_t call)
{
	call_t *c = call_find(call);
	return c && !c->id;
}

bool mgc_call_current(uint32_t call)
{
	call_t *c = call_find(call);
	return c && c->owner == S.owner;
}

uint32_t mgc_call_left_ms(uint32_t call)
{
	call_t *c = call_find(call);
	if (!c) {
		return 0;
	}
	int32_t left = (int32_t)(c->deadline - CALL_GRACE_MS - now());
	return left > 0 ? (uint32_t)left : 0;
}

void mgc_answer(uint32_t token, bool ok, char *payload, const char *error)
{
	call_t *c = call_find(token);
	if (!c) {
		say('W', "a result for call %u came after its time: dropped", (unsigned)token);
		xfree(payload);
		return;
	}
	uint32_t ms = now() - c->at;
	if (!c->id) {
		if (c->local) {
			c->local(ok, payload ? payload : "{}", error ? error : "failed", ms, c->local_arg);
		}
		xfree(payload);
	} else {
		say('I', "%s answered %s in %u ms (%u bytes)", c->cmd, ok ? "ok" : "with an error", (unsigned)ms,
		    (unsigned)(payload ? strlen(payload) : 0));
		result_push(c->id, c->cmd, ok, payload, error);
		xfree(c->id);
	}
	memset(c, 0, sizeof(*c));
}

/* Starts one call: a slot, then the handler (which may answer at once). */
static void dispatch(const char *id, const char *command, const cJSON *params, uint32_t timeout_ms, bool bound,
		     mgc_local_fn local, void *local_arg)
{
	const mgc_cmd_t *cmd = find(command);
	if (!cmd) {
		char msg[80];
		snprintf(msg, sizeof(msg), "unsupported command: %.48s", command);
		if (local) {
			local(false, "{}", msg, 0, local_arg);
		} else {
			result_push(id, command, false, NULL, msg);
		}
		return;
	}
	call_t *c = NULL;
	for (int i = 0; i < MGC_CALLS_MAX && !c; i++) {
		if (!S.calls[i].token) {
			c = &S.calls[i];
		}
	}
	if (!c) {
		if (local) {
			local(false, "{}", "busy: too many calls running", 0, local_arg);
		} else {
			result_push(id, command, false, NULL, "busy: too many calls running");
		}
		return;
	}
	memset(c, 0, sizeof(*c));
	if (++S.next_token == 0) {
		S.next_token = 1;
	}
	c->token = S.next_token;
	c->id = local ? NULL : xstrdup(id);
	snprintf(c->cmd, sizeof(c->cmd), "%s", command);
	c->at = now();
	c->owner = S.owner;
	uint32_t t = timeout_ms ? timeout_ms : cmd->timeout_ms ? cmd->timeout_ms : MGC_DEFAULT_TIMEOUT_MS;
	c->deadline = c->at + t + CALL_GRACE_MS;
	c->bound = bound;
	c->local = local;
	c->local_arg = local_arg;
	if (!local && !c->id) {
		memset(c, 0, sizeof(*c));
		return;
	}
	cmd->fn(c->token, params, cmd->arg);
}

/* Calls past their time (the invoke's timeout and 5 s): answered with an error now. */
static void calls_expire(uint32_t t)
{
	for (int i = 0; i < MGC_CALLS_MAX; i++) {
		call_t *c = &S.calls[i];
		if (c->token && due(c->deadline, t)) {
			say('W', "%s got no answer in time: answering timed out", c->cmd);
			mgc_answer(c->token, false, NULL, "timed out on the device");
		}
	}
}

int mgc_invoke_local(const char *command, const char *params_json, bool owner_bound, mgc_local_fn done, void *arg)
{
	if (params_json && !mgc_json_depth_ok(params_json, strlen(params_json))) {
		return -1;
	}
	cJSON *p = params_json && params_json[0] ? cJSON_Parse(params_json) : NULL;
	if (params_json && params_json[0] && !cJSON_IsObject(p)) {
		cJSON_Delete(p);
		return -1;
	}
	dispatch(NULL, command, p, 0, owner_bound, done, arg);
	cJSON_Delete(p);
	return 0;
}

/* ---- control messages going out ---- */

static void result_free(result_t *r);

static void tx_free(void)
{
	xfree(S.tx.own[0]);
	xfree(S.tx.own[1]);
	if (S.tx.r) {
		result_free(S.tx.r);
	}
	memset(&S.tx, 0, sizeof(S.tx));
}

static void tx_set(const char *what, const char *a, size_t na, const char *b, size_t nb, const char *c, size_t nc)
{
	memset(&S.tx, 0, sizeof(S.tx));
	S.tx.on = true;
	S.tx.seg[0] = a;
	S.tx.len[0] = na;
	S.tx.seg[1] = b;
	S.tx.len[1] = nb;
	S.tx.seg[2] = c;
	S.tx.len[2] = nc;
	uint32_t body = (uint32_t)(na + nb + nc);
	mgc_le32(S.tx.hdr, body);
	S.tx.total = 4 + body;
	snprintf(S.tx.what, sizeof(S.tx.what), "%s", what);
}

/* The next control message: link.register first, then the heartbeat, then results. */
static bool tx_next(void)
{
	if (S.reg_queued) {
		S.reg_queued = false;
		char *reg = build_register();
		if (!reg) {
			S.rejected_ver = S.cmds_ver;   /* nothing to retry with until the table changes */
			S.reg_answered = true;
			return false;
		}
		tx_set("link.register", reg, strlen(reg), NULL, 0, NULL, 0);
		S.tx.own[0] = reg;
		S.tx.is_reg = true;
		S.reg_sent_ver = S.cmds_ver;
		return true;
	}
	if (!S.registered && !S.reg_answered) {
		return false;   /* results and the heartbeat wait for the registration's reply */
	}
	if (S.hb_owed || S.ping_owed) {
		static const char HB[] = "{\"method\":\"link.heartbeat\"}";
		tx_set(S.ping_owed ? "session.ping" : "link.heartbeat", HB, sizeof(HB) - 1, NULL, 0, NULL, 0);
		S.hb_owed = S.ping_owed = false;
		return true;
	}
	result_t *r = result_pop();
	if (!r) {
		return false;
	}
	/* each escaped character takes 6 bytes at most, and json_esc keeps 7 spare */
	size_t cap = 80 + strlen(r->id) * 6 + 8 + (r->error ? strlen(r->error) * 6 + 8 : 0);
	char *head = xalloc(cap);
	if (!head) {
		say('E', "no memory for %s's result: dropped", r->cmd);
		S.dropped++;
		result_free(r);
		return false;
	}
	int n = snprintf(head, cap, "{\"method\":\"link.result\",\"id\":\"");
	n += (int)json_esc(head + n, cap - (size_t)n, r->id);
	if (r->ok) {
		snprintf(head + n, cap - (size_t)n, "\",\"ok\":true,\"payload\":");
	} else {
		n += snprintf(head + n, cap - (size_t)n, "\",\"ok\":false,\"error\":\"");
		n += (int)json_esc(head + n, cap - (size_t)n - 3, r->error);
		snprintf(head + n, cap - (size_t)n, "\"}");
	}
	char what[40];
	snprintf(what, sizeof(what), "%s result", r->cmd);
	if (r->ok) {
		const char *pl = r->payload ? r->payload : "{}";
		tx_set(what, head, strlen(head), pl, strlen(pl), "}", 1);
	} else {
		tx_set(what, head, strlen(head), NULL, 0, NULL, 0);
	}
	S.tx.own[0] = head;
	S.tx.r = r;
	return true;
}

/* Copies tx bytes [off, off + n) into dst. */
static void tx_copy(uint8_t *dst, size_t off, size_t n)
{
	while (n) {
		if (off < 4) {
			size_t k = 4 - off < n ? 4 - off : n;
			memcpy(dst, S.tx.hdr + off, k);
			dst += k;
			off += k;
			n -= k;
			continue;
		}
		size_t base = 4;
		for (int i = 0; i < 3 && n; i++) {
			if (off < base + S.tx.len[i]) {
				size_t at = off - base, k = S.tx.len[i] - at < n ? S.tx.len[i] - at : n;
				memcpy(dst, S.tx.seg[i] + at, k);
				dst += k;
				off += k;
				n -= k;
			}
			base += S.tx.len[i];
		}
	}
}

/* The session's control stream (MGC_CTRL_STREAM): on the VM's Gadget API over Wi-Fi, as the ESP32's Home Link opens
 * it, on the daemon's /link-control over the phone's BLE relay. Every frame of it names that service. */
static int ctrl_svc(void)
{
	return S.via_wifi ? MGC_SERVICE_GADGET : MGC_SERVICE_DAEMON;
}

static const char *ctrl_path(void)
{
	return S.via_wifi ? "/api/gadget/control" : "/link-control";
}

static bool send_env(const uint8_t *m, size_t n)
{
	if (!c_send(m, n)) {
		return false;
	}
	S.last_sent = now();
	return true;
}

static void req_finish(req_t *q, int status);

/* Requests (on the daemon): each starts once the session's control stream is up (its own stream), its body in pieces
 * within the room. False if a send failed (the session is over). */
static bool req_pump(size_t chunk_max)
{
	if (!S.ctrl_ok) {
		return true;
	}
	for (int i = 0; i < MGC_REQS_MAX; i++) {
		req_t *q = &S.reqs[i];
		while (q->id && !q->end_sent) {
			if (!q->head_sent) {
				const char *hdrs[8];
				for (int k = 0; k < q->nh; k++) {
					hdrs[2 * k] = q->hk[k];
					hdrs[2 * k + 1] = q->hv[k];
				}
				size_t env = mgc_wire_request(S.out, MGC_CHUNK_MAX + MGC_WIRE_CHUNK_OVERHEAD, MGC_SERVICE_DAEMON,
							      S.next_stream, q->verb, q->path, hdrs, q->nh, NULL, 0, q->len == 0);
				if (!env || env > c_cmax()) {
					req_finish(q, -1);
					continue;
				}
				if (c_room() < env) {
					return true;
				}
				q->stream = S.next_stream++;
				if (!send_env(S.out, env)) {
					say('W', "request %s %.48s didn't go: the session ends", q->verb, q->path);
					return false;
				}
				q->head_sent = true;
				q->end_sent = q->len == 0;
				q->deadline = now() + MGC_REQ_TIMEOUT_MS;
				say('I', "request %s %.48s on stream %d (%u bytes of body)", q->verb, q->path, (int)q->stream,
				    (unsigned)q->len);
				continue;
			}
			size_t n = q->len - q->off < chunk_max ? q->len - q->off : chunk_max;
			if (c_room() < n + MGC_WIRE_CHUNK_OVERHEAD) {
				return true;
			}
			bool last = q->off + n == q->len;
			size_t env = mgc_wire_chunk(S.out, MGC_CHUNK_MAX + MGC_WIRE_CHUNK_OVERHEAD, MGC_SERVICE_DAEMON, q->stream,
						    q->body + q->off, n, last);
			if (!env || !send_env(S.out, env)) {
				say('W', "request %s %.48s: a piece didn't go: the session ends", q->verb, q->path);
				return false;
			}
			q->off += n;
			q->end_sent = last;
		}
	}
	return true;
}

static bool sreq_pump(size_t chunk_max);

/* Sends what the client's room takes. False if a send failed (the session is over). */
static bool tx_pump(void)
{
	uint32_t cmax = c_cmax();
	if (!S.sid || !S.out || cmax <= MGC_WIRE_CHUNK_OVERHEAD + 16) {
		return true;
	}
	size_t chunk_max = cmax - MGC_WIRE_CHUNK_OVERHEAD < MGC_CHUNK_MAX ? cmax - MGC_WIRE_CHUNK_OVERHEAD : MGC_CHUNK_MAX;
	for (int rounds = 0; rounds < 8; rounds++) {
		if (!S.tx.on && !tx_next()) {
			return req_pump(chunk_max) && sreq_pump(chunk_max);
		}
		size_t n = S.tx.total - S.tx.off < chunk_max ? S.tx.total - S.tx.off : chunk_max;
		if (c_room() < n + MGC_WIRE_CHUNK_OVERHEAD) {
			return true;   /* the client's credit and the out queue: next pass */
		}
		tx_copy(S.chunk, S.tx.off, n);
		size_t env = mgc_wire_chunk(S.out, MGC_CHUNK_MAX + MGC_WIRE_CHUNK_OVERHEAD, ctrl_svc(), MGC_CTRL_STREAM, S.chunk,
					    n, false);
		if (!env || !send_env(S.out, env)) {
			say('W', "a %u-byte message didn't go (%s, room %u): the session ends", (unsigned)env, S.tx.what,
			    (unsigned)c_room());
			return false;
		}
		S.tx.off += n;
		if (S.tx.off >= S.tx.total) {
			if (S.tx.is_reg) {
				S.reg_sent = true;
				S.reg_sent_at = now();
				say('I', "link.register sent (%u bytes, %d commands)", (unsigned)(S.tx.total - 4), S.ncmds);
			} else {
				if (strstr(S.tx.what, " result")) {
					S.results_sent++;
				}
				say('I', "%s sent (%u bytes)", S.tx.what, (unsigned)(S.tx.total - 4));
			}
			tx_free();
		}
	}
	return true;
}

/* ---- requests of the device's own ---- */

/* Whether a Response frame's status is an HTTP status. A request's callback takes one as the answer; what it takes
 * any other for (below 0 a failure that ended the request, 0 a body chunk) is the core's to say, never the VM's. */
static bool http_status(uint32_t status)
{
	return status >= 100 && status <= 999;
}

/* The request this session started on a stream: one whose Request frame hasn't gone has none. */
static req_t *req_by_stream(int64_t stream)
{
	for (int i = 0; i < MGC_REQS_MAX; i++) {
		if (S.reqs[i].id && S.reqs[i].head_sent && S.reqs[i].stream == stream) {
			return &S.reqs[i];
		}
	}
	return NULL;
}

static req_t *req_by_id(int id)
{
	for (int i = 0; i < MGC_REQS_MAX; i++) {
		if (id && S.reqs[i].id == id) {
			return &S.reqs[i];
		}
	}
	return NULL;
}

static void req_finish(req_t *q, int status)
{
	mgc_req_fn done = q->done;
	void *arg = q->arg;
	uint8_t *resp = q->resp;
	size_t n = q->resp_len;
	say(status >= 200 && status < 300 ? 'I' : 'W', "request %s %.48s: %s%d (%u bytes sent, %u back%s)", q->verb, q->path,
	    status < 0 ? "failed " : "HTTP ", status, (unsigned)q->off, (unsigned)n, q->resp_cut ? ", cut" : "");
	memset(q, 0, sizeof(*q));
	if (done) {
		done(status, resp ? resp : (const uint8_t *)"", n, arg);
	}
	xfree(resp);
}

int mgc_request(const char *verb, const char *path, const char *const *hdrs, int nh, const uint8_t *body, size_t len,
		uint32_t wait_ms, mgc_req_fn done, void *arg)
{
	if (!verb || !path || strlen(verb) >= sizeof(S.reqs[0].verb) || strlen(path) >= sizeof(S.reqs[0].path) || nh < 0 ||
	    nh > 4 || (len && !body)) {
		return -2;
	}
	req_t *q = NULL;
	for (int i = 0; i < MGC_REQS_MAX && !q; i++) {
		if (!S.reqs[i].id) {
			q = &S.reqs[i];
		}
	}
	if (!q) {
		return -3;
	}
	memset(q, 0, sizeof(*q));
	for (int i = 0; i < nh; i++) {
		if (strlen(hdrs[2 * i]) >= sizeof(q->hk[0]) || strlen(hdrs[2 * i + 1]) >= sizeof(q->hv[0])) {
			return -2;
		}
		strcpy(q->hk[i], hdrs[2 * i]);
		strcpy(q->hv[i], hdrs[2 * i + 1]);
	}
	if (++S.next_req <= 0) {
		S.next_req = 1;
	}
	q->id = S.next_req;
	strcpy(q->verb, verb);
	strcpy(q->path, path);
	q->nh = nh;
	q->body = body;
	q->len = len;
	q->wait_until = now() + wait_ms;
	q->done = done;
	q->arg = arg;
	S.requests++;
	return q->id;
}

int mgc_call_request(uint32_t call, const char *verb, const char *path, const char *const *hdrs, int nh,
		     const uint8_t *body, size_t len, uint32_t wait_ms, mgc_req_fn done, void *arg)
{
	if (!mgc_call_current(call)) {
		say('W', "request %s %.48s for call %u refused: the call is gone or the gadget's owner changed since it came",
		    verb ? verb : "?", path ? path : "?", (unsigned)call);
		return -6;
	}
	return mgc_request(verb, path, hdrs, nh, body, len, wait_ms, done, arg);
}

void mgc_request_cancel(int id)
{
	req_t *q = req_by_id(id);
	if (q) {
		xfree(q->resp);
		memset(q, 0, sizeof(*q));
	}
}

static int reqs_waiting(void)
{
	int n = 0;
	for (int i = 0; i < MGC_REQS_MAX; i++) {
		n += S.reqs[i].id != 0;
	}
	return n;
}

/* The session ended: started requests fail, the rest wait on. One the client's unasked close (closed or no_network,
 * the BLE link still up) cut before any response goes again once the session reopens, once and within its wait, if
 * it's a GET or HEAD; a POST (or any other method) is never re-sent blind (mgcommands.h). */
static void reqs_session_end(bool unasked)
{
	for (int i = 0; i < MGC_REQS_MAX; i++) {
		req_t *q = &S.reqs[i];
		if (!q->id || !q->stream) {
			continue;
		}
		if (unasked && !q->resent && !q->status && !q->resp_len && !due(q->wait_until, now()) &&
		    (!strcmp(q->verb, "GET") || !strcmp(q->verb, "HEAD"))) {
			q->resent = true;
			q->stream = 0;
			q->head_sent = q->end_sent = false;
			q->off = 0;
			say('I', "request %s %.48s: the client closed the session unasked, sent again once it reopens",
			    q->verb, q->path);
			continue;
		}
		req_finish(q, -1);
	}
}

static void reqs_expire(uint32_t t)
{
	for (int i = 0; i < MGC_REQS_MAX; i++) {
		req_t *q = &S.reqs[i];
		if (!q->id) {
			continue;
		}
		if (!q->stream && due(q->wait_until, t) && !(S.sid && S.ctrl_ok)) {
			req_finish(q, -2);
		} else if (q->stream && due(q->deadline, t)) {
			req_finish(q, -4);
		}
	}
}

/* ---- streamed requests (mgc_req_open: noise_ctrl_req_*) ---- */

static sreq_t *sreq_by_id(int64_t id)
{
	for (int i = 0; i < MGC_SREQS_MAX; i++) {
		if (id && S.sreqs[i].id == id) {
			return &S.sreqs[i];
		}
	}
	return NULL;
}

static sreq_t *sreq_by_stream(int64_t stream)
{
	for (int i = 0; i < MGC_SREQS_MAX; i++) {
		if (S.sreqs[i].id && S.sreqs[i].head_sent && S.sreqs[i].stream == stream && !S.sreqs[i].cancel_owed) {
			return &S.sreqs[i];
		}
	}
	return NULL;
}

static void sreq_clear(sreq_t *s)
{
	xfree(s->blob);
	xfree(s->q);
	memset(s, 0, sizeof(*s));
}

/* Ends a request with a failure: its slot first (cb may open another), then cb once. */
static void sreq_fail(sreq_t *s, int status, const char *why)
{
	mgc_sreq_cb cb = s->cb;
	void *ctx = s->ctx;
	const char *verb = s->blob ? s->blob : "?";
	const char *path = s->blob ? s->blob + strlen(s->blob) + 1 : "?";
	say('W', "request %lld %s %.48s: %s (%d)", (long long)s->id, verb, path, why, status);
	S.sreqs_failed++;
	sreq_clear(s);
	if (cb) {
		cb(ctx, status, NULL, 0, true);
	}
}

static void gadget_route_off(const char *why)
{
	if (!S.gadget_off) {
		S.gadget_off = true;
		say('I', "the gadget route was %s on this link: the owner's routes for the rest of this boot", why);
	}
}

int64_t mgc_req_open(const char *verb, const char *path, const char *const *headers, bool end_body, mgc_sreq_cb cb,
		     mgc_sreq_hdr_cb hdr_cb, void *ctx)
{
	if (!verb || !path || !cb || !*verb || *path != '/') {
		return 0;
	}
	size_t len = strlen(verb) + strlen(path) + 2;
	int n = 0;
	for (const char *const *h = headers; h && *h; h++, n++) {
		len += strlen(*h) + 1;
	}
	if (n % 2 || n / 2 > MGC_SREQ_HDRS_MAX || len > MGC_SREQ_HEAD_MAX) {
		return 0;
	}
	sreq_t *s = NULL;
	for (int i = 0; i < MGC_SREQS_MAX && !s; i++) {
		if (!S.sreqs[i].id) {
			s = &S.sreqs[i];
		}
	}
	if (!s) {
		say('W', "request %s %.48s: %d already open", verb, path, MGC_SREQS_MAX);
		return 0;
	}
	char *blob = xalloc(len + 1);
	if (!blob) {
		return 0;
	}
	char *p = blob;
	const char *first[2] = {verb, path};
	for (int i = 0; i < 2; i++) {
		size_t l = strlen(first[i]) + 1;
		memcpy(p, first[i], l);
		p += l;
	}
	for (const char *const *h = headers; h && *h; h++) {
		size_t l = strlen(*h) + 1;
		memcpy(p, *h, l);
		p += l;
	}
	*p = 0;
	memset(s, 0, sizeof(*s));
	if (++S.next_sreq < 1000) {
		S.next_sreq = 1000;
	}
	s->id = S.next_sreq;
	s->blob = blob;
	s->nh = n / 2;
	s->gadget = !strncmp(path, "/api/gadget/", 12);   /* the VM's gadget API: its own service type */
	s->open_end = end_body;
	s->end_queued = end_body;
	s->wait_until = now() + MGC_SREQ_WAIT_OPEN_MS;
	s->cb = cb;
	s->hcb = hdr_cb;
	s->ctx = ctx;
	S.sreqs_opened++;
	if (!(S.sid && S.ctrl_ok)) {
		say('I', "request %lld %s %.48s waits for the session", (long long)s->id, verb, path);
	}
	return s->id;
}

bool mgc_req_send(int64_t id, const void *data, size_t len, bool end_body)
{
	sreq_t *s = sreq_by_id(id);
	if (!s || s->cancel_owed || s->end_queued || s->q_len + len > MGC_SREQ_QUEUE_MAX) {
		return false;
	}
	if (len) {
		if (!s->q) {
			s->q = xalloc(MGC_SREQ_QUEUE_MAX);
			if (!s->q) {
				return false;
			}
		}
		memcpy(s->q + s->q_len, data, len);
		s->q_len += len;
	}
	s->end_queued = end_body;
	return true;
}

void mgc_req_cancel(int64_t id)
{
	sreq_t *s = sreq_by_id(id);
	if (!s) {
		return;
	}
	if (s->head_sent && S.sid) {
		s->cancel_owed = true;   /* a Reset (cancelled) goes on its stream, then the slot is free */
		s->cb = NULL;
		s->hcb = NULL;
		xfree(s->q);
		s->q = NULL;
		s->q_len = 0;
	} else {
		sreq_clear(s);
	}
}

size_t mgc_req_max_body(void)
{
	uint32_t m = S.sid ? c_cmax() : (S.has_wifi ? S.wifi.max_message : 0);
	if (!m || m > MGC_RX_MAX) {
		m = MGC_RX_MAX;
	}
	return m > MGC_SREQ_FRAME_OVERHEAD + 1024 ? m - MGC_SREQ_FRAME_OVERHEAD : 1024;
}

bool mgc_gadget_route_ok(void)
{
	return S.sid && S.via_wifi && S.ctrl_ok && !S.gadget_off;
}

/* The service a streamed request's every frame names, picked by its path when it opened. */
static int sreq_svc(const sreq_t *s)
{
	return s->gadget ? MGC_SERVICE_GADGET : MGC_SERVICE_DAEMON;
}

/* Streamed requests: their Reset owed, their Request frame, then their body in pieces within the room. False if a
 * send failed (the session is over). */
static bool sreq_pump(size_t chunk_max)
{
	if (!S.ctrl_ok) {
		return true;
	}
	for (int i = 0; i < MGC_SREQS_MAX; i++) {
		sreq_t *s = &S.sreqs[i];
		if (!s->id) {
			continue;
		}
		if (s->cancel_owed) {
			if (c_room() < 64) {
				return true;
			}
			size_t env = mgc_wire_reset(S.out, MGC_CHUNK_MAX + MGC_WIRE_CHUNK_OVERHEAD, sreq_svc(s), s->stream,
						    MGC_RESET_CANCELLED, "cancelled");
			if (!env || !send_env(S.out, env)) {
				return false;
			}
			say('I', "request %lld canceled: Reset on stream %d", (long long)s->id, (int)s->stream);
			sreq_clear(s);
			continue;
		}
		if (!s->head_sent) {
			const char *verb = s->blob, *path = verb + strlen(verb) + 1;
			if (s->gadget && (!S.via_wifi || S.gadget_off)) {
				sreq_fail(s, MGC_SREQ_RESET, S.via_wifi ? "the gadget route is off on this link"
									 : "the gadget route isn't served over the BLE relay");
				continue;
			}
			const char *hdrs[2 * MGC_SREQ_HDRS_MAX];
			const char *p = path + strlen(path) + 1;
			for (int k = 0; k < 2 * s->nh; k++) {
				hdrs[k] = p;
				p += strlen(p) + 1;
			}
			size_t env = mgc_wire_request(S.out, MGC_CHUNK_MAX + MGC_WIRE_CHUNK_OVERHEAD, sreq_svc(s),
						      S.next_stream, verb, path, hdrs, s->nh, NULL, 0, s->open_end);
			if (!env || env > c_cmax()) {
				sreq_fail(s, MGC_SREQ_FAILED, "its head doesn't fit one message");
				continue;
			}
			if (c_room() < env) {
				return true;
			}
			if (!send_env(S.out, env)) {
				say('W', "request %lld %s %.48s didn't go: the session ends", (long long)s->id, verb, path);
				return false;   /* it waits for the next session, with no stream of this one */
			}
			s->stream = S.next_stream++;
			s->head_sent = true;
			s->end_sent = s->open_end;
			say('I', "request %lld %s %.48s on stream %d%s", (long long)s->id, verb, path, (int)s->stream,
			    s->gadget ? " (gadget route)" : "");
		}
		size_t off = 0;
		while (!s->end_sent && (off < s->q_len || s->end_queued)) {
			size_t n = s->q_len - off < chunk_max ? s->q_len - off : chunk_max;
			if (c_room() < n + MGC_WIRE_CHUNK_OVERHEAD) {
				break;
			}
			bool last = s->end_queued && off + n == s->q_len;
			size_t env = mgc_wire_chunk(S.out, MGC_CHUNK_MAX + MGC_WIRE_CHUNK_OVERHEAD, sreq_svc(s), s->stream, s->q + off,
						    n, last);
			if (!env || !send_env(S.out, env)) {
				say('W', "request %lld: a piece didn't go: the session ends", (long long)s->id);
				return false;
			}
			off += n;
			s->end_sent = last;
			if (!n && !last) {
				break;
			}
		}
		if (off) {
			memmove(s->q, s->q + off, s->q_len - off);
			s->q_len -= off;
		}
	}
	return true;
}

/* One frame of a streamed request's response. */
static void sreq_frame(sreq_t *s, const mgc_frame_t *f)
{
	if (f->kind == MGC_FRAME_RESET) {
		if (s->gadget) {
			gadget_route_off("Reset");
		}
		sreq_fail(s, s->gadget ? MGC_SREQ_RESET : MGC_SREQ_FAILED, "the VM reset its stream");
		return;
	}
	if (f->kind != MGC_FRAME_RESPONSE && f->kind != MGC_FRAME_CHUNK) {
		return;
	}
	if (f->kind == MGC_FRAME_RESPONSE && !http_status(f->status)) {
		sreq_fail(s, MGC_SREQ_FAILED, "the VM answered with no HTTP status");
		return;
	}
	mgc_sreq_cb cb = s->cb;
	void *ctx = s->ctx;
	s->in_bytes += (uint32_t)f->len;
	if (f->kind == MGC_FRAME_RESPONSE) {
		if (s->gadget && f->status == 403) {
			gadget_route_off("refused (HTTP 403: a VM from before it)");
		}
		if (s->hcb) {
			for (int i = 0; i < f->nh; i++) {
				s->hcb(ctx, f->hdrs[i].key, f->hdrs[i].key_len, f->hdrs[i].value, f->hdrs[i].value_len);
			}
		}
	}
	if (f->end) {
		say('I', "request %lld %.48s: %u bytes back, ended", (long long)s->id, s->blob + strlen(s->blob) + 1,
		    (unsigned)s->in_bytes);
		S.sreqs_ok++;
		sreq_clear(s);   /* before cb: it may open the next */
	}
	if (cb) {
		cb(ctx, f->kind == MGC_FRAME_RESPONSE ? (int)f->status : 0, f->data ? f->data : (const uint8_t *)"", f->len, f->end);
	}
}

static int sreqs_waiting(void)
{
	int n = 0;
	for (int i = 0; i < MGC_SREQS_MAX; i++) {
		n += S.sreqs[i].id != 0;
	}
	return n;
}

static void sreqs_session_end(void)
{
	for (int i = 0; i < MGC_SREQS_MAX; i++) {
		sreq_t *s = &S.sreqs[i];
		if (s->id && s->cancel_owed) {
			sreq_clear(s);
		} else if (s->id && s->head_sent) {
			sreq_fail(s, MGC_SREQ_FAILED, "the session ended");
		}
	}
}

static void sreqs_expire(uint32_t t)
{
	for (int i = 0; i < MGC_SREQS_MAX; i++) {
		sreq_t *s = &S.sreqs[i];
		if (s->id && !s->head_sent && due(s->wait_until, t) && !(S.sid && S.ctrl_ok)) {
			sreq_fail(s, MGC_SREQ_NO_SESSION, "no session came");
		}
	}
}

static bool sreqs_owe(void)
{
	for (int i = 0; i < MGC_SREQS_MAX; i++) {
		sreq_t *s = &S.sreqs[i];
		if (s->id && (s->cancel_owed || !s->head_sent || (!s->end_sent && (s->q_len || s->end_queued)))) {
			return true;
		}
	}
	return false;
}

/* One frame of a request's response. */
static void req_frame(req_t *q, const mgc_frame_t *f)
{
	if (f->kind == MGC_FRAME_RESET) {
		req_finish(q, -1);
		return;
	}
	if (f->kind == MGC_FRAME_RESPONSE) {
		if (!http_status(f->status)) {
			req_finish(q, -1);
			return;
		}
		q->status = (int)f->status;
	}
	if (f->len) {
		if (!q->resp) {
			q->resp = xalloc(MGC_REQ_RESP_MAX + 1);
		}
		size_t k = q->resp && q->resp_len < MGC_REQ_RESP_MAX ? MGC_REQ_RESP_MAX - q->resp_len : 0;
		if (k > f->len) {
			k = f->len;
		}
		if (k) {
			memcpy(q->resp + q->resp_len, f->data, k);
			q->resp_len += k;
			q->resp[q->resp_len] = 0;
		}
		q->resp_cut |= k < f->len;
	}
	if (f->end) {
		req_finish(q, q->status ? q->status : -1);
	}
}

/* ---- messages from the VM ---- */

static void on_register_reply(const cJSON *msg, size_t n)
{
	const cJSON *err = cJSON_GetObjectItem(msg, "error");
	uint32_t ms = now() - S.reg_sent_at;
	S.reg_answered = true;
	char a[34], b[34];
	bool acked = !(err && !cJSON_IsNull(err) && !cJSON_IsFalse(err));
	const cJSON *type = cJSON_GetObjectItem(msg, "type");
	const cJSON *st = cJSON_GetObjectItem(cJSON_GetObjectItem(msg, "result"), "status");
	bool registered = acked && cJSON_IsString(type) && !strcmp(type->valuestring, "res") && cJSON_IsString(st) &&
			  !strcmp(st->valuestring, "registered");
	if (S.via_wifi && S.wifi.registered) {
		S.wifi.registered(S.wifi.ctx, S.sid & ~WIFI_SID, registered);   /* the tunnel: a registration that took */
	}
	if (!acked) {
		S.registered = false;
		S.rejected_ver = S.reg_sent_ver;
		say('W', "link.register reply: rejected, code %s (%u bytes, %u ms after it went)",
		    log_name(cJSON_IsObject(err) ? cJSON_GetObjectItem(err, "code") : NULL, a), (unsigned)n, (unsigned)ms);
		return;
	}
	S.registered = registered;
	S.acked_ver = S.reg_sent_ver;
	S.hb_owed = S.registered;
	S.hb_at = now();
	say('I', "link.register reply: %s, status %s (%u bytes, %u ms after it went)",
	    S.registered ? "registered" : "accepted, not registered", log_name(st, b), (unsigned)n, (unsigned)ms);
}

static void on_control(const char *json, size_t n)
{
	if (!mgc_json_depth_ok(json, n)) {
		say('W', "refused a control message nested over %d levels (%u bytes)", MGC_JSON_DEPTH_MAX, (unsigned)n);
		return;
	}
	cJSON *msg = cJSON_ParseWithLength(json, n);
	if (!cJSON_IsObject(msg)) {
		say('W', "refused a control message that isn't a JSON object (%u bytes)", (unsigned)n);
		cJSON_Delete(msg);
		return;
	}
	const cJSON *id = cJSON_GetObjectItem(msg, "id");
	const cJSON *method = cJSON_GetObjectItem(msg, "method");
	const cJSON *type = cJSON_GetObjectItem(msg, "type");
	const cJSON *event = cJSON_GetObjectItem(msg, "event");
	char a[34], b[34], c[34];
	if (S.reg_sent && !S.reg_answered && cJSON_IsString(id) && !strcmp(id->valuestring, S.reg_id)) {
		on_register_reply(msg, n);
	} else if (cJSON_IsString(method) && !strcmp(method->valuestring, "link.invoke")) {
		const cJSON *cmd = cJSON_GetObjectItem(msg, "command");
		const cJSON *params = cJSON_GetObjectItem(msg, "params");
		const cJSON *t = cJSON_GetObjectItem(msg, "timeout_ms");
		if (!cJSON_IsString(id) || !id->valuestring[0]) {
			say('W', "refused a link.invoke without an id (%u bytes)", (unsigned)n);
		} else if (strlen(id->valuestring) > MGC_ID_MAX) {
			say('W', "refused a link.invoke whose id is over %d bytes (%u bytes)", MGC_ID_MAX, (unsigned)n);
		} else if (results_waiting() >= MGC_RESULTS_MAX) {
			S.dropped++;
			say('W', "dropped a link.invoke (command=%s): %d results already wait to go", log_name(cmd, a),
			    results_waiting());
		} else {
			const char *name = cJSON_IsString(cmd) ? cmd->valuestring : "";
			S.invokes++;
			say('I', "invoke request: command=%s", log_name(cmd, a));
			dispatch(id->valuestring, name, cJSON_IsObject(params) ? params : NULL,
				 cJSON_IsNumber(t) && t->valuedouble > 0 && t->valuedouble < 3600000 ? (uint32_t)t->valuedouble : 0,
				 false, NULL, NULL);
		}
	} else if (cJSON_IsString(type) && !strcmp(type->valuestring, "event") && cJSON_IsString(event) &&
		   (!strcmp(event->valuestring, "link.unpaired") || !strcmp(event->valuestring, "node.unpaired"))) {
		say('W', "the VM sent %s: Muse unpaired the gadget", event->valuestring);
		if (S.ops.unpaired) {
			S.ops.unpaired(S.ops.ctx);
		}
	} else {
		say('I', "unhandled control message: type %s, method %s, event %s (%u bytes): accepted", log_name(type, a),
		    log_name(method, b), log_name(event, c), (unsigned)n);
	}
	cJSON_Delete(msg);
}

/* Control records from body bytes: u32 length + JSON; a zero length is the VM's keepalive. */
static void ctl_feed(const uint8_t *d, size_t n)
{
	while (n) {
		if (S.skip) {
			size_t k = S.skip < n ? S.skip : n;
			S.skip -= k;
			d += k;
			n -= k;
			continue;
		}
		size_t room = MGC_CTRL_MAX + 4 - S.ctl_len;
		size_t k = n < room ? n : room;
		memcpy(S.ctl + S.ctl_len, d, k);
		S.ctl_len += k;
		d += k;
		n -= k;
		size_t at = 0;
		while (S.ctl_len - at >= 4) {
			const uint8_t *h = S.ctl + at;
			uint32_t len = (uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24;
			if (len > MGC_CTRL_MAX) {
				say('W', "a control message of %u bytes is over %u: skipped", (unsigned)len, (unsigned)MGC_CTRL_MAX);
				S.skip = len - (S.ctl_len - at - 4);   /* what's here of it is under MGC_CTRL_MAX < len */
				at = S.ctl_len;
				break;
			}
			if (S.ctl_len - at - 4 < len) {
				break;
			}
			if (len) {
				on_control((const char *)h + 4, len);
			}
			at += 4 + len;
		}
		memmove(S.ctl, S.ctl + at, S.ctl_len - at);
		S.ctl_len -= at;
	}
}

/* One message from the VM. False if it ends the session. */
static bool on_message(const uint8_t *m, size_t n)
{
	mgc_frame_t f;
	if (mgc_wire_parse(m, n, &f)) {
		say('W', "refused a message that isn't a ServiceResponseEnvelope (%u bytes)", (unsigned)n);
		return true;
	}
	if (f.stream <= 0) {
		say('W', "refused a frame that names no stream (%u bytes)", (unsigned)n);
		return true;
	}
	if (f.stream != MGC_CTRL_STREAM) {
		sreq_t *sq = sreq_by_stream(f.stream);
		req_t *q = sq ? NULL : req_by_stream(f.stream);
		if (sq) {
			sreq_frame(sq, &f);
		} else if (q) {
			req_frame(q, &f);
		} else {
			say('I', "a frame on stream %d, which this session doesn't run (%u bytes): skipped", (int)f.stream,
			    (unsigned)n);
		}
		return true;
	}
	switch (f.kind) {
	case MGC_FRAME_RESPONSE:
		if (f.status != 200) {
			say('W', "the VM answered %s %u: closing the session", ctrl_path(), (unsigned)f.status);
			return false;
		}
		if (!S.ctrl_ok) {
			say('I', "the VM took %s (%u ms after the open)", ctrl_path(), (unsigned)(now() - S.opened_at));
		}
		S.ctrl_ok = true;
		if (f.len) {
			ctl_feed(f.data, f.len);
		}
		return !f.end;
	case MGC_FRAME_CHUNK:
		if (f.len) {
			ctl_feed(f.data, f.len);
		}
		if (f.end) {
			say('W', "the VM ended %s: closing the session", ctrl_path());
			return false;
		}
		return true;
	case MGC_FRAME_RESET:
		say('W', "the VM reset %s: closing the session", ctrl_path());
		return false;
	default:
		say('I', "a frame of a kind this session doesn't run (%u bytes): skipped", (unsigned)n);
		return true;
	}
}

/* ---- the session's begin and end ---- */

static void buffers_free(void)
{
	xfree(S.rx);
	xfree(S.out);
	xfree(S.chunk);
	xfree(S.ctl);
	S.rx = S.out = S.chunk = S.ctl = NULL;
	S.ctl_len = S.skip = 0;
}

/* The running session ends; unasked: the client's own close of it, noted by mgc_state (a cut GET or HEAD goes again).
 * The note is that session's alone: every end takes it. */
static void session_end_as(bool unasked)
{
	bool replay = unasked && S.unasked_end && S.linked && !S.via_wifi;
	S.unasked_end = false;
	if (!S.sid) {
		return;
	}
	uint32_t open_ms = now() - S.opened_at;
	if (S.tx.on && S.tx.r && !S.tx.off) {
		/* none of it went: it goes whole in the next session (MGC_RESULT_WAIT_MS) */
		result_t *r = S.tx.r;
		S.tx.r = NULL;
		r->at = now();
		r->next = S.rq;
		S.rq = r;
		S.nresults++;
		if (!S.rq_tail) {
			S.rq_tail = r;
		}
	} else if (S.tx.on && !S.tx.is_reg && S.tx.off) {
		say('W', "%s was part way out when the session ended: lost", S.tx.what);
	}
	tx_free();
	reqs_session_end(replay);
	sreqs_session_end();
	buffers_free();
	say('I', "%s session %u over (open %u ms; %s)", S.via_wifi ? "Wi-Fi VM" : "device", (unsigned)(S.sid & ~WIFI_SID),
	    (unsigned)open_ms,
	    S.registered ? "it was registered" : S.reg_answered ? "its registration was refused" : "never registered");
	if (open_ms >= MGC_STABLE_MS) {
		memset(S.delay, 0, sizeof(S.delay));
	}
	S.gone_sid = S.sid;
	S.sid = 0;
	S.via_wifi = false;
	S.ctrl_ok = S.reg_sent = S.reg_answered = S.registered = S.reg_queued = false;
	S.hb_owed = false;
	S.idle_closed = false;
}

/* This side's ends (its own close, a link loss, a refused begin): never the client's. */
static void session_end(void)
{
	session_end_as(false);
}

static bool session_begin(uint32_t sid)
{
	S.unasked_end = false;
	S.sid = sid;
	S.via_wifi = (sid & WIFI_SID) != 0;
	S.opened_at = now();
	if (!S.id || !S.id->node_id || !S.id->node_id[0]) {
		say('W', "no node id for this setup: session %u closed (never under a guessed id)", (unsigned)(sid & ~WIFI_SID));
		S.gone_sid = sid;   /* closed once, not begun again */
		return false;
	}
	S.sessions++;
	S.wifi_sessions += S.via_wifi;
	S.rx = xalloc(MGC_RX_MAX);
	S.out = xalloc(MGC_CHUNK_MAX + MGC_WIRE_CHUNK_OVERHEAD);
	S.chunk = xalloc(MGC_CHUNK_MAX);
	S.ctl = xalloc(MGC_CTRL_MAX + 4);
	S.ask_on = false;
	S.closing = false;
	S.idle_closed = false;
	S.idle_at = 0;
	if (!S.rx || !S.out || !S.chunk || !S.ctl) {
		say('E', "device session %u: no memory for its buffers", (unsigned)sid);
		return false;
	}
	if (!S.via_wifi) {
		S.sid_epoch = S.rep_epoch;
	}
	S.next_stream = MGC_CTRL_STREAM + 2;
	size_t n = mgc_wire_request(S.out, MGC_CHUNK_MAX, ctrl_svc(), MGC_CTRL_STREAM, "POST", ctrl_path(), NULL, 0, NULL, 0,
				    false);
	if (!n || !send_env(S.out, n)) {
		say('E', "device session %u: POST %s didn't go", (unsigned)sid, ctrl_path());
		return false;
	}
	S.reg_queued = true;   /* every session registers again, from the start */
	if (S.via_wifi) {
		say('I', "VM session open: POST %s over Wi-Fi (session %u)", ctrl_path(), (unsigned)(sid & ~WIFI_SID));
	} else {
		say('I', "device session open: POST %s over BLE (session %u, epoch %u)", ctrl_path(), (unsigned)sid,
		    S.sid_epoch);
	}
	return true;
}

/* This side ends the running session: over BLE with open_request [0] (closing until the client answers), over
 * Wi-Fi through the carrier (which connects again). */
static void close_session(void)
{
	if (S.via_wifi) {
		uint32_t sid = S.sid & ~WIFI_SID;
		session_end();
		S.wifi.end(S.wifi.ctx, sid);
		return;
	}
	S.ops.request(S.ops.ctx, false);
	S.closing = true;
	S.closing_at = now();
	session_end();
}

void mgc_owner_changed(void)
{
	say('W', "the gadget's owner changed: the session ends, and the former owner's calls, results and requests");
	S.owner++;   /* a wired console's calls stay, but nothing they start reaches the new owner's VM (mgc_call_request) */
	if (S.sid) {
		close_session();   /* fails the requests that started */
	}
	for (int i = 0; i < MGC_CALLS_MAX; i++) {
		call_t *c = &S.calls[i];
		if (c->token && c->bound && c->local) {
			c->local(false, "{}", "the gadget's owner changed", now() - c->at, c->local_arg);
		}
		if (c->token && (c->id || c->bound)) {
			xfree(c->id);
			memset(c, 0, sizeof(*c));
		}
	}
	result_t *r;
	while ((r = result_pop()) != NULL) {
		S.dropped++;
		result_free(r);
	}
	for (int i = 0; i < MGC_REQS_MAX; i++) {
		if (S.reqs[i].id) {
			req_finish(&S.reqs[i], -1);
		}
	}
	for (int i = 0; i < MGC_SREQS_MAX; i++) {
		sreq_t *q = &S.sreqs[i];
		if (q->id && q->cancel_owed) {
			sreq_clear(q);
		} else if (q->id) {
			sreq_fail(q, MGC_SREQ_FAILED, "the gadget's owner changed");
		}
	}
	S.acked_ver = S.rejected_ver = 0;   /* the new owner's VM gets the table afresh */
	S.gadget_off = false;
}

/* ---- the task and the asks ---- */

static bool hello_done(void)
{
	return S.linked && S.ops.client_max(S.ops.ctx) > 0;
}

static bool reg_owed(void)
{
	return S.ncmds && S.acked_ver != S.cmds_ver && S.rejected_ver != S.cmds_ver;
}

static const char *task_why(uint32_t t)
{
	if (S.hold_on[MGC_TASK_USER] && !due(S.hold_until[MGC_TASK_USER], t)) {
		return "a user action";
	}
	if (S.hold_on[MGC_TASK_WAKE] && !due(S.hold_until[MGC_TASK_WAKE], t)) {
		return "a wake";
	}
	if (calls_waiting()) {
		return "a command running";
	}
	if (S.rq || S.tx.on) {
		return "results to send";
	}
	if (reqs_waiting() || sreqs_waiting()) {
		return "a request";
	}
	if (S.sid && S.reg_sent && !S.reg_answered) {
		return "link.register unanswered";
	}
	if (reg_owed()) {
		return "a registration owed";
	}
	if (S.ping_owed) {
		return "a ping";
	}
	return NULL;
}

void mgc_hold(int kind, uint32_t ms)
{
	if (kind < 0 || kind >= MGC_TASK_KINDS) {
		return;
	}
	uint32_t t = now();
	if (!ms) {
		S.hold_on[kind] = false;
		return;
	}
	if (!S.hold_on[kind] || due(S.hold_until[kind], t + ms)) {
		S.hold_until[kind] = t + ms;
	}
	S.hold_on[kind] = true;
}

static int ask_kind(uint8_t st)
{
	return st == ST_NO_NETWORK ? ASK_NO_NETWORK : ASK_CLOSED;
}

/* The next ask of kind k: at once for a series that hasn't asked, else its next step after its last. */
static void ask_schedule(int k, uint32_t t)
{
	uint32_t at = S.delay[k] ? S.sent_at[k] + S.delay[k] : t;
	if (due(at, t)) {
		at = t;
	}
	if (!S.ask_on || (int32_t)(at - S.ask_at) < 0) {
		S.ask_at = at;
	}
	S.ask_on = true;
	S.ask_kind = k;
}

static void ask_restart(void)
{
	memset(S.delay, 0, sizeof(S.delay));
	S.ask_on = false;
}

void mgc_state(uint8_t st, uint16_t epoch)
{
	S.last_state = st;
	uint32_t t = now();
	if (st == ST_OPEN) {
		S.rep_epoch = epoch;
		S.rep_open = true;
		return;   /* followed through the session id (mgc_poll) */
	}
	S.rep_open = false;
	S.unasked_end = false;   /* set below only for the client's own close of the open BLE session */
	if (st == ST_CONNECTING) {
		return;
	}
	if (mgc_wifi_up()) {
		/* Wi-Fi carries the VM session: the phone's ends are noted, nothing is asked of it */
		S.closing = false;
		S.ended = true;
		S.ended_kind = ask_kind(st);
		return;
	}
	S.ended = true;
	S.ended_kind = ask_kind(st);
	if (st == ST_AUTH_FAILED || st == ST_NOT_ENROLLED || st == ST_TOO_LARGE) {
		S.no_reask = true;
		S.ask_on = false;
		say('W', "the client reported the session %s: not asking again until new credentials or a new hello",
		    st == ST_AUTH_FAILED ? "auth_failed" : st == ST_NOT_ENROLLED ? "not_enrolled" : "too_large");
		return;
	}
	if (S.closing) {
		S.closing = false;
		if (S.reask_after_close && S.linked && !S.no_reask && task_why(t)) {
			S.reask_after_close = false;
			S.ask_on = true;   /* the close that restarts a session: ask for the next one at once */
			S.ask_at = t;
			S.ask_kind = ASK_CLOSED;
		}
		return;   /* our own close (open_request [0]) */
	}
	/* the client's own end of the open BLE session: a GET or HEAD it cut goes again */
	S.unasked_end = (st == ST_CLOSED || st == ST_NO_NETWORK) && S.sid && !S.via_wifi;
	if (!S.linked || S.no_reask) {
		return;
	}
	if (!task_why(t)) {
		S.ask_on = false;
		say('I', "the client reported the session %s; no active task, so not asking again",
		    st == ST_NO_NETWORK ? "no_network" : "closed");
		return;
	}
	ask_schedule(S.ended_kind, t);
	say('I', "the client reported the session %s; asking for one in %u ms", st == ST_NO_NETWORK ? "no_network" : "closed",
	    (unsigned)(S.ask_at - t));
}

void mgc_link(bool up)
{
	if (S.linked == up) {
		return;
	}
	S.linked = up;
	S.rep_open = false;
	S.unasked_end = false;
	S.reask_after_close = false;
	ask_restart();
	S.no_reask = false;
	S.closing = false;
	S.ended = false;
	S.ended_kind = ASK_CLOSED;
	S.marks_seen = false;
	if (!up && !S.via_wifi) {
		session_end();
	}
}

static void ask_now(uint32_t t, const char *why)
{
	int k = S.ask_kind;
	S.ops.request(S.ops.ctx, true);
	S.asks++;
	S.sent_at[k] = t;
	S.delay[k] = S.delay[k] ? (S.delay[k] * 2 < ASK_CAP_MS[k] ? S.delay[k] * 2 : ASK_CAP_MS[k]) : 1000;
	/* A silent client is asked again at the next step, but no sooner than MGC_SILENT_REASK_MS: it may be opening
	 * the VM connection (seconds), and the Android relay answers an ask with the session open as a second open. */
	uint32_t next = S.delay[k] < MGC_SILENT_REASK_MS ? MGC_SILENT_REASK_MS : S.delay[k];
	S.ask_on = true;
	S.ask_at = t + next;
	say('I', "asked the client for a session (%s; next ask in %u ms if none opens)", why, (unsigned)next);
}

static void task_step(uint32_t t)
{
	const char *why = task_why(t);
	bool on = why != NULL;
	if (on != S.task_on) {
		S.task_on = on;
		if (!on) {
			S.ask_on = false;
			S.idle_at = t + MGC_IDLE_CLOSE_MS;
			say('I', "task ended: no more asks or keepalives; an open session closes in %u s unless a task comes",
			    (unsigned)(MGC_IDLE_CLOSE_MS / 1000));
		} else {
			S.idle_at = 0;
			S.closing = false;
			if (!S.sid && hello_done() && !S.no_reask && !mgc_wifi_up()) {
				ask_schedule(S.ended ? S.ended_kind : ASK_CLOSED, t);
				say('I', "task active (%s): asking the client for a session%s", why, S.ask_at != t ? " at its series' next step" : "");
			} else {
				say('I', "task active (%s)", why);
			}
		}
	}
	bool wifi = mgc_wifi_up();
	if (on && !S.sid && hello_done() && !S.no_reask && !S.ask_on && !wifi) {
		ask_schedule(S.ended ? S.ended_kind : ASK_CLOSED, t);
	}
	if (wifi) {
		S.ask_on = false;   /* the device session over BLE carries credentials only */
	}
	bool close_owed = S.closing && !due(S.closing_at + MGC_CLOSE_WAIT_MS, t);
	if (S.ask_on && !S.sid && !close_owed && due(S.ask_at, t) && due(S.hello_at + MGC_HELLO_GRACE_MS, t)) {
		if (!on || !hello_done() || S.no_reask) {
			S.ask_on = false;
		} else {
			ask_now(t, why);
		}
	}
	if (S.sid && !S.via_wifi && on && !S.tx.on && S.ctrl_ok && t - S.last_sent >= MGC_KEEPALIVE_MS && S.out &&
	    c_room() >= MGC_WIRE_CHUNK_OVERHEAD) {
		size_t n = mgc_wire_chunk(S.out, MGC_CHUNK_MAX, ctrl_svc(), MGC_CTRL_STREAM, NULL, 0, false);
		if (n && send_env(S.out, n)) {
			S.keepalives++;
			say('I', "keepalive: an empty %s frame (task active)", ctrl_path());
		}
	}
	if (S.sid && !S.via_wifi && !on && !S.idle_closed && S.idle_at && due(S.idle_at, t)) {
		S.idle_closed = true;
		S.closing = true;
		S.closing_at = now();
		S.ops.request(S.ops.ctx, false);
		say('I', "no task for %u s: closing the session (open_request [0])", (unsigned)(MGC_IDLE_CLOSE_MS / 1000));
	}
}

/* ---- the worker's pass ---- */

bool mgc_poll(void)
{
	uint32_t t = now();
	if (S.ops.marks) {
		uint32_t h, s;
		S.ops.marks(S.ops.ctx, &h, &s);
		if (S.marks_seen && (h != S.hellos || s != S.saved)) {
			bool saved = s != S.saved;
			ask_restart();
			S.no_reask = false;
			if (saved && !S.sid && S.ended && task_why(t) && hello_done()) {
				ask_schedule(S.ended_kind, t);   /* new credentials may fix what ended it: at once */
			}
		}
		if (h != S.hellos) {
			S.hello_at = t;   /* a new hello: the client opens on its own first */
		}
		S.hellos = h;
		S.saved = s;
		S.marks_seen = true;
	}
	bool hd = hello_done();
	if (hd && !S.hello_was) {
		S.hello_at = t;
	}
	S.hello_was = hd;
	uint32_t ws = wifi_sid();
	uint32_t sid = S.linked ? S.ops.session_id(S.ops.ctx) : 0;
	if (ws) {
		/* Wi-Fi carries the VM session; the device session over BLE carries credentials only (the ESP32's
		 * cfg.creds_session): a session the phone opens is closed at once, once */
		if (sid && sid != S.ble_shut) {
			S.ble_shut = sid;
			S.ble_shuts++;
			if (S.sid == sid && !S.via_wifi) {
				session_end();
			}
			S.ops.request(S.ops.ctx, false);
			S.closing = true;
			S.closing_at = now();
			say('I', "Wi-Fi carries the VM session: the phone's session %u closed (credentials only over BLE)",
			    (unsigned)sid);
		}
		sid = WIFI_SID | ws;
	} else if (sid && sid == S.ble_shut) {
		sid = 0;   /* closed for Wi-Fi: never begun */
	}
	if (!ws && !S.via_wifi && sid && S.sid && sid != S.sid && sid != S.gone_sid && S.rep_open &&
	    S.rep_epoch == S.sid_epoch) {
		/* The client reported the open session again (the same epoch): the same VM session on the phone, its
		 * /link-control still open there. The device session's queues were emptied by the report. */
		if (S.ops.quiet && S.ops.quiet(S.ops.ctx)) {
			S.reopens_kept++;
			say('I', "the client reported session epoch %u open again: the same session, kept (nothing was in flight)",
			    S.sid_epoch);
			S.sid = sid;
		} else {
			S.reopens_reset++;
			say('W', "the client reported session epoch %u open again with bytes in flight, which that drops: closing it "
				 "to start clean", S.sid_epoch);
			session_end();
			S.gone_sid = sid;
			S.ops.request(S.ops.ctx, false);
			S.closing = true;
			S.closing_at = now();
			S.reask_after_close = true;
		}
	}
	if (sid != S.sid && !(sid && sid == S.gone_sid)) {
		session_end_as(true);   /* the client's end of it, if mgc_state noted one */
		if (sid) {
			S.ended = false;
			if (!session_begin(sid)) {
				if (S.via_wifi) {
					close_session();
				} else {
					session_end();
					S.ops.request(S.ops.ctx, false);
					S.closing = true;
					S.closing_at = now();
				}
			}
		}
	}
	bool more = false;
	if (S.sid) {
		/* While results can go (the registration answered) and some already wait, what the VM sends stays in the
		 * carrier: each invoke queues a result, and the carrier's credit isn't given back meanwhile. */
		for (int k = 0; k < 4 && S.sid && !(results_waiting() >= MGC_RESULTS_RX && S.reg_answered); k++) {
			uint32_t n = c_next();
			if (!n) {
				break;
			}
			size_t got = c_take(S.rx, MGC_RX_MAX);
			if (!got) {
				break;
			}
			if (!on_message(S.rx, got)) {
				close_session();
				break;
			}
			more = true;
		}
	}
	if (S.sid && S.reg_sent && !S.reg_answered && due(S.reg_sent_at + MGC_REGISTER_WAIT_MS, t)) {
		/* as a refusal: results go, and the table isn't owed again until it changes or a new session opens */
		say('W', "link.register got no reply in %u s", (unsigned)(MGC_REGISTER_WAIT_MS / 1000));
		S.reg_answered = true;
		S.rejected_ver = S.reg_sent_ver;
	}
	if (S.sid && S.reg_answered && !S.reg_queued && !S.tx.is_reg && S.reg_sent_ver != S.cmds_ver &&
	    S.rejected_ver != S.cmds_ver) {
		S.reg_queued = true;   /* the table changed since: register again */
		S.reg_sent = S.reg_answered = false;
	}
	calls_expire(t);
	reqs_expire(t);
	sreqs_expire(t);
	/* results with no session wait MGC_RESULT_WAIT_MS for one */
	if (!S.sid) {
		while (S.rq && due(S.rq->at + MGC_RESULT_WAIT_MS, t)) {
			result_t *r = result_pop();
			S.dropped++;
			say('W', "%s's result found no session in %u s: dropped", r->cmd, (unsigned)(MGC_RESULT_WAIT_MS / 1000));
			result_free(r);
		}
	}
	if (S.sid && S.via_wifi && S.registered && due(S.hb_at + MGC_WIFI_HEARTBEAT_MS, t)) {
		S.hb_owed = true;   /* a Wi-Fi session's heartbeat: after the registration, then every 24 h */
		S.hb_at = t;
	}
	if (S.sid && !tx_pump()) {
		close_session();
	}
	task_step(t);
	bool req_out = false;
	for (int i = 0; i < MGC_REQS_MAX; i++) {
		req_out |= S.reqs[i].id && S.reqs[i].stream && !S.reqs[i].end_sent;
	}
	return more || (S.sid && (S.tx.on || S.rq || S.reg_queued || req_out || sreqs_owe()));
}

/* ---- bench ---- */

void mgc_bench_open(void)
{
	mgc_hold(MGC_TASK_USER, MGC_USER_TASK_MS);
	S.no_reask = false;
	ask_restart();
}

void mgc_bench_close(void)
{
	S.hold_on[MGC_TASK_USER] = S.hold_on[MGC_TASK_WAKE] = false;
	S.closing = true;
	S.closing_at = now();
	S.ops.request(S.ops.ctx, false);
}

void mgc_bench_ping(void)
{
	S.ping_owed = true;
}

size_t mgc_status(char *out, size_t cap)
{
	uint32_t t = now();
	const char *why = task_why(t);
	return (size_t)snprintf(out, cap,
				"session %s%u, hello %s, registered %s (v%u acked %u), task %s, calls %d, results queued %s, "
				"sessions %u (epoch %u; open again %u kept, %u restarted), invokes %u, results %u, requests %u, "
				"keepalives %u, asks %u, last state %u%s; Wi-Fi %s (sessions %u, phone sessions closed for it %u)",
				S.sid ? (S.via_wifi ? "open over Wi-Fi " : "open over BLE ") : "none ", (unsigned)(S.sid & ~WIFI_SID),
				hello_done() ? "yes" : "no",
				S.registered ? "yes" : "no", (unsigned)S.cmds_ver, (unsigned)S.acked_ver, why ? why : "none",
				calls_waiting(), S.rq ? "yes" : "no", (unsigned)S.sessions, S.sid_epoch, (unsigned)S.reopens_kept,
				(unsigned)S.reopens_reset, (unsigned)S.invokes, (unsigned)S.results_sent, (unsigned)S.requests,
				(unsigned)S.keepalives, (unsigned)S.asks, S.last_state,
				S.no_reask ? ", no re-ask" : "", !S.has_wifi ? "none" : mgc_wifi_up() ? "up" : "down",
				(unsigned)S.wifi_sessions, (unsigned)S.ble_shuts);
}

size_t mgc_sreq_status(char *out, size_t cap)
{
	return (size_t)snprintf(out, cap, "streamed requests: %d open, %u opened, %u ended, %u failed; gadget route %s",
				sreqs_waiting(), (unsigned)S.sreqs_opened, (unsigned)S.sreqs_ok, (unsigned)S.sreqs_failed,
				S.gadget_off ? "off (Reset or refused this boot)"
				: mgc_gadget_route_ok() ? "served (Wi-Fi)" : "not served (no Wi-Fi session)");
}

/* ---- console params ---- */

static bool num_like(const char *s)
{
	char *end;
	if (!*s) {
		return false;
	}
	strtod(s, &end);
	return *end == 0;
}

int mgc_params_words(const char *in, char *out, size_t cap)
{
	while (*in == ' ') {
		in++;
	}
	if (!mgc_json_depth_ok(in, strlen(in))) {
		return -1;
	}
	if (!*in) {
		return snprintf(out, cap, "{}") < (int)cap ? 0 : -1;
	}
	if (*in == '{') {
		cJSON *j = cJSON_Parse(in);
		bool ok = cJSON_IsObject(j);
		cJSON_Delete(j);
		if (ok) {
			return snprintf(out, cap, "%s", in) < (int)cap ? 0 : -1;
		}
	}
	/* words: a=1 b=x, or {a:1,b:x} with its quotes eaten */
	char buf[256];
	snprintf(buf, sizeof(buf), "%s", in);
	char *p = buf;
	size_t n = strlen(p);
	if (n && p[0] == '{' && p[n - 1] == '}') {
		p[n - 1] = 0;
		p++;
	}
	size_t o = 0;
	int k = snprintf(out, cap, "{");
	if (k < 0 || (size_t)k >= cap) {
		return -1;
	}
	o = (size_t)k;
	bool first = true;
	char *save = NULL;
	for (char *w = strtok_r(p, " ,", &save); w; w = strtok_r(NULL, " ,", &save)) {
		char *eq = strchr(w, '=');
		if (!eq) {
			eq = strchr(w, ':');
		}
		if (!eq || eq == w) {
			return -1;
		}
		*eq = 0;
		const char *key = w, *val = eq + 1;
		char ek[64], ev[160];
		json_esc(ek, sizeof(ek), key);
		bool raw = num_like(val) || !strcmp(val, "true") || !strcmp(val, "false") || !strcmp(val, "null");
		if (!raw) {
			json_esc(ev, sizeof(ev), val);
		}
		k = snprintf(out + o, cap - o, raw ? "%s\"%s\":%s" : "%s\"%s\":\"%s\"", first ? "" : ",", ek, raw ? val : ev);
		if (k < 0 || (size_t)k >= cap - o) {
			return -1;
		}
		o += (size_t)k;
		first = false;
	}
	if (o + 2 > cap) {
		return -1;
	}
	out[o++] = '}';
	out[o] = 0;
	cJSON *j = cJSON_Parse(out);
	bool ok = cJSON_IsObject(j);
	cJSON_Delete(j);
	return ok ? 0 : -1;
}
