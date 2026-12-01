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
 * Host tests of the GIGA Link setup fork (third_party/giga_link_setup): optional Wi-Fi. A native phone in C runs the
 * real protocol against the real core (src/shared/sdk_link_setup.c: the fork plus the SDK's helpers and token proof)
 * with the SDK's builtin crypto: P-256 ECDH, HKDF-SHA256, AES-256-GCM. Synthetic tokens and networks only; nothing
 * is stored or sent anywhere.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_link_setup.h"
#include "mgls_crypto.h"
#include "mgls_util.h"

#if !defined(MGLS_GIGA_TARGET_EXTENSION)
#error "the test must see the GIGA fork's header"
#endif

static int failures, checks;
#define CHECK(c)                                                                     \
	do {                                                                         \
		++checks;                                                            \
		if (!(c)) {                                                          \
			++failures;                                                  \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
		}                                                                    \
	} while (0)

/* ---- Host RNG (deterministic: the device and the phone share it) ---------- */

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static int host_rng(void *ctx, uint8_t *out, size_t len)
{
	(void)ctx;
	for (size_t i = 0; i < len; i++) {
		rng_state ^= rng_state << 13;
		rng_state ^= rng_state >> 7;
		rng_state ^= rng_state << 17;
		out[i] = (uint8_t)(rng_state >> 24);
	}
	return 0;
}

/* ---- The board side (callbacks) ----------------------------------------- */

#define SSID_SECRET "SyntheticNet"
#define PASS_SECRET "synthetic-pass-123"
#define ACCESS_TOK  "synthetic.access.token.0123456789"
#define REFRESH_TOK "synthetic.refresh.token.abcdefghijklmnopqrstuvwxyz"

static struct {
	mgls_t s;
	mgls_config_t cfg;
	_Alignas(8) uint8_t ws[sizeof(mgls_workspace_t)];
	bool lent;
	bool returned_wiped;
	uint32_t now;
	/* commit */
	int commits;
	int commit_fail;
	uint8_t last_flags;
	bool last_wifi_supplied;
	char last_ssid[64], last_pw[80];
	size_t last_ssid_len, last_pw_len;
	char last_access[256];
	/* wifi hooks */
	int validates, validate_fail;
	char validated_ssid[64], validated_pw[80];
	size_t validated_ssid_len, validated_pw_len;
	int joins_started, join_polls, join_after, join_result, join_start_result;
	int cancels;
	int scans_started, scan_polls, scan_after, scan_result_mode, scan_start_result;
	char scan_json[2048];
	/* events */
	int ev_provisioned, ev_storage_failed;
	/* log lines (formatted) */
	char logbuf[16384];
	size_t loglen;
} B;

static void *borrow(void *ctx, size_t need)
{
	(void)ctx;
	if (need != sizeof(B.ws) || B.lent) {
		return NULL;
	}
	B.lent = true;
	return B.ws;
}

static void release_ws(void *ctx, void *ws)
{
	(void)ctx;
	bool zero = true;
	for (size_t i = 0; i < sizeof(B.ws); i++) {
		if (((uint8_t *)ws)[i]) {
			zero = false;
			break;
		}
	}
	B.returned_wiped = zero;
	B.lent = false;
}

/* The phone's inbox: complete messages from the device. */
#define INBOX_MAX 32
static struct {
	char msg[INBOX_MAX][4096];
	size_t len[INBOX_MAX];
	int count;
	char asm_buf[8192];
	size_t asm_len;
	int notify_calls;
	size_t max_notify;
} P;

static int notify_cb(void *ctx, const uint8_t *data, size_t len)
{
	(void)ctx;
	P.notify_calls++;
	if (len > P.max_notify) {
		P.max_notify = len;
	}
	if (len >= 3 && data[0] == 0xFE) {
		if (data[1] == 0) {
			P.asm_len = 0;
		}
		memcpy(&P.asm_buf[P.asm_len], &data[3], len - 3);
		P.asm_len += len - 3;
		if (data[1] + 1 == data[2] && P.count < INBOX_MAX) {
			memcpy(P.msg[P.count], P.asm_buf, P.asm_len);
			P.msg[P.count][P.asm_len] = '\0';
			P.len[P.count++] = P.asm_len;
			P.asm_len = 0;
		}
	} else if (P.count < INBOX_MAX) {
		memcpy(P.msg[P.count], data, len);
		P.msg[P.count][len] = '\0';
		P.len[P.count++] = len;
	}
	return MGLS_OK;
}

static void disconnect_cb(void *ctx)
{
	(void)ctx;
}

static int commit_cb(void *ctx, const mgls_credentials_t *c)
{
	(void)ctx;
	B.commits++;
	if (B.commit_fail) {
		return -1;
	}
	B.last_flags = c->flags;
	B.last_wifi_supplied = c->wifi_supplied;
	B.last_ssid_len = c->ssid_len;
	B.last_pw_len = c->password_len;
	B.last_ssid[0] = B.last_pw[0] = '\0';
	if (c->wifi_supplied) {
		CHECK(c->ssid != NULL && c->password != NULL && c->ssid_len <= 32 && c->password_len <= 64);
		memcpy(B.last_ssid, c->ssid, c->ssid_len);
		B.last_ssid[c->ssid_len] = '\0';
		memcpy(B.last_pw, c->password, c->password_len);
		B.last_pw[c->password_len] = '\0';
	} else {
		CHECK(c->ssid == NULL && c->password == NULL && c->ssid_len == 0 && c->password_len == 0);
	}
	if (c->access_len < sizeof(B.last_access)) {
		memcpy(B.last_access, c->access_token, c->access_len);
		B.last_access[c->access_len] = '\0';
	}
	return 0;
}

static int erase_cb(void *ctx)
{
	(void)ctx;
	return 0;
}

static void event_cb(void *ctx, enum mgls_event ev)
{
	(void)ctx;
	if (ev == MGLS_EV_PROVISIONED) {
		B.ev_provisioned++;
	}
	if (ev == MGLS_EV_STORAGE_FAILED) {
		B.ev_storage_failed++;
	}
}

static void log_cb(void *ctx, const char *fmt, long a, long b)
{
	(void)ctx;
	if (B.loglen + 256 < sizeof(B.logbuf)) {
		int n = snprintf(&B.logbuf[B.loglen], 256, fmt, a, b);
		if (n > 0) {
			B.loglen += (size_t)(n < 255 ? n : 255);
			B.logbuf[B.loglen++] = '\n';
		}
	}
}

static bool set_up_cb(void *ctx)
{
	(void)ctx;
	return false;
}

static bool may_prompt_cb(void *ctx, uint32_t since)
{
	(void)ctx;
	return since >= MGLS_RESETUP_PROMPT_MS;
}

/* The board's own rules, as the GIGA applies them: ssid bytes printable (no control characters), password empty
 * (open) or 8..63 printable ASCII (WPA2). */
static int wifi_validate_cb(void *ctx, const char *ssid, size_t ssid_len, const char *pw, size_t pw_len)
{
	(void)ctx;
	B.validates++;
	CHECK(ssid[ssid_len] == '\0' && pw[pw_len] == '\0');
	memcpy(B.validated_ssid, ssid, ssid_len + 1);
	memcpy(B.validated_pw, pw, pw_len + 1);
	B.validated_ssid_len = ssid_len;
	B.validated_pw_len = pw_len;
	if (B.validate_fail) {
		return B.validate_fail;
	}
	for (size_t i = 0; i < ssid_len; i++) {
		if ((unsigned char)ssid[i] < 0x20 || ssid[i] == 0x7F) {
			return 1;
		}
	}
	if (pw_len != 0 && (pw_len < 8 || pw_len > 63)) {
		return 2;
	}
	for (size_t i = 0; i < pw_len; i++) {
		if (pw[i] < 0x20 || pw[i] > 0x7E) {
			return 3;
		}
	}
	return 0;
}

static int wifi_join_cb(void *ctx, bool start, const char *ssid, size_t ssid_len, const char *pw, size_t pw_len)
{
	(void)ctx;
	if (start) {
		B.joins_started++;
		CHECK(ssid != NULL && ssid_len >= 1 && pw != NULL && pw_len <= 64);
		B.join_polls = 0;
		return B.join_start_result;
	}
	CHECK(ssid == NULL && ssid_len == 0 && pw == NULL && pw_len == 0);
	if (++B.join_polls < B.join_after) {
		return MGLS_AGAIN;
	}
	return B.join_result;
}

/* scan_result_mode: 0 good list, 1 invalid UTF-8, 2 oversize count, 3 not an array, 4 failure, 5 never done,
 * 6 control char, 7 the largest list (exactly MGLS_WIFI_SCAN_MAX bytes), 8 overlong UTF-8 */
static int wifi_scan_cb(void *ctx, bool start, char *out, size_t cap)
{
	(void)ctx;
	if (start) {
		CHECK(out == NULL && cap == 0);
		B.scans_started++;
		B.scan_polls = 0;
		return B.scan_start_result;
	}
	CHECK(out != NULL && cap == MGLS_WIFI_SCAN_MAX);
	if (++B.scan_polls < B.scan_after) {
		return MGLS_AGAIN;
	}
	switch (B.scan_result_mode) {
	case 0: {
		const char *j = "[{\"ssid\":\"Caf\xc3\xa9 \xe2\x98\x95\",\"rssi\":-48,\"secure\":true},"
				"{\"ssid\":\"Open\",\"rssi\":-80,\"secure\":false}]";
		size_t n = strlen(j);
		memcpy(out, j, n);
		snprintf(B.scan_json, sizeof(B.scan_json), "%s", j);
		return (int)n;
	}
	case 1:
		memcpy(out, "[\"\xc3\x28\"]", 6);
		return 6;
	case 2:
		memset(out, ' ', cap);
		return (int)cap + 1;
	case 3:
		memcpy(out, "{\"a\":1}", 7);
		return 7;
	case 4:
		return -5;
	case 5:
		return MGLS_AGAIN;
	case 6:
		memcpy(out, "[\"a\nb\"]", 7);
		return 7;
	case 7: {
		size_t n = cap;
		out[0] = '[';
		out[1] = '"';
		for (size_t i = 2; i < n - 2; i++) {
			out[i] = (char)('a' + (char)(i % 26));
		}
		out[n - 2] = '"';
		out[n - 1] = ']';
		memcpy(B.scan_json, out, n);
		B.scan_json[n] = '\0';
		return (int)n;
	}
	case 8:
		memcpy(out, "[\"\xc0\xaf\"]", 6);
		return 6;
	default:
		return -1;
	}
}

static void wifi_cancel_cb(void *ctx)
{
	(void)ctx;
	B.cancels++;
}

static void board_init(uint8_t mode, bool join, bool scan, bool validate)
{
	static const uint8_t addr[6] = {0xa8, 0x61, 0x0a, 0x12, 0x34, 0x56};

	memset(&B, 0, sizeof(B));
	memset(&P, 0, sizeof(P));
	B.cfg.bd_addr = addr;
	B.cfg.firmware_version = "0.4.0";
	B.cfg.mgcommands = 1;
	B.cfg.borrow = borrow;
	B.cfg.release = release_ws;
	B.cfg.notify = notify_cb;
	B.cfg.disconnect = disconnect_cb;
	B.cfg.random = host_rng;
	B.cfg.commit = commit_cb;
	B.cfg.erase = erase_cb;
	B.cfg.event = event_cb;
	B.cfg.log = log_cb;
	B.cfg.set_up = set_up_cb;
	B.cfg.may_prompt = may_prompt_cb;
	B.cfg.wifi_mode = mode;
	B.cfg.build_sha = mode == MGLS_WIFI_OPTIONAL ? "abc1234" : NULL;
	B.cfg.wifi_validate = validate ? wifi_validate_cb : NULL;
	B.cfg.wifi_join = join ? wifi_join_cb : NULL;
	B.cfg.wifi_scan = scan ? wifi_scan_cb : NULL;
	B.cfg.wifi_cancel = wifi_cancel_cb;
	B.join_after = 3;
	B.join_result = MGLS_OK;
	B.join_start_result = MGLS_OK;
	B.scan_after = 3;
	B.scan_start_result = MGLS_OK;
	CHECK(mgls_init(&B.s, &B.cfg) == MGLS_OK);
	B.now = 1000;
}

static void pump(int rounds)
{
	for (int i = 0; i < rounds; i++) {
		B.now += 10;
		mgls_poll(&B.s, B.now);
	}
}

/* ---- The phone ----------------------------------------------------------- */

static struct {
	mglsc_p256_t key;
	uint8_t mpub[65], mnonce[16];
	uint8_t tx_key[32], rx_key[32]; /* phone tx = mobile->device */
	char sid[24];
	uint32_t tx_ctr, rx_ctr;
	uint16_t mtu;
} Ph;

static void phone_write(const char *json)
{
	size_t n = strlen(json);
	size_t per = (size_t)Ph.mtu - 3 - 3;
	if (n <= 200) {
		mgls_rx(&B.s, (const uint8_t *)json, n);
	} else {
		size_t total = (n + per - 1) / per;
		uint8_t buf[600];
		for (size_t i = 0; i < total; i++) {
			size_t off = i * per, k = n - off < per ? n - off : per;
			buf[0] = 0xFE;
			buf[1] = (uint8_t)i;
			buf[2] = (uint8_t)total;
			memcpy(&buf[3], &json[off], k);
			mgls_rx(&B.s, buf, k + 3);
		}
	}
	pump(3);
}

static const char *take(void)
{
	static char out[4096];
	if (P.count == 0) {
		return NULL;
	}
	memcpy(out, P.msg[0], P.len[0] + 1);
	for (int i = 1; i < P.count; i++) {
		memcpy(P.msg[i - 1], P.msg[i], P.len[i] + 1);
		P.len[i - 1] = P.len[i];
	}
	P.count--;
	return out;
}

/* A string member of a flat JSON object (test-side reader). */
static bool json_get(const char *json, const char *key, char *out, size_t cap)
{
	char buf[4096];
	mgls_jfield_t f[24];
	uint8_t n = 0;
	size_t l = strlen(json);
	if (l >= sizeof(buf)) {
		return false;
	}
	memcpy(buf, json, l + 1);
	if (mgj_parse(buf, l, f, 24, &n)) {
		return false;
	}
	const mgls_jfield_t *fl = mgj_get(buf, f, n, key);
	if (fl == NULL || (size_t)fl->len + 1 > cap) {
		return false;
	}
	memcpy(out, &buf[fl->val], fl->len);
	out[fl->len] = '\0';
	return true;
}

static void aad_nonce(uint8_t dir, uint32_t ctr, char *aad, size_t cap, size_t *al, uint8_t nonce[12])
{
	int n = snprintf(aad, cap, "hatch-link ble setup v1|%s|%s|%u", Ph.sid, dir == 0 ? "m2d" : "d2m", ctr);
	*al = (size_t)n;
	memset(nonce, 0, 12);
	nonce[0] = dir;
	nonce[8] = (uint8_t)(ctr >> 24);
	nonce[9] = (uint8_t)(ctr >> 16);
	nonce[10] = (uint8_t)(ctr >> 8);
	nonce[11] = (uint8_t)ctr;
}

static void phone_send_encrypted(const char *pt)
{
	static uint8_t buf[4096];
	static char ct_b64[6000], env[7000];
	char tag_b64[32], aad[96];
	size_t n = strlen(pt), al;
	uint8_t nonce[12];

	memcpy(buf, pt, n);
	aad_nonce(0, Ph.tx_ctr, aad, sizeof(aad), &al, nonce);
	CHECK(mglsc_gcm_seal(Ph.tx_key, nonce, (const uint8_t *)aad, al, buf, n) == 0);
	CHECK(mgls_b64_encode(buf, n, ct_b64, sizeof(ct_b64)) >= 0);
	CHECK(mgls_b64_encode(&buf[n], 16, tag_b64, sizeof(tag_b64)) >= 0);
	snprintf(env, sizeof(env),
		 "{\"action\":\"pairing_encrypted\",\"session_id\":\"%s\",\"counter\":\"%u\",\"ciphertext\":\"%s\","
		 "\"tag\":\"%s\"}",
		 Ph.sid, Ph.tx_ctr, ct_b64, tag_b64);
	Ph.tx_ctr++;
	phone_write(env);
}

/* Decrypts the next device message (a pairing_encrypted envelope); NULL if none or not one. */
static const char *phone_recv(void)
{
	static char pt[4096];
	const char *m = take();
	char ct_s[6000], tag_s[40], ctr_s[16], aad[96];
	uint8_t ct[4200], tag[16], nonce[12];
	size_t cl, tl, al;

	if (m == NULL) {
		return NULL;
	}
	if (!json_get(m, "ciphertext", ct_s, sizeof(ct_s)) || !json_get(m, "tag", tag_s, sizeof(tag_s)) ||
	    !json_get(m, "counter", ctr_s, sizeof(ctr_s))) {
		snprintf(pt, sizeof(pt), "PLAIN:%s", m);
		return pt;
	}
	CHECK((uint32_t)strtoul(ctr_s, NULL, 10) == Ph.rx_ctr);
	CHECK(mgls_b64_decode(ct_s, strlen(ct_s), ct, sizeof(ct) - 16, &cl) == 0);
	CHECK(mgls_b64_decode(tag_s, strlen(tag_s), tag, sizeof(tag), &tl) == 0 && tl == 16);
	memcpy(&ct[cl], tag, 16);
	aad_nonce(1, Ph.rx_ctr, aad, sizeof(aad), &al, nonce);
	if (mglsc_gcm_open(Ph.rx_key, nonce, (const uint8_t *)aad, al, ct, cl) != 0) {
		snprintf(pt, sizeof(pt), "BADTAG");
		return pt;
	}
	Ph.rx_ctr++;
	memcpy(pt, ct, cl);
	pt[cl] = '\0';
	return pt;
}

static bool status_is(const char *pt, const char *st)
{
	char v[64];
	return pt != NULL && json_get(pt, "status", v, sizeof(v)) && strcmp(v, st) == 0;
}

static void transcript_of(const char *ready, const char *mpub_b64, const char *mn_b64, char *out, size_t cap)
{
	char dev[40], node[40], mac[40], model[40], fw[40], dpub[100], dn[40];
	json_get(ready, "device_id", dev, sizeof(dev));
	json_get(ready, "node_id", node, sizeof(node));
	json_get(ready, "mac", mac, sizeof(mac));
	json_get(ready, "model", model, sizeof(model));
	json_get(ready, "firmware_version", fw, sizeof(fw));
	json_get(ready, "device_pub", dpub, sizeof(dpub));
	json_get(ready, "device_nonce", dn, sizeof(dn));
	snprintf(out, cap,
		 "hatch-link-pairing-v5\nversion=5\ninitiator_role=mobile\nresponder_role=link\ndevice_id=%s\nnode_id=%s"
		 "\nmac=%s\nmodel=%s\nfirmware_version=%s\nselected_cipher_suite=p256-hkdf-sha256-aes-gcm-v1"
		 "\npairing_auth=none\npairing_auth_epoch=0\npairing_policy=confirm_press\nconfirm_timeout_seconds=60"
		 "\nmobile_pub=%s\ndevice_pub=%s\nmobile_nonce=%s\ndevice_nonce=%s",
		 dev, node, mac, model, fw, mpub_b64, dpub, mpub_b64 == NULL ? "" : mn_b64, dn);
}

/* Connect, hello, finished, confirm on screen: a confirmed session. confirm false: stop before the press. */
static bool phone_pair(bool confirm)
{
	char hello[512], mpub_b64[100], mn_b64[40], dpub_b64[100], th_b64[60], sid[40], tr[1200];
	uint8_t dpub[65], ss[32], th[32], salt_in[64], salt[32], secret[32], sid_in[128], h[32];
	size_t dl;
	const char *m;

	memset(&Ph, 0, sizeof(Ph));
	Ph.mtu = 185;
	mgls_connected(&B.s, B.now);
	mgls_mtu_changed(&B.s, Ph.mtu);
	CHECK(mglsc_p256_keygen(&Ph.key, Ph.mpub) == 0);
	host_rng(NULL, Ph.mnonce, 16);
	mgls_b64_encode(Ph.mpub, 65, mpub_b64, sizeof(mpub_b64));
	mgls_b64_encode(Ph.mnonce, 16, mn_b64, sizeof(mn_b64));
	snprintf(hello, sizeof(hello),
		 "{\"action\":\"pairing_client_hello\",\"version\":5,\"pairing_auth\":\"none\","
		 "\"pairing_policy\":\"confirm_press\",\"mobile_pub\":\"%s\",\"mobile_nonce\":\"%s\"}",
		 mpub_b64, mn_b64);
	phone_write(hello);
	m = take();
	if (m == NULL || !json_get(m, "device_pub", dpub_b64, sizeof(dpub_b64)) ||
	    !json_get(m, "transcript_hash", th_b64, sizeof(th_b64)) || !json_get(m, "session_id", sid, sizeof(sid))) {
		CHECK(!"pairing_ready");
		return false;
	}
	transcript_of(m, mpub_b64, mn_b64, tr, sizeof(tr));
	mglsc_sha256((const uint8_t *)tr, strlen(tr), th);
	{
		char mine[60];
		mgls_b64_encode(th, 32, mine, sizeof(mine));
		CHECK(strcmp(mine, th_b64) == 0); /* the transcript (firmware_version included) is unchanged */
	}
	CHECK(mgls_b64_decode(dpub_b64, strlen(dpub_b64), dpub, 65, &dl) == 0 && dl == 65);
	CHECK(mglsc_p256_ecdh(&Ph.key, dpub, ss) == 0);
	mglsc_p256_free(&Ph.key);
	{
		char dn_b64[40];
		uint8_t dn[16];
		json_get(m, "device_nonce", dn_b64, sizeof(dn_b64));
		mgls_b64_decode(dn_b64, strlen(dn_b64), dn, 16, &dl);
		memcpy(salt_in, Ph.mnonce, 16);
		memcpy(&salt_in[16], dn, 16);
		memcpy(&salt_in[32], th, 32);
	}
	mglsc_sha256(salt_in, 64, salt);
	mglsc_hkdf32(salt, 32, ss, 32, (const uint8_t *)"hatch-link ble setup v1", 23, secret);
	mglsc_hkdf_expand32(secret, (const uint8_t *)"mobile->device", 14, Ph.tx_key);
	mglsc_hkdf_expand32(secret, (const uint8_t *)"device->mobile", 14, Ph.rx_key);
	memcpy(sid_in, "hatch-link session id v1", 24);
	memcpy(&sid_in[24], th, 32);
	memcpy(&sid_in[56], ss, 32);
	mglsc_sha256(sid_in, 88, h);
	mgls_b64_encode(h, 16, Ph.sid, sizeof(Ph.sid));
	CHECK(strcmp(Ph.sid, sid) == 0);
	phone_send_encrypted("{\"action\":\"pairing_client_finished\"}");
	CHECK(status_is(phone_recv(), "confirm_required"));
	pump(2);
	CHECK(mgls_confirm_armed(&B.s));
	if (!confirm) {
		return true;
	}
	CHECK(mgls_confirm_gesture(&B.s));
	pump(2);
	CHECK(status_is(phone_recv(), "pairing_confirmed"));
	return true;
}

static void provision(const char *wifi_fields)
{
	char pt[2048];
	snprintf(pt, sizeof(pt),
		 "{\"action\":\"provision_v2\",\"access_token\":\"" ACCESS_TOK "\",\"refresh_token\":\"" REFRESH_TOK
		 "\",\"token_type\":\"device\"%s}",
		 wifi_fields);
	phone_send_encrypted(pt);
}

static const char *device_info(void)
{
	phone_write("{\"action\":\"get_device_info\"}");
	return take();
}

static bool contains_secret(const uint8_t *p, size_t n)
{
	const char *const s[] = {SSID_SECRET, PASS_SECRET, ACCESS_TOK};
	for (size_t k = 0; k < 3; k++) {
		size_t l = strlen(s[k]);
		for (size_t i = 0; i + l <= n; i++) {
			if (memcmp(&p[i], s[k], l) == 0) {
				return true;
			}
		}
	}
	return false;
}

#define WIFI_OK ",\"ssid\":\"" SSID_SECRET "\",\"password\":\"" PASS_SECRET "\""

/* ---- Tests ----------------------------------------------------------------- */

static void test_none_mode_unchanged(void)
{
	char v[64];
	board_init(MGLS_WIFI_NONE, true, true, true);
	mgls_connected(&B.s, B.now);
	mgls_mtu_changed(&B.s, 185);
	const char *di = device_info();
	CHECK(di != NULL && json_get(di, "wifi", v, sizeof(v)) && strcmp(v, "none") == 0);
	CHECK(json_get(di, "build_sha", v, sizeof(v)) && strcmp(v, "") == 0);
	CHECK(json_get(di, "version", v, sizeof(v)) && strcmp(v, "0.4.0") == 0);
	mgls_disconnected(&B.s);
	phone_pair(true);
	phone_send_encrypted("{\"action\":\"wifi_scan\"}");
	const char *r = phone_recv();
	CHECK(r != NULL && strcmp(r, "{\"type\":\"wifi_scan_result\",\"networks\":[]}") == 0);
	CHECK(B.scans_started == 0);
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "error_wifi_unsupported"));
	CHECK(B.validates == 0 && B.commits == 0);
	provision("");
	CHECK(status_is(phone_recv(), "auth_ok"));
	CHECK(B.commits == 1 && !B.last_wifi_supplied && B.last_flags == (MGLS_CRED_SETUP_COMPLETE | MGLS_CRED_WIFI_SKIPPED));
	mgls_disconnected(&B.s);
	CHECK(B.returned_wiped);
	printf("none mode: wifi \"none\", empty scan, ssid refused, token-only as before\n");
}

static void test_device_info_optional(void)
{
	char v[64], fw[64];
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	mgls_connected(&B.s, B.now);
	mgls_mtu_changed(&B.s, 185);
	const char *di = device_info();
	CHECK(di != NULL && json_get(di, "wifi", v, sizeof(v)) && strcmp(v, "optional") == 0);
	CHECK(json_get(di, "build_sha", v, sizeof(v)) && strcmp(v, "abc1234") == 0);
	CHECK(json_get(di, "version", fw, sizeof(fw)) && strcmp(fw, "0.4.0") == 0);
	CHECK(json_get(di, "node_id", v, sizeof(v)) && strcmp(v, "homelink-123456") == 0);
	CHECK(json_get(di, "device_id", v, sizeof(v)) && strcmp(v, "hatch-link:a8:61:0a:12:34:56") == 0);
	CHECK(json_get(di, "model", v, sizeof(v)) && strcmp(v, "hatch_link") == 0);
	mgls_disconnected(&B.s);
	printf("optional mode: device_info wifi \"optional\", build_sha, identity unchanged\n");
}

static void test_optional_token_only(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	phone_pair(true);
	provision(",\"ssid\":\"\",\"password\":\"\"");
	CHECK(status_is(phone_recv(), "auth_ok"));
	CHECK(B.commits == 1 && !B.last_wifi_supplied);
	CHECK(B.last_flags == (MGLS_CRED_SETUP_COMPLETE | MGLS_CRED_WIFI_SKIPPED));
	CHECK(B.validates == 0 && B.joins_started == 0);
	CHECK(strcmp(B.last_access, ACCESS_TOK) == 0);
	mgls_disconnected(&B.s);
	CHECK(B.returned_wiped);
	printf("optional token-only: Wi-Fi skipped, stored Wi-Fi untouched (wifi_json NULL)\n");
}

static void test_optional_validate_commit_no_join(void)
{
	board_init(MGLS_WIFI_OPTIONAL, false, true, true);
	phone_pair(true);
	provision(WIFI_OK);
	const char *r = phone_recv();
	CHECK(status_is(r, "auth_ok"));
	CHECK(phone_recv() == NULL); /* no wifi_* status without a join */
	CHECK(B.validates == 1 && strcmp(B.validated_ssid, SSID_SECRET) == 0 && strcmp(B.validated_pw, PASS_SECRET) == 0);
	CHECK(B.commits == 1 && B.last_wifi_supplied && strcmp(B.last_ssid, SSID_SECRET) == 0 &&
	      strcmp(B.last_pw, PASS_SECRET) == 0);
	CHECK(B.last_flags == MGLS_CRED_SETUP_COMPLETE);
	mgls_disconnected(&B.s);
	CHECK(B.returned_wiped);
	printf("optional, no join hook: validate -> commit(pair + raw Wi-Fi JSON) -> auth_ok\n");
}

static void test_validate_refusal_then_retry(void)
{
	board_init(MGLS_WIFI_OPTIONAL, false, true, true);
	phone_pair(true);
	B.validate_fail = 7;
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "error_missing_credentials"));
	CHECK(B.commits == 0 && mgls_session_active(&B.s));
	B.validate_fail = 0;
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "auth_ok"));
	CHECK(B.commits == 1);
	mgls_disconnected(&B.s);
	printf("validate refusal: error_missing_credentials, old set kept, retry succeeds\n");
}

static void test_field_checks(void)
{
	static const char *const bad[] = {
		",\"ssid\":\"\",\"password\":\"" PASS_SECRET "\"",                 /* password without ssid */
		",\"password\":\"" PASS_SECRET "\"",                               /* password, no ssid at all */
		",\"ssid\":\"" SSID_SECRET "\",\"password\":5",                    /* not a string */
		",\"ssid\":\"123456789012345678901234567890123\",\"password\":\"x\"", /* 33-byte ssid */
		",\"ssid\":\"a\",\"password\":\"12345678901234567890123456789012345678901234567890123456789012345\"",
		",\"ssid\":7,\"password\":\"x\"",
	};
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	phone_pair(true);
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		provision(bad[i]);
		CHECK(status_is(phone_recv(), "error_missing_credentials"));
	}
	CHECK(B.validates == 0 && B.joins_started == 0 && B.commits == 0);
	provision(",\"ssid\":\"a\",\"password\":\"1234567890123456789012345678901234567890123456789012345678901234\"");
	CHECK(status_is(phone_recv(), "error_missing_credentials")); /* 64 B passes the core, the board's rule refuses */
	CHECK(B.validates == 1 && B.validated_pw_len == 64);
	provision(",\"ssid\":\"12345678901234567890123456789012\",\"password\":\"1234567890123456789012345678901234567890"
		  "12345678901234567890123\""); /* 32-byte ssid, 63-character passphrase: allowed */
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	pump(6);
	CHECK(status_is(phone_recv(), "wifi_connected"));
	CHECK(status_is(phone_recv(), "auth_ok"));
	mgls_disconnected(&B.s);
	printf("field checks: %zu malformed Wi-Fi sets refused before validate; 32 B ssid / 63 passphrase accepted\n",
	       sizeof(bad) / sizeof(bad[0]));
}

static void test_decoded_values(void)
{
	/* JSON escapes are undone before the hooks: a quote, a backslash and UTF-8 reach them as bytes. */
	board_init(MGLS_WIFI_OPTIONAL, false, true, true);
	phone_pair(true);
	provision(",\"ssid\":\"Caf\\u00e9 \\\"Q\\\" \\\\x\",\"password\":\"pa\\\"ss\\u00e9word\"");
	CHECK(status_is(phone_recv(), "error_missing_credentials")); /* the board refuses a non-ASCII password */
	CHECK(strcmp(B.validated_ssid, "Caf\xc3\xa9 \"Q\" \\x") == 0 && B.validated_ssid_len == 12);
	provision(",\"ssid\":\"Caf\\u00e9 \\\"Q\\\" \\\\x\",\"password\":\"pa\\\"ss word\"");
	CHECK(status_is(phone_recv(), "auth_ok"));
	CHECK(strcmp(B.last_ssid, "Caf\xc3\xa9 \"Q\" \\x") == 0 && strcmp(B.last_pw, "pa\"ss word") == 0);
	mgls_disconnected(&B.s);
	/* A control character reaches the board's rule, which refuses it; \u0000 never gets past the JSON reader. */
	board_init(MGLS_WIFI_OPTIONAL, false, true, true);
	phone_pair(true);
	provision(",\"ssid\":\"a\\u0001b\",\"password\":\"" PASS_SECRET "\"");
	CHECK(status_is(phone_recv(), "error_missing_credentials") && B.validates == 1);
	provision(",\"ssid\":\"a\\u0000b\",\"password\":\"" PASS_SECRET "\"");
	CHECK(status_is(phone_recv(), "error_invalid_command") && B.validates == 1);
	provision(",\"ssid\":\"Short\",\"password\":\"1234567\"");
	CHECK(status_is(phone_recv(), "error_missing_credentials"));
	CHECK(B.commits == 0);
	mgls_disconnected(&B.s);
	/* An open network: password "", null or absent. */
	static const char *const open_sets[] = {",\"ssid\":\"OpenNet\",\"password\":\"\"", ",\"ssid\":\"OpenNet\",\"password\":null",
						 ",\"ssid\":\"OpenNet\""};
	for (size_t i = 0; i < 3; i++) {
		board_init(MGLS_WIFI_OPTIONAL, false, true, true);
		phone_pair(true);
		provision(open_sets[i]);
		CHECK(status_is(phone_recv(), "auth_ok"));
		CHECK(B.last_wifi_supplied && strcmp(B.last_ssid, "OpenNet") == 0 && B.last_pw_len == 0);
		CHECK(B.last_flags == MGLS_CRED_SETUP_COMPLETE);
		mgls_disconnected(&B.s);
	}
	printf("decoded values: escapes undone, UTF-8 kept, control/short refused by the board rule, open networks\n");
}

static void test_join_success_busy_and_wipe(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.join_after = 6;
	phone_pair(true);
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	CHECK(B.joins_started == 1 && B.commits == 0);
	CHECK(!mgls_idle(&B.s));
	phone_send_encrypted("{\"action\":\"wifi_scan\"}"); /* while the join runs */
	CHECK(status_is(phone_recv(), "error_operation_in_progress"));
	CHECK(B.scans_started == 0);
	pump(8);
	CHECK(status_is(phone_recv(), "wifi_connected"));
	CHECK(status_is(phone_recv(), "auth_ok"));
	CHECK(B.commits == 1 && B.last_flags == MGLS_CRED_SETUP_COMPLETE && B.last_wifi_supplied &&
	      strcmp(B.last_ssid, SSID_SECRET) == 0 && strcmp(B.last_pw, PASS_SECRET) == 0);
	CHECK(strcmp(B.last_access, ACCESS_TOK) == 0);
	CHECK(B.ev_provisioned == 1);
	/* The held JSON is gone from the lent workspace once committed. */
	CHECK(!contains_secret(B.ws, sizeof(B.ws)));
	CHECK(!contains_secret((const uint8_t *)B.logbuf, B.loglen));
	provision(WIFI_OK); /* the session is consumed */
	CHECK(status_is(phone_recv(), "error_pairing_confirm_required"));
	mgls_disconnected(&B.s);
	CHECK(B.returned_wiped && B.cancels == 0);
	printf("join: wifi_connecting -> (busy meanwhile) -> wifi_connected -> commit -> auth_ok; held JSON wiped\n");
}

static void test_join_failure_then_retry(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.join_result = -3;
	phone_pair(true);
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	pump(6);
	CHECK(status_is(phone_recv(), "wifi_failed"));
	CHECK(B.commits == 0 && mgls_session_active(&B.s));
	CHECK(!contains_secret(B.ws, sizeof(B.ws)));
	B.join_result = MGLS_OK;
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	pump(6);
	CHECK(status_is(phone_recv(), "wifi_connected"));
	CHECK(status_is(phone_recv(), "auth_ok"));
	CHECK(B.commits == 1);
	mgls_disconnected(&B.s);
	printf("join failure: wifi_failed, nothing stored, held JSON wiped, retry on the same session\n");
}

static void test_join_timeout_and_start_refusal(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.join_after = 1000000;
	phone_pair(true);
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	for (int i = 0; i < 50 && P.count == 0; i++) {
		B.now += 1000;
		mgls_poll(&B.s, B.now);
	}
	CHECK(status_is(phone_recv(), "wifi_failed"));
	CHECK(B.cancels == 1 && B.commits == 0);
	B.join_start_result = -1;
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_failed"));
	CHECK(B.commits == 0);
	mgls_disconnected(&B.s);
	printf("join timeout (%u ms): wifi_failed + cancel; a refused start: wifi_failed at once\n",
	       (unsigned)MGLS_WIFI_JOIN_MS);
}

static void test_disconnect_during_join(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.join_after = 1000;
	phone_pair(true);
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	int polled = B.join_polls;
	mgls_disconnected(&B.s);
	CHECK(B.cancels == 1 && B.commits == 0 && B.returned_wiped);
	pump(5);
	CHECK(B.join_polls == polled); /* never polled after the cancel */
	printf("disconnect during the join: cancel, no commit, workspace back wiped\n");
}

static void test_unconfirmed_and_plaintext(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	mgls_connected(&B.s, B.now);
	mgls_mtu_changed(&B.s, 185);
	phone_write("{\"action\":\"wifi_scan\"}");
	CHECK(strcmp(take(), "error_encryption_required") == 0);
	mgls_disconnected(&B.s);
	phone_pair(false); /* the prompt is up, not confirmed */
	phone_send_encrypted("{\"action\":\"wifi_scan\"}");
	CHECK(status_is(phone_recv(), "error_pairing_confirm_required"));
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "error_pairing_confirm_required"));
	CHECK(B.scans_started == 0 && B.validates == 0 && B.joins_started == 0 && B.commits == 0);
	mgls_disconnected(&B.s);
	printf("unconfirmed: wifi_scan / provision_v2 refused; plaintext wifi_scan needs encryption\n");
}

static void test_scan_results(void)
{
	static const char *const names[] = {"good", "bad UTF-8", "oversize", "not an array", "failed", "never",
					    "control char", "largest (1024 B)", "overlong UTF-8"};
	for (int mode = 0; mode <= 8; mode++) {
		board_init(MGLS_WIFI_OPTIONAL, true, true, true);
		B.scan_result_mode = mode;
		B.scan_after = 10; /* still queued when the repeat comes */
		phone_pair(true);
		if (mode == 7) {
			mgls_mtu_changed(&B.s, 23); /* the most chunks: 17 B each */
		}
		P.max_notify = 0;
		phone_send_encrypted("{\"action\":\"wifi_scan\"}");
		phone_send_encrypted("{\"action\":\"wifi_scan\"}"); /* a repeat while queued: one answer */
		for (int i = 0; i < 40 && P.count == 0; i++) {
			B.now += 1000;
			mgls_poll(&B.s, B.now);
		}
		const char *r = phone_recv();
		char expect[2200];
		if (mode == 0 || mode == 7) {
			snprintf(expect, sizeof(expect), "{\"type\":\"wifi_scan_result\",\"networks\":%s}", B.scan_json);
		} else {
			snprintf(expect, sizeof(expect), "{\"type\":\"wifi_scan_result\",\"networks\":[]}");
		}
		CHECK(r != NULL && strcmp(r, expect) == 0);
		CHECK(phone_recv() == NULL);
		CHECK(B.scans_started == 1);
		CHECK(mode == 5 ? B.cancels == 1 : B.cancels == 0);
		CHECK(P.max_notify <= (mode == 7 ? 20u : 182u));
		mgls_disconnected(&B.s);
		CHECK(B.returned_wiped);
		printf("scan %-17s -> %s\n", names[mode], mode == 0 || mode == 7 ? "forwarded, sealed" : "empty list");
	}
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.scan_start_result = -2;
	phone_pair(true);
	phone_send_encrypted("{\"action\":\"wifi_scan\"}");
	CHECK(strcmp(phone_recv(), "{\"type\":\"wifi_scan_result\",\"networks\":[]}") == 0);
	mgls_disconnected(&B.s);
	board_init(MGLS_WIFI_OPTIONAL, true, false, true);
	phone_pair(true);
	phone_send_encrypted("{\"action\":\"wifi_scan\"}");
	CHECK(strcmp(phone_recv(), "{\"type\":\"wifi_scan_result\",\"networks\":[]}") == 0);
	mgls_disconnected(&B.s);
	printf("scan start refused / no scan hook -> empty list\n");
}

static void test_scan_cancel_paths(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.scan_after = 1000;
	phone_pair(true);
	phone_send_encrypted("{\"action\":\"wifi_scan\"}");
	pump(3);
	mgls_disconnected(&B.s);
	CHECK(B.cancels == 1 && B.returned_wiped);
	/* A provision_v2 with Wi-Fi drops a scan still queued. */
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.scan_after = 1000;
	phone_pair(true);
	phone_send_encrypted("{\"action\":\"wifi_scan\"}");
	pump(3);
	provision(WIFI_OK);
	CHECK(B.cancels == 1);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	pump(6);
	CHECK(status_is(phone_recv(), "wifi_connected"));
	CHECK(status_is(phone_recv(), "auth_ok"));
	CHECK(B.scan_polls < 1000);
	/* A new hello on the connection ends the session and its scan. */
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.scan_after = 1000;
	phone_pair(true);
	phone_send_encrypted("{\"action\":\"wifi_scan\"}");
	pump(3);
	mgls_disconnected(&B.s);
	CHECK(B.cancels == 1);
	/* A token-only provision while a scan is queued: the session is consumed; the scan's answer never goes out. */
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.scan_after = 5;
	phone_pair(true);
	phone_send_encrypted("{\"action\":\"wifi_scan\"}");
	provision("");
	CHECK(status_is(phone_recv(), "auth_ok"));
	pump(20);
	CHECK(phone_recv() == NULL && B.cancels == 1);
	mgls_disconnected(&B.s);
	printf("scan cancelled by disconnect, by a Wi-Fi provision, by session end, by a consumed session\n");
}

static void test_commit_failure_wifi(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	B.commit_fail = 1;
	phone_pair(true);
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	pump(6);
	CHECK(status_is(phone_recv(), "wifi_connected"));
	CHECK(status_is(phone_recv(), "error_storage"));
	CHECK(B.commits == 1 && B.ev_storage_failed == 1 && B.ev_provisioned == 0);
	CHECK(!contains_secret(B.ws, sizeof(B.ws)));
	mgls_disconnected(&B.s);
	printf("commit failure after the join: error_storage, old set kept, held JSON wiped\n");
}

#if defined(GIGA_TEST_WRAP_DERIVE)
/* Fault fixture (test binary only, linked with -Wl,--wrap=mgtp_derive_key; the
 * call crosses translation units: sdk_link_setup.c -> sdk_token_proof.c, as in
 * the firmware): the token proof key derivation fails once armed. */
#include "mg_token_proof.h"
static int derive_fail, derive_calls;
int __real_mgtp_derive_key(const char *access, size_t access_len, const char *node_id, size_t node_id_len,
			   uint8_t k[32]);
int __wrap_mgtp_derive_key(const char *access, size_t access_len, const char *node_id, size_t node_id_len,
			   uint8_t k[32])
{
	derive_calls++;
	if (derive_fail) {
		memset(k, 0, 32);
		return -1;
	}
	return __real_mgtp_derive_key(access, access_len, node_id, node_id_len, k);
}

/* K cannot be derived after a successful join: the commit hook never runs, so
 * the board's barrier must be released by wifi_cancel (the network worker would
 * otherwise wait forever in Ready). error_storage, nothing stored, held pair and
 * Wi-Fi wiped; the success path still never cancels. */
static void test_derive_failure_after_join(void)
{
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	derive_fail = 1;
	derive_calls = 0;
	phone_pair(true);
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	CHECK(B.joins_started == 1 && B.cancels == 0);
	pump(6);
	CHECK(status_is(phone_recv(), "wifi_connected"));
	CHECK(status_is(phone_recv(), "error_storage"));
	CHECK(derive_calls == 1);
	CHECK(B.commits == 0 && B.ev_storage_failed == 1 && B.ev_provisioned == 0); /* the stored pair untouched */
	CHECK(B.cancels == 1);                                                         /* the barrier is released */
	CHECK(!contains_secret(B.ws, sizeof(B.ws)));
	CHECK(!contains_secret((const uint8_t *)B.logbuf, B.loglen));
	pump(5);
	CHECK(B.cancels == 1 && B.join_polls <= 6); /* the join is not polled again */
	mgls_disconnected(&B.s);
	CHECK(B.cancels == 1 && B.returned_wiped);
	/* Unarmed, the same flow commits and never cancels (the success path is unchanged). */
	derive_fail = 0;
	board_init(MGLS_WIFI_OPTIONAL, true, true, true);
	phone_pair(true);
	provision(WIFI_OK);
	CHECK(status_is(phone_recv(), "wifi_connecting"));
	pump(6);
	CHECK(status_is(phone_recv(), "wifi_connected"));
	CHECK(status_is(phone_recv(), "auth_ok"));
	CHECK(B.commits == 1 && B.cancels == 0);
	mgls_disconnected(&B.s);
	CHECK(B.cancels == 0);
	printf("key derivation failure after the join: error_storage, nothing stored, wifi_cancel releases the board\n");
}
#endif

static void test_sizes(void)
{
	printf("workspace %zu B (TX %u, RX %u, hold %u); encrypted scan plaintext max %u B\n", sizeof(mgls_workspace_t),
	       (unsigned)MGLS_TX_CAP, (unsigned)MGLS_RX_CAP, (unsigned)sizeof(((mgls_workspace_t *)0)->hold),
	       (unsigned)MGLS__SCAN_PT_MAX);
	CHECK(MGLS_TX_CAP < 65536 && MGLS__ENC_PT_CAP >= MGLS__SCAN_PT_MAX);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	CHECK(mglsc_init(host_rng, NULL) == 0);
	test_sizes();
	test_none_mode_unchanged();
	test_device_info_optional();
	test_optional_token_only();
	test_optional_validate_commit_no_join();
	test_validate_refusal_then_retry();
	test_field_checks();
	test_decoded_values();
	test_join_success_busy_and_wipe();
	test_join_failure_then_retry();
	test_join_timeout_and_start_refusal();
	test_disconnect_during_join();
	test_unconfirmed_and_plaintext();
	test_scan_results();
	test_scan_cancel_paths();
	test_commit_failure_wifi();
#if defined(GIGA_TEST_WRAP_DERIVE)
	test_derive_failure_after_join();
#endif
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
