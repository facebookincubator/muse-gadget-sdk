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

/* Host checks for the storage component's portable cores: NDEF, the MFRC522 / ISO 14443 A path over a
 * modelled reader and cards, USB mass storage (BOT/SCSI) over a RAM disk, the console line assembler, the
 * JSON helpers, the eyes' JPEG frame check and their AVIs' RIFF walk. Exit 1 on any failure. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ait_avi.h"
#include "ait_jpeg.h"
#include "ait_msc.h"
#include "ait_ndef.h"
#include "ait_rc522.h"
#include "ait_text.h"
#include "sim_rc522.h"

static int fails, checks;
#define CHECK(c, ...)                                               \
	do {                                                        \
		checks++;                                           \
		if (!(c)) {                                         \
			fails++;                                    \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
		}                                                   \
	} while (0)

/* ---- NDEF builders ---- */
static int rec(uint8_t *out, uint8_t flags, uint8_t tnf, const char *type, const uint8_t *pl, int pln)
{
	int n = 0, tl = (int)strlen(type);
	bool sr = pln < 256;
	out[n++] = (uint8_t)(flags | (sr ? 0x10 : 0) | tnf);
	out[n++] = (uint8_t)tl;
	if (sr) {
		out[n++] = (uint8_t)pln;
	} else {
		out[n++] = (uint8_t)(pln >> 24);
		out[n++] = (uint8_t)(pln >> 16);
		out[n++] = (uint8_t)(pln >> 8);
		out[n++] = (uint8_t)pln;
	}
	memcpy(out + n, type, (size_t)tl);
	n += tl;
	memcpy(out + n, pl, (size_t)pln);
	return n + pln;
}

static int text_rec(uint8_t *out, uint8_t flags, const char *lang, const char *text)
{
	uint8_t pl[1024];
	int ll = (int)strlen(lang), tl = (int)strlen(text);
	pl[0] = (uint8_t)ll;
	memcpy(pl + 1, lang, (size_t)ll);
	memcpy(pl + 1 + ll, text, (size_t)tl);
	return rec(out, flags, 1, "T", pl, 1 + ll + tl);
}

static int uri_rec(uint8_t *out, uint8_t flags, uint8_t code, const char *rest)
{
	uint8_t pl[256];
	int n = (int)strlen(rest);
	pl[0] = code;
	memcpy(pl + 1, rest, (size_t)n);
	return rec(out, flags, 1, "U", pl, n + 1);
}

static int tlv(uint8_t *out, const uint8_t *msg, int n)
{
	int k = 0;
	out[k++] = 0x03;
	if (n < 0xFF) {
		out[k++] = (uint8_t)n;
	} else {
		out[k++] = 0xFF;
		out[k++] = (uint8_t)(n >> 8);
		out[k++] = (uint8_t)n;
	}
	memcpy(out + k, msg, (size_t)n);
	k += n;
	out[k++] = 0xFE;
	return k;
}

static void test_ndef(void)
{
	uint8_t msg[2048], area[2100];
	ait_ndef_record_t r[4];
	const uint8_t *m;
	size_t ml, need;

	/* one text record */
	int n = text_rec(msg, 0xC0, "en", "Hello");
	int a = tlv(area, msg, n);
	CHECK(ait_ndef_find(area, (size_t)a, &m, &ml, &need) == 0 && ml == (size_t)n, "find text");
	CHECK(ait_ndef_parse(m, ml, r, 4) == 1, "one record");
	CHECK(r[0].kind == AIT_NDEF_TEXT && !strcmp(r[0].value, "Hello") && !strcmp(r[0].lang, "en"), "text %s", r[0].value);

	/* text + URI, after a lock control TLV and NULLs */
	n = text_rec(msg, 0x80, "en-US", "Fox the explorer");
	n += uri_rec(msg + n, 0x40, 0x04, "muse.example/c/fox");
	uint8_t pre[] = { 0x00, 0x01, 0x03, 0xA0, 0x10, 0x44, 0x00 };
	memcpy(area, pre, sizeof(pre));
	a = (int)sizeof(pre) + tlv(area + sizeof(pre), msg, n);
	CHECK(ait_ndef_find(area, (size_t)a, &m, &ml, &need) == 0, "find after lock TLV");
	CHECK(ait_ndef_parse(m, ml, r, 4) == 2, "two records");
	CHECK(r[1].kind == AIT_NDEF_URI && !strcmp(r[1].value, "https://muse.example/c/fox"), "uri %s", r[1].value);
	CHECK(!strcmp(r[0].lang, "en-US"), "lang %s", r[0].lang);

	/* a short area asks for more */
	CHECK(ait_ndef_find(area, 12, &m, &ml, &need) == AIT_NDEF_SHORT && need == (size_t)a - 1, "short: need %zu", need);
	/* empty and absent */
	uint8_t empty[] = { 0x03, 0x00, 0xFE };
	CHECK(ait_ndef_find(empty, 3, &m, &ml, &need) == AIT_NDEF_NONE, "empty TLV");
	uint8_t term[] = { 0x00, 0xFE, 0x03, 0x05 };
	CHECK(ait_ndef_find(term, 4, &m, &ml, &need) == AIT_NDEF_NONE, "terminator");

	/* MIME JSON, external type, binary payload */
	const char *js = "{\"character\":\"fox\",\"level\":3}";
	n = rec(msg, 0x80, 2, "application/json", (const uint8_t *)js, (int)strlen(js));
	n += rec(msg + n, 0x00, 4, "muse.example:card", (const uint8_t *)"fox", 3);
	uint8_t bin[5] = { 0x00, 0x01, 0xFF, 0x10, 0x7F };
	n += rec(msg + n, 0x40, 2, "application/octet-stream", bin, 5);
	CHECK(ait_ndef_parse(msg, (size_t)n, r, 4) == 3, "three records");
	CHECK(r[0].kind == AIT_NDEF_MIME && !strcmp(r[0].type, "application/json") && !strcmp(r[0].value, js), "mime");
	CHECK(r[1].kind == AIT_NDEF_EXTERNAL && !strcmp(r[1].value, "fox"), "external");
	CHECK(r[2].hex && !strcmp(r[2].value, "0001ff107f"), "hex %s", r[2].value);

	/* a long record (4-byte length) in a 3-byte-length TLV: the value is cut on a character */
	char big[600];
	for (int i = 0; i < 599; i++) {
		big[i] = (char)('a' + i % 26);
	}
	big[599] = 0;
	memcpy(big + 190, "\xc3\xa9", 2);          /* an é across the cut */
	n = text_rec(msg, 0xC0, "en", big);
	a = tlv(area, msg, n);
	CHECK(area[1] == 0xFF, "3-byte TLV length");
	CHECK(ait_ndef_find(area, (size_t)a, &m, &ml, &need) == 0, "find long");
	CHECK(ait_ndef_parse(m, ml, r, 4) == 1 && r[0].truncated && strlen(r[0].value) == 190, "cut at %zu", strlen(r[0].value));
	CHECK(r[0].payload_len == 602, "payload_len %u", r[0].payload_len);

	/* UTF-16 text */
	uint8_t u16[] = { 0x82, 'e', 'n', 0x00, 'H', 0x00, 'i', 0x00, 0xE9 };
	n = rec(msg, 0xC0, 1, "T", u16, sizeof(u16));
	CHECK(ait_ndef_parse(msg, (size_t)n, r, 4) == 1 && !strcmp(r[0].value, "Hi\xc3\xa9"), "utf16 %s", r[0].value);

	/* text from a stranger's card: control characters (C0, DEL, C1) dropped, a tab a space, bytes that aren't
	 * UTF-8 made '?', the language code printable ASCII; the same for a URI and a UTF-16 text */
	n = text_rec(msg, 0x80, "e\x01", "Hi\x1b[31m\r\n@fake\x7f\xc2\x9b\xff\xc0\xafok\tend\xed\xa0\x80");
	n += uri_rec(msg + n, 0x00, 0x04, "x.example/\x1b]0;t\x07");
	uint8_t u16bad[] = { 0x82, 'e', 'n', 0x00, 'A', 0x00, 0x07, 0xD8, 0x00, 0x00, 'B' };
	n += rec(msg + n, 0x40, 1, "T", u16bad, sizeof(u16bad));
	CHECK(ait_ndef_parse(msg, (size_t)n, r, 4) == 3, "three records");
	CHECK(!strcmp(r[0].value, "Hi[31m@fake???ok end???") && !strcmp(r[0].lang, "e?"), "text cleaned [%s] [%s]", r[0].value,
	      r[0].lang);
	CHECK(!strcmp(r[1].value, "https://x.example/]0;t"), "uri cleaned [%s]", r[1].value);
	CHECK(!strcmp(r[2].value, "A???B"), "utf16 cleaned [%s]", r[2].value);

	/* malformed: payload past the end */
	uint8_t bad[] = { 0xD1, 0x01, 0x20, 'T', 0x02 };
	CHECK(ait_ndef_parse(bad, sizeof(bad), r, 4) == AIT_NDEF_BAD, "bad length");
	/* more records than kept: counted */
	n = 0;
	for (int i = 0; i < 5; i++) {
		n += text_rec(msg + n, (uint8_t)((i == 0 ? 0x80 : 0) | (i == 4 ? 0x40 : 0)), "en", "x");
	}
	CHECK(ait_ndef_parse(msg, (size_t)n, r, 2) == 5, "count all");
	CHECK(!strcmp(ait_ndef_uri_prefix(0x23), "urn:nfc:") && !strcmp(ait_ndef_uri_prefix(0x99), ""), "prefixes");
}

/* ---- reader ---- */
static void field_on(const ait_rc522_io_t *io)
{
	ait_rc522_setup(io);
	ait_rc522_antenna(io, true);
}

static void test_reader(void)
{
	sim_t s;
	ait_rc522_io_t io;
	sim_init(&s);
	sim_io(&s, &io);
	uint8_t v = 0;
	CHECK(io.rd(io.ctx, RC_VERSION, &v) == 0 && ait_rc522_known_version(v), "version %02x", v);
	CHECK(ait_rc522_setup(&io) == 0, "setup");

	ait_picc_t c;
	ait_nfc_tag_t tag;
	char hex[24];

	/* empty field */
	field_on(&io);
	CHECK(ait_nfc_find(&io, &c) == AIT_RC_TIMEOUT, "empty field");

	/* an NTAG213 with a text and a URI */
	uint8_t msg[800], area[900];
	int n = text_rec(msg, 0x80, "en", "Fox");
	n += uri_rec(msg + n, 0x40, 0x04, "muse.example/c/fox");
	int a = tlv(area, msg, n);
	static const uint8_t uid7[7] = { 0x04, 0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6 };
	sim_tag_t ntag;
	sim_tag_t2(&ntag, uid7, area, a, 144);
	sim_add(&s, &ntag);
	field_on(&io);
	CHECK(ait_nfc_find(&io, &c) == 0, "find ntag");
	ait_uid_hex(&c, hex);
	CHECK(c.uid_len == 7 && !strcmp(hex, "04A1B2C3D4E5F6") && c.sak == 0x00, "ntag uid %s sak %02x", hex, c.sak);
	CHECK(c.atqa[0] == 0x44, "atqa");
	ait_nfc_read(&io, &c, &tag);
	CHECK(tag.type == AIT_TAG_T2 && tag.ndef == 0 && tag.nrec == 2, "ntag read: ndef %d nrec %d", tag.ndef, tag.nrec);
	CHECK(!strcmp(tag.rec[0].value, "Fox") && !strcmp(tag.rec[1].value, "https://muse.example/c/fox"), "ntag recs");
	CHECK(tag.area_size == 144, "area size %u", tag.area_size);
	long ops_ntag = s.ops;
	printf("  ntag213 find+read: %ld register accesses, %d frames\n", ops_ntag, s.frames);

	/* an unformatted Type 2 */
	sim_clear(&s);
	sim_tag_t raw;
	sim_tag_t2(&raw, uid7, NULL, 0, 48);
	sim_add(&s, &raw);
	field_on(&io);
	CHECK(ait_nfc_find(&io, &c) == 0, "find raw");
	ait_nfc_read(&io, &c, &tag);
	CHECK(tag.ndef == AIT_NDEF_NONE && tag.nrec == 0, "unformatted: %d", tag.ndef);

	/* an NTAG216 with more NDEF than the read limit */
	sim_clear(&s);
	char big[700];
	memset(big, 'z', 699);
	big[699] = 0;
	n = text_rec(msg, 0xC0, "en", big);
	a = tlv(area, msg, n);
	sim_tag_t big216;
	sim_tag_t2(&big216, uid7, area, a, 888);
	sim_add(&s, &big216);
	field_on(&io);
	CHECK(ait_nfc_find(&io, &c) == 0, "find 216");
	ait_nfc_read(&io, &c, &tag);
	CHECK(tag.ndef == AIT_NDEF_SHORT && tag.area_read == AIT_NFC_AREA_MAX, "216: ndef %d read %u", tag.ndef, tag.area_read);

	/* MIFARE Classic 1K with NDEF in sector 1 and on into sector 2 */
	sim_clear(&s);
	n = text_rec(msg, 0x80, "en", "Owl, wise and sleepy, likes the moon");
	n += uri_rec(msg + n, 0x40, 0x03, "example.org/owl");
	a = tlv(area, msg, n);
	CHECK(a > 48, "spans two sectors (%d)", a);
	static const uint8_t uid4[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
	sim_tag_t mfc;
	sim_tag_mfc(&mfc, uid4, 4, area, a, true);
	sim_add(&s, &mfc);
	field_on(&io);
	CHECK(ait_nfc_find(&io, &c) == 0 && c.uid_len == 4 && c.sak == 0x08, "find classic");
	ait_nfc_read(&io, &c, &tag);
	CHECK(tag.type == AIT_TAG_MFC_1K && tag.ndef == 0 && tag.nrec == 2, "classic read %d %d", tag.ndef, tag.nrec);
	CHECK(!strcmp(tag.rec[1].value, "http://example.org/owl"), "classic uri %s", tag.rec[1].value);
	CHECK(tag.area_read == 96, "two sectors read (%u)", tag.area_read);

	/* Classic without the NDEF key */
	sim_clear(&s);
	sim_tag_mfc(&mfc, uid4, 4, area, a, false);
	sim_add(&s, &mfc);
	field_on(&io);
	CHECK(ait_nfc_find(&io, &c) == 0, "find classic 2");
	ait_nfc_read(&io, &c, &tag);
	CHECK(tag.ndef == AIT_NDEF_NONE, "no NDEF key: %d", tag.ndef);

	/* a 10-byte UID through three cascade levels */
	sim_clear(&s);
	static const uint8_t uid10[10] = { 0x08, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99 };
	sim_tag_mfc(&mfc, uid10, 10, NULL, 0, true);
	mfc.sak = 0x20;
	sim_add(&s, &mfc);
	field_on(&io);
	CHECK(ait_nfc_find(&io, &c) == 0 && c.uid_len == 10 && !memcmp(c.uid, uid10, 10), "10-byte uid");
	ait_nfc_read(&io, &c, &tag);
	CHECK(tag.type == AIT_TAG_ISO_DEP && tag.ndef == 1, "iso-dep: uid only");

	/* two cards that collide late (last bit of the first level) and early (first bit) */
	static const uint8_t ua[4] = { 0x11, 0x22, 0x33, 0x44 }, ub[4] = { 0x11, 0x22, 0x33, 0xC4 };
	static const uint8_t uc[4] = { 0x01, 0x22, 0x33, 0x44 }, ud[4] = { 0x00, 0x22, 0x33, 0x44 };
	const uint8_t *pairs[2][2] = { { ua, ub }, { uc, ud } };
	for (int p = 0; p < 2; p++) {
		sim_clear(&s);
		sim_tag_t t1, t2;
		sim_tag_mfc(&t1, pairs[p][0], 4, NULL, 0, true);
		sim_tag_mfc(&t2, pairs[p][1], 4, NULL, 0, true);
		sim_add(&s, &t1);
		sim_add(&s, &t2);
		field_on(&io);
		ait_picc_t c1, c2;
		CHECK(ait_nfc_find(&io, &c1) == 0, "collision %d: first", p);
		/* the colliding bit is taken as 1 */
		const uint8_t *want = (pairs[p][0][3] & 0x80) || (pairs[p][0][0] & 1) ? pairs[p][0] : pairs[p][1];
		if (p == 0) {
			want = ub;
		}
		CHECK(!memcmp(c1.uid, want, 4), "collision %d: picks the 1 bit", p);
		CHECK(ait_picc_halt(&io) == 0, "halt");
		CHECK(ait_picc_request(&io, false, c2.atqa) == 0 && ait_picc_select(&io, &c2) == 0, "collision %d: second", p);
		CHECK(!ait_picc_same(&c1, &c2) && (!memcmp(c2.uid, pairs[p][0], 4) || !memcmp(c2.uid, pairs[p][1], 4)),
		      "collision %d: the other card", p);
		/* the halted one stays quiet for REQA, wakes for WUPA */
		CHECK(ait_picc_halt(&io) == 0, "halt 2");
		CHECK(ait_picc_request(&io, false, c2.atqa) == AIT_RC_TIMEOUT, "both halted: REQA quiet");
		CHECK(ait_picc_request(&io, true, c2.atqa) == 0, "WUPA wakes");
	}
}

/* ---- USB mass storage ---- */
#define DISK_BLOCKS 64
static uint8_t disk[DISK_BLOCKS * 512];
static uint32_t disk_blocks = DISK_BLOCKS;
static int disk_fail_lba = -1, ejected, stalled;
static uint32_t disk_held;      /* blocks written that the medium holds back until a sync, as the card's driver does */
static int disk_sync_fail;
static uint8_t txlog[70000];
static size_t txn;
static uint32_t tx_lens[64];
static int tx_n;
static const uint8_t *pend_send;
static uint32_t pend_send_len;
static uint8_t *pend_recv;
static uint32_t pend_recv_len;

static uint32_t m_blocks(void *c)
{
	(void)c;
	return disk_blocks;
}

static int m_read(void *c, uint32_t lba, uint32_t n, uint8_t *buf)
{
	(void)c;
	if (disk_fail_lba >= 0 && (int)lba <= disk_fail_lba && disk_fail_lba < (int)(lba + n)) {
		return -1;
	}
	memcpy(buf, disk + lba * 512, n * 512);
	return 0;
}

static int m_write(void *c, uint32_t lba, uint32_t n, const uint8_t *buf)
{
	(void)c;
	memcpy(disk + lba * 512, buf, n * 512);
	disk_held += n;
	return 0;
}

static int m_sync(void *c)
{
	(void)c;
	if (disk_sync_fail) {
		return -1;
	}
	disk_held = 0;
	return 0;
}

static void m_eject(void *c)
{
	(void)c;
	ejected++;
}

static void m_send(void *c, const uint8_t *b, uint32_t n)
{
	(void)c;
	pend_send = b;
	pend_send_len = n;
}

/* The device controller copies each packet it receives whole: a read for less than whole packets would let
 * a host write past it. */
static int short_recvs;
static void m_recv(void *c, uint8_t *b, uint32_t n)
{
	(void)c;
	short_recvs += n % AIT_MSC_PACKET != 0;
	pend_recv = b;
	pend_recv_len = n;
}

static void m_stall(void *c)
{
	(void)c;
	stalled++;
}

static const ait_msc_io_t mio = { m_blocks, m_read, m_write, m_sync, m_eject, m_send, m_recv, m_stall, NULL,
				  "Muse", "Gadget AIT1 SD", "0100" };

/* Runs one command as a Bulk-Only Transport host does: the CBW, then the data stage, then the 13-byte CSW as
 * the very next bulk-in transfer. On data-in, each send is recorded in tx_lens[0..tx_n) and appended to txlog
 * (txn bytes); a short packet (0 bytes or not a multiple of AIT_MSC_PACKET) or reaching dlen ends the host's
 * data stage, so anything other than the CSW after it fails with -5 (and resets the device as a host does). On
 * data-out, dlen bytes (out, or zeros) go into whatever reads the device posts. Returns the CSW status (or
 * negative on a framing error). */
static int cmd(ait_msc_t *m, const uint8_t *cb, int cblen, uint32_t dlen, bool in, const uint8_t *out,
	       uint32_t *residue)
{
	uint8_t cbw[31] = { 0x55, 0x53, 0x42, 0x43, 0x78, 0x56, 0x34, 0x12 };
	cbw[8] = (uint8_t)dlen;
	cbw[9] = (uint8_t)(dlen >> 8);
	cbw[10] = (uint8_t)(dlen >> 16);
	cbw[11] = (uint8_t)(dlen >> 24);
	cbw[12] = in ? 0x80 : 0x00;
	cbw[14] = (uint8_t)cblen;
	memcpy(cbw + 15, cb, (size_t)cblen);
	txn = 0;
	tx_n = 0;
	if (!pend_recv || pend_recv_len < 31) {
		return -2;
	}
	memcpy(pend_recv, cbw, 31);
	pend_recv = NULL;
	ait_msc_out_done(m, 31);
	uint32_t sent_out = 0, host_out = in ? 0 : dlen;
	bool data_done = !in || dlen == 0;
	for (int guard = 0; guard < 10000; guard++) {
		if (pend_send) {
			const uint8_t *b = pend_send;
			uint32_t n = pend_send_len;
			pend_send = NULL;
			if (!data_done) {
				if (n > dlen - txn || n > sizeof(txlog) - txn) {
					ait_msc_reset(m);
					return -4;      /* data-in past dlen */
				}
				if (n) {
					memcpy(txlog + txn, b, n);
				}
				txn += n;
				if (tx_n < (int)(sizeof(tx_lens) / sizeof(tx_lens[0]))) {
					tx_lens[tx_n++] = n;
				}
				if (n == 0 || n % AIT_MSC_PACKET != 0 || txn == dlen) {
					data_done = true;
				}
				ait_msc_in_done(m);
				continue;
			}
			if (n != AIT_MSC_CSW_LEN || b[0] != 0x55 || b[1] != 0x53 || b[2] != 0x42 || b[3] != 0x53) {
				ait_msc_reset(m);
				return -5;              /* not a CSW where the host reads status */
			}
			if (residue) {
				*residue = (uint32_t)b[8] | (uint32_t)b[9] << 8 | (uint32_t)b[10] << 16 | (uint32_t)b[11] << 24;
			}
			int st = b[12];
			if (b[4] != 0x78 || b[5] != 0x56 || b[6] != 0x34 || b[7] != 0x12) {
				st = -3;                /* tag mismatch */
			}
			ait_msc_in_done(m);
			return st;
		} else if (pend_recv && sent_out < host_out) {
			uint8_t *b = pend_recv;
			uint32_t n = pend_recv_len < host_out - sent_out ? pend_recv_len : host_out - sent_out;
			pend_recv = NULL;
			if (out) {
				memcpy(b, out + sent_out, n);
			} else {
				memset(b, 0, n);
			}
			sent_out += n;
			ait_msc_out_done(m, n);
		} else {
			return -1;
		}
	}
	return -1;
}

static void test_msc(void)
{
	static ait_msc_t m;
	uint32_t res = 0;
	ait_msc_init(&m, &mio);
	ait_msc_reset(&m);
	CHECK(pend_recv && pend_recv_len == AIT_MSC_PACKET, "waits for a CBW, in a whole packet");

	uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };
	/* first command after the medium appears: INQUIRY passes (no attention for it) */
	CHECK(cmd(&m, inq, 6, 36, true, NULL, &res) == 0 && txn == 36 && res == 0, "inquiry");
	CHECK(!memcmp(txlog + 8, "Muse    Gadget AIT1 SD  0100", 28) && txlog[1] == 0x80, "inquiry strings");
	uint8_t tur[6] = { 0 };
	CHECK(cmd(&m, tur, 6, 0, false, NULL, &res) == 1, "unit attention first");
	uint8_t rs[6] = { 0x03, 0, 0, 0, 18, 0 };
	CHECK(cmd(&m, rs, 6, 18, true, NULL, &res) == 0 && txlog[2] == 0x06 && txlog[12] == 0x28, "sense: medium changed");
	CHECK(cmd(&m, tur, 6, 0, false, NULL, &res) == 0, "ready");

	uint8_t cap[10] = { 0x25 };
	CHECK(cmd(&m, cap, 10, 8, true, NULL, &res) == 0 && txn == 8, "read capacity");
	CHECK(txlog[3] == DISK_BLOCKS - 1 && txlog[6] == 0x02, "capacity values");

	/* write 10 blocks at 3 (two transfers), read them back */
	static uint8_t pat[10 * 512];
	for (int i = 0; i < (int)sizeof(pat); i++) {
		pat[i] = (uint8_t)(i * 7 + 3);
	}
	uint8_t w10[10] = { 0x2A, 0, 0, 0, 0, 3, 0, 0, 10, 0 };
	CHECK(cmd(&m, w10, 10, sizeof(pat), false, pat, &res) == 0 && res == 0, "write10");
	CHECK(!memcmp(disk + 3 * 512, pat, sizeof(pat)), "written");
	uint8_t r10[10] = { 0x28, 0, 0, 0, 0, 3, 0, 0, 10, 0 };
	CHECK(cmd(&m, r10, 10, sizeof(pat), true, NULL, &res) == 0 && txn == sizeof(pat) && !memcmp(txlog, pat, sizeof(pat)),
	      "read10");
	CHECK(m.reads == 10 && m.writes == 10, "counters %u %u", m.reads, m.writes);

	/* the host's flush answers once every block it wrote is on the medium; one that doesn't take fails */
	uint8_t sync10[10] = { 0x35 };
	CHECK(disk_held == 10 && cmd(&m, sync10, 10, 0, false, NULL, &res) == 0 && disk_held == 0,
	      "synchronize cache: the writes on the medium first");
	CHECK(cmd(&m, w10, 10, sizeof(pat), false, pat, &res) == 0 && disk_held == 10, "written again");
	disk_sync_fail = 1;
	CHECK(cmd(&m, sync10, 10, 0, false, NULL, &res) == 1, "a flush that doesn't take fails");
	CHECK(cmd(&m, rs, 6, 18, true, NULL, &res) == 0 && txlog[2] == 0x03 && txlog[12] == 0x03, "sense: write fault");
	disk_sync_fail = 0;

	/* out of range */
	uint8_t r_oor[10] = { 0x28, 0, 0, 0, 0, 60, 0, 0, 8, 0 };
	CHECK(cmd(&m, r_oor, 10, 8 * 512, true, NULL, &res) == 1 && txn == 0 && tx_n == 1 && tx_lens[0] == 0 &&
	      res == 8 * 512, "out of range fails (ZLP then CSW), residue %u", res);
	CHECK(cmd(&m, rs, 6, 18, true, NULL, &res) == 0 && txlog[2] == 0x05 && txlog[12] == 0x21, "sense: LBA out of range");

	/* a read error: full data-in, the command fails with a medium error */
	disk_fail_lba = 5;
	CHECK(cmd(&m, r10, 10, sizeof(pat), true, NULL, &res) == 1 && txn == sizeof(pat), "read error fails");
	CHECK(cmd(&m, rs, 6, 18, true, NULL, &res) == 0 && txlog[2] == 0x03 && txlog[12] == 0x11, "sense: read error");
	disk_fail_lba = -1;

	/* a short answer to a longer request ends on its short packet, followed directly by the CSW with the residue */
	CHECK(cmd(&m, inq, 6, 64, true, NULL, &res) == 0 && tx_n == 1 && tx_lens[0] == 36 && txn == 36 && res == 28,
	      "inquiry short transfer then CSW, residue %u", res);

	/* unknown command */
	uint8_t unk[6] = { 0xC5 };
	CHECK(cmd(&m, unk, 6, 0, false, NULL, &res) == 1, "unknown fails");
	CHECK(cmd(&m, rs, 6, 18, true, NULL, &res) == 0 && txlog[2] == 0x05 && txlog[12] == 0x20, "sense: invalid command");

	/* a write the device refuses still takes the host's data in */
	uint8_t w_oor[10] = { 0x2A, 0, 0, 0, 0, 63, 0, 0, 2, 0 };
	CHECK(cmd(&m, w_oor, 10, 1024, false, pat, &res) == 1 && res == 1024, "write out of range, residue %u", res);
	/* and data out that isn't whole packets: taken in whole-packet reads, the short packet ends it */
	CHECK(cmd(&m, unk, 6, 100, false, NULL, &res) == 1 && res == 100, "100 bytes refused data out, residue %u", res);
	CHECK(cmd(&m, tur, 6, 0, false, NULL, &res) == 0, "next command after it");

	/* direction mismatch */
	CHECK(cmd(&m, r10, 10, sizeof(pat), false, pat, &res) == 2, "phase error");

	/* the medium goes: not ready; comes back: attention */
	disk_blocks = 0;
	CHECK(cmd(&m, tur, 6, 0, false, NULL, &res) == 1, "no medium");
	CHECK(cmd(&m, rs, 6, 18, true, NULL, &res) == 0 && txlog[2] == 0x02 && txlog[12] == 0x3A, "sense: no medium");
	CHECK(cmd(&m, cap, 10, 8, true, NULL, &res) == 1 && tx_n == 1 && tx_lens[0] == 0 && txn == 0 && res == 8,
	      "capacity without medium: ZLP then CSW, residue %u", res);
	disk_blocks = DISK_BLOCKS;
	CHECK(cmd(&m, tur, 6, 0, false, NULL, &res) == 1, "attention after the medium returns");
	CHECK(cmd(&m, tur, 6, 0, false, NULL, &res) == 0, "ready again");

	/* eject */
	uint8_t ssu[6] = { 0x1B, 0, 0, 0, 0x02, 0 };
	CHECK(cmd(&m, ssu, 6, 0, false, NULL, &res) == 0 && ejected == 1, "eject");

	/* mode sense (192-byte allocation) and format capacities (252): short data transfer, then the CSW directly */
	uint8_t ms6[6] = { 0x1A, 0, 0x3F, 0, 192, 0 };
	CHECK(cmd(&m, ms6, 6, 192, true, NULL, &res) == 0 && tx_n == 1 && tx_lens[0] == 4 && txn == 4 && txlog[0] == 3 &&
	      res == 188, "mode sense 6: 4-byte short transfer then CSW, residue %u", res);
	uint8_t rfc[10] = { 0x23, 0, 0, 0, 0, 0, 0, 0, 0xFC, 0 };
	CHECK(cmd(&m, rfc, 10, 0xFC, true, NULL, &res) == 0 && tx_n == 1 && tx_lens[0] == 12 && txn == 12 &&
	      txlog[3] == 8 && txlog[8] == 2 && res == 240,
	      "format capacities: 12-byte short transfer then CSW, residue %u", res);
	uint8_t rs64[6] = { 0x03, 0, 0, 0, 64, 0 };
	CHECK(cmd(&m, rs64, 6, 64, true, NULL, &res) == 0 && tx_n == 1 && tx_lens[0] == 18 && txn == 18 && res == 46,
	      "request sense 64: 18-byte short transfer then CSW, residue %u", res);
	/* short data that is an exact multiple of the packet size ends with a ZLP before the CSW */
	uint8_t r1[10] = { 0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0 };
	CHECK(cmd(&m, r1, 10, 1024, true, NULL, &res) == 0 && tx_n == 2 && tx_lens[0] == 512 && tx_lens[1] == 0 &&
	      txn == 512 && !memcmp(txlog, pat, 512) && res == 512,
	      "short exact-multiple read10: 512 bytes, ZLP, then CSW, residue %u", res);

	/* an invalid CBW stalls until a reset */
	uint8_t junk[31] = { 1, 2, 3 };
	memcpy(pend_recv, junk, 31);
	pend_recv = NULL;
	ait_msc_out_done(&m, 31);
	CHECK(stalled == 1 && !pend_recv && !pend_send, "invalid CBW stalls");
	ait_msc_reset(&m);
	CHECK(cmd(&m, tur, 6, 0, false, NULL, &res) == 0, "after reset");

	/* a full 64-byte packet where the CBW goes (a valid CBW in its first 31 bytes): the read holds it, and it's
	 * refused as a CBW */
	uint8_t big[AIT_MSC_PACKET] = { 0x55, 0x53, 0x42, 0x43, 0x78, 0x56, 0x34, 0x12 };
	big[14] = 6;
	CHECK(pend_recv && pend_recv_len >= sizeof(big), "the CBW read holds a whole packet");
	memcpy(pend_recv, big, sizeof(big));
	pend_recv = NULL;
	ait_msc_out_done(&m, sizeof(big));
	CHECK(stalled == 2 && !pend_recv && !pend_send, "a 64-byte CBW stalls");
	ait_msc_reset(&m);
	CHECK(cmd(&m, tur, 6, 0, false, NULL, &res) == 0, "after reset");
	CHECK(short_recvs == 0, "every OUT read is whole packets (%d weren't)", short_recvs);
}

/* ---- text ---- */
static void test_text(void)
{
	ait_line_t l;
	uint8_t e[4];
	size_t en;
	ait_line_init(&l);
	const char *in = "sd?\r\nnfc  scanx\x7f\r";
	int lines = 0;
	char got[2][64];
	for (const char *p = in; *p; p++) {
		if (ait_line_feed(&l, (uint8_t)*p, e, &en)) {
			strcpy(got[lines++], l.buf);
		}
	}
	CHECK(lines == 2 && !strcmp(got[0], "sd?") && !strcmp(got[1], "nfc  scan"), "lines %d [%s]", lines, got[1]);
	/* overflow drops the line; ctrl-C drops it too */
	for (int i = 0; i < 300; i++) {
		CHECK(!ait_line_feed(&l, 'a', NULL, NULL), "long");
	}
	CHECK(!ait_line_feed(&l, '\n', NULL, NULL), "overflowed line dropped");
	ait_line_feed(&l, 'x', NULL, NULL);
	ait_line_feed(&l, 0x03, NULL, NULL);
	CHECK(!ait_line_feed(&l, '\n', NULL, NULL), "ctrl-c");
	CHECK(ait_line_feed(&l, 'm', NULL, NULL) == false && ait_line_feed(&l, '\n', e, &en) && !strcmp(l.buf, "m") && en == 2,
	      "LF alone ends a line");

	char b[256];
	ait_json_t j;
	ait_json_init(&j, b, sizeof(b));
	ait_json_obj(&j);
	ait_json_key(&j, "ok");
	ait_json_bool(&j, true);
	ait_json_key(&j, "payload");
	ait_json_obj(&j);
	ait_json_key(&j, "text");
	ait_json_str(&j, "a\"b\\c\n\x01");
	ait_json_key(&j, "n");
	ait_json_int(&j, -42);
	ait_json_key(&j, "list");
	ait_json_arr(&j);
	ait_json_int(&j, 1);
	ait_json_int(&j, 2);
	ait_json_end_arr(&j);
	ait_json_end_obj(&j);
	ait_json_end_obj(&j);
	size_t n = ait_json_done(&j);
	CHECK(n && !strcmp(b, "{\"ok\":true,\"payload\":{\"text\":\"a\\\"b\\\\c\\n\\u0001\",\"n\":-42,\"list\":[1,2]}}"), "json %s", b);
	/* a string that isn't UTF-8 (a FAT name in code page 437) comes out as valid UTF-8 */
	ait_json_init(&j, b, sizeof(b));
	ait_json_str(&j, "\x82t\xc3\xa9\xe2\x82");
	CHECK(ait_json_done(&j) && !strcmp(b, "\"\\ufffdt\xc3\xa9\\ufffd\\ufffd\""), "json utf-8 %s", b);
	char small[40];
	ait_json_init(&j, small, sizeof(small));
	ait_json_obj(&j);
	ait_json_key(&j, "long");
	ait_json_str(&j, "0123456789012345678901234567890123456789");
	ait_json_end_obj(&j);
	n = ait_json_done(&j);
	CHECK(n == 0 || strstr(small, "\"ok\":false"), "overflow -> error (%s)", small);
	char big[128];
	ait_json_init(&j, big, sizeof(big));
	ait_json_obj(&j);
	ait_json_key(&j, "long");
	ait_json_str(&j, "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890");
	ait_json_end_obj(&j);
	n = ait_json_done(&j);
	CHECK(n > 0 && strstr(big, "\"code\":\"failed\""), "overflow error result %s", big);
	/* an entry that doesn't fit is taken back whole, and the rest still closes */
	ait_json_init(&j, big, sizeof(big));
	ait_json_obj(&j);
	ait_json_key(&j, "list");
	ait_json_arr(&j);
	ait_json_str(&j, "a");
	ait_json_mark_t mk = ait_json_mark(&j);
	ait_json_str(&j, "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890");
	ait_json_rewind(&j, mk);
	ait_json_end_arr(&j);
	ait_json_end_obj(&j);
	n = ait_json_done(&j);
	CHECK(n > 0 && !strcmp(big, "{\"list\":[\"a\"]}"), "rewind %s", big);

	char s[32];
	long long num = 0;
	bool bv = false;
	const char *obj = " {\"path\":\"/sd0/eyes\",\"nested\":{\"a\":[1,{\"b\":2}]},\"loop\":true,\"n\":12,\"f\":1.5,\"u\":\"\\u00e9x\"} ";
	CHECK(ait_json_is_object(obj), "object");
	CHECK(ait_json_get(obj, "path", s, sizeof(s), NULL, NULL) == AIT_JV_STRING && !strcmp(s, "/sd0/eyes"), "get string");
	char s4[4];
	CHECK(ait_json_get(obj, "path", s4, sizeof(s4), NULL, NULL) == AIT_JV_LONG, "a string past its buffer isn't cut short");
	CHECK(ait_json_get(obj, "loop", NULL, 0, NULL, &bv) == AIT_JV_BOOL && bv, "get bool");
	CHECK(ait_json_get(obj, "n", NULL, 0, &num, NULL) == AIT_JV_NUMBER && num == 12, "get int");
	CHECK(ait_json_get(obj, "f", NULL, 0, &num, NULL) == AIT_JV_OTHER, "float is not an integer");
	CHECK(ait_json_get(obj, "u", s, sizeof(s), NULL, NULL) == AIT_JV_STRING && !strcmp(s, "\xc3\xa9x"), "unicode escape");
	CHECK(ait_json_get(obj, "missing", s, sizeof(s), NULL, NULL) == AIT_JV_NONE, "missing");
	CHECK(ait_json_get(obj, "a", s, sizeof(s), NULL, NULL) == AIT_JV_NONE, "nested keys don't count");
	CHECK(ait_json_get("{}", "x", s, sizeof(s), NULL, NULL) == AIT_JV_NONE, "empty object");
	CHECK(ait_json_get(NULL, "x", s, sizeof(s), NULL, NULL) == AIT_JV_NONE, "no params");
	CHECK(ait_json_get("[1]", "x", s, sizeof(s), NULL, NULL) == AIT_JV_OTHER, "not an object");
	CHECK(!ait_json_is_object("{\"a\":}"), "broken");
}

/* ---- the eyes' JPEG frame check (ait_jpeg.c) ---- */
static size_t seg(uint8_t *out, uint8_t m, const uint8_t *body, size_t n)
{
	out[0] = 0xFF;
	out[1] = m;
	out[2] = (uint8_t)((n + 2) >> 8);
	out[3] = (uint8_t)(n + 2);
	memcpy(out + 4, body, n);
	return n + 4;
}

static uint8_t frame_cq = 1;   /* the quantization table the chroma components name */

static size_t sof0(uint8_t *out, unsigned w, unsigned h)
{
	const uint8_t b[15] = {8, (uint8_t)(h >> 8), (uint8_t)h, (uint8_t)(w >> 8), (uint8_t)w, 3,
			       1, 0x21, 0, 2, 0x11, frame_cq, 3, 0x11, frame_cq};
	return seg(out, 0xC0, b, sizeof(b));
}

/* One Huffman table (class and id byte tc_th) with codes codes, as a DHT segment's body: 17 + codes bytes. */
static size_t huff_table(uint8_t *out, uint8_t tc_th, unsigned codes)
{
	memset(out, 0, 17 + codes);
	out[0] = tc_th;
	for (unsigned len = 16, left = codes; left; len--) {   /* the longest codes take the most */
		unsigned k = left < (1u << (len < 8 ? len : 8)) ? left : (1u << (len < 8 ? len : 8));
		out[len] = (uint8_t)(k > 255 ? 255 : k);
		left -= out[len];
	}
	return 17 + codes;
}

/* Which of the default tables a frame carries: Huffman bit id * 2 + class, quantization bit id. */
static unsigned frame_huff = 0xF, frame_quant = 0x3;

/* A baseline frame's header as encoders write it (APP0, DQT, SOF0, DHT, SOS), extra segments where given, then
 * scan data and EOI. */
static size_t frame(uint8_t *out, unsigned w, unsigned h, const uint8_t *before_sof, size_t nb,
		    const uint8_t *after_sof, size_t na)
{
	static const uint8_t app0[14] = {'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
	uint8_t dqt[2 * 65] = {0}, dht[4 * (17 + 12)];
	static const uint8_t sos[12] = {3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
	size_t n = 0, nq = 0, nh = 0;
	for (unsigned id = 0; id < 2; id++) {
		if (frame_quant & (1u << id)) {
			dqt[nq] = (uint8_t)id;
			for (int e = 1; e <= 64; e++) {
				dqt[nq + e] = (uint8_t)(e * 3 + id * 50);   /* each table's own entries */
			}
			nq += 65;
		}
		for (unsigned cls = 0; cls < 2; cls++) {
			if (frame_huff & (1u << (id * 2 + cls))) {
				nh += huff_table(dht + nh, (uint8_t)(cls << 4 | id), cls ? 10 : 12);
			}
		}
	}
	out[n++] = 0xFF;
	out[n++] = 0xD8;
	n += seg(out + n, 0xE0, app0, sizeof(app0));
	if (nq) {
		n += seg(out + n, 0xDB, dqt, nq);
	}
	if (nb) {
		memcpy(out + n, before_sof, nb);
		n += nb;
	}
	n += sof0(out + n, w, h);
	if (na) {
		memcpy(out + n, after_sof, na);
		n += na;
	}
	if (nh) {
		n += seg(out + n, 0xC4, dht, nh);
	}
	n += seg(out + n, 0xDA, sos, sizeof(sos));
	for (int i = 0; i < 300; i++) {
		out[n++] = (uint8_t)(i * 37 + 11) == 0xFF ? 0 : (uint8_t)(i * 37 + 11);
	}
	out[n++] = 0xFF;
	out[n++] = 0xD9;
	return n;
}

static void test_jpeg(void)
{
	static uint8_t f[2048], x[64];
	size_t n = frame(f, 320, 160, NULL, 0, NULL, 0);
	CHECK(ait_jpeg_frame_ok(f, n, 320, 160), "a baseline frame of the AVI's size");
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a 320x160 frame in a 160x160 AVI");
	size_t sos_end = 0;
	for (size_t i = 2; i + 4 <= n; i += 2 + ((size_t)f[i + 2] << 8 | f[i + 3])) {
		if (f[i + 1] == 0xDA) {
			sos_end = i + 2 + ((size_t)f[i + 2] << 8 | f[i + 3]);
			break;
		}
	}
	bool cut_ok = false;
	for (size_t k = 0; k < sos_end; k++) {
		cut_ok |= ait_jpeg_frame_ok(f, k, 320, 160);
	}
	CHECK(!cut_ok && ait_jpeg_frame_ok(f, sos_end, 320, 160), "a frame cut short of its scan's header");
	/* a second, larger SOF0 after the one that matches (the decoder would take its size), or before it */
	size_t k = sof0(x, 640, 480);
	n = frame(f, 160, 160, NULL, 0, x, k);
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a second, larger SOF0 after the first");
	n = frame(f, 160, 160, x, k, NULL, 0);
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a larger SOF0 before the one of the AVI's size");
	k = sof0(x, 160, 160);
	n = frame(f, 160, 160, NULL, 0, x, k);
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "two SOF0 of the same size");
	/* a larger SOF0 only one of the SDK's two walks sees: after a second SOI (one reads it as two bytes, the other
	 * as a segment), after a fill byte (the other way round); inside a comment's body both skip it */
	uint8_t soi_sof[2 + 19] = {0xFF, 0xD8};
	sof0(soi_sof + 2, 640, 480);
	n = frame(f, 160, 160, soi_sof, sizeof(soi_sof), NULL, 0);
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a second SOI");
	uint8_t fill[1 + 19] = {0xFF};
	sof0(fill + 1, 640, 480);
	n = frame(f, 160, 160, fill, sizeof(fill), NULL, 0);
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a fill byte before a marker");
	uint8_t com[4 + 19];
	k = sof0(x, 640, 480);
	seg(com, 0xFE, x, k);
	n = frame(f, 160, 160, com, sizeof(com), NULL, 0);
	CHECK(ait_jpeg_frame_ok(f, n, 160, 160), "a SOF0 inside a comment's body is only the comment's");
	/* broken segments */
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	f[2 + 3] = 2;   /* APP0's length: no body */
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a segment length of 2");
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	f[2 + 2] = 0x7F;   /* APP0 runs past the frame */
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a segment past the frame's end");
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	f[0] = 0;
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "no SOI");
	CHECK(!ait_jpeg_frame_ok(NULL, 0, 160, 160) && !ait_jpeg_frame_ok(f, 1, 160, 160), "nothing");
	/* the SOF0 itself: one component, a short segment */
	static const uint8_t gray[9] = {8, 0, 160, 0, 160, 1, 1, 0x11, 0};
	k = seg(x, 0xC0, gray, sizeof(gray));
	f[0] = 0xFF;
	f[1] = 0xD8;
	n = 2 + seg(f + 2, 0xDB, gray, sizeof(gray));
	memcpy(f + n, x, k);
	n += k;
	static const uint8_t sos1[8] = {1, 1, 0, 0, 63, 0};
	n += seg(f + n, 0xDA, sos1, sizeof(sos1));
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a one-component SOF0 (the hardware decodes three)");
	/* a frame with no SOF0 before its scan */
	n = 2 + seg(f + 2, 0xDA, sos1, sizeof(sos1));
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "no SOF0");

	/* the tables the decoder writes into its registers: at most 12 DC and 162 AC codes, ids 0 and 1, 8-bit
	 * quantization; all four Huffman tables and quantization tables 0 and 1 before the scan */
	static uint8_t t[4 + 17 + 200];
	struct {
		uint8_t tc_th;
		unsigned codes;
		bool ok;
		const char *what;
	} hc[] = {
		{0x10, 162, true, "an AC table of 162 codes"},
		{0x11, 163, false, "an AC table of 163 codes (past the decoder's register window)"},
		{0x00, 12, true, "a DC table of 12 codes"},
		{0x01, 13, false, "a DC table of 13 codes"},
		{0x02, 1, false, "a Huffman table id 2"},
		{0x20, 1, false, "a Huffman table class 2"},
	};
	for (size_t i = 0; i < sizeof(hc) / sizeof(hc[0]); i++) {
		uint8_t body[17 + 200];
		k = seg(t, 0xC4, body, huff_table(body, hc[i].tc_th, hc[i].codes));
		n = frame(f, 160, 160, NULL, 0, t, k);
		CHECK(ait_jpeg_frame_ok(f, n, 160, 160) == hc[i].ok, "%s", hc[i].what);
	}
	uint8_t body[17 + 200];
	k = huff_table(body, 0x10, 30);
	k = seg(t, 0xC4, body, k - 1);
	n = frame(f, 160, 160, NULL, 0, t, k);
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a Huffman table cut short by its segment");
	static const uint8_t q16[1 + 128] = {0x10}, q2[65] = {0x02}, q0short[64] = {0x00};
	n = frame(f, 160, 160, NULL, 0, t, seg(t, 0xDB, q16, sizeof(q16)));
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a 16-bit quantization table");
	n = frame(f, 160, 160, NULL, 0, t, seg(t, 0xDB, q2, sizeof(q2)));
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a quantization table id 2");
	n = frame(f, 160, 160, NULL, 0, t, seg(t, 0xDB, q0short, sizeof(q0short)));
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a quantization table cut short");
	frame_quant = 0x1;
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "quantization table 0 only (the decoder reads table 1 too)");
	frame_quant = 0x3;
	frame_huff = 0x7;
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "three Huffman tables of the four");
	frame_huff = 0xF;
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	for (size_t i = 2; i + 4 <= n; i += 2 + ((size_t)f[i + 2] << 8 | f[i + 3])) {
		if (f[i + 1] == 0xC0) {
			f[i + 4 + 8] = 2;   /* the first component's quantization table */
			break;
		}
	}
	CHECK(!ait_jpeg_frame_ok(f, n, 160, 160), "a component naming quantization table 2");

	/* table 0 alone, every component on it (ffmpeg's MJPEG): table 1 supplied as its copy, inside the buffer */
	static uint8_t g[2048 + AIT_JPEG_DQT1_LEN + 8];
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	CHECK(ait_jpeg_frame_fix(f, n, sizeof(f), 160, 160) == n, "a frame with both tables passes as it is");
	frame_quant = 0x1;
	frame_cq = 0;
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	memset(g, 0xA5, sizeof(g));
	memcpy(g, f, n);
	size_t m = ait_jpeg_frame_fix(g, n, n + AIT_JPEG_DQT1_LEN, 160, 160);
	CHECK(m == n + AIT_JPEG_DQT1_LEN && ait_jpeg_frame_ok(g, m, 160, 160) && g[m] == 0xA5,
	      "table 0 alone: table 1 supplied, the frame then passes, nothing written past it");
	const uint8_t *q[2] = {NULL, NULL};
	for (size_t i = 2; i + 4 <= m && g[i + 1] != 0xDA; i += 2 + ((size_t)g[i + 2] << 8 | g[i + 3])) {
		for (size_t o = i + 4; g[i + 1] == 0xDB && o + 65 <= i + 2 + ((size_t)g[i + 2] << 8 | g[i + 3]); o += 65) {
			q[g[o] & 1] = g + o + 1;
		}
	}
	CHECK(q[0] && q[1] && !memcmp(q[0], q[1], 64) && q[0][0] == 3, "table 1 is table 0's copy");
	CHECK(!memcmp(g + m - 302, f + n - 302, 302), "the scan data moved whole");
	memcpy(g, f, n);
	memset(g + n, 0xA5, AIT_JPEG_DQT1_LEN);
	CHECK(ait_jpeg_frame_fix(g, n, n + AIT_JPEG_DQT1_LEN - 1, 160, 160) == 0 && !memcmp(g, f, n) && g[n] == 0xA5,
	      "no room for the segment: refused, the buffer as it was");
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	for (size_t i = 2; i + 4 <= n; i += 2 + ((size_t)f[i + 2] << 8 | f[i + 3])) {
		if (f[i + 1] == 0xC0) {
			f[i + 4 + 11] = 1;   /* a component on the table the frame doesn't define */
			break;
		}
	}
	CHECK(ait_jpeg_frame_fix(f, n, sizeof(f), 160, 160) == 0, "a component naming the missing table 1: refused");
	frame_quant = 0x2;
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	CHECK(ait_jpeg_frame_fix(f, n, sizeof(f), 160, 160) == 0, "table 1 alone: refused");
	frame_quant = 0x1;
	k = sof0(x, 640, 480);
	n = frame(f, 160, 160, NULL, 0, x, k);
	CHECK(ait_jpeg_frame_fix(f, n, sizeof(f), 160, 160) == 0, "table 0 alone with a second SOF0: refused");
	frame_huff = 0x7;
	n = frame(f, 160, 160, NULL, 0, NULL, 0);
	CHECK(ait_jpeg_frame_fix(f, n, sizeof(f), 160, 160) == 0, "table 0 alone, a Huffman table missing: refused");
	frame_huff = 0xF;
	frame_quant = 0x3;
	frame_cq = 1;
}

/* ---- the eyes' AVI chunk walk (ait_avi.c) ---- */

static uint8_t avi[300000];
static size_t avi_n;

static void put32(size_t at, uint32_t v)
{
	avi[at] = (uint8_t)v;
	avi[at + 1] = (uint8_t)(v >> 8);
	avi[at + 2] = (uint8_t)(v >> 16);
	avi[at + 3] = (uint8_t)(v >> 24);
}

/* A chunk at the end: its id and length, then len bytes of body (and its pad byte); where its length went. */
static size_t chunk(const char *id, uint32_t len)
{
	size_t at = avi_n;
	memcpy(avi + at, id, 4);
	put32(at + 4, len);
	memset(avi + at + 8, 0, len + (len & 1));
	avi_n = at + 8 + len + (len & 1);
	return at + 4;
}

/* A LIST's header (its length fixed by list_end). */
static size_t list(const char *type)
{
	size_t at = chunk("LIST", 4);
	memcpy(avi + at + 4, type, 4);
	return at;
}

static void list_end(size_t len_at)
{
	put32(len_at, (uint32_t)(avi_n - len_at - 4));
}

static int avi_read(void *ctx, uint32_t off, void *buf, uint32_t n)
{
	(void)ctx;
	if ((uint64_t)off + n > avi_n) {
		return -1;
	}
	memcpy(buf, avi + off, n);
	return 0;
}

static uint32_t get32(size_t at)
{
	return (uint32_t)avi[at] | (uint32_t)avi[at + 1] << 8 | (uint32_t)avi[at + 2] << 16 |
	       (uint32_t)avi[at + 3] << 24;
}

/* The SDK's libavi.a walk as its disassembly reads (AVI_open_input_file): each chunk by its raw length (never padded),
 * a LIST's length less its 4-byte type, hdrl copied (len - 4 bytes) and walked with a signed offset, a LIST in it
 * stepped over by 12, any other chunk by 8 + its raw length, each header read at the offset whatever is left. Safe:
 * it ends, and reads nothing past the file or the hdrl copy. */
static bool libavi_walk_safe(void)
{
	uint64_t off = 12;
	int steps = 0;
	while (off + 8 <= avi_n) {
		uint32_t len = get32(off + 4);
		if (!memcmp(avi + off, "LIST", 4)) {
			if (off + 12 > avi_n) {
				return true;   /* its type read comes up short: libavi fails the file */
			}
			uint32_t n = len - 4;   /* as libavi takes it (a length under 4 wraps) */
			if (!memcmp(avi + off + 8, "hdrl", 4)) {
				if ((uint64_t)off + 12 + n > avi_n) {
					return true;   /* the copy's read comes up short: libavi fails the file */
				}
				size_t h = off + 12;
				for (int32_t i = 0; i < (int32_t)n; steps++) {
					if (steps > 100000 || (uint32_t)i + 8 > n) {
						return false;   /* looping, or a header read past the copy */
					}
					if (!memcmp(avi + h + (uint32_t)i, "LIST", 4)) {
						i += 12;
						continue;
					}
					i = (int32_t)((uint32_t)i + 8 + get32(h + (uint32_t)i + 4));
				}
			}
			off += 12 + (uint64_t)n;
		} else {
			off += 8 + (uint64_t)len;
		}
		if (++steps > 100000) {
			return false;
		}
	}
	return true;
}

/* The guard's answer; and whenever it takes a file, libavi's own walk of it is safe too. */
static bool avi_ok(void)
{
	bool ok = ait_avi_riff_ok(avi_read, NULL, avi_n);
	if (ok && !libavi_walk_safe()) {
		printf("FAIL the guard took a file libavi's walk isn't safe on\n");
		fails++;
	}
	return ok;
}

/* Where the build's lengths went (patched by the checks below). */
static size_t a_riff, a_hdrl, a_avih, a_strl, a_strh, a_strf, a_movi, a_idx1;

/* A face's AVI as ffmpeg writes one: RIFF AVI [LIST hdrl [avih, LIST strl [strh vids, strf]], LIST movi [00dc], idx1] */
static void avi_build(void)
{
	avi_n = 0;
	a_riff = chunk("RIFF", 4);
	memcpy(avi + 8, "AVI ", 4);
	a_hdrl = list("hdrl");
	a_avih = chunk("avih", 56);
	a_strl = list("strl");
	a_strh = chunk("strh", 56);
	memcpy(avi + a_strh + 4, "vids", 4);
	memcpy(avi + a_strh + 8, "MJPG", 4);
	a_strf = chunk("strf", 40);
	list_end(a_strl);
	list_end(a_hdrl);
	a_movi = list("movi");
	(void)chunk("00dc", 101);   /* odd: its pad byte follows */
	list_end(a_movi);
	a_idx1 = chunk("idx1", 16);
	list_end(a_riff);
}

static void test_avi(void)
{
	avi_build();
	CHECK(avi_ok(), "a face's AVI as ffmpeg writes it");
	/* the lengths libavi loops on or reads past with, inside hdrl and on hdrl itself */
	put32(a_strh, 0xfffffff8u);
	CHECK(!avi_ok(), "strh of 0xfffffff8 (libavi's offset wraps: it loops)");
	put32(a_strh, 0x7ffffff8u);
	CHECK(!avi_ok(), "strh of 0x7ffffff8 (libavi reads past hdrl)");
	avi_build();
	put32(a_avih, 0xfffffff8u);
	CHECK(!avi_ok(), "avih of 0xfffffff8");
	avi_build();
	put32(a_hdrl, 0xfffffff8u);
	CHECK(!avi_ok(), "LIST hdrl of 0xfffffff8");
	avi_build();
	put32(a_hdrl, 0x7ffffff8u);
	CHECK(!avi_ok(), "LIST hdrl of 0x7ffffff8");
	avi_build();
	put32(a_strl, 0xfffffff8u);
	CHECK(!avi_ok(), "LIST strl of 0xfffffff8");
	avi_build();
	put32(a_movi, 0xfffffff8u);
	CHECK(!avi_ok(), "LIST movi of 0xfffffff8");
	avi_build();
	put32(a_idx1, 0xffffffffu);
	CHECK(!avi_ok(), "idx1 of 0xffffffff (its pad would wrap a 32-bit sum to 0)");
	/* the nesting inside hdrl: a chunk past its LIST, a LIST past hdrl, hdrl's end not a chunk's end */
	avi_build();
	put32(a_strf, 44);
	CHECK(!avi_ok(), "strf past the end of strl");
	avi_build();
	put32(a_strl, (uint32_t)(avi_n));
	CHECK(!avi_ok(), "LIST strl past hdrl");
	avi_build();
	put32(a_hdrl, 4 + 8 + 56 + 2);
	CHECK(!avi_ok(), "hdrl ending inside a chunk header");
	avi_build();
	put32(a_strl, 3);
	CHECK(!avi_ok(), "a LIST shorter than its type");
	/* the lengths libavi reads of avih, strh and strf */
	avi_build();
	put32(a_strf, 38);
	CHECK(!avi_ok(), "a video strf of 38 bytes (libavi reads 40)");
	avi_build();
	put32(a_avih, 54);
	CHECK(!avi_ok(), "avih of 54 bytes");
	avi_build();
	memcpy(avi + a_strh + 4, "auds", 4);
	put32(a_strf, 16);
	memcpy(avi + a_strf + 4 + 16, "JUNK", 4);   /* the rest of the old strf: a JUNK chunk of 16 */
	put32(a_strf + 4 + 16 + 4, 16);
	CHECK(avi_ok(), "an audio stream's strf of 16 bytes, then JUNK");
	/* the order: hdrl, then movi, then idx1 */
	avi_build();
	memcpy(avi + a_idx1 - 4, "idx2", 4);
	CHECK(avi_ok(), "an unknown chunk after movi is skipped");
	avi_build();
	memcpy(avi + a_movi + 4, "movX", 4);
	CHECK(!avi_ok(), "no movi");
	avi_build();
	memcpy(avi + a_hdrl + 4, "hdrX", 4);   /* an unknown LIST: skipped whole */
	CHECK(!avi_ok(), "no hdrl");
	/* the file's end */
	avi_build();
	avi_n -= 1;
	CHECK(!avi_ok(), "the last chunk cut short");
	avi_build();
	memset(avi + avi_n, 0xff, 7);
	avi_n += 7;
	CHECK(avi_ok(), "7 bytes left over at the end (libavi stops there)");
	avi_build();
	CHECK(!ait_avi_riff_ok(avi_read, NULL, (uint64_t)UINT32_MAX + 1), "a file over 4 GiB");
	memcpy(avi + 8, "WAVE", 4);
	CHECK(!avi_ok(), "RIFF WAVE");
	/* the walks parting at an odd length: RIFF pads it and libavi doesn't, so a header RIFF skips is one libavi
	 * reads. Two files where they part, both starting hdrl with JUNK of 1 (libavi goes on at 9, RIFF at 10): in
	 * the first, a JUNK of 0 whose end libavi reads as a length of 75 ('K') lands it at raw offset 92, inside a
	 * 200-byte JUNK RIFF skips whole; in the second, libavi at 9 reads a length of 256 across the next RIFF header
	 * (whose id ends in a zero byte and whose length is 1) and lands at raw offset 273, inside a 300-byte JUNK. At
	 * 92 or 273 a hidden header of 0xfffffff8 or 0x7ffffff8: libavi loops, or reads past its copy. */
	const uint32_t hidden[] = {0xfffffff8u, 0x7ffffff8u};
	for (int k = 0; k < 2; k++) {
		avi_n = 0;
		a_riff = chunk("RIFF", 4);
		memcpy(avi + 8, "AVI ", 4);
		a_hdrl = list("hdrl");
		size_t base = avi_n;
		chunk("JUNK", 1);
		chunk("JUNK", 0);
		chunk("JUNK", 200);
		a_strh = chunk("strh", 56);
		memcpy(avi + a_strh + 4, "vids", 4);
		chunk("strf", 40);
		list_end(a_hdrl);
		a_movi = list("movi");
		list_end(a_movi);
		chunk("idx1", 16);
		list_end(a_riff);
		memcpy(avi + base + 92, "JUNK", 4);
		put32(base + 96, hidden[k]);
		CHECK(!libavi_walk_safe(), "hidden header at raw offset 92 (%08x): libavi's walk is not safe on it",
		      hidden[k]);
		CHECK(!avi_ok(), "hidden header at raw offset 92 (%08x): refused (an odd length)", hidden[k]);
		avi_n = 0;
		a_riff = chunk("RIFF", 4);
		memcpy(avi + 8, "AVI ", 4);
		a_hdrl = list("hdrl");
		base = avi_n;
		chunk("JUNK", 1);                   /* RIFF: 0 -> 10; libavi: 0 -> 9 */
		chunk("JUN", 1);                    /* RIFF at 10, its id "JUN\0": libavi's length at 13 is 0x100 */
		chunk("JUNK", 300);                 /* RIFF at 20, skipped whole; libavi: 9 -> 273, inside it */
		memcpy(avi + base + 273, "JUNK", 4);
		put32(base + 273 + 4, hidden[k]);
		a_strh = chunk("strh", 56);
		memcpy(avi + a_strh + 4, "vids", 4);
		chunk("strf", 40);
		list_end(a_hdrl);
		a_movi = list("movi");
		list_end(a_movi);
		list_end(a_riff);
		CHECK(!libavi_walk_safe(), "hidden header at raw offset 273 (%08x): libavi's walk is not safe on it",
		      hidden[k]);
		CHECK(!avi_ok(), "hidden header at raw offset 273 (%08x): refused (an odd length)", hidden[k]);
	}
	/* an odd length anywhere the guard walks: refused, even where both walks would be safe */
	avi_build();
	memcpy(avi + a_idx1 - 4, "JUNK", 4);
	put32(a_idx1, 15);
	avi_n -= 1;
	CHECK(!avi_ok(), "an odd-length chunk at the top");
	avi_build();
	put32(a_strf, 39);
	CHECK(!avi_ok(), "an odd-length chunk in hdrl");
	avi_build();
	CHECK(avi_ok() && libavi_walk_safe(), "a face's AVI: taken, and libavi's walk of it safe");

	/* the index: at the cap taken, one entry past it refused (libavi's segment table would wrap) */
	for (int over = 0; over < 2; over++) {
		avi_n = 0;
		a_riff = chunk("RIFF", 4);
		memcpy(avi + 8, "AVI ", 4);
		a_hdrl = list("hdrl");
		chunk("avih", 56);
		a_strl = list("strl");
		a_strh = chunk("strh", 56);
		memcpy(avi + a_strh + 4, "vids", 4);
		chunk("strf", 40);
		list_end(a_strl);
		list_end(a_hdrl);
		a_movi = list("movi");
		list_end(a_movi);
		chunk("idx1", AIT_AVI_IDX1_MAX + (over ? 16u : 0u));
		list_end(a_riff);
		CHECK(avi_ok() == !over, "an idx1 of %u bytes: %s", AIT_AVI_IDX1_MAX + (over ? 16u : 0u),
		      over ? "refused" : "taken");
	}

	/* hdrl too big for libavi's copy */
	avi_n = 0;
	a_riff = chunk("RIFF", 4);
	memcpy(avi + 8, "AVI ", 4);
	a_hdrl = list("hdrl");
	chunk("avih", 56);
	chunk("JUNK", AIT_AVI_HDRL_MAX);
	list_end(a_hdrl);
	a_movi = list("movi");
	list_end(a_movi);
	list_end(a_riff);
	CHECK(!avi_ok(), "hdrl over %u bytes", AIT_AVI_HDRL_MAX);
}

int main(void)
{
	test_ndef();
	test_reader();
	test_msc();
	test_text();
	test_jpeg();
	test_avi();
	printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "ok", checks, fails);
	return fails ? 1 : 0;
}
