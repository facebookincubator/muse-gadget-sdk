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

#include <string.h>

#include "sim_rc522.h"

static uint32_t now_cb(void *ctx)
{
	return ((sim_t *)ctx)->now;
}

static void sleep_cb(void *ctx, uint32_t ms)
{
	((sim_t *)ctx)->now += ms;
}

static void cl_bytes(const sim_tag_t *t, int level, uint8_t cl[5])
{
	if (t->uid_len == 4 || (t->uid_len == 7 && level == 1) || (t->uid_len == 10 && level == 2)) {
		const uint8_t *u = t->uid + (t->uid_len == 4 ? 0 : t->uid_len == 7 ? 3 : 6);
		memcpy(cl, u, 4);
	} else {
		cl[0] = 0x88;
		memcpy(cl + 1, t->uid + 3 * level, 3);
	}
	cl[4] = (uint8_t)(cl[0] ^ cl[1] ^ cl[2] ^ cl[3]);
}

static bool final_level(const sim_tag_t *t, int level)
{
	return (t->uid_len == 4 && level == 0) || (t->uid_len == 7 && level == 1) || (t->uid_len == 10 && level == 2);
}

static int bit_of(const uint8_t *b, int i)
{
	return (b[i / 8] >> (i % 8)) & 1;
}

static bool crc_ok(const uint8_t *p, int n)
{
	uint16_t c = ait_crc_a(p, (size_t)(n - 2));
	return n >= 3 && p[n - 2] == (uint8_t)c && p[n - 1] == (uint8_t)(c >> 8);
}

static void respond(sim_t *s, const uint8_t *b, int n, int last_bits)
{
	memcpy(s->fifo, b, (size_t)n);
	s->fifo_n = n;
	s->fifo_rd = 0;
	s->reg[RC_CONTROL] = (uint8_t)((s->reg[RC_CONTROL] & ~7) | (last_bits & 7));
	s->reg[RC_COMIRQ] |= 0x30;
}

static void respond_crc(sim_t *s, const uint8_t *b, int n)
{
	uint8_t t[24];
	memcpy(t, b, (size_t)n);
	uint16_t c = ait_crc_a(t, (size_t)n);
	t[n] = (uint8_t)c;
	t[n + 1] = (uint8_t)(c >> 8);
	respond(s, t, n + 2, 0);
}

static void timeout(sim_t *s)
{
	s->reg[RC_COMIRQ] |= 0x01;
}

static sim_tag_t *active(sim_t *s)
{
	for (int i = 0; i < s->ntags; i++) {
		if (s->tags[i]->st == 2) {
			return s->tags[i];
		}
	}
	return NULL;
}

static void exec_transceive(sim_t *s)
{
	uint8_t tx[64];
	int n = s->fifo_n;
	memcpy(tx, s->fifo, (size_t)n);
	uint8_t framing = s->reg[RC_BITFRAMING];
	int txlast = framing & 7, rxalign = (framing >> 4) & 7;
	s->fifo_n = s->fifo_rd = 0;
	s->reg[RC_ERROR] = 0;
	s->frames++;
	bool field = (s->reg[RC_TXCONTROL] & 3) == 3;
	if (!field || n == 0) {
		timeout(s);
		return;
	}
	int bits = (n - 1) * 8 + (txlast ? txlast : 8);

	if (bits == 7 && (tx[0] == 0x26 || tx[0] == 0x52)) {
		int k = 0;
		uint8_t a0 = 0, a1 = 0;
		bool differ = false;
		for (int i = 0; i < s->ntags; i++) {
			sim_tag_t *t = s->tags[i];
			if (t->st == 0 || (t->st == 3 && tx[0] == 0x52)) {
				t->st = 1;
				t->level = 0;
				if (k && (t->atqa[0] != a0 || t->atqa[1] != a1)) {
					differ = true;
				}
				a0 = t->atqa[0];
				a1 = t->atqa[1];
				k++;
			}
		}
		if (!k) {
			timeout(s);
			return;
		}
		uint8_t r[2] = { a0, a1 };
		respond(s, r, 2, 0);
		if (differ) {
			s->reg[RC_ERROR] |= 0x08;
			s->reg[RC_COLL] = 1;
		}
		return;
	}
	if (n >= 2 && (tx[0] == 0x93 || tx[0] == 0x95 || tx[0] == 0x97)) {
		int level = tx[0] == 0x93 ? 0 : tx[0] == 0x95 ? 1 : 2;
		uint8_t nvb = tx[1];
		if (nvb == 0x70) {
			if (n != 9 || !crc_ok(tx, 9)) {
				timeout(s);
				return;
			}
			sim_tag_t *hit = NULL;
			for (int i = 0; i < s->ntags; i++) {
				sim_tag_t *t = s->tags[i];
				if (t->st != 1 || t->level != level) {
					continue;
				}
				uint8_t cl[5];
				cl_bytes(t, level, cl);
				if (!memcmp(cl, tx + 2, 5) && !hit) {
					hit = t;
				} else {
					t->st = 0;      /* not selected: back to idle */
				}
			}
			if (!hit) {
				timeout(s);
				return;
			}
			uint8_t sak;
			if (final_level(hit, level)) {
				hit->st = 2;
				hit->auth_sector = -1;
				sak = hit->sak;
			} else {
				hit->level = level + 1;
				sak = 0x04;
			}
			respond_crc(s, &sak, 1);
			return;
		}
		int kbits = ((nvb >> 4) - 2) * 8 + (nvb & 0x0F);
		if (kbits < 0 || kbits > 32) {
			timeout(s);
			return;
		}
		uint8_t known[5] = { 0 };
		memcpy(known, tx + 2, (size_t)(n - 2));
		sim_tag_t *resp[4];
		int k = 0;
		for (int i = 0; i < s->ntags; i++) {
			sim_tag_t *t = s->tags[i];
			if (t->st != 1 || t->level != level) {
				continue;
			}
			uint8_t cl[5];
			cl_bytes(t, level, cl);
			bool match = true;
			for (int b = 0; b < kbits; b++) {
				if (bit_of(cl, b) != bit_of(known, b)) {
					match = false;
					break;
				}
			}
			if (match) {
				resp[k++] = t;
			}
		}
		if (!k) {
			timeout(s);
			return;
		}
		uint8_t out[5] = { 0 };     /* the 40 bits as they arrive (first byte: from kbits on) */
		uint8_t cl0[5];
		cl_bytes(resp[0], level, cl0);
		int coll = -1;
		for (int b = kbits; b < 40; b++) {
			int v = bit_of(cl0, b);
			bool d = false;
			for (int i = 1; i < k; i++) {
				uint8_t cli[5];
				cl_bytes(resp[i], level, cli);
				if (bit_of(cli, b) != v) {
					d = true;
				}
			}
			if (d) {
				coll = b;
				out[b / 8] |= (uint8_t)(1u << (b % 8));
				break;
			}
			if (v) {
				out[b / 8] |= (uint8_t)(1u << (b % 8));
			}
		}
		int whole = kbits / 8;
		uint8_t r[5];
		int nr = 5 - whole;
		for (int i = 0; i < nr; i++) {
			r[i] = out[whole + i];
		}
		r[0] &= (uint8_t)~((1u << rxalign) - 1u);
		respond(s, r, nr, 0);
		if (coll >= 0) {
			s->reg[RC_ERROR] |= 0x08;
			int pos = coll - whole * 8 + 1;
			s->reg[RC_COLL] = (uint8_t)(pos == 32 ? 0 : pos);
		}
		return;
	}
	if (n == 4 && tx[0] == 0x50) {
		sim_tag_t *t = active(s);
		if (t && crc_ok(tx, 4)) {
			t->st = 3;
			t->auth_sector = -1;
		}
		timeout(s);
		return;
	}
	if (n == 4 && tx[0] == 0x30) {
		sim_tag_t *t = active(s);
		if (!t || !crc_ok(tx, 4)) {
			timeout(s);
			return;
		}
		uint8_t d[16];
		if (t->kind == SIM_T2) {
			int pages = t->mem_len / 4;
			if (tx[1] >= pages) {
				uint8_t nak = 0x00;
				respond(s, &nak, 1, 4);
				t->st = 0;
				return;
			}
			for (int i = 0; i < 16; i++) {
				d[i] = t->mem[(tx[1] * 4 + i) % t->mem_len];
			}
		} else {
			if (t->auth_sector != tx[1] / 4) {
				uint8_t nak = 0x04;
				respond(s, &nak, 1, 4);
				t->st = 0;
				return;
			}
			memcpy(d, t->mem + tx[1] * 16, 16);
		}
		respond_crc(s, d, 16);
		return;
	}
	timeout(s);
}

static void exec_auth(sim_t *s)
{
	uint8_t *f = s->fifo;
	sim_tag_t *t = active(s);
	int n = s->fifo_n;
	s->fifo_n = s->fifo_rd = 0;
	if (!t || t->kind != SIM_MFC || n != 12 || f[0] != 0x60) {
		timeout(s);
		return;
	}
	int sector = f[1] / 4;
	const uint8_t *u = t->uid + t->uid_len - 4;
	if (memcmp(f + 8, u, 4) || memcmp(f + 2, t->key_a[sector], 6)) {
		t->st = 0;
		timeout(s);
		return;
	}
	t->auth_sector = sector;
	s->reg[RC_STATUS2] |= 0x08;
	s->reg[RC_COMIRQ] |= 0x10;
}

static int rd_cb(void *ctx, uint8_t reg, uint8_t *val)
{
	sim_t *s = ctx;
	s->ops++;
	s->now += s->ms_per_op;
	if (s->absent) {
		return -1;
	}
	switch (reg) {
	case RC_FIFODATA:
		*val = s->fifo_rd < s->fifo_n ? s->fifo[s->fifo_rd++] : 0;
		return 0;
	case RC_FIFOLEVEL:
		*val = (uint8_t)(s->fifo_n - s->fifo_rd);
		return 0;
	case RC_VERSION:
		*val = 0x92;
		return 0;
	default:
		*val = s->reg[reg & 0x3F];
		return 0;
	}
}

static int wr_cb(void *ctx, uint8_t reg, uint8_t v)
{
	sim_t *s = ctx;
	s->ops++;
	s->now += s->ms_per_op;
	if (s->absent) {
		return -1;
	}
	switch (reg) {
	case RC_COMMAND:
		s->reg[RC_COMMAND] = v & 0x1F;
		if ((v & 0x0F) == RC_CMD_SOFTRESET) {
			memset(s->reg, 0, sizeof(s->reg));
			s->fifo_n = s->fifo_rd = 0;
		} else if ((v & 0x0F) == RC_CMD_MFAUTHENT) {
			exec_auth(s);
		}
		return 0;
	case RC_BITFRAMING:
		s->reg[RC_BITFRAMING] = v & 0x7F;
		if ((v & 0x80) && (s->reg[RC_COMMAND] & 0x0F) == RC_CMD_TRANSCEIVE) {
			exec_transceive(s);
		}
		return 0;
	case RC_COMIRQ:
		if (v & 0x80) {
			s->reg[RC_COMIRQ] |= v & 0x7F;
		} else {
			s->reg[RC_COMIRQ] &= (uint8_t)~v;
		}
		return 0;
	case RC_FIFOLEVEL:
		if (v & 0x80) {
			s->fifo_n = s->fifo_rd = 0;
		}
		return 0;
	case RC_FIFODATA:
		if (s->fifo_n < 64) {
			s->fifo[s->fifo_n++] = v;
		}
		return 0;
	case RC_TXCONTROL:
		s->reg[RC_TXCONTROL] = v;
		if ((v & 3) != 3) {
			for (int i = 0; i < s->ntags; i++) {
				s->tags[i]->st = 0;     /* no field: every card loses power */
				s->tags[i]->auth_sector = -1;
			}
			s->reg[RC_STATUS2] &= (uint8_t)~0x08;
		}
		return 0;
	default:
		s->reg[reg & 0x3F] = v;
		return 0;
	}
}

void sim_init(sim_t *s)
{
	memset(s, 0, sizeof(*s));
}

void sim_io(sim_t *s, ait_rc522_io_t *io)
{
	io->rd = rd_cb;
	io->wr = wr_cb;
	io->sleep_ms = sleep_cb;
	io->now_ms = now_cb;
	io->ctx = s;
}

void sim_add(sim_t *s, sim_tag_t *t)
{
	t->st = 0;
	t->auth_sector = -1;
	s->tags[s->ntags++] = t;
}

void sim_clear(sim_t *s)
{
	s->ntags = 0;
}

void sim_tag_t2(sim_tag_t *t, const uint8_t *uid7, const uint8_t *tlv, int tlv_len, int data_bytes)
{
	memset(t, 0, sizeof(*t));
	t->kind = SIM_T2;
	memcpy(t->uid, uid7, 7);
	t->uid_len = 7;
	t->sak = 0x00;
	t->atqa[0] = 0x44;
	t->atqa[1] = 0x00;
	uint8_t *m = t->mem;
	m[0] = uid7[0];
	m[1] = uid7[1];
	m[2] = uid7[2];
	m[3] = (uint8_t)(0x88 ^ uid7[0] ^ uid7[1] ^ uid7[2]);
	memcpy(m + 4, uid7 + 3, 4);
	m[8] = (uint8_t)(uid7[3] ^ uid7[4] ^ uid7[5] ^ uid7[6]);
	m[12] = 0xE1;
	m[13] = 0x10;
	m[14] = (uint8_t)(data_bytes / 8);
	if (tlv) {
		memcpy(m + 16, tlv, (size_t)tlv_len);
	} else {
		m[12] = 0;      /* not formatted */
	}
	t->mem_len = 16 + data_bytes + 20;
}

void sim_tag_mfc(sim_tag_t *t, const uint8_t *uid, int uid_len, const uint8_t *tlv, int tlv_len, bool ndef_key)
{
	static const uint8_t mad[6] = { 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5 };
	static const uint8_t ndef[6] = { 0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7 };
	static const uint8_t ff[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
	memset(t, 0, sizeof(*t));
	t->kind = SIM_MFC;
	memcpy(t->uid, uid, (size_t)uid_len);
	t->uid_len = (uint8_t)uid_len;
	t->sak = 0x08;
	t->atqa[0] = 0x04;
	t->atqa[1] = 0x00;
	t->mem_len = 64 * 16;
	memcpy(t->key_a[0], mad, 6);
	for (int s = 1; s < 16; s++) {
		memcpy(t->key_a[s], ndef_key ? ndef : ff, 6);
	}
	/* the TLV over the data blocks of sectors 1..15 (trailers skipped) */
	int at = 0;
	for (int s = 1; s < 16 && at < tlv_len; s++) {
		for (int b = 0; b < 3 && at < tlv_len; b++) {
			int blk = s * 4 + b;
			int k = tlv_len - at < 16 ? tlv_len - at : 16;
			memcpy(t->mem + blk * 16, tlv + at, (size_t)k);
			at += k;
		}
	}
}
