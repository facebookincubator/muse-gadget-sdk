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

#include "ait_rc522.h"

#define R(reg, v)                                     \
	do {                                          \
		if (io->rd(io->ctx, (reg), (v)) < 0) { \
			return AIT_RC_IO;              \
		}                                     \
	} while (0)
#define W(reg, v)                                     \
	do {                                          \
		if (io->wr(io->ctx, (reg), (v)) < 0) { \
			return AIT_RC_IO;              \
		}                                     \
	} while (0)

#define IRQ_TIMER 0x01
#define IRQ_IDLE 0x10
#define IRQ_RX 0x20
#define ERR_PROTOCOL 0x01
#define ERR_PARITY 0x02
#define ERR_COLL 0x08
#define ERR_BUFOVFL 0x10
#define STATUS2_CRYPTO1 0x08
#define WAIT_MS 40              /* past the reader's own 25 ms timer */

uint16_t ait_crc_a(const uint8_t *p, size_t n)
{
	uint16_t crc = 0x6363;
	for (size_t i = 0; i < n; i++) {
		uint8_t b = (uint8_t)(p[i] ^ (crc & 0xFF));
		b = (uint8_t)(b ^ (b << 4));
		crc = (uint16_t)((crc >> 8) ^ ((uint16_t)b << 8) ^ ((uint16_t)b << 3) ^ (b >> 4));
	}
	return crc;
}

static void put_crc(uint8_t *p, size_t n)
{
	uint16_t c = ait_crc_a(p, n);
	p[n] = (uint8_t)c;
	p[n + 1] = (uint8_t)(c >> 8);
}

static bool crc_ok(const uint8_t *p, size_t n)
{
	if (n < 3) {
		return false;
	}
	uint16_t c = ait_crc_a(p, n - 2);
	return p[n - 2] == (uint8_t)c && p[n - 1] == (uint8_t)(c >> 8);
}

bool ait_rc522_known_version(uint8_t v)
{
	return v == 0x91 || v == 0x92 || v == 0x88 || v == 0x12 || v == 0xB2;
}

const char *ait_rc522_version_name(uint8_t v)
{
	switch (v) {
	case 0x91:
		return "MFRC522 v1.0";
	case 0x92:
		return "MFRC522 v2.0";
	case 0x88:
		return "FM17522";
	case 0x12:
		return "MFRC522 clone (0x12)";
	case 0xB2:
		return "FM17522E";
	default:
		return "unknown";
	}
}

int ait_rc522_setup(const ait_rc522_io_t *io)
{
	W(RC_TXMODE, 0x00);             /* 106 kbit/s, no hardware CRC: frames carry their own */
	W(RC_RXMODE, 0x00);
	W(RC_MODWIDTH, 0x26);
	W(RC_TMODE, 0x80);              /* the timer starts at the end of every transmission */
	W(RC_TPRESCALER, 0xA9);         /* 40 kHz */
	W(RC_TRELOAD_H, 0x03);          /* 1000 ticks: 25 ms */
	W(RC_TRELOAD_L, 0xE8);
	W(RC_TXASK, 0x40);              /* 100 % ASK */
	W(RC_MODE, 0x3D);               /* CRC preset 6363h */
	W(RC_RFCFG, 0x70);              /* receiver gain 48 dB */
	W(RC_COMIEN, 0x00);
	return ait_rc522_antenna(io, false);
}

int ait_rc522_antenna(const ait_rc522_io_t *io, bool on)
{
	uint8_t v;
	R(RC_TXCONTROL, &v);
	uint8_t want = on ? (uint8_t)(v | 0x03) : (uint8_t)(v & ~0x03);
	if (want != v) {
		W(RC_TXCONTROL, want);
	}
	return AIT_RC_OK;
}

int ait_rc522_transceive(const ait_rc522_io_t *io, const uint8_t *tx, size_t ntx, uint8_t tx_last_bits,
			 uint8_t rx_align, uint8_t *rx, size_t *nrx, uint8_t *rx_bits, uint8_t *coll_pos)
{
	uint8_t framing = (uint8_t)((rx_align & 7) << 4 | (tx_last_bits & 7));
	uint8_t irq, err, lvl, ctl;

	W(RC_COMMAND, RC_CMD_IDLE);
	W(RC_COMIRQ, 0x7F);
	W(RC_FIFOLEVEL, 0x80);
	for (size_t i = 0; i < ntx; i++) {
		W(RC_FIFODATA, tx[i]);
	}
	W(RC_BITFRAMING, framing);
	W(RC_COMMAND, RC_CMD_TRANSCEIVE);
	W(RC_BITFRAMING, (uint8_t)(framing | 0x80));     /* StartSend */
	uint32_t t0 = io->now_ms(io->ctx);
	for (;;) {
		R(RC_COMIRQ, &irq);
		if (irq & (IRQ_RX | IRQ_IDLE)) {
			break;
		}
		if ((irq & IRQ_TIMER) || io->now_ms(io->ctx) - t0 > WAIT_MS) {
			W(RC_COMMAND, RC_CMD_IDLE);
			return AIT_RC_TIMEOUT;
		}
	}
	R(RC_ERROR, &err);
	if (err & (ERR_BUFOVFL | ERR_PARITY | ERR_PROTOCOL)) {
		return AIT_RC_ERR;
	}
	R(RC_FIFOLEVEL, &lvl);
	lvl &= 0x7F;
	if (lvl > *nrx) {
		return AIT_RC_NOROOM;
	}
	for (uint8_t i = 0; i < lvl; i++) {
		R(RC_FIFODATA, &rx[i]);
	}
	R(RC_CONTROL, &ctl);
	*nrx = lvl;
	*rx_bits = ctl & 7;
	if (err & ERR_COLL) {
		uint8_t coll;
		R(RC_COLL, &coll);
		if (coll_pos) {
			*coll_pos = (coll & 0x20) ? 0 : (coll & 0x1F) ? (coll & 0x1F) : 32;
		}
		return AIT_RC_COLLISION;
	}
	return AIT_RC_OK;
}

int ait_picc_request(const ait_rc522_io_t *io, bool wupa, uint8_t atqa[2])
{
	uint8_t cmd = wupa ? 0x52 : 0x26;
	uint8_t rx[2];
	size_t n = sizeof(rx);
	uint8_t bits = 0;
	W(RC_COLL, 0x00);               /* bits after a collision read as 0 */
	int r = ait_rc522_transceive(io, &cmd, 1, 7, 0, rx, &n, &bits, NULL);
	if (r == AIT_RC_COLLISION) {
		atqa[0] = atqa[1] = 0;  /* several cards: their ATQAs differ; select picks one */
		return AIT_RC_OK;
	}
	if (r) {
		return r;
	}
	if (n != 2 || bits != 0) {
		return AIT_RC_ERR;
	}
	atqa[0] = rx[0];
	atqa[1] = rx[1];
	return AIT_RC_OK;
}

/* One cascade level: anticollision until all 32 bits of this level's UID part are known, then SELECT.
 * cl[0..3] = the level's UID bytes (cl[0] may be the cascade tag 88h), *sak the answer. */
static int select_level(const ait_rc522_io_t *io, uint8_t sel, uint8_t cl[4], uint8_t *sak)
{
	uint8_t known[5] = { 0 };       /* the level's 4 UID bytes and BCC as they become known */
	int kbits = 0;
	bool bcc_rx = false;

	for (int round = 0; round < 33 && kbits < 32; round++) {
		uint8_t buf[9];
		int whole = kbits / 8, rem = kbits % 8;
		size_t ntx = (size_t)(2 + whole + (rem ? 1 : 0));
		buf[0] = sel;
		buf[1] = (uint8_t)((2 + whole) << 4 | rem);
		memcpy(buf + 2, known, (size_t)(whole + (rem ? 1 : 0)));
		uint8_t rx[6];
		size_t n = sizeof(rx);
		uint8_t bits = 0, pos = 0;
		int r = ait_rc522_transceive(io, buf, ntx, (uint8_t)rem, (uint8_t)rem, rx, &n, &bits, &pos);
		if (r != AIT_RC_OK && r != AIT_RC_COLLISION) {
			return r;
		}
		/* merge: the first received byte completes known[whole] from bit rem on */
		if (n > 0) {
			uint8_t keep = (uint8_t)((1u << rem) - 1u);
			known[whole] = (uint8_t)((known[whole] & keep) | (rx[0] & (uint8_t)~keep));
			for (size_t i = 1; i < n && whole + (int)i < 5; i++) {
				known[whole + i] = rx[i];
			}
		}
		if (r == AIT_RC_OK) {
			/* 40 bits from here: the rest of the UID part and BCC */
			if (whole + (int)n != 5 || bits != 0) {
				return AIT_RC_ERR;
			}
			kbits = 32;
			bcc_rx = true;
			break;
		}
		/* a collision: take the colliding bit as 1 and ask again with everything before it known */
		if (pos == 0) {
			return AIT_RC_COLLISION;
		}
		int at = whole * 8 + (int)pos;      /* 1-based bit of the level's 40 */
		if (at <= kbits || at > 32) {
			return AIT_RC_COLLISION;
		}
		int b = at - 1;
		known[b / 8] = (uint8_t)(known[b / 8] | (1u << (b % 8)));
		/* bits after it are unknown again */
		uint8_t mask = (uint8_t)((2u << (b % 8)) - 1u);
		known[b / 8] &= mask;
		for (int i = b / 8 + 1; i < 5; i++) {
			known[i] = 0;
		}
		kbits = at;
	}
	if (kbits < 32) {
		return AIT_RC_COLLISION;
	}
	uint8_t bcc = (uint8_t)(known[0] ^ known[1] ^ known[2] ^ known[3]);
	if (bcc_rx && bcc != known[4]) {
		return AIT_RC_ERR;
	}
	known[4] = bcc;         /* a collision on the last UID bit leaves the BCC to us */
	uint8_t buf[9] = { sel, 0x70, known[0], known[1], known[2], known[3], known[4] };
	put_crc(buf, 7);
	uint8_t rx[3];
	size_t n = sizeof(rx);
	uint8_t bits = 0;
	int r = ait_rc522_transceive(io, buf, 9, 0, 0, rx, &n, &bits, NULL);
	if (r) {
		return r;
	}
	if (n != 3 || bits != 0) {
		return AIT_RC_ERR;
	}
	if (!crc_ok(rx, 3)) {
		return AIT_RC_CRC;
	}
	memcpy(cl, known, 4);
	*sak = rx[0];
	return AIT_RC_OK;
}

int ait_picc_select(const ait_rc522_io_t *io, ait_picc_t *c)
{
	static const uint8_t sel[3] = { 0x93, 0x95, 0x97 };
	uint8_t len = 0;
	W(RC_COLL, 0x00);
	for (int level = 0; level < 3; level++) {
		uint8_t cl[4], sak = 0;
		int r = select_level(io, sel[level], cl, &sak);
		if (r) {
			return r;
		}
		if (sak & 0x04) {       /* UID not complete: cl[0] is the cascade tag */
			if (cl[0] != 0x88 || level == 2) {
				return AIT_RC_ERR;
			}
			memcpy(c->uid + len, cl + 1, 3);
			len += 3;
			continue;
		}
		memcpy(c->uid + len, cl, 4);
		len += 4;
		c->uid_len = len;
		c->sak = sak;
		return AIT_RC_OK;
	}
	return AIT_RC_ERR;
}

int ait_picc_halt(const ait_rc522_io_t *io)
{
	uint8_t buf[4] = { 0x50, 0x00 };
	put_crc(buf, 2);
	uint8_t rx[4];
	size_t n = sizeof(rx);
	uint8_t bits = 0;
	int r = ait_rc522_transceive(io, buf, 4, 0, 0, rx, &n, &bits, NULL);
	return r == AIT_RC_TIMEOUT ? AIT_RC_OK : r ? r : AIT_RC_ERR;   /* a halted card says nothing */
}

static int read16(const ait_rc522_io_t *io, uint8_t addr, uint8_t out[16])
{
	uint8_t buf[4] = { 0x30, addr };
	put_crc(buf, 2);
	uint8_t rx[18];
	size_t n = sizeof(rx);
	uint8_t bits = 0;
	int r = ait_rc522_transceive(io, buf, 4, 0, 0, rx, &n, &bits, NULL);
	if (r) {
		return r;
	}
	if (n == 1 && bits == 4) {
		return AIT_RC_NAK;
	}
	if (n != 18 || bits != 0) {
		return AIT_RC_ERR;
	}
	if (!crc_ok(rx, 18)) {
		return AIT_RC_CRC;
	}
	memcpy(out, rx, 16);
	return AIT_RC_OK;
}

int ait_t2_read(const ait_rc522_io_t *io, uint8_t page, uint8_t out[16])
{
	return read16(io, page, out);
}

int ait_mfc_auth(const ait_rc522_io_t *io, uint8_t block, const uint8_t key[6], const ait_picc_t *c)
{
	const uint8_t *u = c->uid_len == 4 ? c->uid : c->uid + c->uid_len - 4;
	uint8_t irq, st;
	W(RC_COMMAND, RC_CMD_IDLE);
	W(RC_COMIRQ, 0x7F);
	W(RC_FIFOLEVEL, 0x80);
	W(RC_FIFODATA, 0x60);
	W(RC_FIFODATA, block);
	for (int i = 0; i < 6; i++) {
		W(RC_FIFODATA, key[i]);
	}
	for (int i = 0; i < 4; i++) {
		W(RC_FIFODATA, u[i]);
	}
	W(RC_COMMAND, RC_CMD_MFAUTHENT);
	uint32_t t0 = io->now_ms(io->ctx);
	for (;;) {
		R(RC_COMIRQ, &irq);
		if (irq & IRQ_IDLE) {
			break;
		}
		if ((irq & IRQ_TIMER) || io->now_ms(io->ctx) - t0 > WAIT_MS) {
			W(RC_COMMAND, RC_CMD_IDLE);
			return AIT_RC_AUTH;
		}
	}
	R(RC_STATUS2, &st);
	return (st & STATUS2_CRYPTO1) ? AIT_RC_OK : AIT_RC_AUTH;
}

int ait_mfc_read(const ait_rc522_io_t *io, uint8_t block, uint8_t out[16])
{
	return read16(io, block, out);
}

void ait_mfc_stop(const ait_rc522_io_t *io)
{
	io->wr(io->ctx, RC_STATUS2, 0x00);
}

const char *ait_tag_type_name(uint8_t type)
{
	switch (type) {
	case AIT_TAG_T2:
		return "type2";
	case AIT_TAG_MFC_1K:
		return "mifare_classic_1k";
	case AIT_TAG_MFC_4K:
		return "mifare_classic_4k";
	case AIT_TAG_MFC_MINI:
		return "mifare_mini";
	case AIT_TAG_ISO_DEP:
		return "iso14443_4";
	case AIT_TAG_NONE:
		return "none";
	default:
		return "other";
	}
}

void ait_uid_hex(const ait_picc_t *c, char *out)
{
	static const char hx[] = "0123456789ABCDEF";
	for (int i = 0; i < c->uid_len; i++) {
		out[2 * i] = hx[c->uid[i] >> 4];
		out[2 * i + 1] = hx[c->uid[i] & 15];
	}
	out[2 * c->uid_len] = 0;
}

bool ait_picc_same(const ait_picc_t *a, const ait_picc_t *b)
{
	return a->uid_len == b->uid_len && !memcmp(a->uid, b->uid, a->uid_len);
}

int ait_nfc_find(const ait_rc522_io_t *io, ait_picc_t *c)
{
	memset(c, 0, sizeof(*c));
	int r = ait_picc_request(io, true, c->atqa);
	if (r) {
		return r;
	}
	r = ait_picc_select(io, c);
	if (r == AIT_RC_ERR || r == AIT_RC_CRC || r == AIT_RC_COLLISION) {
		/* once more from the top: a card moving through the field garbles a frame now and then */
		uint8_t atqa[2];
		if (ait_picc_request(io, true, atqa) == AIT_RC_OK) {
			r = ait_picc_select(io, c);
		}
	}
	return r;
}

static uint8_t classify(uint8_t sak)
{
	switch (sak & 0x7F) {
	case 0x00:
		return AIT_TAG_T2;
	case 0x08:
	case 0x28:
		return AIT_TAG_MFC_1K;
	case 0x18:
	case 0x38:
		return AIT_TAG_MFC_4K;
	case 0x09:
		return AIT_TAG_MFC_MINI;
	default:
		return (sak & 0x20) ? AIT_TAG_ISO_DEP : AIT_TAG_OTHER;
	}
}

static void parse(ait_nfc_tag_t *tag, const uint8_t *area, size_t len, bool more_possible)
{
	const uint8_t *msg;
	size_t mlen = 0, need = 0;
	int r = ait_ndef_find(area, len, &msg, &mlen, &need);
	if (r == AIT_NDEF_SHORT && !more_possible) {
		tag->ndef = AIT_NDEF_SHORT;
		return;
	}
	if (r) {
		tag->ndef = r;
		return;
	}
	int n = ait_ndef_parse(msg, mlen, tag->rec, AIT_NFC_MAX_REC);
	if (n < 0) {
		tag->ndef = n;
		return;
	}
	tag->nrec = n;
	tag->ndef = 0;
}

static void read_t2(const ait_rc522_io_t *io, ait_nfc_tag_t *tag, uint8_t *area)
{
	uint8_t blk[16];
	int r = ait_t2_read(io, 3, blk);     /* pages 3-6: the capability container and the area's start */
	if (r) {
		tag->ndef = r;
		return;
	}
	if (blk[0] != 0xE1) {
		tag->ndef = AIT_NDEF_NONE;      /* not NDEF formatted */
		return;
	}
	size_t size = (size_t)blk[2] * 8;
	size_t limit = size && size < AIT_NFC_AREA_MAX ? size : AIT_NFC_AREA_MAX;
	tag->area_size = (uint16_t)size;
	memcpy(area, blk + 4, 12);
	size_t have = 12;
	uint8_t page = 7;
	for (;;) {
		const uint8_t *msg;
		size_t mlen, need = 0;
		size_t cut = have < limit ? have : limit;
		int f = ait_ndef_find(area, cut, &msg, &mlen, &need);
		if (f != AIT_NDEF_SHORT || have >= limit) {
			break;
		}
		r = ait_t2_read(io, page, blk);
		if (r) {
			tag->area_read = (uint16_t)cut;
			tag->ndef = r;
			return;
		}
		size_t take = limit - have < 16 ? limit - have : 16;
		memcpy(area + have, blk, take);
		have += take;
		page = (uint8_t)(page + 4);
	}
	tag->area_read = (uint16_t)(have < limit ? have : limit);
	parse(tag, area, tag->area_read, false);
}

static void read_mfc(const ait_rc522_io_t *io, ait_nfc_tag_t *tag, uint8_t *area)
{
	static const uint8_t ndef_key[6] = { 0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7 };   /* NFC Forum public key */
	int sectors = tag->type == AIT_TAG_MFC_MINI ? 5 : 16;
	size_t have = 0;
	for (int s = 1; s < sectors && have + 48 <= AIT_NFC_AREA_MAX; s++) {
		int r = ait_mfc_auth(io, (uint8_t)(s * 4), ndef_key, &tag->card);
		if (r) {
			ait_mfc_stop(io);
			tag->area_read = (uint16_t)have;
			if (s == 1) {
				tag->ndef = AIT_NDEF_NONE;   /* no NDEF sector (or another key) */
			} else {
				parse(tag, area, have, false);
			}
			return;
		}
		for (int b = 0; b < 3; b++) {
			r = ait_mfc_read(io, (uint8_t)(s * 4 + b), area + have);
			if (r) {
				ait_mfc_stop(io);
				tag->area_read = (uint16_t)have;
				tag->ndef = r;
				return;
			}
			have += 16;
		}
		const uint8_t *msg;
		size_t mlen, need = 0;
		if (ait_ndef_find(area, have, &msg, &mlen, &need) != AIT_NDEF_SHORT) {
			break;
		}
	}
	ait_mfc_stop(io);
	tag->area_read = (uint16_t)have;
	parse(tag, area, have, false);
}

void ait_nfc_read(const ait_rc522_io_t *io, const ait_picc_t *c, ait_nfc_tag_t *tag)
{
	uint8_t area[AIT_NFC_AREA_MAX];
	memset(tag, 0, sizeof(*tag));
	tag->card = *c;
	tag->type = classify(c->sak);
	tag->ndef = 1;
	switch (tag->type) {
	case AIT_TAG_T2:
		read_t2(io, tag, area);
		break;
	case AIT_TAG_MFC_1K:
	case AIT_TAG_MFC_4K:
	case AIT_TAG_MFC_MINI:
		read_mfc(io, tag, area);
		break;
	default:
		break;
	}
}

void ait_nfc_track_init(ait_nfc_track_t *t, uint32_t gone_ms)
{
	memset(t, 0, sizeof(*t));
	t->gone_ms = gone_ms;
}

int ait_nfc_track(ait_nfc_track_t *t, const ait_picc_t *c, uint32_t now)
{
	if (c) {
		if (t->present && ait_picc_same(&t->card, c)) {
			t->last_seen = now;
			return AIT_NFC_EV_NONE;
		}
		t->present = true;
		t->card = *c;
		t->last_seen = now;
		return AIT_NFC_EV_ARRIVED;
	}
	if (t->present && now - t->last_seen >= t->gone_ms) {
		t->present = false;
		return AIT_NFC_EV_LEFT;
	}
	return AIT_NFC_EV_NONE;
}
