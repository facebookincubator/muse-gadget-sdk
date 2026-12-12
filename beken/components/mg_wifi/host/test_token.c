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

/* Host check for core/mg_token_core.c: the VM fetch_vms picks and the id its session names (the shared cases of
 * protocols/test-vectors/vm-select-v1.json, its path the first argument, and the board's own), the refresh request
 * pieces, the answer, and when a refresh happens. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#include "mg_token_core.h"
#include "mg_wifi_core.h"

static int fails;
#define CHECK(c)                                                              \
	do {                                                                  \
		if (!(c)) {                                                   \
			printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);   \
			fails++;                                              \
		}                                                             \
	} while (0)

/* the fake: a store, a clock, an API */
static char s_access[2000], s_refresh[3000];
static int s_set_up = 1, s_store_fails, s_posts, s_status, s_revokes, s_held;   /* s_held: a setup session is open */
static uint32_t s_now = 1000;
static char s_bearer[3100], s_body[512], s_logs[4096];
static const char *s_new_access, *s_new_refresh, *s_swap_to;   /* s_swap_to: the app stores this during the post */
static const char *s_swap_refresh;   /* ...or this refresh token, its access unchanged */

static int f_read(void *c, char *a, size_t ac, char *r, size_t rc)
{
	(void)c;
	if (!s_set_up) {
		return -1;
	}
	snprintf(a, ac, "%s", s_access);
	snprintf(r, rc, "%s", s_refresh);
	return 0;
}
static int64_t s_stored_expires_in;
static int f_store(void *c, const mgt_pair_t *p, const char *replaces)
{
	(void)c;
	if (s_store_fails) {
		return -1;
	}
	if (strcmp(replaces, s_refresh)) {
		return 1;   /* the app stored another pair meanwhile */
	}
	snprintf(s_access, sizeof(s_access), "%s", p->access);
	snprintf(s_refresh, sizeof(s_refresh), "%s", p->refresh);
	s_stored_expires_in = p->expires_in_s;
	return 0;
}
static int f_revoke(void *c, const char *refresh)
{
	(void)c;
	if (strcmp(refresh, s_refresh)) {
		return 1;   /* the app stored another pair meanwhile */
	}
	if (s_held) {
		return 2;
	}
	s_revokes++;
	s_set_up = 0;
	s_access[0] = s_refresh[0] = 0;
	return 0;
}
static int f_post(void *c, const char *bearer, const char *body, mgt_pair_t *pair)
{
	(void)c;
	s_posts++;
	snprintf(s_bearer, sizeof(s_bearer), "%s", bearer);
	snprintf(s_body, sizeof(s_body), "%s", body);
	if (s_swap_to) {
		snprintf(s_access, sizeof(s_access), "%s", s_swap_to);
	}
	if (s_swap_refresh) {
		snprintf(s_refresh, sizeof(s_refresh), "%s", s_swap_refresh);
	}
	if (s_status == 200) {
		char json[4096];
		snprintf(json, sizeof(json), "{\"access_token\":\"%s\",\"refresh_token\":\"%s\",\"expires_in\":14400}",
			 s_new_access, s_new_refresh);
		CHECK(mgt_parse_pair(json, strlen(json), pair) == 0);
	}
	return s_status;
}
static uint32_t f_now(void *c)
{
	(void)c;
	return s_now;
}
static void f_log(void *c, int level, const char *line)
{
	(void)c;
	(void)level;
	strncat(s_logs, line, sizeof(s_logs) - strlen(s_logs) - 2);
	strcat(s_logs, "\n");
}

static const char *str_of(const cJSON *o, const char *key)
{
	const cJSON *v = cJSON_GetObjectItem(o, key);
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

/* The shared cases (vm-select-v1.json): each case's vms as fetch_vms lists them ("default", a token; a key a case
 * leaves out stays out), the VM picked and the id its session names (null: none). A case without its name, its
 * preferred id or its expected VM fails, never crashes the run. */
static void vm_select_vectors(const char *path)
{
	FILE *f = path ? fopen(path, "rb") : NULL;
	CHECK(f != NULL);
	if (!f) {
		return;
	}
	static char buf[16384];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	cJSON *root = cJSON_Parse(buf), *c;
	const cJSON *cases = cJSON_GetObjectItem(root, "cases");
	int count = 0;
	cJSON_ArrayForEach(c, cases) {
		cJSON *list = cJSON_CreateArray(), *v;
		cJSON_ArrayForEach(v, cJSON_GetObjectItem(c, "vms")) {
			cJSON *e = cJSON_CreateObject();
			const char *keys[] = {"vm_id", "vm_name", "vm_url"};
			for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
				if (str_of(v, keys[i])) {
					cJSON_AddStringToObject(e, keys[i], str_of(v, keys[i]));
				}
			}
			cJSON_AddStringToObject(e, "vm_auth_token", "token");
			cJSON_AddBoolToObject(e, "default", cJSON_IsTrue(cJSON_GetObjectItem(v, "is_default")));
			cJSON_AddItemToArray(list, e);
		}
		const cJSON *want = cJSON_GetObjectItem(c, "expect"), *sid = cJSON_GetObjectItem(want, "session_id");
		const char *name = str_of(c, "name"), *pref = str_of(c, "preferred"), *want_vm = str_of(want, "vm_name");
		const cJSON *got = pref ? mgt_vm_pick(list, pref, NULL) : NULL;
		char id[MGW_VM_SESSION_ID_MAX + 1];
		size_t k = mgt_vm_session_id(got, id, sizeof(id));
		const char *got_vm = got ? str_of(got, "vm_name") : NULL;
		bool ok = name && pref && want_vm && got_vm && !strcmp(got_vm, want_vm) &&
			  (cJSON_IsString(sid) ? k && !strcmp(id, sid->valuestring) : cJSON_IsNull(sid) && k == 0);
		if (!ok) {
			printf("FAIL vm-select-v1: %s: picked %s, session id %s\n", name ? name : "(a case without a name)",
			       got_vm ? got_vm : "(none)", k ? id : "(none)");
			fails++;
		}
		count++;
		cJSON_Delete(list);
	}
	CHECK(count >= 7);
	cJSON_Delete(root);
	printf("vm-select-v1: %d cases\n", count);
}

int main(int argc, char **argv)
{
	char b[64];
	vm_select_vectors(argc > 1 ? argv[1] : NULL);
	char nid[8] = "x";
	CHECK(mgt_vm_session_id(NULL, nid, sizeof(nid)) == 0 && !nid[0]);   /* no VM picked (an empty vm_list) */
	/* bearer */
	CHECK(mgt_refresh_bearer("rt:node:abc", b, sizeof(b)) == 0 && !strcmp(b, "hatch_refresh:abc"));
	CHECK(mgt_refresh_bearer("abc", b, sizeof(b)) == 0 && !strcmp(b, "hatch_refresh:abc"));
	CHECK(mgt_refresh_bearer("abc:", b, sizeof(b)) < 0);
	CHECK(mgt_refresh_bearer("", b, sizeof(b)) < 0);
	CHECK(mgt_refresh_bearer("0123456789012345678901234567890123456789012345678901234567890", b, 32) < 0);
	/* fetch_vms: the VM picked */
	const char *vms = "{\"vm_list\":[{\"vm_id\":\"vm-none\",\"vm_url\":\"wss://n.example/\",\"default\":true},"
			  "{\"vm_id\":\"vm-a\",\"vm_url\":\"wss://a.example/\",\"vm_auth_token\":\"ta\",\"is_default\":true},"
			  "{\"vm_id\":\"vm-b\",\"vm_ws_url\":\"wss://b.example/\",\"vm_auth_token\":\"tb\",\"default\":true},"
			  "{\"vm_id\":\"vm-c\",\"vm_url\":\"wss://c.example/\",\"vm_auth_token\":\"tc\"}]}";
	cJSON *vr = cJSON_Parse(vms), *vl = cJSON_GetObjectItem(vr, "vm_list");
	int nv = 0;
	const cJSON *pk = mgt_vm_pick(vl, "vm-c", &nv);
	CHECK(nv == 3 && pk && !strcmp(cJSON_GetObjectItem(pk, "vm_id")->valuestring, "vm-c"));   /* the setup's VM */
	pk = mgt_vm_pick(vl, "vm-gone", NULL);
	CHECK(pk && !strcmp(cJSON_GetObjectItem(pk, "vm_id")->valuestring, "vm-b"));   /* not listed: "default", not "is_default" */
	pk = mgt_vm_pick(vl, "vm-none", NULL);
	CHECK(pk && !strcmp(cJSON_GetObjectItem(pk, "vm_id")->valuestring, "vm-b"));   /* listed without a token: passed over */
	pk = mgt_vm_pick(vl, NULL, NULL);
	CHECK(pk && !strcmp(cJSON_GetObjectItem(pk, "vm_id")->valuestring, "vm-b"));
	cJSON_DeleteItemFromArray(vl, 2);   /* no default left: the first with a token */
	pk = mgt_vm_pick(vl, "", &nv);
	CHECK(nv == 2 && pk && !strcmp(cJSON_GetObjectItem(pk, "vm_id")->valuestring, "vm-a"));
	cJSON_Delete(vr);
	vr = cJSON_Parse("{\"vm_list\":[{\"vm_id\":\"vm-x\",\"vm_url\":\"wss://x.example/\"},"
			 "{\"vm_id\":\"vm-y\",\"vm_auth_token\":\"ty\"}]}");
	CHECK(mgt_vm_pick(cJSON_GetObjectItem(vr, "vm_list"), "vm-x", &nv) == NULL && nv == 0);   /* no token, no URL */
	cJSON_Delete(vr);
	/* the ESP32's bound (vm_connect_params into vm_id[128]), in vm-select-v1.json's shape: a 127-byte vm_id is the
	 * session's whole; a 128-byte one names no session (never cut), the default chosen all the same. The preferred id
	 * stays 1 to 64 bytes (Link setup's core and the ESP32's setup_vm_id[65]), so a 64-byte one is matched. */
	char id64[65], id127[128], id128[129], js[700], sid[MGW_VM_SESSION_ID_MAX + 1];
	memset(id64, 'p', 64);
	id64[64] = 0;
	memset(id127, 'a', 127);
	id127[127] = 0;
	memset(id128, 'b', 128);
	id128[128] = 0;
#define VM(name, host, rest) "{\"vm_id\":\"%s\",\"vm_name\":\"" name "\",\"vm_url\":\"wss://" host ".example/\"," \
			      "\"vm_auth_token\":\"t\"" rest "}"
	snprintf(js, sizeof(js), "{\"vm_list\":[" VM("Long", "l", ",\"default\":true") "," VM("Max", "m", "") ","
				 VM("Setup", "s", "") "]}", id128, id127, id64);
#undef VM
	vr = cJSON_Parse(js);
	const cJSON *vl3 = cJSON_GetObjectItem(vr, "vm_list");
	CHECK(mgt_vm_session_id(cJSON_GetArrayItem(vl3, 1), sid, sizeof(sid)) == 127 && !strcmp(sid, id127));
	pk = mgt_vm_pick(vl3, "", &nv);
	CHECK(nv == 3 && pk && !strcmp(cJSON_GetObjectItem(pk, "vm_name")->valuestring, "Long") &&
	      mgt_vm_session_id(pk, sid, sizeof(sid)) == 0 && !sid[0]);   /* the default, with no session to name */
	pk = mgt_vm_pick(vl3, id64, NULL);
	CHECK(pk && !strcmp(cJSON_GetObjectItem(pk, "vm_name")->valuestring, "Setup") &&
	      mgt_vm_session_id(pk, sid, sizeof(sid)) == 64);
	cJSON_Delete(vr);
	/* body */
	char *body = mgt_refresh_body("gadget-9f5383", "mgst_x");
	CHECK(body && !strcmp(body, "{\"device_id\":\"gadget-9f5383\",\"sdk_token\":\"mgst_x\"}"));
	cJSON_free(body);
	body = mgt_refresh_body("gadget-9f5383", NULL);
	CHECK(body && !strcmp(body, "{\"device_id\":\"gadget-9f5383\"}"));
	cJSON_free(body);
	CHECK(mgt_refresh_body("", NULL) == NULL);
	/* the answer */
	mgt_pair_t *p = malloc(sizeof(*p));
	const char *ok = "{\"access_token\":\"A\",\"refresh_token\":\"R\",\"expires_in\":14400}";
	CHECK(mgt_parse_pair(ok, strlen(ok), p) == 0 && !strcmp(p->access, "A") && !strcmp(p->refresh, "R") &&
	      p->expires_in_s == 14400);
	const char *frac = "{\"access_token\":\"A\",\"refresh_token\":\"R\",\"expires_in\":1.5}";
	CHECK(mgt_parse_pair(frac, strlen(frac), p) == 0 && p->expires_in_s == 0);
	const char *miss = "{\"access_token\":\"A\"}";
	CHECK(mgt_parse_pair(miss, strlen(miss), p) == -1);
	CHECK(mgt_parse_pair("[]", 2, p) == -1);
	char big[1200];
	snprintf(big, sizeof(big), "{\"access_token\":\"%01100d\",\"refresh_token\":\"R\"}", 0);
	CHECK(mgt_parse_pair(big, strlen(big), p) == -2);
	/* token bytes the device session can't hand back */
	const char *quote = "{\"access_token\":\"A\\\"x\",\"refresh_token\":\"R\"}";
	const char *ctl = "{\"access_token\":\"A\",\"refresh_token\":\"R\\u0001\"}";
	CHECK(mgt_parse_pair(quote, strlen(quote), p) == -3 && mgt_parse_pair(ctl, strlen(ctl), p) == -3);
	free(p);

	/* when */
	mgt_ops_t ops = {NULL, f_read, f_store, f_revoke, f_post, f_now, f_log, malloc, free};
	mgt_state_t st;
	memset(&st, 0, sizeof(st));
	strcpy(s_access, "A1");
	strcpy(s_refresh, "rt:gadget-9f5383:R1");
	s_status = 200;
	s_new_access = "A2";
	s_new_refresh = "rt:gadget-9f5383:R2";
	CHECK(mgt_refresh(&ops, &st, "A1", "gadget-9f5383", true, NULL) == MGT_REFRESHED);
	CHECK(!strcmp(s_bearer, "hatch_refresh:R1") && strstr(s_body, "gadget-9f5383"));
	CHECK(!strcmp(s_access, "A2") && !strcmp(s_refresh, "rt:gadget-9f5383:R2") && st.refreshes == 1 &&
	      s_stored_expires_in == 14400);
	CHECK(mgt_refresh(&ops, &st, "A2", "gadget-9f5383", true, NULL) == MGT_TOO_SOON && s_posts == 1);
	s_now += MGT_GAP_MS;
	strcpy(s_access, "A3");   /* the app refreshed meanwhile */
	CHECK(mgt_refresh(&ops, &st, "A2", "gadget-9f5383", true, NULL) == MGT_PAIR_CHANGED && s_posts == 1);
	/* a 403 isn't final: the pair stays, with a backoff */
	s_status = 403;
	CHECK(mgt_refresh(&ops, &st, "A3", "gadget-9f5383", true, NULL) == MGT_REFUSED && s_posts == 2 && st.refused == 1);
	CHECK(!strcmp(s_access, "A3") && s_set_up && s_revokes == 0);
	s_now += MGT_GAP_MS * 5;
	CHECK(mgt_refresh(&ops, &st, "A3", "gadget-9f5383", true, NULL) == MGT_TOO_SOON && s_posts == 2);
	s_now += MGT_REFUSED_GAP_MS;
	s_swap_to = "A4";   /* the app stored a new pair while ours was refused */
	CHECK(mgt_refresh(&ops, &st, "A3", "gadget-9f5383", true, NULL) == MGT_PAIR_CHANGED && s_posts == 3);
	s_swap_to = NULL;
	/* a 5xx, a timeout and no answer keep the pair */
	const int keep[] = {500, 503, 408, -1};
	for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
		s_now += MGT_GAP_MS;
		s_status = keep[i];
		CHECK(mgt_refresh(&ops, &st, "A4", "gadget-9f5383", true, NULL) == MGT_FAILED && s_set_up && !strcmp(s_access, "A4"));
	}
	CHECK(st.failed == 4 && s_revokes == 0);
	s_now += MGT_GAP_MS;
	s_status = 200;
	s_store_fails = 1;
	s_new_access = "A5";
	s_new_refresh = "R5";
	CHECK(mgt_refresh(&ops, &st, "A4", "gadget-9f5383", true, NULL) == MGT_FAILED && !strcmp(s_access, "A4"));
	s_store_fails = 0;
	s_now += MGT_GAP_MS;
	CHECK(mgt_refresh(&ops, &st, "A4", "gadget-9f5383", true, "mgst_y") == MGT_REFRESHED && strstr(s_body, "mgst_y"));
	/* the app's new refresh token lands while ours is on the network: ours isn't stored */
	s_now += MGT_REFUSED_GAP_MS;
	s_swap_refresh = "R-app";
	s_new_access = "A6";
	s_new_refresh = "R6";
	CHECK(mgt_refresh(&ops, &st, "A5", "gadget-9f5383", true, NULL) == MGT_PAIR_CHANGED && !strcmp(s_refresh, "R-app") &&
	      !strcmp(s_access, "A5"));
	s_swap_refresh = NULL;
	s_now += MGT_GAP_MS;
	mgt_new_pair_refused(&ops, &st);
	s_now += MGT_GAP_MS * 2;
	CHECK(mgt_refresh(&ops, &st, "A5", "gadget-9f5383", true, NULL) == MGT_TOO_SOON);
	/* a refreshed pair the device session couldn't hand back (its credentials document over 2048 B) isn't stored */
	static char long_a[MGT_ACCESS_MAX + 1], long_r[1101];
	memset(long_a, 'a', MGT_ACCESS_MAX);
	memset(long_r, 'r', 1100);
	s_now += MGT_REFUSED_GAP_MS;
	s_new_access = long_a;
	s_new_refresh = long_r;
	CHECK(mgt_refresh(&ops, &st, "A5", "gadget-9f5383", true, NULL) == MGT_FAILED && !strcmp(s_access, "A5") &&
	      !strcmp(s_refresh, "R-app"));
	/* a 401 to a refresh nothing asked for (the console's) keeps the pair */
	s_now += MGT_GAP_MS;
	s_status = 401;
	CHECK(mgt_refresh(&ops, &st, NULL, "gadget-9f5383", true, NULL) == MGT_REFUSED && s_set_up && s_revokes == 0);
	/* a 401 to a refresh sent without the node id saved with the setup may be about the request: the pair stays */
	s_now += MGT_REFUSED_GAP_MS;
	CHECK(mgt_refresh(&ops, &st, "A5", "gadget-9f5383", false, NULL) == MGT_REFUSED && s_set_up && s_revokes == 0 &&
	      !strcmp(s_access, "A5") && strstr(s_logs, "the pairing is kept"));
	/* a 401 to the refresh a refusal asked for is final, but only for the refused pair */
	s_now += MGT_REFUSED_GAP_MS;
	s_swap_to = "A-app2";
	s_swap_refresh = "R-app2";
	CHECK(mgt_refresh(&ops, &st, "A5", "gadget-9f5383", true, NULL) == MGT_PAIR_CHANGED && s_set_up && s_revokes == 0 &&
	      !strcmp(s_refresh, "R-app2"));
	s_swap_to = s_swap_refresh = NULL;
	s_now += MGT_GAP_MS;
	CHECK(mgt_refresh(&ops, &st, "A-app2", "gadget-9f5383", true, NULL) == MGT_REVOKED && s_revokes == 1 && !s_set_up &&
	      !strcmp(s_bearer, "hatch_refresh:R-app2"));
	s_now += MGT_REFUSED_GAP_MS;
	CHECK(mgt_refresh(&ops, &st, "A-app2", "gadget-9f5383", true, NULL) == MGT_NO_PAIR && s_revokes == 1);
	/* a final 401 while a Link setup session is open: the pair stays (revoke's "not now"), with no 10 min wait after
	 * it: the next refusal, the session over, unpairs once the minute's gap has passed */
	s_set_up = 1;
	strcpy(s_access, "A8");
	strcpy(s_refresh, "R8");
	s_held = 1;
	CHECK(mgt_refresh(&ops, &st, "A8", "gadget-9f5383", true, NULL) == MGT_HELD && s_set_up && s_revokes == 1 &&
	      !strcmp(s_refresh, "R8"));
	s_held = 0;
	CHECK(mgt_refresh(&ops, &st, "A8", "gadget-9f5383", true, NULL) == MGT_TOO_SOON && s_set_up);
	s_now += MGT_GAP_MS;
	CHECK(mgt_refresh(&ops, &st, "A8", "gadget-9f5383", true, NULL) == MGT_REVOKED && s_revokes == 2 && !s_set_up);
	CHECK(!strstr(s_logs, "R1") && !strstr(s_logs, "R2") && !strstr(s_logs, "A2") && !strstr(s_logs, "mgst"));
	if (fails) {
		printf("%d checks failed\n", fails);
		return 1;
	}
	printf("token refresh (bearer, body, answer, when: refreshed, too soon, a newer pair, a 403 kept, a 5xx, a timeout "
	       "and no answer kept, a pair too long for the device session, a 401 unpairs the refused pair only, and only "
	       "with the setup's node id, and not while a Link setup session is open): ok\n");
	printf("PASS token refresh\n");
	return 0;
}
