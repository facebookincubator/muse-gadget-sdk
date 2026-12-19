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
 * The gadget's Wi-Fi record, its two-copy store, the backoff and the scan list (mg_wifi_core.h). Calls into one
 * store must be serialized by the caller (they share the scratch copies below).
 */
#include <string.h>

#include "mg_wifi_core.h"

#ifndef MG_PSRAM_BSS
#define MG_PSRAM_BSS   /* the board build places these in PSRAM (the component's CMakeLists): no DMA reads them */
#endif
static mgw_flash_t s_buf MG_PSRAM_BSS, s_back MG_PSRAM_BSS;

/* Version 1: one network; its record is version 8's up to channel. */
typedef struct {
	uint8_t flags;
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	char username[MGW_USER_MAX + 1];
	char api_url[MGW_URL_MAX + 1];
	char api_url_v2[MGW_URL_MAX + 1];
	char noise_host[MGW_URL_MAX + 1];
	uint8_t bssid[6];
	uint8_t channel;
} mgw_rec_v1_t;
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	mgw_rec_v1_t rec;
	uint32_t crc;
} mgw_flash_v1_t;
_Static_assert(offsetof(mgw_rec_t, channel) == offsetof(mgw_rec_v1_t, channel), "version 8 extends version 1");
_Static_assert(sizeof(mgw_flash_v1_t) <= sizeof(mgw_flash_t), "a version 1 copy reads within a version 8 read");

/* Version 2: up to eight networks, no kinds; its record is version 8's up to auth. */
typedef struct {
	mgw_rec_v1_t v1;
	uint8_t hidden;
	uint8_t others_n;
	mgw_net_t others[MGW_KNOWN_MAX - 1];
} mgw_rec_v2_t;
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	mgw_rec_v2_t rec;
	uint32_t crc;
} mgw_flash_v2_t;
_Static_assert(offsetof(mgw_rec_t, auth) == sizeof(mgw_rec_v2_t), "version 3 extends version 2");
_Static_assert(sizeof(mgw_flash_v2_t) <= sizeof(mgw_flash_t), "a version 2 copy reads within a version 8 read");

/* Version 3: each network's kind, no node id; its record is version 8's up to node_id. */
typedef struct {
	mgw_rec_v2_t v2;
	uint8_t auth[MGW_KNOWN_MAX];
} mgw_rec_v3_t;
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	mgw_rec_v3_t rec;
	uint32_t crc;
} mgw_flash_v3_t;
_Static_assert(offsetof(mgw_rec_t, node_id) == sizeof(mgw_rec_v3_t), "version 4 extends version 3");
_Static_assert(sizeof(mgw_flash_v3_t) <= sizeof(mgw_flash_t), "a version 3 copy reads within a version 8 read");

/* Version 4: a node id of up to 31 bytes (one short of the longest), no preferred VM. */
#define MGW_NODE_MAX_V5 31
typedef struct {
	mgw_rec_v3_t v3;
	char node_id[MGW_NODE_MAX_V5 + 1];
} mgw_rec_v4_t;
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	mgw_rec_v4_t rec;
	uint32_t crc;
} mgw_flash_v4_t;
_Static_assert(offsetof(mgw_rec_t, node_id) == offsetof(mgw_rec_v4_t, node_id),
	       "version 8's node id where version 4's is");
_Static_assert(sizeof(mgw_flash_v4_t) <= sizeof(mgw_flash_t), "a version 4 copy reads within a version 8 read");

/* Version 5: version 4's and the preferred VM. */
typedef struct {
	mgw_rec_v4_t v4;
	char preferred_vm[MGW_VM_ID_MAX + 1];
} mgw_rec_v5_t;
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	mgw_rec_v5_t rec;
	uint32_t crc;
} mgw_flash_v5_t;
_Static_assert(sizeof(mgw_flash_v5_t) <= sizeof(mgw_flash_t), "a version 5 copy reads within a version 8 read");

_Static_assert(sizeof(mgw_flash_t) <= 4096, "a copy fits its 4 KiB sector");

/* Version 7: this one's record up to trial_owed. */
typedef struct {
	uint8_t rec[offsetof(mgw_rec_t, trial_owed)];
} mgw_rec_v7_t;
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	mgw_rec_v7_t rec;
	uint32_t crc;
} mgw_flash_v7_t;
_Static_assert(offsetof(mgw_flash_v7_t, rec) == offsetof(mgw_flash_t, rec), "version 7's record where version 8's is");
_Static_assert(sizeof(mgw_flash_v7_t) <= sizeof(mgw_flash_t), "a version 7 copy reads within a version 8 read");

/* Version 6: this one's record up to trial. */
typedef struct {
	uint8_t rec[offsetof(mgw_rec_t, trial)];
} mgw_rec_v6_t;
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	mgw_rec_v6_t rec;
	uint32_t crc;
} mgw_flash_v6_t;
_Static_assert(offsetof(mgw_flash_v6_t, rec) == offsetof(mgw_flash_t, rec), "version 6's record where version 8's is");
_Static_assert(sizeof(mgw_flash_v6_t) <= sizeof(mgw_flash_t), "a version 6 copy reads within a version 8 read");

uint32_t mgw_crc32(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint32_t c = 0xFFFFFFFFu;
	while (len--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
		}
	}
	return ~c;
}

static bool terminated(const char *s, size_t cap)
{
	return memchr(s, 0, cap) != NULL;
}

static bool strings_ok(const mgw_rec_v1_t *x)
{
	return terminated(x->ssid, sizeof(x->ssid)) && terminated(x->pass, sizeof(x->pass)) &&
	       terminated(x->username, sizeof(x->username)) && terminated(x->api_url, sizeof(x->api_url)) &&
	       terminated(x->api_url_v2, sizeof(x->api_url_v2)) && terminated(x->noise_host, sizeof(x->noise_host));
}

static bool others_ok(const mgw_net_t *others, uint8_t n)
{
	if (n > MGW_KNOWN_MAX - 1) {
		return false;
	}
	for (int i = 0; i < n; i++) {
		if (!terminated(others[i].ssid, sizeof(others[i].ssid)) || !terminated(others[i].pass, sizeof(others[i].pass))) {
			return false;
		}
	}
	return true;
}

static bool auth_ok(const uint8_t *auth)
{
	for (int i = 0; i < MGW_KNOWN_MAX; i++) {
		if (auth[i] >= MGW_AUTH_UNSUPPORTED) {
			return false;
		}
	}
	return true;
}

/* No trial: the fields versions 7 and 8 added, zero. */
static void no_trial(mgw_flash_t *r)
{
	memset(&r->rec.trial, 0, sizeof(r->rec) - offsetof(mgw_rec_t, trial));
}

/* A valid copy of any version; an older one is converted in place (the fields it lacks zero). */
static bool valid(mgw_flash_t *r)
{
	if (r->magic != MGW_MAGIC) {
		return false;
	}
	if (r->version == 1) {
		mgw_flash_v1_t *o = (mgw_flash_v1_t *)r;
		if (o->len != sizeof(*o) || o->crc != mgw_crc32(o, offsetof(mgw_flash_v1_t, crc)) || !strings_ok(&o->rec)) {
			return false;
		}
		memset(&r->rec.hidden, 0, sizeof(r->rec) - offsetof(mgw_rec_t, hidden));
		return true;
	}
	if (r->version == 2) {
		mgw_flash_v2_t *o = (mgw_flash_v2_t *)r;
		if (o->len != sizeof(*o) || o->crc != mgw_crc32(o, offsetof(mgw_flash_v2_t, crc)) || !strings_ok(&o->rec.v1) ||
		    !others_ok(o->rec.others, o->rec.others_n)) {
			return false;
		}
		memset(r->rec.auth, 0, sizeof(r->rec.auth));
		memset(r->rec.node_id, 0, sizeof(r->rec.node_id));
		memset(r->rec.preferred_vm, 0, sizeof(r->rec.preferred_vm));
		no_trial(r);
		return true;
	}
	const mgw_rec_t *x = &r->rec;
	if (r->version == 3) {
		mgw_flash_v3_t *o = (mgw_flash_v3_t *)r;
		if (o->len != sizeof(*o) || o->crc != mgw_crc32(o, offsetof(mgw_flash_v3_t, crc)) ||
		    !strings_ok(&o->rec.v2.v1) || !others_ok(o->rec.v2.others, o->rec.v2.others_n) || !auth_ok(o->rec.auth)) {
			return false;
		}
		memset(r->rec.node_id, 0, sizeof(r->rec.node_id));
		memset(r->rec.preferred_vm, 0, sizeof(r->rec.preferred_vm));
		no_trial(r);
		return true;
	}
	if (r->version == 4) {
		mgw_flash_v4_t *o = (mgw_flash_v4_t *)r;
		if (o->len != sizeof(*o) || o->crc != mgw_crc32(o, offsetof(mgw_flash_v4_t, crc)) ||
		    !strings_ok(&o->rec.v3.v2.v1) || !others_ok(o->rec.v3.v2.others, o->rec.v3.v2.others_n) ||
		    !auth_ok(o->rec.v3.auth) || !terminated(o->rec.node_id, sizeof(o->rec.node_id))) {
			return false;
		}
		r->rec.node_id[MGW_NODE_MAX] = 0;   /* the byte version 4 didn't have (its crc's) */
		memset(r->rec.preferred_vm, 0, sizeof(r->rec.preferred_vm));
		no_trial(r);
		return true;
	}
	if (r->version == 5) {
		mgw_flash_v5_t *o = (mgw_flash_v5_t *)r;
		if (o->len != sizeof(*o) || o->crc != mgw_crc32(o, offsetof(mgw_flash_v5_t, crc)) ||
		    !strings_ok(&o->rec.v4.v3.v2.v1) || !others_ok(o->rec.v4.v3.v2.others, o->rec.v4.v3.v2.others_n) ||
		    !auth_ok(o->rec.v4.v3.auth) || !terminated(o->rec.v4.node_id, sizeof(o->rec.v4.node_id)) ||
		    !terminated(o->rec.preferred_vm, sizeof(o->rec.preferred_vm))) {
			return false;
		}
		char vm[MGW_VM_ID_MAX + 1];   /* the preferred VM moves one byte on, past the longer node id */
		memcpy(vm, o->rec.preferred_vm, sizeof(vm));
		r->rec.node_id[MGW_NODE_MAX] = 0;
		memcpy(r->rec.preferred_vm, vm, sizeof(vm));
		memset(vm, 0, sizeof(vm));
		no_trial(r);
		return true;
	}
	if (r->version == 6) {
		mgw_flash_v6_t *o = (mgw_flash_v6_t *)r;
		if (o->len != sizeof(*o) || o->crc != mgw_crc32(o, offsetof(mgw_flash_v6_t, crc))) {
			return false;
		}
		no_trial(r);   /* its crc too */
	} else if (r->version == 7) {
		mgw_flash_v7_t *o = (mgw_flash_v7_t *)r;
		if (o->len != sizeof(*o) || o->crc != mgw_crc32(o, offsetof(mgw_flash_v7_t, crc))) {
			return false;
		}
		/* its crc too: none owed */
		memset(&r->rec.trial_owed, 0, sizeof(r->rec) - offsetof(mgw_rec_t, trial_owed));
	} else if (r->len != sizeof(*r) || r->version != MGW_VERSION ||
		   r->crc != mgw_crc32(r, offsetof(mgw_flash_t, crc))) {
		return false;
	}
	return strings_ok((const mgw_rec_v1_t *)x) && others_ok(x->others, x->others_n) && auth_ok(x->auth) &&
	       terminated(x->node_id, sizeof(x->node_id)) && terminated(x->preferred_vm, sizeof(x->preferred_vm)) &&
	       x->trial <= 1 && terminated(x->trial_ssid, sizeof(x->trial_ssid)) && x->before_n <= MGW_KNOWN_MAX &&
	       (!x->before_n || others_ok(x->before, x->before_n - 1)) &&
	       (!x->before_n || others_ok(&x->before[x->before_n - 1], 1)) && auth_ok(x->before_auth) &&
	       x->trial_owed <= x->trial;
}

static void wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;
	while (n--) {
		*v++ = 0;
	}
}

/* Picks the newest valid copy: st->cur and st->seq, its record left in s_buf (the caller wipes it). 0 found, 1 none,
 * < 0 a read error (as none). st->partial: a copy couldn't be read. */
static int scan(mgw_store_t *st)
{
	const mgw_flash_ops_t *f = st->f;
	uint32_t seq[2] = {0, 0};
	bool ok[2] = {false, false};
	int err = 0;

	st->cur = -1;
	st->prev = -1;
	st->partial = false;
	st->seq = 0;
	for (int i = 0; i < 2; i++) {
		if (f->read(f->ctx, f->addr[i], &s_buf, sizeof(s_buf)) != 0) {
			err = -1;
			continue;
		}
		ok[i] = valid(&s_buf);
		seq[i] = s_buf.seq;
	}
	if (ok[0] && ok[1]) {
		st->cur = (int32_t)(seq[1] - seq[0]) > 0 ? 1 : 0;
	} else if (ok[0] || ok[1]) {
		st->cur = ok[0] ? 0 : 1;
	}
	if (st->cur >= 0) {
		if (f->read(f->ctx, f->addr[st->cur], &s_buf, sizeof(s_buf)) == 0 && valid(&s_buf)) {
			st->seq = s_buf.seq;
		} else {
			st->cur = -1;
			err = -1;   /* the chosen copy didn't read back: unknown, not empty */
		}
	}
	st->partial = err != 0;
	return st->cur >= 0 ? 0 : err ? err : 1;
}

int mgw_store_load(mgw_store_t *st, const mgw_flash_ops_t *f, mgw_rec_t *out)
{
	st->f = f;
	memset(out, 0, sizeof(*out));
	int rc = scan(st);
	if (st->cur >= 0) {
		*out = s_buf.rec;
	}
	wipe(&s_buf, sizeof(s_buf));
	return rc;
}

/* A copy holds no record: its record's bytes read back all erased or all zeros (a zeroed copy is no valid record). */
static bool copy_clean(const mgw_flash_ops_t *f, uint32_t addr)
{
	bool ff = true, zero = true;
	if (f->read(f->ctx, addr, &s_back, sizeof(s_back)) != 0) {
		return false;
	}
	const uint8_t *b = (const uint8_t *)&s_back;
	for (size_t i = 0; i < sizeof(s_back); i++) {
		ff = ff && b[i] == 0xFF;
		zero = zero && b[i] == 0;
	}
	wipe(&s_back, sizeof(s_back));
	return ff || zero;
}

/* A copy cleared: erased, read back (an erase's result isn't taken: the Beken SDK's reports success unchecked), and
 * programmed to zeros, which need no erase, when anything of a record is left, read back again; one already clean
 * isn't touched. 0 once it reads back clean. */
static int copy_clear(const mgw_flash_ops_t *f, uint32_t addr)
{
	if (copy_clean(f, addr)) {
		return 0;   /* nothing there: no erase */
	}
	(void)f->erase(f->ctx, addr);
	if (copy_clean(f, addr)) {
		return 0;
	}
	memset(&s_buf, 0, sizeof(s_buf));
	(void)f->write(f->ctx, addr, &s_buf, sizeof(s_buf));
	return copy_clean(f, addr) ? 0 : -1;
}

int mgw_store_save(mgw_store_t *st, const mgw_rec_t *r)
{
	const mgw_flash_ops_t *f = st->f;
	if (st->partial) {
		(void)scan(st);   /* a copy that couldn't be read may be the newest: both read again first */
		wipe(&s_buf, sizeof(s_buf));
		if (st->partial) {
			return -1;
		}
	}
	int t = st->cur < 0 ? 0 : !st->cur;
	int rc = 0;

	memset(&s_buf, 0, sizeof(s_buf));
	s_buf.magic = MGW_MAGIC;
	s_buf.seq = st->seq + 1;
	s_buf.len = sizeof(s_buf);
	s_buf.version = MGW_VERSION;
	s_buf.rec = *r;
	s_buf.crc = mgw_crc32(&s_buf, offsetof(mgw_flash_t, crc));
	if (f->erase(f->ctx, f->addr[t]) != 0 || f->write(f->ctx, f->addr[t], &s_buf, sizeof(s_buf)) != 0) {
		rc = -1;
	} else if (f->read(f->ctx, f->addr[t], &s_back, sizeof(s_back)) != 0 || memcmp(&s_back, &s_buf, sizeof(s_buf))) {
		rc = -2;
	}
	if (rc == 0) {
		st->prev = st->cur;
		st->cur = (int8_t)t;
		st->seq = s_buf.seq;
	} else {
		(void)f->erase(f->ctx, f->addr[t]);   /* never leave a half record that a later load could take */
	}
	wipe(&s_buf, sizeof(s_buf));
	wipe(&s_back, sizeof(s_back));
	return rc;
}

int mgw_store_undo(mgw_store_t *st)
{
	const mgw_flash_ops_t *f = st->f;
	if (st->cur < 0) {
		return 0;
	}
	if (copy_clear(f, f->addr[st->cur]) != 0) {
		return -1;   /* the saved record may still be there: it stays current */
	}
	st->cur = st->prev;
	st->prev = -1;
	if (st->cur < 0) {
		st->seq = 0;
	} else if (f->read(f->ctx, f->addr[st->cur], &s_buf, sizeof(s_buf)) == 0 && valid(&s_buf)) {
		st->seq = s_buf.seq;
	} else {
		st->cur = -1;
	}
	wipe(&s_buf, sizeof(s_buf));
	return 0;
}

int mgw_store_erase(mgw_store_t *st)
{
	const mgw_flash_ops_t *f = st->f;
	int a = copy_clear(f, f->addr[0]), b = copy_clear(f, f->addr[1]);
	if (a || b) {
		(void)scan(st);   /* what's left decides: a later save numbers above it (or waits until both read) */
		wipe(&s_buf, sizeof(s_buf));
		return -1;
	}
	st->cur = -1;
	st->prev = -1;
	st->partial = false;
	st->seq = 0;
	return 0;
}

bool mgw_ssid_ok(const char *ssid)
{
	size_t n = ssid ? strlen(ssid) : 0;
	return n >= 1 && n <= MGW_SSID_MAX;
}

bool mgw_pass_ok(const char *pass)
{
	size_t n = pass ? strlen(pass) : 0;
	if (n == 64) {
		for (size_t i = 0; i < n; i++) {
			char c = pass[i];
			if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
				return false;
			}
		}
		return true;
	}
	return n == 0 || (n >= 8 && n <= 63);
}

bool mgw_pass_ok_for(int auth, const char *pass)
{
	size_t n = pass ? strlen(pass) : 0;
	return auth == MGW_AUTH_SAE ? n >= 1 && n <= MGW_PASS_MAX : mgw_pass_ok(pass);
}

int mgw_auth_from_name(const char *name)
{
	static const char *const names[] = {"open", "owe", "psk", "sae"};
	if (!name) {
		return MGW_AUTH_UNKNOWN;
	}
	for (int i = 0; i < 4; i++) {
		if (!strcmp(name, names[i])) {
			return MGW_AUTH_OPEN + i;
		}
	}
	return MGW_AUTH_UNSUPPORTED;
}

bool mgw_auth_fits(int auth, const char *pass)
{
	bool have = pass && pass[0];
	switch (auth) {
	case MGW_AUTH_UNKNOWN:
		return true;
	case MGW_AUTH_OPEN:
	case MGW_AUTH_OWE:
		return !have;
	case MGW_AUTH_PSK:
	case MGW_AUTH_SAE:
		return have;
	default:
		return false;
	}
}

int mgw_auth_floor(int auth, const char *pass)
{
	return auth == MGW_AUTH_UNKNOWN && pass && pass[0] ? MGW_AUTH_PSK : auth;
}

/* ---- what scans heard ---- */

void mgw_heard_add(mgw_heard_t *h, const char *ssid, uint8_t kind)
{
	if (!ssid || !ssid[0] || !kind) {
		return;
	}
	uint32_t crc = mgw_crc32(ssid, strlen(ssid)) | 1u;   /* never 0: 0 marks a free entry */
	int at = -1, old = 0;
	for (int i = 0; i < MGW_HEARD_MAX; i++) {
		if (h->e[i].crc == crc) {
			at = i;
			break;
		}
		if (h->e[i].used < h->e[old].used) {
			old = i;
		}
	}
	if (at < 0) {
		at = old;   /* a free entry (used 0) or the least recent */
		h->e[at].crc = crc;
		h->e[at].kinds = 0;
	}
	h->e[at].kinds |= kind;
	h->e[at].used = ++h->clock ? h->clock : ++h->clock;
}

uint8_t mgw_heard_kinds(const mgw_heard_t *h, const char *ssid)
{
	if (!ssid || !ssid[0]) {
		return 0;
	}
	uint32_t crc = mgw_crc32(ssid, strlen(ssid)) | 1u;
	for (int i = 0; i < MGW_HEARD_MAX; i++) {
		if (h->e[i].crc == crc) {
			return h->e[i].kinds;
		}
	}
	return 0;
}

bool mgw_heard_sae_only(uint8_t kinds)
{
	return (kinds & MGW_HEARD_SAE) && !(kinds & MGW_HEARD_PSK);
}

static int keep_index(const char *ssid, const char *const *keep, int nkeep)
{
	for (int k = 0; k < nkeep; k++) {
		if (keep[k] && !strcmp(keep[k], ssid)) {
			return k;
		}
	}
	return -1;
}

void mgw_heard_scan(mgw_heard_t *h, mgw_heard_get_fn get, void *ctx, int n, const char *const *keep, int nkeep)
{
	uint8_t was[MGW_HEARD_KEEP], cur[MGW_HEARD_KEEP];
	const char *ssid, *other;
	uint8_t kind, more;
	nkeep = nkeep < MGW_HEARD_KEEP ? nkeep : MGW_HEARD_KEEP;
	for (int k = 0; k < nkeep; k++) {
		was[k] = keep[k] ? mgw_heard_kinds(h, keep[k]) : 0;
		cur[k] = 0;
	}
	for (int i = 0; i < n; i++) {
		if (!get(ctx, i, &ssid, &kind) || !ssid || !ssid[0]) {
			continue;
		}
		int k = keep_index(ssid, keep, nkeep);
		if (k >= 0) {
			cur[k] |= kind;   /* every one of them, however long the scan */
			continue;
		}
		if (i >= MGW_HEARD_SCAN_MAX) {
			continue;
		}
		bool first = true;
		for (int j = 0; j < i && first; j++) {
			first = !(get(ctx, j, &other, &more) && other && !strcmp(other, ssid));
		}
		if (!first) {
			continue;   /* its name went in with its first access point */
		}
		for (int j = i + 1; j < n && j < MGW_HEARD_SCAN_MAX; j++) {
			if (get(ctx, j, &other, &more) && other && !strcmp(other, ssid)) {
				kind |= more;
			}
		}
		mgw_heard_add(h, ssid, kind);
	}
	for (int k = 0; k < nkeep; k++) {
		if (keep[k] && (was[k] | cur[k])) {
			mgw_heard_add(h, keep[k], was[k] | cur[k]);
		}
	}
}

void mgw_scan_secure(struct mgw_ap *aps, int n, const mgw_heard_t *h, mgw_heard_get_fn get, void *ctx, int total)
{
	const char *ssid;
	uint8_t kind;
	for (int a = 0; a < n; a++) {
		bool secure = aps[a].secure || (mgw_heard_kinds(h, aps[a].ssid) & (MGW_HEARD_PSK | MGW_HEARD_SAE));
		for (int i = 0; i < total && !secure; i++) {
			secure = get(ctx, i, &ssid, &kind) && ssid && !strcmp(ssid, aps[a].ssid) &&
				 (kind & (MGW_HEARD_PSK | MGW_HEARD_SAE));
		}
		aps[a].secure = secure;
	}
}

int mgw_kind_for(int saved, const char *pass, uint8_t heard)
{
	if (pass && pass[0]) {
		if (saved == MGW_AUTH_PSK || saved == MGW_AUTH_SAE) {
			return saved;
		}
		return mgw_heard_sae_only(heard) ? MGW_AUTH_SAE : MGW_AUTH_PSK;
	}
	if (saved == MGW_AUTH_PSK || saved == MGW_AUTH_SAE) {
		return MGW_KIND_SECURED;
	}
	if (saved == MGW_AUTH_OWE) {
		return MGW_AUTH_OWE;   /* saved as OWE: stays OWE, whatever open access point has its name */
	}
	if (!heard) {
		return MGW_KIND_NOT_HEARD;
	}
	return heard == MGW_HEARD_OPEN ? MGW_AUTH_OPEN : MGW_KIND_SECURED;
}

/* ---- the saved networks ---- */

int mgw_known_count(const mgw_rec_t *r)
{
	return (r->flags & MGW_F_NETWORK) ? 1 + r->others_n : 0;
}

bool mgw_known_get(const mgw_rec_t *r, int i, mgw_net_t *out)
{
	if (i < 0 || i >= mgw_known_count(r)) {
		return false;
	}
	if (i == 0) {
		memset(out, 0, sizeof(*out));
		memcpy(out->ssid, r->ssid, sizeof(out->ssid));
		memcpy(out->pass, r->pass, sizeof(out->pass));
		out->hidden = r->hidden;
	} else {
		*out = r->others[i - 1];
	}
	return true;
}

int mgw_known_auth(const mgw_rec_t *r, int i)
{
	return i >= 0 && i < mgw_known_count(r) ? r->auth[i] : MGW_AUTH_UNKNOWN;
}

int mgw_known_find(const mgw_rec_t *r, const char *ssid)
{
	int n = mgw_known_count(r);
	if (!ssid) {
		return -1;
	}
	if (n && !strcmp(r->ssid, ssid)) {
		return 0;
	}
	for (int i = 1; i < n; i++) {
		if (!strcmp(r->others[i - 1].ssid, ssid)) {
			return i;
		}
	}
	return -1;
}

int mgw_known_kind(const mgw_rec_t *r, const char *ssid)
{
	mgw_net_t n;
	int k = mgw_known_find(r, ssid);
	int kind = k >= 0 && mgw_known_get(r, k, &n) ? mgw_auth_floor(mgw_known_auth(r, k), n.pass) : MGW_AUTH_UNKNOWN;
	memset(&n, 0, sizeof(n));
	return kind;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
	size_t n = src ? strlen(src) : 0;
	if (n >= cap) {
		n = cap - 1;
	}
	memset(dst, 0, cap);
	if (n) {
		memcpy(dst, src, n);
	}
}

/* One saved network and its kind, while the list is rebuilt. */
typedef struct {
	mgw_net_t net;
	uint8_t auth;
} entry_t;

/* Writes the list back into r: list[0] first, the rest others[]. */
static void put_list(mgw_rec_t *r, const entry_t *list, int n, bool first_changed)
{
	if (n > MGW_KNOWN_MAX) {
		n = MGW_KNOWN_MAX;
	}
	wipe(r->ssid, sizeof(r->ssid));
	wipe(r->pass, sizeof(r->pass));
	wipe(r->others, sizeof(r->others));
	memset(r->auth, 0, sizeof(r->auth));
	r->hidden = 0;
	r->others_n = 0;
	if (first_changed) {
		memset(r->bssid, 0, sizeof(r->bssid));
		r->channel = 0;   /* the hint was the old first's */
	}
	if (!n) {
		r->flags &= (uint8_t)~MGW_F_NETWORK;
		return;
	}
	r->flags |= MGW_F_NETWORK;
	memcpy(r->ssid, list[0].net.ssid, sizeof(r->ssid));
	memcpy(r->pass, list[0].net.pass, sizeof(r->pass));
	r->hidden = list[0].net.hidden;
	for (int i = 0; i < n; i++) {
		if (i) {
			r->others[i - 1] = list[i].net;
		}
		r->auth[i] = list[i].auth;
	}
	r->others_n = (uint8_t)(n - 1);
}

static entry_t s_list[MGW_KNOWN_MAX + 1] MG_PSRAM_BSS;

static bool entry_get(const mgw_rec_t *r, int i, entry_t *e)
{
	e->auth = (uint8_t)mgw_known_auth(r, i);
	return mgw_known_get(r, i, &e->net);
}

bool mgw_known_remember(mgw_rec_t *r, const char *ssid, const char *pass, int hidden, int auth)
{
	if (!mgw_ssid_ok(ssid) || auth >= MGW_AUTH_UNSUPPORTED) {
		return false;
	}
	int at = mgw_known_find(r, ssid), n = 0, count = mgw_known_count(r);
	if (auth < 0) {
		auth = at >= 0 ? mgw_known_auth(r, at) : MGW_AUTH_UNKNOWN;
	}
	if (!mgw_pass_ok_for(auth, pass ? pass : "") || !mgw_auth_fits(auth, pass)) {
		return false;
	}
	mgw_net_t cur;
	memset(&s_list[0], 0, sizeof(s_list[0]));
	copy_str(s_list[0].net.ssid, sizeof(s_list[0].net.ssid), ssid);
	copy_str(s_list[0].net.pass, sizeof(s_list[0].net.pass), pass);
	s_list[0].net.hidden = hidden < 0 ? (at >= 0 && mgw_known_get(r, at, &cur) && cur.hidden) : hidden != 0;
	s_list[0].auth = (uint8_t)auth;
	n = 1;
	for (int i = 0; i < count && n < MGW_KNOWN_MAX; i++) {
		if (i != at && entry_get(r, i, &s_list[n])) {
			n++;
		}
	}
	put_list(r, s_list, n, at != 0);
	wipe(s_list, sizeof(s_list));
	wipe(&cur, sizeof(cur));
	return true;
}

bool mgw_known_forget(mgw_rec_t *r, const char *ssid)
{
	int at = mgw_known_find(r, ssid), n = 0, count = mgw_known_count(r);
	if (at < 0) {
		return false;
	}
	for (int i = 0; i < count; i++) {
		if (i != at && entry_get(r, i, &s_list[n])) {
			n++;
		}
	}
	put_list(r, s_list, n, at == 0);
	wipe(s_list, sizeof(s_list));
	if (r->trial && !r->trial_owed && !strcmp(r->trial_ssid, ssid)) {
		mgw_trial_keep(r);   /* its trial ends: the network gone, nothing comes back (an owed revert would) */
	}
	/* nor does a revert bring it back: gone from the networks it would put back too */
	int k = 0, was = r->before_n <= MGW_KNOWN_MAX ? r->before_n : MGW_KNOWN_MAX;
	for (int i = 0; i < was; i++) {
		if (!strcmp(r->before[i].ssid, ssid)) {
			continue;
		}
		if (k != i) {
			r->before[k] = r->before[i];
			r->before_auth[k] = r->before_auth[i];
		}
		k++;
	}
	for (int i = k; i < was; i++) {
		wipe(&r->before[i], sizeof(r->before[i]));
		r->before_auth[i] = 0;
	}
	r->before_n = (uint8_t)k;
	return true;
}

void mgw_known_forget_all(mgw_rec_t *r)
{
	put_list(r, NULL, 0, true);
	mgw_trial_keep(r);
}

/* ---- a re-setup's trial ---- */

bool mgw_trial_begin(mgw_rec_t *r, const mgw_rec_t *old)
{
	mgw_net_t a, b;
	int count = mgw_known_count(old);
	bool have = mgw_known_get(r, 0, &a);
	bool same = have && mgw_known_get(old, 0, &b) && !strcmp(a.ssid, b.ssid) && !strcmp(a.pass, b.pass) &&
		    mgw_known_auth(r, 0) == mgw_known_auth(old, 0);
	bool on = have && !same && (old->trial || count > 0);
	if (on) {
		if (old->trial) {
			/* an earlier trial never kept: what comes back is still what came before it */
			r->before_n = old->before_n;
			memcpy(r->before, old->before, sizeof(r->before));
			memcpy(r->before_auth, old->before_auth, sizeof(r->before_auth));
		} else {
			wipe(r->before, sizeof(r->before));
			memset(r->before_auth, 0, sizeof(r->before_auth));
			for (int i = 0; i < count; i++) {
				(void)mgw_known_get(old, i, &r->before[i]);
				r->before_auth[i] = (uint8_t)mgw_known_auth(old, i);
			}
			r->before_n = (uint8_t)count;
		}
		r->trial = 1;
		r->trial_owed = 0;
		r->trial_joins = 1;   /* the setup's own join */
		copy_str(r->trial_ssid, sizeof(r->trial_ssid), a.ssid);
	} else if (!same) {
		mgw_trial_keep(r);    /* nothing to come back to */
	}
	wipe(&a, sizeof(a));
	wipe(&b, sizeof(b));
	return on;
}

void mgw_trial_keep(mgw_rec_t *r)
{
	r->trial = 0;
	r->trial_owed = 0;
	r->trial_joins = 0;
	memset(r->trial_ssid, 0, sizeof(r->trial_ssid));
	r->before_n = 0;
	wipe(r->before, sizeof(r->before));
	memset(r->before_auth, 0, sizeof(r->before_auth));
}

void mgw_trial_revert(mgw_rec_t *r)
{
	int n = r->before_n <= MGW_KNOWN_MAX ? r->before_n : MGW_KNOWN_MAX;
	for (int i = 0; i < n; i++) {
		s_list[i].net = r->before[i];
		s_list[i].auth = r->before_auth[i];
	}
	put_list(r, s_list, n, true);
	wipe(s_list, sizeof(s_list));
	mgw_trial_keep(r);
}

static mgw_rec_t s_base MG_PSRAM_BSS;

bool mgw_setup_networks(mgw_rec_t *r, const char *ssid, const char *pass, int hidden, int auth, bool resetup,
			bool *began)
{
	*began = false;
	if (r->trial_owed) {
		mgw_trial_revert(r);   /* an owed revert first, before the setup reads the saved networks */
	}
	s_base = *r;
	bool ok = mgw_known_remember(r, ssid, pass, hidden, auth);
	if (ok && resetup) {
		*began = mgw_trial_begin(r, &s_base);
	} else if (ok) {
		mgw_trial_keep(r);   /* a first setup keeps its network: no earlier trial goes on to drop it */
	}
	wipe(&s_base, sizeof(s_base));
	return ok;
}

bool mgw_trial_due(uint32_t on_ms, uint8_t joins)
{
	return on_ms >= MGW_TRIAL_MS || joins > MGW_TRIAL_JOINS;
}

void mgw_trial_rt_sync(mgw_trial_rt_t *cur, mgw_trial_rt_t *prev, uint32_t gen, uint32_t now)
{
	if (cur->gen == gen) {
		return;
	}
	mgw_trial_rt_down(cur, now);
	mgw_trial_rt_t was = *cur;
	if (gen && prev->gen == gen) {
		*cur = *prev;   /* the earlier trial back, as it was */
	} else {
		memset(cur, 0, sizeof(*cur));
		cur->gen = gen;
	}
	*prev = was;
}

void mgw_trial_rt_link(mgw_trial_rt_t *t, uint32_t link, bool on_trial, uint32_t now)
{
	mgw_trial_rt_down(t, now);
	if (on_trial && link) {
		memmove(&t->links[1], &t->links[0], sizeof(t->links) - sizeof(t->links[0]));
		t->links[0] = link;
		t->up = true;
		t->up_at = now;
	}
}

void mgw_trial_rt_down(mgw_trial_rt_t *t, uint32_t now)
{
	if (t->up) {
		t->on_ms += now - t->up_at;
		t->up = false;
	}
}

uint32_t mgw_trial_rt_on_ms(const mgw_trial_rt_t *t, uint32_t now)
{
	return t->on_ms + (t->up ? now - t->up_at : 0);
}

static bool trial_link_was(const mgw_trial_rt_t *t, uint32_t link)
{
	for (int i = 0; link && i < MGW_TRIAL_LINKS; i++) {
		if (t->links[i] == link) {
			return true;
		}
	}
	return false;
}

bool mgw_trial_rt_has_link(const mgw_trial_rt_t *t, uint32_t link)
{
	return trial_link_was(t, link);
}

static int trial_pending(const mgw_trial_rt_t *t, uint32_t now, bool owed)
{
	bool due = (int32_t)(now - t->retry_at) >= 0;
	return !due ? MGW_TRIAL_NONE : t->pending_keep && !owed ? MGW_TRIAL_KEEP : MGW_TRIAL_REVERT;
}

int mgw_trial_rt_earned(mgw_trial_rt_t *t, uint32_t now, bool owed)
{
	if (t->pending) {
		return trial_pending(t, now, owed);
	}
	return owed ? MGW_TRIAL_REVERT : MGW_TRIAL_KEEP;
}

int mgw_trial_rt_decide(mgw_trial_rt_t *t, uint32_t now, uint8_t joins, bool owed, uint32_t answer)
{
	if (t->pending) {
		return trial_pending(t, now, owed);   /* decided already: the same again at its deadline, nothing new */
	}
	if (owed) {
		return MGW_TRIAL_REVERT;   /* decided before a restart: no answer keeps it */
	}
	if (trial_link_was(t, answer)) {
		return MGW_TRIAL_KEEP;
	}
	return t->up && mgw_trial_due(mgw_trial_rt_on_ms(t, now), joins) ? MGW_TRIAL_REVERT : MGW_TRIAL_NONE;
}

void mgw_trial_rt_done(mgw_trial_rt_t *t, int decision, bool saved, uint32_t now)
{
	if (saved) {
		uint32_t gen = t->gen;
		memset(t, 0, sizeof(*t));
		t->gen = gen;   /* the record's trial is over: the next sync moves on */
		return;
	}
	t->pending = true;
	t->pending_keep = decision == MGW_TRIAL_KEEP;
	t->retry_at = now + MGW_TRIAL_RETRY_MS;
}

bool mgw_rise_to_sae(int kind, uint8_t heard)
{
	return kind == MGW_AUTH_PSK && mgw_heard_sae_only(heard);
}

int mgw_known_best(const mgw_rec_t *r, const mgw_ap_t *aps, int n, const bool *tried)
{
	int best = -1, best_rssi = -1000;
	for (int i = 0; i < n; i++) {
		int k = mgw_known_find(r, aps[i].ssid);
		if (k < 0 || (tried && tried[k])) {
			continue;
		}
		if (aps[i].rssi > best_rssi) {
			best = k;
			best_rssi = aps[i].rssi;
		}
	}
	return best;
}

int mgw_known_next_hidden(const mgw_rec_t *r, const bool *tried)
{
	int n = mgw_known_count(r);
	mgw_net_t net;
	for (int k = 0; k < n; k++) {
		if (mgw_known_get(r, k, &net) && net.hidden && !(tried && tried[k])) {
			wipe(&net, sizeof(net));
			return k;
		}
	}
	wipe(&net, sizeof(net));
	return -1;
}

uint32_t mgw_backoff_ms(uint32_t failures)
{
	if (failures == 0) {
		return 0;
	}
	if (failures > 6) {
		return 60000;
	}
	return 1000u << (failures - 1);
}

int mgw_scan_tidy(mgw_ap_t *aps, int n)
{
	int kept = 0;
	for (int i = 0; i < n; i++) {
		if (!aps[i].ssid[0]) {
			continue;
		}
		int j;
		for (j = 0; j < kept && strcmp(aps[j].ssid, aps[i].ssid) != 0; j++) {
		}
		if (j < kept) {
			if (aps[i].rssi > aps[j].rssi) {
				aps[j].rssi = aps[i].rssi;
			}
			aps[j].secure |= aps[i].secure;   /* any of them asking for a password: the name does */
		} else {
			aps[kept++] = aps[i];
		}
	}
	/* strongest first (insertion sort: a scan has a few dozen) */
	for (int i = 1; i < kept; i++) {
		mgw_ap_t t = aps[i];
		int j = i - 1;
		while (j >= 0 && aps[j].rssi < t.rssi) {
			aps[j + 1] = aps[j];
			j--;
		}
		aps[j + 1] = t;
	}
	return kept;
}

