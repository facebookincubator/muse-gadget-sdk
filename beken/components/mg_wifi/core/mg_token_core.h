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
 * The device token refresh (docs/wifi.md), as the ESP32 Home Link's vm_api.c does it: POST
 * {api_url_v2}/device_token/refresh with the refresh token ("Bearer hatch_refresh:<token>", the access-token leg
 * skipped: it was just refused, and that leg can mint a pair that is dead on arrival), body {"device_id":
 * <node id>, "sdk_token": ...}; the answer is the new pair and expires_in. And which of fetch_vms' VMs the gadget
 * connects to. Plain C over cJSON, host-tested.
 */
#ifndef MG_TOKEN_CORE_H
#define MG_TOKEN_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGT_REFRESH_PATH "/device_token/refresh"
#define MGT_ACCESS_MAX 1024    /* MGLS_ACCESS_TOKEN_MAX */
#define MGT_REFRESH_MAX 2048   /* MGLS_REFRESH_TOKEN_MAX */

/* The bearer value (without "Bearer "): "hatch_refresh:" and the part of the refresh token after its last ':'.
 * 0, or < 0 (empty, or it doesn't fit). */
int mgt_refresh_bearer(const char *refresh, char *out, size_t cap);

/* The shared rule (protocols/test-vectors/vm-select-v1.json, as the ESP32's vm_connect.h and Linux's
 * muse_api.vm_session_id): a fetch_vms entry's VM id is its vm_id, else the first host label of its URL (vm_ws_url,
 * else vm_url: wss://<id>.<domain>/, letters, digits and dashes only); a VM's name is never an id. Into out (cap
 * bytes): its length, or 0 when there's none to take, or one longer than MGW_VM_SESSION_ID_MAX (127 bytes, as the
 * ESP32's vm_id[128]: refused, never cut), or with no vm (NULL): no session can name it. */
struct cJSON;
size_t mgt_vm_session_id(const struct cJSON *vm, char *out, size_t cap);

/* fetch_vms' vm_list: the VM the gadget connects to, as the ESP32's vm_select_unbound(): the one whose VM id
 * (mgt_vm_session_id) is preferred (the VM the phone was on at setup; NULL or "": none) while the list has it, else
 * the one marked "default": true, else the first; only entries with a vm_auth_token and a URL count (as vm_api.c's
 * parse). NULL when none counts. *count: how many count. */
const struct cJSON *mgt_vm_pick(const struct cJSON *vm_list, const char *preferred, int *count);

/* The request body, printed (cJSON_free it); sdk_token may be NULL. NULL on failure. */
char *mgt_refresh_body(const char *device_id, const char *sdk_token);

typedef struct {
	char access[MGT_ACCESS_MAX + 1];
	char refresh[MGT_REFRESH_MAX + 1];
	int64_t expires_in_s;   /* 0: absent or not a whole number of seconds up to ten years */
	int64_t date_s;         /* the answer's Date header (the caller's post sets it), 0 none */
} mgt_pair_t;

/* The 200 answer's pair: 0, -1 not a JSON object or a token missing/empty, -2 a token too long, -3 a token byte the
 * device session can't hand back (outside printable ASCII, a quote or a backslash). The parsed copies are wiped; the
 * caller wipes out. */
int mgt_parse_pair(const char *body, size_t len, mgt_pair_t *out);

void mgt_wipe(void *p, size_t n);

/* ---- when to refresh, and a revocation (the ESP32's vm_api.c and app.c policy) ---- */

#define MGT_GAP_MS 60000            /* at most one refresh a minute */
#define MGT_REFUSED_GAP_MS 600000   /* 10 min after a refused refresh or a new pair that was refused too */

typedef struct {
	void *ctx;
	/* The stored pair, NUL-terminated: 0, or < 0 (none: not set up). */
	int (*read)(void *ctx, char *access, size_t acap, char *refresh, size_t rcap);
	/* Stores the new pair in place of the one whose refresh token is replaces, in one step under the store's lock:
	 * 0 stored, 1 the store holds another pair now (the Muse app's: nothing stored), < 0 failed. */
	int (*store)(void *ctx, const mgt_pair_t *pair, const char *replaces);
	/* The refresh endpoint refused this refresh token for good (HTTP 401): unpair, only while the store still holds
	 * it, compared and erased in one step under the store's lock: 0 unpaired, 1 the store holds another pair now
	 * (nothing erased), 2 not now (a Link setup session is open: nothing erased, and the next refused refresh asks
	 * again), < 0 failed (nothing erased). May be NULL: nothing is erased. */
	int (*revoke)(void *ctx, const char *refresh);
	/* POSTs the refresh with this bearer value and body: the HTTP status (a 200 fills pair), or < 0 (no
	 * answer). */
	int (*post)(void *ctx, const char *bearer, const char *body, mgt_pair_t *pair);
	uint32_t (*now_ms)(void *ctx);
	void (*log)(void *ctx, int level, const char *line);   /* 0 info, 1 warning */
	void *(*alloc)(size_t n);
	void (*release)(void *p);
} mgt_ops_t;

typedef struct {
	uint32_t next_ok_ms;   /* no refresh before this (valid when gated) */
	int gated;
	uint32_t refreshes, refused, failed;
	int last;              /* the last mgt_refresh() result, -1 none */
	uint32_t last_ms;
} mgt_state_t;

enum mgt_result {
	MGT_REFRESHED = 0,     /* a new pair is stored: use it */
	MGT_PAIR_CHANGED,      /* the stored pair isn't the refused one any more (the Muse app's refresh): use it */
	MGT_REFUSED,           /* the refresh token was refused (403, or a 401 not known to be final): kept */
	MGT_FAILED,            /* no answer, a bad one (5xx, a timeout), or a pair the device session can't hand back */
	MGT_TOO_SOON,          /* inside the gap after the last try */
	MGT_NO_PAIR,           /* not set up */
	MGT_REVOKED,           /* a 401 to the refresh token a refusal asked for: final, the gadget is unpaired */
	MGT_HELD,              /* not asked, or such a 401 kept, while a Link setup session is open (revoke's 2) */
};
const char *mgt_result_name(int r);

/* The stored access token refused_access was just refused (401/403): refresh the pair, unless the store
 * already holds a different one or the last try was too recent. A 401 from the refresh endpoint is final when
 * device_id is the one the pair was issued for (id_known: the node id saved with the setup, as the ESP32 sends its
 * stored one): the refused pair is revoked (ops->revoke). Without it the request may not be the one the pair takes,
 * so a 401 keeps the pair as a 403, a 5xx, a timeout or no answer do. refused_access NULL: a refresh nothing asked
 * for (the console's): the stored pair, and a 401 keeps it too, as the ESP32's proactive refresh does. sdk_token may
 * be NULL. A refreshed pair whose device session credentials document (node_id, both tokens, access_expires_at)
 * would pass MG_SESSION_MAX_CREDENTIALS isn't stored. */
int mgt_refresh(const mgt_ops_t *ops, mgt_state_t *st, const char *refused_access, const char *device_id, bool id_known,
		const char *sdk_token);
/* The pair a refresh gave was refused too: no refresh for MGT_REFUSED_GAP_MS (vm_api's "dead on arrival"). */
void mgt_new_pair_refused(const mgt_ops_t *ops, mgt_state_t *st);

#ifdef __cplusplus
}
#endif

#endif
