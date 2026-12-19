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

/* The update file's MCUboot envelope as it streams in (mgo_env.h), by the SMP core's rules and in its terms. */
#include <stdio.h>
#include <string.h>

#include "mgo_env.h"

#define TLV_INFO 0x6907u
#define TLV_PROT_INFO 0x6908u
#define TLV_SHA256 0x10u

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void mgo_env_init(mgo_env_t *e, const mgo_env_ops_t *ops, uint64_t total)
{
	memset(e, 0, sizeof(*e));
	e->ops = *ops;
	e->total = total;
	e->ops.sha_init(e->sha);
}

static int header(mgo_env_t *e)
{
	const uint8_t *h = e->hdr;
	if (rd32(h) != MGO_MCUBOOT_MAGIC) {
		return MG_SMP_EINVAL;
	}
	e->hdr_size = rd16(h + 8);
	e->prot_size = rd16(h + 10);
	e->img_size = rd32(h + 12);
	e->id.version.major = h[20];
	e->id.version.minor = h[21];
	e->id.version.revision = rd16(h + 22);
	e->id.version.build = rd32(h + 24);
	/* header, payload, protected TLVs, then at least the TLV info header and a SHA-256 TLV (40 bytes) */
	uint64_t need = (uint64_t)e->hdr_size + e->img_size + e->prot_size + 40;
	if (e->hdr_size < 32 || !e->img_size || need > e->total) {
		return MG_SMP_EINVAL;
	}
	return e->ops.header(e->ops.ctx, &e->id.version, e->img_size);
}

static void tlv_byte(mgo_env_t *e, uint8_t b, bool prot)
{
	if (e->tlv_n < 4) {
		e->tlv_hb[e->tlv_n++] = b;
		if (e->tlv_n == 4) {
			e->tlv_type = rd16(e->tlv_hb);
			e->tlv_len = rd16(e->tlv_hb + 2);
			e->tlv_pos = 0;
			if (e->tlv_type == TLV_INFO || e->tlv_type == TLV_PROT_INFO || e->tlv_len == 0) {
				e->tlv_n = 0;   /* an area header (TLVs follow), or an empty TLV */
			}
		}
		return;
	}
	if (prot && e->tlv_type == MG_SMP_TLV_BUILD_ID && e->tlv_len == 4) {
		e->id.build_id = e->id.build_id << 8 | b;   /* big-endian, as imgtool writes it */
	} else if (!prot && e->tlv_type == TLV_SHA256 && e->tlv_len == 32 && !e->have_hash) {
		e->hash[e->tlv_pos] = b;
		if (e->tlv_pos == 31) {
			e->have_hash = true;
		}
	}
	if (++e->tlv_pos >= e->tlv_len) {
		e->tlv_n = 0;
	}
}

int mgo_env_feed(mgo_env_t *e, const uint8_t *p, size_t n)
{
	while (n) {
		uint32_t off = e->off, k;
		if ((uint64_t)off + n > e->total) {
			return MG_SMP_EINVAL;   /* more than the file's length */
		}
		if (off < 32) {
			k = 32 - off < n ? 32 - off : (uint32_t)n;
			memcpy(e->hdr + off, p, k);
			e->ops.sha_update(e->sha, p, k);
			if (off + k == 32) {
				int rc = header(e);
				if (rc) {
					return rc;
				}
			}
		} else {
			uint32_t pay = e->hdr_size, end = pay + e->img_size, hashed = end + e->prot_size;
			if (off < pay) {
				k = pay - off < n ? pay - off : (uint32_t)n;   /* the header's padding */
				e->ops.sha_update(e->sha, p, k);
			} else if (off < end) {
				k = end - off < n ? end - off : (uint32_t)n;
				e->ops.sha_update(e->sha, p, k);
				int rc = e->ops.payload(e->ops.ctx, off - pay, p, k);
				if (rc) {
					return rc;
				}
			} else if (off < hashed) {
				k = hashed - off < n ? hashed - off : (uint32_t)n;   /* protected TLVs: hashed, the build id */
				e->ops.sha_update(e->sha, p, k);
				if (off == end) {
					e->tlv_n = 0;
				}
				for (uint32_t i = 0; i < k; i++) {
					tlv_byte(e, p[i], true);
				}
			} else {
				k = (uint32_t)n;   /* the TLV area: not hashed, the SHA-256 */
				if (off == hashed) {
					e->tlv_n = 0;
				}
				for (uint32_t i = 0; i < k; i++) {
					tlv_byte(e, p[i], false);
				}
			}
		}
		e->off += k;
		p += k;
		n -= k;
	}
	return MG_SMP_EOK;
}

int mgo_env_end(mgo_env_t *e)
{
	uint8_t got[32];
	if (e->off != e->total || e->off < 32 || e->off < (uint64_t)e->hdr_size + e->img_size + e->prot_size + 40) {
		return MG_SMP_EINVAL;
	}
	e->ops.sha_final(e->sha, got);
	return e->have_hash && !memcmp(got, e->hash, 32) ? MG_SMP_EOK : MG_SMP_ECORRUPT;
}

static int vcmp(const mg_smp_version_t *a, const mg_smp_version_t *b)
{
	if (a->major != b->major) {
		return a->major < b->major ? -1 : 1;
	}
	if (a->minor != b->minor) {
		return a->minor < b->minor ? -1 : 1;
	}
	if (a->revision != b->revision) {
		return a->revision < b->revision ? -1 : 1;
	}
	if (a->build != b->build) {
		return a->build < b->build ? -1 : 1;
	}
	return 0;
}

int mgo_gate(const mg_smp_version_t *cand, uint32_t cand_build, bool build_known, const mg_smp_version_t *cur,
	     uint32_t cur_build, bool force)
{
	int c = vcmp(cand, cur);
	if (force || c > 0) {
		return MGO_GATE_INSTALL;
	}
	if (c == 0) {
		return !build_known ? MGO_GATE_PROBE : cand_build == cur_build ? MGO_GATE_SAME : MGO_GATE_CLASH;
	}
	return MGO_GATE_OLDER;
}

void mgo_version_str(const mg_smp_version_t *v, char *out, size_t cap)
{
	if (v->build) {
		snprintf(out, cap, "%u.%u.%u+%u", v->major, v->minor, v->revision, (unsigned)v->build);
	} else {
		snprintf(out, cap, "%u.%u.%u", v->major, v->minor, v->revision);
	}
}
