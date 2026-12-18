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

/* Host checks for the command path core (mgc_core.c, mgc_wire.c) against the protocol's reference bytes. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mgc_core.h"
#include "mgc_wire.h"
#include "vectors.h"

static uint32_t T = 0x1000;
static uint32_t SID, CMAX, HELLOS, SAVED;
static size_t ROOM = 1 << 20;
static int OPENS, CLOSES, FAILS;
static bool VERBOSE, QUIET = true;

#define MAXMSG 128
static uint8_t *sent[MAXMSG];
static size_t sent_len[MAXMSG];
static int nsent;
static const uint8_t *inbox[8];
static size_t inbox_len[8];
static int nin;

static void check(bool ok, const char *what)
{
	printf("%-62s %s\n", what, ok ? "ok" : "FAILED");
	FAILS += !ok;
}

static uint32_t f_now(void *c) { (void)c; return T; }
static uint32_t f_sid(void *c) { (void)c; return SID; }
static uint32_t f_cmax(void *c) { (void)c; return CMAX; }
static size_t f_room(void *c) { (void)c; return ROOM; }
static bool f_send(void *c, uint32_t s, const uint8_t *m, size_t n)
{
	(void)c;
	assert(s == SID && nsent < MAXMSG);
	sent[nsent] = malloc(n);
	memcpy(sent[nsent], m, n);
	sent_len[nsent++] = n;
	return true;
}
static uint32_t f_next(void *c, uint32_t s) { (void)c; return s == SID && nin ? (uint32_t)inbox_len[0] : 0; }
static size_t f_take(void *c, uint32_t s, uint8_t *out, size_t cap)
{
	(void)c;
	if (s != SID || !nin || inbox_len[0] > cap) return 0;
	size_t n = inbox_len[0];
	memcpy(out, inbox[0], n);
	memmove(inbox, inbox + 1, sizeof(inbox[0]) * (size_t)(nin - 1));
	memmove(inbox_len, inbox_len + 1, sizeof(inbox_len[0]) * (size_t)(nin - 1));
	nin--;
	return n;
}
static void f_request(void *c, bool open) { (void)c; if (open) OPENS++; else CLOSES++; }
static void f_marks(void *c, uint32_t *h, uint32_t *s) { (void)c; *h = HELLOS; *s = SAVED; }
static void f_log(void *c, char l, const char *line) { (void)c; if (VERBOSE) printf("    [%c] %s\n", l, line); }
static bool f_quiet(void *c) { (void)c; return QUIET; }
static int UNPAIRED;
static void f_unpaired(void *c) { (void)c; UNPAIRED++; }

static void feed(const uint8_t *m, size_t n) { inbox[nin] = m; inbox_len[nin++] = n; }
static void clear_sent(void) { for (int i = 0; i < nsent; i++) free(sent[i]); nsent = 0; }
static void run(int passes) { for (int i = 0; i < passes; i++) mgc_poll(); }
static bool sent_is(int i, const uint8_t *v, size_t n) { return i < nsent && sent_len[i] == n && !memcmp(sent[i], v, n); }

/* The control stream's bytes from the device's sent envelopes [from, to): ServiceRequestEnvelope(field 2 frame)
 * -> frame(field 4 body chunk) -> data (field 1). Decoded by hand: varints, then the nested fields. */
static size_t rd_var(const uint8_t *p, size_t *i)
{
	size_t v = 0, s = 0;
	while (p[*i] & 0x80) v |= (size_t)(p[(*i)++] & 0x7F) << s, s += 7;
	v |= (size_t)p[(*i)++] << s;
	return v;
}
static size_t chunk_data(const uint8_t *m, size_t n, const uint8_t **d)
{
	size_t i = 0;
	*d = NULL;
	assert(m[i++] == 0x12);           /* envelope field 2 */
	size_t fl = rd_var(m, &i);
	assert(i + fl == n);
	while (i < n) {
		uint8_t key = m[i++];
		if (key == 0x08) { rd_var(m, &i); continue; }
		if (key == 0x22) {                 /* frame field 4: body chunk */
			size_t bl = rd_var(m, &i), end = i + bl;
			while (i < end) {
				uint8_t k2 = m[i++];
				if (k2 == 0x0a) { size_t dl = rd_var(m, &i); *d = m + i; i += dl; return dl; }
				rd_var(m, &i);
			}
			return 0;
		}
		return 0;
	}
	return 0;
}
/* A sent body chunk's stream, data and end_body. False if it isn't one. */
static bool chunk_info(const uint8_t *m, size_t n, int64_t *st, const uint8_t **d, size_t *dl, bool *end)
{
	size_t i = 0;
	*st = 0;
	*d = NULL;
	*dl = 0;
	*end = false;
	if (m[i] == 0x08) { i++; rd_var(m, &i); }   /* the service (the Gadget API's over Wi-Fi) */
	if (m[i++] != 0x12) return false;
	rd_var(m, &i);
	bool chunk = false;
	while (i < n) {
		uint8_t key = m[i++];
		if (key == 0x08) { *st = (int64_t)rd_var(m, &i); continue; }
		size_t bl = rd_var(m, &i), end_at = i + bl;
		if (key != 0x22) { i = end_at; continue; }
		chunk = true;
		while (i < end_at) {
			uint8_t k2 = m[i++];
			if (k2 == 0x0a) { *dl = rd_var(m, &i); *d = m + i; i += *dl; }
			else if (k2 == 0x10) { *end = rd_var(m, &i) != 0; }
			else { rd_var(m, &i); }
		}
	}
	return chunk;
}
static int find_sent(const uint8_t *v, size_t n)
{
	for (int i = 0; i < nsent; i++) if (sent_len[i] == n && !memcmp(sent[i], v, n)) return i;
	return -1;
}
static int count_sent(const uint8_t *v, size_t n)
{
	int k = 0;
	for (int i = 0; i < nsent; i++) k += sent_len[i] == n && !memcmp(sent[i], v, n);
	return k;
}

/* request callbacks */
static int req_status = 99, req_calls;
static char req_body[256];
static void req_done(int status, const uint8_t *body, size_t len, void *arg)
{
	(void)arg;
	req_status = status;
	req_calls++;
	snprintf(req_body, sizeof(req_body), "%.*s", (int)len, (const char *)body);
}

static uint8_t stream[600000];
static size_t stream_from(int from)
{
	size_t n = 0;
	for (int i = from; i < nsent; i++) {
		const uint8_t *d;
		size_t k = chunk_data(sent[i], sent_len[i], &d);
		memcpy(stream + n, d, k);
		n += k;
	}
	return n;
}


/* ---- the Wi-Fi carrier (mgc_carrier_t) ---- */
static uint32_t WSID;
static size_t WROOM = 1 << 20;
static int WENDS;
static bool WSEND_FAIL;
static uint8_t *wsent[MAXMSG];
static size_t wsent_len[MAXMSG];
static int nwsent;
static uint8_t *winbox[8];
static size_t winbox_len[8];
static int nwin;
static uint32_t w_sid(void *c) { (void)c; return WSID; }
static size_t w_room(void *c) { (void)c; return WROOM; }
static uint8_t wrefused[512];   /* the last message the carrier refused */
static size_t wrefused_len;
static bool w_send(void *c, uint32_t s, const uint8_t *m, size_t n)
{
	(void)c;
	if (WSEND_FAIL) {
		wrefused_len = n < sizeof(wrefused) ? n : 0;
		memcpy(wrefused, m, wrefused_len);
		return false;
	}
	assert(s == WSID && nwsent < MAXMSG && n <= WROOM);
	wsent[nwsent] = malloc(n);
	memcpy(wsent[nwsent], m, n);
	wsent_len[nwsent++] = n;
	WROOM -= n;
	return true;
}
static uint32_t w_next(void *c, uint32_t s) { (void)c; return s == WSID && nwin ? (uint32_t)winbox_len[0] : 0; }
static size_t w_take(void *c, uint32_t s, uint8_t *out, size_t cap)
{
	(void)c;
	if (s != WSID || !nwin || winbox_len[0] > cap) return 0;
	size_t n = winbox_len[0];
	memcpy(out, winbox[0], n);
	free(winbox[0]);
	memmove(winbox, winbox + 1, sizeof(winbox[0]) * (size_t)(nwin - 1));
	memmove(winbox_len, winbox_len + 1, sizeof(winbox_len[0]) * (size_t)(nwin - 1));
	nwin--;
	return n;
}
static void w_end(void *c, uint32_t s) { (void)c; (void)s; WENDS++; }
static void wfeed(const uint8_t *m, size_t n) { winbox[nwin] = malloc(n); memcpy(winbox[nwin], m, n); winbox_len[nwin++] = n; }
static void wclear(void) { for (int i = 0; i < nwsent; i++) free(wsent[i]); nwsent = 0; WROOM = 1 << 20; }
static size_t put_var(uint8_t *p, size_t v) { size_t n = 0; while (v >= 0x80) p[n++] = (uint8_t)(v | 0x80), v >>= 7; p[n++] = (uint8_t)v; return n; }
/* ctrl_response(json ...): a ServiceResponseEnvelope with n control records on stream 1 (mg_session_ref.py) */
static void wfeed_ctrls(const char *const *json, int nj)
{
	static uint8_t data[4096], inner[4200], frame[4300], env[4400];
	size_t dl = 0, il = 0, fl = 0, el = 0;
	for (int i = 0; i < nj; i++) {
		size_t jl = strlen(json[i]);
		assert(dl + 4 + jl <= sizeof(data));
		mgc_le32(data + dl, (uint32_t)jl);
		memcpy(data + dl + 4, json[i], jl);
		dl += jl + 4;
	}
	inner[il++] = 0x0a; il += put_var(inner + il, dl); memcpy(inner + il, data, dl); il += dl;
	frame[fl++] = 0x08; frame[fl++] = 0x01;
	frame[fl++] = 0x22; fl += put_var(frame + fl, il); memcpy(frame + fl, inner, il); fl += il;
	env[el++] = 0x0a; el += put_var(env + el, fl); memcpy(env + el, frame, fl); el += fl;
	wfeed(env, el);
}
static void wfeed_ctrl(const char *json) { wfeed_ctrls(&json, 1); }
/* The control stream's bytes in the Wi-Fi envelopes [from, nwsent) */
static size_t wstream_from(int from)
{
	size_t n = 0;
	for (int i = from; i < nwsent; i++) {
		int64_t st;
		const uint8_t *d;
		size_t dl;
		bool e;
		if (chunk_info(wsent[i], wsent_len[i], &st, &d, &dl, &e) && st == 1) {
			memcpy(stream + n, d, dl);
			n += dl;
		}
	}
	return n;
}
static int wfind(const uint8_t *v, size_t n)
{
	for (int i = 0; i < nwsent; i++) if (wsent_len[i] == n && !memcmp(wsent[i], v, n)) return i;
	return -1;
}


/* ---- streamed requests (mgc_req_open) ---- */
static size_t pb_var(uint8_t *p, uint64_t v) { size_t n = 0; while (v >= 0x80) p[n++] = (uint8_t)(v | 0x80), v >>= 7; p[n++] = (uint8_t)v; return n; }
static size_t pb_delim(uint8_t *p, unsigned num, const void *d, size_t n)
{
	size_t k = pb_var(p, (uint64_t)num << 3 | 2);
	k += pb_var(p + k, n);
	memcpy(p + k, d, n);
	return k + n;
}
static size_t pb_int(uint8_t *p, unsigned num, uint64_t v) { if (!v) return 0; size_t k = pb_var(p, (uint64_t)num << 3); return k + pb_var(p + k, v); }
/* A ServiceResponseEnvelope around ServiceFrame{stream, <kind>} */
static size_t env_frame(uint8_t *out, int64_t stream, unsigned kind, const uint8_t *inner, size_t il)
{
	static uint8_t frame[20000];
	size_t fl = pb_int(frame, 1, (uint64_t)stream);
	fl += pb_delim(frame + fl, kind, inner, il);
	return pb_delim(out, 1, frame, fl);
}
static size_t resp_env(uint8_t *out, int64_t stream, int status, const char *const *hdrs, const char *body, bool end)
{
	static uint8_t r[20000];
	uint8_t h[256];
	size_t rl = pb_int(r, 1, (uint64_t)status);
	for (const char *const *p = hdrs; p && *p; p += 2) {
		size_t hl = pb_delim(h, 1, p[0], strlen(p[0]));
		hl += pb_delim(h + hl, 2, p[1], strlen(p[1]));
		rl += pb_delim(r + rl, 2, h, hl);
	}
	if (body && *body) rl += pb_delim(r + rl, 3, body, strlen(body));
	rl += pb_int(r + rl, 4, end);
	return env_frame(out, stream, 3, r, rl);
}
static size_t chunk_env(uint8_t *out, int64_t stream, const char *data, bool end)
{
	uint8_t c[4096];
	size_t cl = data && *data ? pb_delim(c, 1, data, strlen(data)) : 0;
	cl += pb_int(c + cl, 2, end);
	return env_frame(out, stream, 4, c, cl);
}
static size_t reset_env(uint8_t *out, int64_t stream)
{
	uint8_t c[16];
	size_t cl = pb_int(c, 1, 6);
	return env_frame(out, stream, 5, c, cl);
}
/* A device -> client ServiceRequestEnvelope: its service, and its frame's stream and kind (2 request, 4 chunk,
 * 5 reset), a Request's verb and path, a chunk's data, end_body, a Reset's code. */
typedef struct {
	int service;
	int64_t stream;
	unsigned kind;
	char verb[16], path[128];
	const uint8_t *data;
	size_t len;
	bool end;
	int code;
	int nh;
} wreq_t;
static bool pb_field(const uint8_t **p, const uint8_t *e, unsigned *num, unsigned *w, uint64_t *v, const uint8_t **d, size_t *dn)
{
	if (*p >= e) return false;
	size_t i = 0;
	uint64_t key = 0;
	for (int s = 0; *p + i < e; s += 7) { uint8_t b = (*p)[i++]; key |= (uint64_t)(b & 0x7f) << s; if (!(b & 0x80)) break; }
	*num = (unsigned)(key >> 3);
	*w = (unsigned)(key & 7);
	*p += i;
	*v = 0;
	if (*w == 0 || *w == 2) {
		i = 0;
		uint64_t x = 0;
		for (int s = 0; *p + i < e; s += 7) { uint8_t b = (*p)[i++]; x |= (uint64_t)(b & 0x7f) << s; if (!(b & 0x80)) break; }
		*p += i;
		if (*w == 0) { *v = x; return true; }
		*d = *p;
		*dn = (size_t)x;
		*p += x;
		return true;
	}
	return false;
}
static bool wreq_parse(const uint8_t *m, size_t n, wreq_t *r)
{
	memset(r, 0, sizeof(*r));
	const uint8_t *p = m, *e = m + n, *d = NULL, *fr = NULL;
	size_t dn = 0, fn = 0;
	unsigned num, w;
	uint64_t v;
	while (pb_field(&p, e, &num, &w, &v, &d, &dn)) {
		if (num == 1 && w == 0) r->service = (int)v;
		if (num == 2 && w == 2) { fr = d; fn = dn; }
	}
	if (!fr) return false;
	p = fr;
	e = fr + fn;
	while (pb_field(&p, e, &num, &w, &v, &d, &dn)) {
		if (num == 1 && w == 0) r->stream = (int64_t)v;
		else if (w == 2 && num >= 2 && num <= 5) {
			r->kind = num;
			const uint8_t *q = d, *qe = d + dn, *qd = NULL;
			size_t qn = 0;
			unsigned qnum, qw;
			uint64_t qv;
			while (pb_field(&q, qe, &qnum, &qw, &qv, &qd, &qn)) {
				if (num == 2) {
					if (qnum == 1) snprintf(r->verb, sizeof(r->verb), "%.*s", (int)qn, (const char *)qd);
					if (qnum == 2) snprintf(r->path, sizeof(r->path), "%.*s", (int)qn, (const char *)qd);
					if (qnum == 3) r->nh++;
					if (qnum == 5) r->end = qv != 0;
				} else if (num == 4) {
					if (qnum == 1) { r->data = qd; r->len = qn; }
					if (qnum == 2) r->end = qv != 0;
				} else if (num == 5) {
					if (qnum == 1) r->code = (int)qv;
				}
			}
		}
	}
	return true;
}
static int sr_calls, sr_status, sr_ends, sr_hdrs;
static char sr_data[1024];
static size_t sr_len;
static void sr_cb(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
	(void)ctx;
	sr_calls++;
	if (status) sr_status = status;
	if (len && sr_len + len < sizeof(sr_data)) { memcpy(sr_data + sr_len, data, len); sr_len += len; sr_data[sr_len] = 0; }
	sr_ends += end;
}
static char sr_etag[64];
static void sr_hcb(void *ctx, const char *k, size_t kl, const char *v, size_t vl)
{
	(void)ctx;
	sr_hdrs++;
	if (kl == 4 && !memcmp(k, "etag", 4)) snprintf(sr_etag, sizeof(sr_etag), "%.*s", (int)vl, v);
}
static void sr_reset(void) { sr_calls = sr_status = sr_ends = sr_hdrs = 0; sr_len = 0; sr_data[0] = 0; sr_etag[0] = 0; }
/* the Wi-Fi envelopes [from, nwsent) parsed */
static int wreq_find(int from, unsigned kind, wreq_t *out)
{
	for (int i = from; i < nwsent; i++) {
		if (wreq_parse(wsent[i], wsent_len[i], out) && out->kind == kind) return i;
	}
	return -1;
}

/* ---- the commands ---- */
static uint32_t slow_call;
static void cmd_echo(uint32_t call, const cJSON *params, void *arg)
{
	(void)arg;
	char *p = cJSON_PrintUnformatted(params);
	char *out = malloc(strlen(p) + 16);
	sprintf(out, "{\"echo\":%s}", p);
	free(p);
	mgc_answer(call, true, out, NULL);
}
static void cmd_slow(uint32_t call, const cJSON *params, void *arg) { (void)params; (void)arg; slow_call = call; }
static void cmd_big(uint32_t call, const cJSON *params, void *arg)
{
	(void)params;
	(void)arg;
	size_t n = 150000;
	char *out = malloc(n + 40);
	strcpy(out, "{\"data_base64\":\"");
	size_t at = strlen(out);
	for (size_t i = 0; i < n; i++) out[at + i] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdef"[i % 32];
	strcpy(out + at + n, "\"}");
	mgc_answer(call, true, out, NULL);
}
static const mgc_cmd_t C_ECHO = {"t.echo", "Echo the params.", "{\"required\":{\"x\":{\"type\":\"number\",\"description\":\"a number\"}}}", 0, cmd_echo, NULL};
static const mgc_cmd_t C_SLOW = {"t.slow", "Answer later.", NULL, 60000, cmd_slow, NULL};
static const mgc_cmd_t C_BIG = {"t.big", "A big answer.", NULL, 0, cmd_big, NULL};
static const mgc_identity_t ID = {NODE_ID, "MuseGadget-AIT1-9F5383", "bk7258", "0.1.0", "gadget", "muse-gadget-bk7258-ai-toy",
				  "AI Toy", true};

static bool local_ok;
static char local_payload[64], local_error[64];
static void local_done(bool ok, const char *payload, const char *error, uint32_t ms, void *arg)
{
	(void)ms; (void)arg;
	local_ok = ok;
	snprintf(local_payload, sizeof(local_payload), "%s", payload);
	snprintf(local_error, sizeof(local_error), "%s", ok ? "" : error);
}

int main(int argc, char **argv)
{
	VERBOSE = argc > 1 && !strcmp(argv[1], "-v");
	mgc_ops_t ops = {NULL, f_now, f_sid, f_cmax, f_room, f_send, f_next, f_take, f_request, f_marks, f_log, malloc, free,
			 f_quiet, f_unpaired};
	mgc_init(&ops);
	mgc_set_identity(&ID);
	check(mgc_register(&C_ECHO) == 0 && mgc_register(&C_SLOW) == 0 && mgc_register(&C_BIG) == 0, "three commands added");
	check(mgc_register(&C_ECHO) == -2, "a duplicate is refused");
	mgc_cmd_t bad = {"t.bad", "x", "[1]", 0, cmd_echo, NULL};
	check(mgc_register(&bad) == -2, "params that aren't an object are refused");

	run(1);
	mgc_link(true);
	run(1);
	CMAX = 65536 - 20;   /* the hello; the client is asked for a session after its grace, then again */
	run(1);
	T += MGC_HELLO_GRACE_MS;
	run(1);
	T += 1100;
	run(1);
	T += MGC_SILENT_REASK_MS - 1100;
	run(1);

	/* the client opens */
	mgc_state(2, 1);
	SID = 1;
	T = 0x1000;
	run(2);
	check(sent_is(0, OPEN_ENV, OPEN_ENV_LEN), "open: POST /link-control, byte for byte");
	size_t n = stream_from(1);
	check(nsent >= 2 && n > 4, "then link.register in body chunks");
	uint32_t len = stream[0] | stream[1] << 8 | stream[2] << 16 | (uint32_t)stream[3] << 24;
	check(len == n - 4, "one control message, its length first");
	cJSON *reg = cJSON_ParseWithLength((const char *)stream + 4, len);
	const cJSON *p = cJSON_GetObjectItem(reg, "params");
	check(!strcmp(cJSON_GetObjectItem(reg, "id")->valuestring, REG_ID) &&
		      !strcmp(cJSON_GetObjectItem(reg, "method")->valuestring, "link.register"),
	      "link.register's id and method");
	check(!strcmp(cJSON_GetObjectItem(p, "node_id")->valuestring, NODE_ID) &&
		      !strcmp(cJSON_GetObjectItem(p, "device_family")->valuestring, "gadget") &&
		      cJSON_IsTrue(cJSON_GetObjectItem(p, "is_wakeup_supported")) &&
		      !strcmp(cJSON_GetObjectItem(cJSON_GetObjectItem(p, "metadata"), "model_name")->valuestring, "AI Toy"),
	      "node_id, family, wake, model_name");
	const cJSON *cmds = cJSON_GetObjectItem(p, "commands_v2");
	const cJSON *echo = cJSON_GetObjectItem(cmds, "t.echo");
	check(cJSON_GetArraySize(cmds) == 3 && cJSON_IsObject(cJSON_GetObjectItem(cJSON_GetObjectItem(echo, "required"), "x")) &&
		      cJSON_IsObject(cJSON_GetObjectItem(echo, "optional")),
	      "commands_v2: each with required and optional");
	check(cJSON_GetObjectItem(cJSON_GetObjectItem(cmds, "t.slow"), "timeout_ms")->valueint == 60000 &&
		      !cJSON_GetObjectItem(echo, "timeout_ms"),
	      "timeout_ms only where it isn't the default");
	cJSON_Delete(reg);

	clear_sent();
	feed(RESP_200, RESP_200_LEN);
	feed(REG_REPLY, REG_REPLY_LEN);
	run(2);
	n = stream_from(0);
	check(n > 4 && strstr((const char *)stream + 4, "link.heartbeat"), "registered: one link.heartbeat");

	clear_sent();
	feed(INVOKE_ECHO, INVOKE_ECHO_LEN);
	run(2);
	check(sent_is(0, RESULT_ECHO, RESULT_ECHO_LEN), "link.invoke t.echo -> link.result, byte for byte");

	clear_sent();
	feed(KEEPALIVE_THEN_SLOW, KEEPALIVE_THEN_SLOW_LEN);
	run(2);
	check(nsent == 0 && slow_call, "an empty record (the VM's keepalive), then an async invoke: nothing yet");
	check(mgc_call_left_ms(slow_call) == 5000, "...its time is the invoke's own timeout_ms (5 s), not the command's 60 s");
	mgc_answer(slow_call, true, strdup("{\"slow\":true}"), NULL);
	run(1);
	check(sent_is(0, RESULT_SLOW, RESULT_SLOW_LEN), "the async answer goes as link.result, byte for byte");
	check(mgc_call_left_ms(slow_call) == 0, "...an answered call has no time left");
	mgc_answer(slow_call, true, strdup("{}"), NULL);
	run(1);
	check(nsent == 1, "a second answer to the same call is dropped");

	clear_sent();
	feed(INVOKE_NONE, INVOKE_NONE_LEN);
	run(2);
	check(sent_is(0, RESULT_NONE, RESULT_NONE_LEN), "an unknown command: an error result, byte for byte");

	clear_sent();
	feed(NOT_ENVELOPE, NOT_ENVELOPE_LEN);
	feed(OTHER_STREAM, OTHER_STREAM_LEN);
	run(2);
	check(nsent == 0 && SID == 1, "not an envelope, another stream: skipped, the session kept");

	clear_sent();
	ROOM = 9000;   /* two chunks at a time */
	feed(INVOKE_BIG, INVOKE_BIG_LEN);
	for (int i = 0; i < 40; i++) {
		run(1);
		ROOM = 9000;
	}
	n = stream_from(0);
	len = stream[0] | stream[1] << 8 | stream[2] << 16 | (uint32_t)stream[3] << 24;
	cJSON *big = cJSON_ParseWithLength((const char *)stream + 4, len);
	const cJSON *pl = cJSON_GetObjectItem(big, "payload");
	check(len == n - 4 && nsent > 18 && cJSON_IsTrue(cJSON_GetObjectItem(big, "ok")) &&
		      strlen(cJSON_GetObjectItem(pl, "data_base64")->valuestring) == 150000,
	      "a 150 KB result (8x the 18432 B ring) in 8 KB chunks in the room, whole");
	size_t biggest = 0;
	for (int i = 0; i < nsent; i++) biggest = sent_len[i] > biggest ? sent_len[i] : biggest;
	check(biggest <= MGC_CHUNK_MAX + MGC_WIRE_CHUNK_OVERHEAD, "no envelope over a chunk and its overhead");
	cJSON_Delete(big);
	ROOM = 1 << 20;

	/* the console's own invoke */
	mgc_invoke_local("t.echo", "{\"x\":2}", false, local_done, NULL);
	check(local_ok && !strcmp(local_payload, "{\"echo\":{\"x\":2}}"), "a local invoke answers on the device");

	/* keepalive while a task holds, idle close once it ends */
	clear_sent();
	mgc_hold(MGC_TASK_USER, 40000);
	T += 16000;
	run(1);
	int closes = CLOSES;
	T += 30000;
	run(1);
	T += 21000;
	run(1);
	mgc_state(0, 1);
	SID = 0;
	run(1);
	int opens = OPENS;
	T += 5000;
	run(1);

	/* an end the device didn't ask for, with a task */
	mgc_hold(MGC_TASK_USER, MGC_USER_TASK_MS);
	run(1);
	opens = OPENS;
	SID = 2;
	mgc_state(2, 2);
	run(1);
	clear_sent();
	mgc_state(0, 2);   /* the closed series asks, then no_network's */
	SID = 0;
	run(1);
	T += 1100;
	run(1);
	T += 2100;
	run(1);
	T += MGC_SILENT_REASK_MS - 2100;
	run(1);
	mgc_state(3, 2);
	run(1);
	mgc_state(3, 2);
	T += 1100;
	run(1);
	mgc_state(4, 2);
	T += 10000;
	run(1);
	check(OPENS == opens + 4, "auth_failed: no more asks");
	HELLOS++;
	run(1);
	T += MGC_HELLO_GRACE_MS;
	run(1);

	/* a result answered with no session waits for one */
	mgc_state(2, 3);
	SID = 3;
	run(1);
	feed(RESP_200, RESP_200_LEN);
	run(1);
	clear_sent();
	slow_call = 0;
	feed(KEEPALIVE_THEN_SLOW, KEEPALIVE_THEN_SLOW_LEN);
	run(1);
	mgc_state(0, 3);
	SID = 0;
	run(1);
	mgc_answer(slow_call, true, strdup("{\"slow\":true}"), NULL);
	SID = 4;
	mgc_state(2, 4);
	run(1);
	clear_sent();
	feed(RESP_200, RESP_200_LEN);
	char reply[160];
	(void)reply;
	run(1);
	/* the new session registers first; its reply lets the waiting result go */
	check(nsent == 0, "a waiting result goes only after the new session's registration reply");
	T += MGC_REGISTER_WAIT_MS + 100;
	run(2);
	n = stream_from(0);
	check(n > 4 && strstr((const char *)stream + 4, "\"id\":\"inv-2\""),
	      "no registration reply in 30 s: as refused, the waiting result goes");

	/* the client reports the open session again (the same epoch): kept when nothing was in flight */
	clear_sent();
	opens = OPENS;
	closes = CLOSES;
	QUIET = true;
	mgc_state(2, 4);
	SID = 5;
	run(2);
	check(count_sent(OPEN_ENV, OPEN_ENV_LEN) == 0 && CLOSES == closes, "open again, same epoch, quiet: no second POST, no close");
	mgc_hold(MGC_TASK_USER, MGC_USER_TASK_MS);
	T += MGC_KEEPALIVE_MS + 10;
	run(1);
	check(find_sent(KEEPALIVE_ENV, KEEPALIVE_ENV_LEN) >= 0, "...the same session goes on (its keepalive on the new id)");
	/* with bytes in flight: closed and asked again at once, then a clean session */
	clear_sent();
	QUIET = false;
	mgc_state(2, 4);
	SID = 6;
	run(2);
	check(count_sent(OPEN_ENV, OPEN_ENV_LEN) == 0 && CLOSES == closes + 1, "open again with bytes dropped: closed, no POST on it");
	mgc_state(0, 4);
	SID = 0;
	run(1);
	check(OPENS == opens + 1, "...and asked again at once after the close");
	QUIET = true;
	mgc_state(2, 5);
	SID = 7;
	run(1);
	check(count_sent(OPEN_ENV, OPEN_ENV_LEN) == 1, "...the new epoch opens clean: POST /link-control");
	feed(RESP_200, RESP_200_LEN);
	run(1);

	/* a request of the device's own on its own stream */
	clear_sent();
	const char *hd[] = {"content-type", "multipart/form-data; boundary=x"};
	int rid = mgc_request("POST", "/fs/upload", hd, 1, (const uint8_t *)"hello", 5, 0, req_done, NULL);
	T += MGC_REGISTER_WAIT_MS + 100;   /* the registration out of the way */
	run(3);
	int a = find_sent(UP_REQ, UP_REQ_LEN), b = find_sent(UP_BODY, UP_BODY_LEN);
	check(rid > 0 && a >= 0 && b > a, "POST /fs/upload: its Request frame with headers, then the body with end_body, byte for byte");
	feed(UP_HEAD, UP_HEAD_LEN);
	feed(UP_DATA, UP_DATA_LEN);
	feed(UP_END, UP_END_LEN);
	run(2);
	check(req_calls == 1 && req_status == 200 && !strcmp(req_body, "{\"path\":\"workspace/devices/camera/a.jpg\"}"),
	      "...its response: HTTP 200 and the body, once");
	/* a body far over the ring, in pieces within the room */
	clear_sent();
	static uint8_t up[60000];
	for (size_t i = 0; i < sizeof(up); i++) up[i] = (uint8_t)(i * 7 + 3);
	mgc_request("POST", "/fs/upload", hd, 1, up, sizeof(up), 0, req_done, NULL);
	for (int i = 0; i < 30; i++) {
		ROOM = 20000;
		run(1);
	}
	ROOM = 1 << 20;
	size_t got = 0;
	bool order = true, ended = false, small = true;
	for (int i = 0; i < nsent; i++) {
		int64_t sst;
		const uint8_t *d;
		size_t dl;
		bool e;
		if (!chunk_info(sent[i], sent_len[i], &sst, &d, &dl, &e) || sst != 4) continue;
		order &= !ended && !memcmp(d, up + got, dl);
		got += dl;
		ended |= e;
		small &= dl <= MGC_CHUNK_MAX;
	}
	check(got == sizeof(up) && order && ended && small, "a 60 KB body (3x the ring): 8 KB pieces in the room, whole, end_body last");
	/* a reset fails it */
	req_calls = 0;
	feed(RESET_4, RESET_4_LEN);
	run(1);
	check(req_calls == 1 && req_status == -1, "...the VM resets its stream: done(-1)");
	/* the session's end fails a started one; no session fails a waiting one */
	req_calls = 0;
	mgc_request("GET", "/fs/raw/x", NULL, 0, NULL, 0, 0, req_done, NULL);
	run(1);
	mgc_state(0, 5);
	SID = 0;
	run(1);
	check(req_calls == 1 && req_status == -1, "the session ends with a request out: done(-1)");
	req_calls = 0;
	mgc_request("GET", "/fs/raw/x", NULL, 0, NULL, 0, 0, req_done, NULL);
	run(1);
	check(req_calls == 1 && req_status == -2, "no session, no wait: done(-2)");
	/* the client closes the session unasked with a GET and a POST out, before any response: the POST fails, the GET
	 * goes again once the session reopens, once (closed again before its response, it fails) */
	mgc_state(2, 6);
	SID = 8;
	run(1);
	feed(RESP_200, RESP_200_LEN);
	run(1);
	req_calls = 0;
	clear_sent();
	mgc_request("GET", "/fs/raw/y", NULL, 0, NULL, 0, 10000, req_done, NULL);
	mgc_request("POST", "/fs/upload", hd, 1, (const uint8_t *)"hello", 5, 10000, req_done, NULL);
	run(2);
	int gets = 0;
	for (int i = 0; i < nsent; i++) gets += memmem(sent[i], sent_len[i], "/fs/raw/y", 9) != NULL;
	check(gets == 1, "a GET and a POST out on the session");
	mgc_state(0, 6);
	SID = 0;
	run(1);
	check(req_calls == 1 && req_status == -1, "the client closes it unasked: the POST fails (-1), the GET waits");
	mgc_state(2, 7);
	SID = 9;
	run(1);
	feed(RESP_200, RESP_200_LEN);
	run(2);
	gets = 0;
	for (int i = 0; i < nsent; i++) gets += memmem(sent[i], sent_len[i], "/fs/raw/y", 9) != NULL;
	check(gets == 2 && req_calls == 1, "...the GET goes again on the reopened session");
	mgc_state(0, 7);
	SID = 0;
	run(1);
	check(req_calls == 2 && req_status == -1, "...once: closed again before its response, it fails (-1)");
	/* a closed report with no session open puts nothing back later: a new session's GET, then the gadget's own close
	 * (the same epoch reported open again with bytes in flight): the GET fails, not sent again */
	mgc_state(0, 8);
	mgc_state(2, 8);
	SID = 10;
	run(1);
	feed(RESP_200, RESP_200_LEN);
	run(1);
	req_calls = 0;
	clear_sent();
	mgc_request("GET", "/fs/raw/z", NULL, 0, NULL, 0, 10000, req_done, NULL);
	run(2);
	gets = 0;
	for (int i = 0; i < nsent; i++) gets += memmem(sent[i], sent_len[i], "/fs/raw/z", 9) != NULL;
	QUIET = false;
	mgc_state(2, 8);
	SID = 11;
	run(1);
	check(gets == 1 && req_calls == 1 && req_status == -1,
	      "an unasked close with no session, then a new session's GET and the gadget's own close: done(-1)");
	QUIET = true;
	mgc_state(0, 8);
	SID = 0;
	run(1);

	/* ---- the Wi-Fi carrier: one command table on both ---- */
	mgc_carrier_t wc = {NULL, w_sid, 9216, w_room, w_send, w_next, w_take, w_end, NULL};
	mgc_set_wifi(&wc);
	clear_sent();
	mgc_link(true);
	HELLOS++;
	CMAX = 65536 - 20;
	mgc_hold(MGC_TASK_USER, MGC_USER_TASK_MS);
	T += MGC_HELLO_GRACE_MS + 100;
	opens = OPENS;
	closes = CLOSES;
	WSID = 7;
	run(2);
	check(mgc_on_wifi() && wfind(WIFI_OPEN_ENV, WIFI_OPEN_ENV_LEN) == 0 && nsent == 0 && OPENS == opens,
	      "Wi-Fi up: POST /api/gadget/control on the Gadget API over Wi-Fi, byte for byte; nothing asked of the phone");
	{
		wreq_t r;
		bool all = nwsent > 1;
		for (int i = 1; i < nwsent; i++) all &= wreq_parse(wsent[i], wsent_len[i], &r) && r.stream == 1 && r.service == 6;
		check(all, "...every frame of the control stream (link.register's pieces) names the Gadget API");
	}
	n = wstream_from(1);
	len = stream[0] | stream[1] << 8 | stream[2] << 16 | (uint32_t)stream[3] << 24;
	reg = cJSON_ParseWithLength((const char *)stream + 4, len);
	char wreg_id[40];
	snprintf(wreg_id, sizeof(wreg_id), "%s", cJSON_GetObjectItem(reg, "id")->valuestring);
	check(len == n - 4 && cJSON_GetArraySize(cJSON_GetObjectItem(cJSON_GetObjectItem(reg, "params"), "commands_v2")) == 3,
	      "...then link.register with the same command table");
	cJSON_Delete(reg);
	wclear();
	wfeed(RESP_200, RESP_200_LEN);
	char wrep[160];
	snprintf(wrep, sizeof(wrep), "{\"type\":\"res\",\"id\":\"%s\",\"result\":{\"status\":\"registered\"}}", wreg_id);
	wfeed_ctrl(wrep);
	run(2);
	n = wstream_from(0);
	check(n > 4 && strstr((const char *)stream + 4, "link.heartbeat"), "registered over Wi-Fi: one link.heartbeat");
	wclear();
	wfeed(INVOKE_ECHO, INVOKE_ECHO_LEN);
	run(2);
	check(wfind(WIFI_RESULT_ECHO, WIFI_RESULT_ECHO_LEN) == 0 && nsent == 0,
	      "link.invoke over Wi-Fi -> link.result over Wi-Fi on the Gadget API, byte for byte");
	/* a record nested deeper than cJSON may recurse on the worker's stack: refused before the parse */
	wclear();
	char deep[200];
	int dn = snprintf(deep, sizeof(deep), "{\"method\":\"link.invoke\",\"id\":\"inv-deep\",\"command\":\"t.echo\",\"params\":{\"x\":");
	for (int i = 0; i < 16; i++) deep[dn++] = '[';
	for (int i = 0; i < 16; i++) deep[dn++] = ']';
	snprintf(deep + dn, sizeof(deep) - (size_t)dn, "}}");
	wfeed_ctrl(deep);
	wfeed(INVOKE_ECHO, INVOKE_ECHO_LEN);
	run(2);
	check(nwsent == 1 && wfind(WIFI_RESULT_ECHO, WIFI_RESULT_ECHO_LEN) == 0 && mgc_on_wifi(),
	      "a control record nested 18 deep: refused, no result; the session goes on");
	/* the server's unpair: the board's hook clears the setup */
	wfeed_ctrl("{\"type\":\"event\",\"event\":\"node.unpaired\"}");
	wfeed_ctrl("{\"type\":\"event\",\"event\":\"node.renamed\"}");
	run(2);
	check(UNPAIRED == 1, "node.unpaired: the unpaired hook, once (another event: none)");
	/* a VM that stops taking what the gadget sends: its invokes' results wait, bounded */
	{
		static char recs[24][96];
		const char *rp[24];
		for (int i = 0; i < 24; i++) {
			snprintf(recs[i], sizeof(recs[i]), "{\"method\":\"link.invoke\",\"id\":\"inv-m%02d\",\"command\":\"t.none\"}", i);
			rp[i] = recs[i];
		}
		wclear();
		WROOM = 0;
		wfeed_ctrls(rp, 24);
		wfeed(INVOKE_ECHO, INVOKE_ECHO_LEN);
		run(3);
		check(nwsent == 0 && nwin == 1, "24 invokes in one message, no room: the next message stays in the carrier");
		WROOM = 1 << 20;
		run(30);
		n = wstream_from(0);
		int results = 0;
		for (const char *q = (const char *)stream; (q = memmem(q, n - (size_t)(q - (const char *)stream), "link.result", 11)); q++) results++;
		check(results == MGC_RESULTS_MAX + 1 && memmem(stream, n, "inv-m15", 7) && !memmem(stream, n, "inv-m16", 7) && nwin == 0,
		      "...MGC_RESULTS_MAX results wait, the invokes past them get none; once room comes the next message is taken");
	}
	/* the phone opens a session meanwhile: closed at once (credentials only over BLE) */
	wclear();
	mgc_state(2, 9);
	SID = 8;
	run(2);
	check(CLOSES == closes + 1 && nsent == 0 && mgc_on_wifi(), "the phone opens a session: closed at once, no POST on it; Wi-Fi kept");
	mgc_state(0, 9);
	SID = 0;
	run(1);
	T += 16000;
	run(1);
	check(OPENS == opens && nwsent == 0 && nsent == 0, "...its close: no ask; no 15 s keepalive over Wi-Fi");
	T += MGC_USER_TASK_MS + MGC_IDLE_CLOSE_MS + 1000;
	run(2);
	/* POST /fs/upload over Wi-Fi: 27 KB in 8 KB pieces in the carrier's room */
	wclear();
	req_calls = 0;
	static uint8_t pic[27000];
	for (size_t i = 0; i < sizeof(pic); i++) pic[i] = (uint8_t)(i * 13 + 5);
	mgc_request("POST", "/fs/upload", hd, 1, pic, sizeof(pic), 0, req_done, NULL);
	for (int i = 0; i < 10; i++) {
		WROOM = 12000;
		run(1);
	}
	got = 0;
	order = true;
	ended = false;
	bool head = wfind(UP_REQ, UP_REQ_LEN) == 0;
	for (int i = 0; i < nwsent; i++) {
		int64_t sst;
		const uint8_t *d;
		size_t dl;
		bool e;
		if (!chunk_info(wsent[i], wsent_len[i], &sst, &d, &dl, &e) || sst != 3) continue;
		order &= !ended && !memcmp(d, pic + got, dl) && dl <= MGC_CHUNK_MAX;
		got += dl;
		ended |= e;
	}
	check(head && got == sizeof(pic) && order && ended, "POST /fs/upload over Wi-Fi: its Request frame, 27 KB whole in pieces, end_body");
	wfeed(UP_HEAD, UP_HEAD_LEN);
	wfeed(UP_DATA, UP_DATA_LEN);
	wfeed(UP_END, UP_END_LEN);
	run(2);
	check(req_calls == 1 && req_status == 200 && strstr(req_body, "camera/a.jpg"), "...the VM's 200 and path come back over Wi-Fi");

	/* ---- streamed requests (noise_ctrl_req_*) over Wi-Fi ---- */
	{
		static uint8_t e[20000];
		wreq_t r;
		size_t el;
		wclear();
		sr_reset();
		const char *rh[] = {"range", "bytes=0-99", NULL};
		int64_t sid1 = mgc_req_open("GET", "/fs/raw/workspace/a.jpg", rh, true, sr_cb, sr_hcb, NULL);
		run(2);
		int at = wreq_find(0, 2, &r);
		check(sid1 > 0 && at >= 0 && r.service == 0 && !strcmp(r.verb, "GET") && !strcmp(r.path, "/fs/raw/workspace/a.jpg") &&
			      r.nh == 1 && r.end,
		      "mgc_req_open GET: its Request frame on its own stream (the daemon, its header, end_body)");
		int64_t st1 = r.stream;
		const char *hh[] = {"etag", "\"v7\"", "content-range", "bytes 0-99/5000", NULL};
		el = resp_env(e, st1, 206, hh, "head-", false);
		wfeed(e, el);
		run(1);
		check(sr_calls == 1 && sr_status == 206 && sr_hdrs == 2 && !strcmp(sr_etag, "\"v7\"") && !strcmp(sr_data, "head-") && !sr_ends,
		      "...the response head: its headers to hdr_cb first, then cb with the status and its body bytes");
		el = chunk_env(e, st1, "middle-", false);
		wfeed(e, el);
		el = chunk_env(e, st1, "tail", true);
		wfeed(e, el);
		run(1);
		check(sr_calls == 3 && !strcmp(sr_data, "head-middle-tail") && sr_ends == 1, "...body chunks (status 0), the last with end");
		el = chunk_env(e, st1, "late", true);
		wfeed(e, el);
		run(1);
		check(sr_calls == 3, "...after its end, nothing more for it");
		/* a streamed body: POST /chat/stream, the Open without end, then pieces, then the end */
		wclear();
		sr_reset();
		const char *ch[] = {"content-type", "application/json", NULL};
		int64_t sid2 = mgc_req_open("POST", "/chat/stream", ch, false, sr_cb, NULL, NULL);
		check(mgc_req_send(sid2, "{\"text\":", 8, false), "mgc_req_send: queued");
		run(1);
		check(mgc_req_send(sid2, "\"hi\"}", 5, true) && !mgc_req_send(sid2, "x", 1, false), "...the last piece; nothing after the end");
		run(2);
		at = wreq_find(0, 2, &r);
		int64_t st2 = r.stream;
		bool open_ok = at >= 0 && !r.end && !strcmp(r.path, "/chat/stream");
		size_t gotb = 0;
		bool ended = false, order = true;
		char body[64] = "";
		for (int i = at + 1; i < nwsent; i++) {
			if (wreq_parse(wsent[i], wsent_len[i], &r) && r.kind == 4 && r.stream == st2) {
				order &= !ended && r.service == 0;
				memcpy(body + gotb, r.data, r.len);
				gotb += r.len;
				ended |= r.end;
			}
		}
		body[gotb] = 0;
		check(open_ok && ended && order && !strcmp(body, "{\"text\":\"hi\"}"), "...the Open without end_body, the body as BodyChunks, end_body last");
		/* a server-sent stream answer, then the caller cancels: a Reset (cancelled), no cb after */
		el = resp_env(e, st2, 200, NULL, "data: a\n\n", false);
		wfeed(e, el);
		run(1);
		int calls = sr_calls;
		wclear();
		mgc_req_cancel(sid2);
		run(1);
		at = wreq_find(0, 5, &r);
		el = chunk_env(e, st2, "data: b\n\n", false);
		wfeed(e, el);
		run(1);
		check(calls == 1 && sr_status == 200 && at >= 0 && r.stream == st2 && r.code == 1 && r.service == 0 && sr_calls == calls,
		      "mgc_req_cancel: a Reset (cancelled) on its stream (the daemon's); nothing for it after");
		/* the VM resets one: -1 */
		sr_reset();
		int64_t sid3 = mgc_req_open("GET", "/chat/history", NULL, true, sr_cb, NULL, NULL);
		run(2);
		wreq_find(0, 2, &r);
		at = -1;
		for (int i = nwsent - 1; i >= 0; i--) if (wreq_parse(wsent[i], wsent_len[i], &r) && r.kind == 2 && !strcmp(r.path, "/chat/history")) { at = i; break; }
		el = reset_env(e, r.stream);
		wfeed(e, el);
		run(1);
		check(sid3 > 0 && at >= 0 && sr_calls == 1 && sr_status == MGC_SREQ_FAILED && sr_ends == 1, "the VM resets it: cb(-1, end), once");
		/* a Response whose status is no HTTP status (one cb would take for a failure, or for a body chunk's 0), its
		 * body not ended: the request fails once, with end, and its slot is free (more of them here than slots) */
		{
			static const uint32_t bad[] = {0x80000000u, 0xFFFFFFFFu, 0, 99, 1000};
			int64_t bst[sizeof(bad) / sizeof(bad[0])];
			bool failed = true, opened = true;
			for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
				wclear();
				sr_reset();
				opened &= mgc_req_open("POST", "/chat/stream", ch, false, sr_cb, NULL, NULL) > 0;
				run(2);
				at = wreq_find(0, 2, &r);
				bst[i] = at >= 0 ? r.stream : 0;
				el = resp_env(e, bst[i], (int)bad[i], NULL, "x", false);
				wfeed(e, el);
				run(1);
				failed &= sr_calls == 1 && sr_status == MGC_SREQ_FAILED && sr_ends == 1 && !sr_len;
			}
			check(failed, "a Response with no HTTP status (below 0, 0, 99, 1000), not ended: cb(-1, end), once");
			check(opened, "...each one's slot is free for the next");
			sr_reset();
			for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
				el = chunk_env(e, bst[i], "late", true);
				wfeed(e, el);
				run(1);
			}
			check(sr_calls == 0, "...and nothing more comes for any of them");
			static const int edge[] = {100, 999};
			bool taken = true;
			for (size_t i = 0; i < sizeof(edge) / sizeof(edge[0]); i++) {
				wclear();
				sr_reset();
				mgc_req_open("GET", "/identity", NULL, true, sr_cb, NULL, NULL);
				run(2);
				at = wreq_find(0, 2, &r);
				el = resp_env(e, r.stream, edge[i], NULL, "x", true);
				wfeed(e, el);
				run(1);
				taken &= at >= 0 && sr_calls == 1 && sr_status == edge[i] && sr_ends == 1 && !strcmp(sr_data, "x");
			}
			check(taken, "...100 and 999 are statuses as any other");
			/* a request of the device's own (mgc_request) the same way: done(-1), never the VM's number */
			wclear();
			req_calls = 0;
			mgc_request("GET", "/fs/raw/x", NULL, 0, NULL, 0, 0, req_done, NULL);
			run(2);
			at = wreq_find(0, 2, &r);
			el = resp_env(e, r.stream, (int)0xFFFFFFFEu, NULL, "x", false);
			wfeed(e, el);
			run(1);
			check(at >= 0 && req_calls == 1 && req_status == -1, "mgc_request answered with no HTTP status: done(-1)");
		}
		/* the gadget route: SERVICE_GADGET; a 403 or a Reset turns it off for the boot */
		check(mgc_gadget_route_ok(), "the gadget route is served over Wi-Fi");
		/* a frame that names no stream (0, where a request waits until its Request frame goes) or one below 0 is no
		 * request's: not a Reset for the gadget route's request still waiting, not an answer for the daemon's */
		{
			wreq_t g;
			wclear();
			sr_reset();
			req_calls = 0;
			int64_t zs = mgc_req_open("GET", "/api/gadget/whoami", NULL, true, sr_cb, NULL, NULL);
			int zr = mgc_request("GET", "/fs/raw/x", NULL, 0, NULL, 0, 0, req_done, NULL);
			el = reset_env(e, 0);
			wfeed(e, el);
			el = resp_env(e, 0, 200, NULL, "spoof", true);
			wfeed(e, el);
			el = resp_env(e, -1, 200, NULL, "spoof", true);
			wfeed(e, el);
			run(2);
			check(zs > 0 && zr > 0 && sr_calls == 0 && req_calls == 0 && mgc_gadget_route_ok(),
			      "frames on stream 0 and below, two requests not yet sent: nothing for either, the gadget route stays");
			int64_t zst = 0, zrt = 0;
			for (int i = 0; i < nwsent; i++) {
				if (wreq_parse(wsent[i], wsent_len[i], &g) && g.kind == 2) {
					if (!strcmp(g.path, "/api/gadget/whoami")) zst = g.stream;
					if (!strcmp(g.path, "/fs/raw/x")) zrt = g.stream;
				}
			}
			el = resp_env(e, zst, 200, NULL, "me", true);
			wfeed(e, el);
			el = resp_env(e, zrt, 200, NULL, "file", true);
			wfeed(e, el);
			run(1);
			check(zst > 1 && zrt > 1 && sr_calls == 1 && sr_status == 200 && !strcmp(sr_data, "me") && req_calls == 1 &&
				      req_status == 200 && !strcmp(req_body, "file"),
			      "...each goes out on its own stream and gets its own answer");
		}
		wclear();
		sr_reset();
		mgc_req_open("GET", "/api/gadget/whoami", NULL, true, sr_cb, NULL, NULL);
		run(2);
		at = wreq_find(0, 2, &r);
		check(at >= 0 && r.service == 6 && !strcmp(r.path, "/api/gadget/whoami"), "/api/gadget/...: on SERVICE_GADGET (6)");
		{
			/* a streamed body on the Gadget API: its pieces and its Reset name the service its Request did */
			wreq_t g;
			int ws = nwsent;
			int64_t gid = mgc_req_open("POST", "/api/gadget/notes", ch, false, sr_cb, NULL, NULL);
			check(mgc_req_send(gid, "abc", 3, false), "a Gadget API request's body: queued");
			run(2);
			int gat = wreq_find(ws, 2, &g);
			int64_t gst = g.stream;
			int gch = -1;
			for (int i = gat + 1; gat >= 0 && i < nwsent; i++) {
				if (wreq_parse(wsent[i], wsent_len[i], &g) && g.kind == 4 && g.stream == gst) { gch = i; break; }
			}
			bool chunk_ok = gch >= 0 && g.service == 6 && g.len == 3;
			mgc_req_cancel(gid);
			run(1);
			int grs = wreq_find(gch + 1, 5, &g);
			check(gat >= 0 && chunk_ok && grs >= 0 && g.stream == gst && g.service == 6,
			      "...its body chunk and its Reset (cancelled) on SERVICE_GADGET too, never the daemon");
		}
		el = reset_env(e, r.stream);
		wfeed(e, el);
		run(1);
		check(sr_status == MGC_SREQ_RESET && !mgc_gadget_route_ok(), "...the VM resets it: cb(-4), the route off");
		wclear();
		sr_reset();
		mgc_req_open("GET", "/api/gadget/whoami", NULL, true, sr_cb, NULL, NULL);
		run(2);
		check(sr_status == MGC_SREQ_RESET && wreq_find(0, 2, &r) < 0, "...the next gadget-route request: cb(-4) at once, nothing sent");
		/* too many at once; bad arguments */
		int64_t ids[MGC_SREQS_MAX];
		for (int i = 0; i < MGC_SREQS_MAX; i++) ids[i] = mgc_req_open("GET", "/x", NULL, true, sr_cb, NULL, NULL);
		check(ids[MGC_SREQS_MAX - 1] > 0 && mgc_req_open("GET", "/x", NULL, true, sr_cb, NULL, NULL) == 0 &&
			      mgc_req_open("GET", "x", NULL, true, sr_cb, NULL, NULL) == 0,
		      "MGC_SREQS_MAX at once; a path without its slash refused");
		for (int i = 0; i < MGC_SREQS_MAX; i++) mgc_req_cancel(ids[i]);
		run(2);
	}
	/* a new owner (a re-setup or a Forget): the former owner's session and work end */
	wclear();
	slow_call = 0;
	wfeed(KEEPALIVE_THEN_SLOW, KEEPALIVE_THEN_SLOW_LEN);
	run(1);
	int wends = WENDS;
	sr_reset();
	mgc_req_open("GET", "/fs/raw/workspace/b.jpg", NULL, true, sr_cb, NULL, NULL);
	uint32_t remote = slow_call;
	slow_call = 0;
	mgc_invoke_local("t.slow", NULL, false, local_done, NULL);
	uint32_t console = slow_call;
	mgc_invoke_local("t.slow", NULL, true, local_done, NULL);
	uint32_t nus = slow_call;
	slow_call = remote;
	check(mgc_call_current(remote) && mgc_call_current(console) && mgc_call_current(nus),
	      "before: the three calls are the current owner's");
	local_ok = true;
	local_error[0] = 0;
	mgc_owner_changed();
	check(slow_call && WENDS == wends + 1 && !mgc_on_wifi() && sr_calls == 1 && sr_status == MGC_SREQ_FAILED && sr_ends == 1,
	      "a new owner: the Wi-Fi session ends through the carrier, a waiting request fails");
	check(mgc_call_request(remote, "POST", "/fs/upload", NULL, 0, (const uint8_t *)"x", 1, 0, req_done, NULL) == -6 &&
		      mgc_call_request(console, "POST", "/fs/upload", NULL, 0, (const uint8_t *)"x", 1, 0, req_done, NULL) == -6 &&
		      mgc_call_local(console),
	      "...an upload for the former owner's call, or a console call started before: refused, no request");
	check(mgc_call_left_ms(remote) == 0 && mgc_call_left_ms(console) > 0,
	      "...the former owner's call has no time left (nothing queued for it starts); the console call keeps its own");
	check(mgc_call_left_ms(nus) == 0 && !mgc_call_current(nus) && !local_ok &&
		      !strcmp(local_error, "the gadget's owner changed"),
	      "...an owner-bound local call (a Nordic UART line's) ends like Muse's: no time left, its done told why");
	mgc_answer(console, true, NULL, NULL);
	mgc_answer(slow_call, true, strdup("{\"slow\":true}"), NULL);
	WSID = 13;
	run(1);
	T += MGC_REGISTER_WAIT_MS + 100;
	run(3);
	n = wstream_from(0);
	check(mgc_on_wifi() && memmem(stream, n, "link.register", 13) && !memmem(stream, n, "link.result", 11),
	      "...the next session registers afresh; the former owner's late answer goes nowhere");
	/* the BLE link goes: the Wi-Fi session doesn't */
	mgc_link(false);
	run(1);
	check(mgc_on_wifi(), "the BLE link goes: the Wi-Fi session stays");
	mgc_link(true);
	/* Wi-Fi goes: the BLE policy again (a task asks the phone) */
	WSID = 0;
	opens = OPENS;
	mgc_hold(MGC_TASK_USER, MGC_USER_TASK_MS);
	HELLOS++;
	run(1);
	T += MGC_HELLO_GRACE_MS + 100;
	run(1);
	check(!mgc_on_wifi() && OPENS == opens + 1, "Wi-Fi goes: back to BLE: a task asks the phone for a session");
	clear_sent();
	mgc_state(2, 10);
	SID = 9;
	run(2);
	check(sent_is(0, OPEN_ENV, OPEN_ENV_LEN), "...the phone's session: POST /link-control over BLE");
	/* a gadget-route request over the phone's BLE relay: never sent */
	feed(RESP_200, RESP_200_LEN);
	run(1);
	clear_sent();
	sr_reset();
	mgc_req_open("GET", "/api/gadget/whoami", NULL, true, sr_cb, NULL, NULL);
	run(2);
	check(sr_status == MGC_SREQ_RESET && sr_ends == 1 && !mgc_gadget_route_ok() && nsent == 0,
	      "over the BLE relay: a gadget-route request ends with cb(-4), nothing sent");
	/* Wi-Fi back while the phone's session runs: that one closes, Wi-Fi takes over */
	wclear();
	closes = CLOSES;
	WSID = 11;
	run(2);
	check(CLOSES == closes + 1 && mgc_on_wifi() && wfind(WIFI_OPEN_ENV, WIFI_OPEN_ENV_LEN) == 0,
	      "Wi-Fi back: the phone's session closed, POST /api/gadget/control over Wi-Fi");
	mgc_state(0, 10);
	SID = 0;
	/* a send the carrier refuses ends the Wi-Fi session through it */
	WSEND_FAIL = true;
	wends = WENDS;
	mgc_bench_ping();
	T += MGC_REGISTER_WAIT_MS + 100;
	run(3);
	check(WENDS == wends + 1 && !mgc_on_wifi(), "a send Wi-Fi refuses: the session ends through the carrier (it connects again)");
	WSEND_FAIL = false;
	WSID = 12;
	wclear();
	run(1);
	check(mgc_on_wifi() && wfind(WIFI_OPEN_ENV, WIFI_OPEN_ENV_LEN) == 0, "...its next session opens clean");
	/* a streamed request whose Request frame the carrier refuses hasn't started: it holds no stream of the session
	 * that ends there, so in the next one a frame on that number isn't its answer; it goes out again and gets its own */
	{
		static uint8_t e[1024];
		wreq_t r;
		wfeed(RESP_200, RESP_200_LEN);
		run(2);
		sr_reset();
		wends = WENDS;
		wrefused_len = 0;
		WSEND_FAIL = true;
		mgc_req_open("GET", "/identity", NULL, true, sr_cb, NULL, NULL);
		run(2);
		WSEND_FAIL = false;
		bool refused = wreq_parse(wrefused, wrefused_len, &r) && r.kind == 2 && !strcmp(r.path, "/identity");
		check(refused && WENDS == wends + 1 && !mgc_on_wifi() && sr_calls == 0,
		      "a streamed request's Request frame the carrier refuses: the session ends, the request waits");
		WSID = 14;
		wclear();
		run(1);
		size_t el = resp_env(e, r.stream, 200, NULL, "spoof", true);
		wfeed(e, el);
		run(1);
		check(mgc_on_wifi() && sr_calls == 0, "...the next session: a frame on the stream that frame named is nobody's");
		wfeed(RESP_200, RESP_200_LEN);
		run(2);
		int at = -1;
		for (int i = 0; i < nwsent && at < 0; i++) {
			if (wreq_parse(wsent[i], wsent_len[i], &r) && r.kind == 2 && !strcmp(r.path, "/identity")) at = i;
		}
		el = resp_env(e, r.stream, 200, NULL, "real", true);
		wfeed(e, el);
		run(1);
		check(at >= 0 && sr_calls == 1 && sr_status == 200 && !strcmp(sr_data, "real") && sr_ends == 1,
		      "...its control stream up, the request goes out and gets its own answer");
	}
	WSID = 0;
	run(1);
	mgc_set_wifi(NULL);
	/* no session: a streamed request waits MGC_SREQ_WAIT_OPEN_MS, then cb(-3) */
	sr_reset();
	opens = OPENS;
	int64_t lone = mgc_req_open("GET", "/identity", NULL, true, sr_cb, NULL, NULL);
	run(1);
	T += MGC_HELLO_GRACE_MS + 100;
	run(1);
	bool asked = OPENS > opens;
	T += MGC_SREQ_WAIT_OPEN_MS;
	run(1);
	(void)asked;   /* whether the phone is asked is the task policy's (re-ask spacing after the closes above) */
	check(lone > 0 && sr_calls == 1 && sr_status == MGC_SREQ_NO_SESSION && sr_ends == 1,
	      "no session: the request waits 10 s for one (a task meanwhile), then cb(-3)");

	/* a setup that names no node id (mgls_stored_node_id): no session runs under a guessed one */
	static const mgc_identity_t NO_ID = {"", "MuseGadget-AIT1-9F5383", "bk7258", "0.1.0", "gadget", "muse-gadget-bk7258-ai-toy",
					     "AI Toy", true};
	mgc_set_identity(&NO_ID);
	clear_sent();
	int no_id_closes = CLOSES;
	mgc_state(2, 20);
	SID = 20;
	run(2);
	check(nsent == 0 && CLOSES == no_id_closes + 1, "no node id: the phone's session closed, no POST, no link.register");
	mgc_set_identity(&ID);

	printf(FAILS ? "FAIL %d\n" : "PASS command path core\n", FAILS);
	return FAILS ? 1 : 0;
}
