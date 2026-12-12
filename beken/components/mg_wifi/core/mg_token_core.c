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

/* The device token refresh pieces (mg_token_core.h). */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"

#include "mg_token_core.h"
#include "mg_wifi_core.h"
#include "mgcommands.h"

void mgt_wipe(void *p, size_t n)
{
	volatile unsigned char *v = p;
	while (n--) {
		*v++ = 0;
	}
}

static const cJSON *vm_url(const cJSON *e)
{
	const cJSON *u = cJSON_GetObjectItem(e, "vm_ws_url");
	return cJSON_IsString(u) ? u : cJSON_GetObjectItem(e, "vm_url");
}

size_t mgt_vm_session_id(const cJSON *vm, char *out, size_t cap)
{
	if (!out || !cap) {
		return 0;
	}
	out[0] = 0;
	if (!vm) {
		return 0;   /* no VM picked */
	}
	const cJSON *id = cJSON_GetObjectItem(vm, "vm_id");
	const char *p = NULL;
	size_t n = 0;
	if (cJSON_IsString(id) && id->valuestring[0]) {
		p = id->valuestring;
		n = strlen(p);
	} else {
		const cJSON *u = vm_url(vm);
		const char *s = cJSON_IsString(u) ? strstr(u->valuestring, "://") : NULL;
		const char *dot = s ? strchr(s + 3, '.') : NULL;
		if (!dot) {
			return 0;
		}
		p = s + 3;
		n = (size_t)(dot - p);
		if (strspn(p, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") < n) {
			return 0;
		}
	}
	if (!n || n > MGW_VM_SESSION_ID_MAX || n >= cap) {
		return 0;   /* none, or one that can't be sent whole: refused, never cut */
	}
	memcpy(out, p, n);
	out[n] = 0;
	return n;
}

const cJSON *mgt_vm_pick(const cJSON *vm_list, const char *preferred, int *count)
{
	const cJSON *first = NULL, *dflt = NULL, *setup = NULL, *e;
	int n = 0;
	cJSON_ArrayForEach(e, vm_list) {
		const cJSON *u = vm_url(e);
		if (!cJSON_IsString(cJSON_GetObjectItem(e, "vm_auth_token")) || !cJSON_IsString(u)) {
			continue;   /* as vm_api.c's parse: an entry counts with its URL and its token */
		}
		n++;
		first = first ? first : e;
		if (!dflt && cJSON_IsTrue(cJSON_GetObjectItem(e, "default"))) {
			dflt = e;
		}
		char sid[MGW_VM_SESSION_ID_MAX + 1];
		if (!setup && preferred && preferred[0] && mgt_vm_session_id(e, sid, sizeof(sid)) && !strcmp(sid, preferred)) {
			setup = e;
		}
	}
	if (count) {
		*count = n;
	}
	return setup ? setup : dflt ? dflt : first;
}

int mgt_refresh_bearer(const char *refresh, char *out, size_t cap)
{
	if (!refresh || !*refresh || !out || !cap) {
		return -1;
	}
	const char *raw = strrchr(refresh, ':');
	raw = raw ? raw + 1 : refresh;
	if (!*raw) {
		return -1;
	}
	int n = snprintf(out, cap, "hatch_refresh:%s", raw);
	if (n < 0 || (size_t)n >= cap) {
		mgt_wipe(out, cap);
		return -2;
	}
	return 0;
}

char *mgt_refresh_body(const char *device_id, const char *sdk_token)
{
	if (!device_id || !*device_id) {
		return NULL;
	}
	cJSON *root = cJSON_CreateObject();
	if (!root || !cJSON_AddStringToObject(root, "device_id", device_id) ||
	    (sdk_token && *sdk_token && !cJSON_AddStringToObject(root, "sdk_token", sdk_token))) {
		cJSON_Delete(root);
		return NULL;
	}
	char *body = cJSON_PrintUnformatted(root);
	cJSON *t = cJSON_GetObjectItem(root, "sdk_token");
	if (cJSON_IsString(t)) {
		mgt_wipe(t->valuestring, strlen(t->valuestring));
	}
	cJSON_Delete(root);
	return body;
}

/* Printable ASCII without a quote or backslash: the only token bytes the device session hands back. */
static bool token_chars(const char *t)
{
	for (; *t; t++) {
		unsigned char c = (unsigned char)*t;
		if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') {
			return false;
		}
	}
	return true;
}

/* {"node_id":"","access_token":"","refresh_token":"","access_expires_at":N} around node_id and the pair, with the
 * longest access_expires_at (20 digits): the document the device session hands the pair back in. */
#define CREDS_DOC_FIXED \
	(sizeof("{\"node_id\":\"\",\"access_token\":\"\",\"refresh_token\":\"\",\"access_expires_at\":}") - 1u + 20u)

static bool pair_fits(const mgt_pair_t *p, const char *node_id)
{
	return CREDS_DOC_FIXED + strlen(node_id) + strlen(p->access) + strlen(p->refresh) <= MG_SESSION_MAX_CREDENTIALS;
}

static void wipe_item(cJSON *it)
{
	if (cJSON_IsString(it) && it->valuestring) {
		mgt_wipe(it->valuestring, strlen(it->valuestring));
	}
}

int mgt_parse_pair(const char *body, size_t len, mgt_pair_t *out)
{
	memset(out, 0, sizeof(*out));
	cJSON *root = cJSON_ParseWithLength(body, len);
	if (!cJSON_IsObject(root)) {
		cJSON_Delete(root);
		return -1;
	}
	cJSON *a = cJSON_GetObjectItem(root, "access_token");
	cJSON *r = cJSON_GetObjectItem(root, "refresh_token");
	cJSON *e = cJSON_GetObjectItem(root, "expires_in");
	int rc = 0;
	if (!cJSON_IsString(a) || !a->valuestring || !*a->valuestring || !cJSON_IsString(r) || !r->valuestring ||
	    !*r->valuestring) {
		rc = -1;
	} else if (strlen(a->valuestring) > MGT_ACCESS_MAX || strlen(r->valuestring) > MGT_REFRESH_MAX) {
		rc = -2;
	} else if (!token_chars(a->valuestring) || !token_chars(r->valuestring)) {
		rc = -3;
	} else {
		memcpy(out->access, a->valuestring, strlen(a->valuestring) + 1);
		memcpy(out->refresh, r->valuestring, strlen(r->valuestring) + 1);
		/* vm_api.c parse_token_pair: a whole number of seconds, up to ten years; else none */
		if (cJSON_IsNumber(e) && e->valuedouble >= 1 && e->valuedouble <= 10.0 * 366 * 86400 &&
		    e->valuedouble == (double)(int64_t)e->valuedouble) {
			out->expires_in_s = (int64_t)e->valuedouble;
		}
	}
	wipe_item(a);
	wipe_item(r);
	cJSON_Delete(root);
	return rc;
}

const char *mgt_result_name(int r)
{
	static const char *const n[] = {"refreshed", "a newer pair was stored", "the refresh token was refused",
					"failed", "too soon after the last try", "not set up",
					"the refresh token was revoked: unpaired",
					"held while a Link setup session is open"};
	return (unsigned)r < sizeof(n) / sizeof(n[0]) ? n[r] : "?";
}

static void gate(const mgt_ops_t *ops, mgt_state_t *st, uint32_t ms)
{
	st->gated = 1;
	st->next_ok_ms = ops->now_ms(ops->ctx) + ms;
}

static int done(const mgt_ops_t *ops, mgt_state_t *st, int r)
{
	char line[96];
	st->last = r;
	st->last_ms = ops->now_ms(ops->ctx);
	snprintf(line, sizeof(line), "device token refresh: %s", mgt_result_name(r));
	if (ops->log) {
		ops->log(ops->ctx, r == MGT_REFRESHED || r == MGT_PAIR_CHANGED ? 0 : 1, line);
	}
	return r;
}

int mgt_refresh(const mgt_ops_t *ops, mgt_state_t *st, const char *refused_access, const char *device_id, bool id_known,
		const char *sdk_token)
{
	uint32_t now = ops->now_ms(ops->ctx);
	int r;
	if (st->gated && (int32_t)(now - st->next_ok_ms) < 0) {
		return MGT_TOO_SOON;   /* not logged: the caller says it once */
	}
	char *access = ops->alloc(MGT_ACCESS_MAX + 1);
	char *refresh = ops->alloc(MGT_REFRESH_MAX + 1);
	char *bearer = ops->alloc(MGT_REFRESH_MAX + 32);
	mgt_pair_t *pair = ops->alloc(sizeof(*pair));
	char *body = NULL;
	if (!access || !refresh || !bearer || !pair) {
		r = MGT_FAILED;
		goto out;
	}
	if (ops->read(ops->ctx, access, MGT_ACCESS_MAX + 1, refresh, MGT_REFRESH_MAX + 1) != 0) {
		r = MGT_NO_PAIR;
		goto out;
	}
	if (refused_access && strcmp(access, refused_access) != 0) {
		r = MGT_PAIR_CHANGED;
		goto out;
	}
	body = mgt_refresh_body(device_id, sdk_token);
	if (!body || mgt_refresh_bearer(refresh, bearer, MGT_REFRESH_MAX + 32) != 0) {
		r = MGT_FAILED;
		goto out;
	}
	gate(ops, st, MGT_GAP_MS);
	int status = ops->post(ops->ctx, bearer, body, pair);
	if (status == 200 && !pair_fits(pair, device_id)) {
		if (ops->log) {
			ops->log(ops->ctx, 1, "the refreshed pair is too long for the device session's credentials: not stored");
		}
		st->failed++;
		r = MGT_FAILED;
	} else if (status == 200) {
		int sr = ops->store(ops->ctx, pair, refresh);
		if (sr == 0) {
			st->refreshes++;
			r = MGT_REFRESHED;
		} else if (sr == 1) {
			r = MGT_PAIR_CHANGED;
		} else {
			st->failed++;
			r = MGT_FAILED;
		}
	} else if (status == 401 && refused_access && id_known) {
		/* final (vm_api.c revoked_if_401): only the pair the refusal was for unpairs, compared under the store's lock
		 * (app.c); a pair the app stored meanwhile stays */
		int vr = ops->revoke ? ops->revoke(ops->ctx, refresh) : -1;
		st->refused++;
		if (vr == 0) {
			r = MGT_REVOKED;
		} else if (vr == 1) {
			r = MGT_PAIR_CHANGED;
		} else if (vr == 2) {
			r = MGT_HELD;   /* settled after the session: no 10 min wait, only the gap since this request */
		} else {
			gate(ops, st, MGT_REFUSED_GAP_MS);
			r = MGT_REFUSED;
		}
	} else if (status == 401 || status == 403) {
		/* a 403 isn't proof the pair is dead, nor a 401 to a request whose device_id may not be the pair's: kept,
		 * with a backoff; a pair the app stored meanwhile is used */
		if (status == 401 && refused_access && ops->log) {
			ops->log(ops->ctx, 1, "refresh: HTTP 401 with a node id this setup didn't save: the pairing is kept");
		}
		if (ops->read(ops->ctx, access, MGT_ACCESS_MAX + 1, refresh, MGT_REFRESH_MAX + 1) == 0 && refused_access &&
		    strcmp(access, refused_access) != 0) {
			r = MGT_PAIR_CHANGED;
		} else {
			st->refused++;
			gate(ops, st, MGT_REFUSED_GAP_MS);
			r = MGT_REFUSED;
		}
	} else {
		st->failed++;
		r = MGT_FAILED;
	}
out:
	if (access) {
		mgt_wipe(access, MGT_ACCESS_MAX + 1);
		ops->release(access);
	}
	if (refresh) {
		mgt_wipe(refresh, MGT_REFRESH_MAX + 1);
		ops->release(refresh);
	}
	if (bearer) {
		mgt_wipe(bearer, MGT_REFRESH_MAX + 32);
		ops->release(bearer);
	}
	if (pair) {
		mgt_wipe(pair, sizeof(*pair));
		ops->release(pair);
	}
	if (body) {
		mgt_wipe(body, strlen(body));
		cJSON_free(body);
	}
	return done(ops, st, r);
}

void mgt_new_pair_refused(const mgt_ops_t *ops, mgt_state_t *st)
{
	gate(ops, st, MGT_REFUSED_GAP_MS);
	if (ops->log) {
		ops->log(ops->ctx, 1, "the refreshed token was refused too: the pairing is kept; no refresh for 10 min");
	}
}
