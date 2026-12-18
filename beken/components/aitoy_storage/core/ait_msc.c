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

#include "ait_msc.h"

enum { ST_CBW, ST_IN, ST_READ, ST_WRITE, ST_ZLP, ST_SINK, ST_CSW, ST_STALLED };

/* SCSI operation codes */
#define TEST_UNIT_READY 0x00
#define REQUEST_SENSE 0x03
#define INQUIRY 0x12
#define MODE_SELECT6 0x15
#define MODE_SENSE6 0x1A
#define START_STOP_UNIT 0x1B
#define PREVENT_ALLOW 0x1E
#define READ_FORMAT_CAPACITIES 0x23
#define READ_CAPACITY10 0x25
#define READ10 0x28
#define WRITE10 0x2A
#define VERIFY10 0x2F
#define SYNC_CACHE10 0x35
#define MODE_SENSE10 0x5A

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

_Static_assert(AIT_MSC_BLOCK % AIT_MSC_PACKET == 0 && sizeof(((ait_msc_t *)0)->buf) % AIT_MSC_PACKET == 0,
	       "OUT reads are whole packets");

/* An OUT read of want bytes: rounded up to whole packets, at most the buffer. */
static uint32_t out_len(const ait_msc_t *m, uint32_t want)
{
	if (want >= sizeof(m->buf)) {
		return sizeof(m->buf);
	}
	return (want + AIT_MSC_PACKET - 1) / AIT_MSC_PACKET * AIT_MSC_PACKET;
}

static void wait_cbw(ait_msc_t *m)
{
	m->stage = ST_CBW;
	m->io->recv(m->io->ctx, m->cbw, AIT_MSC_PACKET);
}

static void send_csw(ait_msc_t *m)
{
	uint32_t residue = m->dlen > m->done ? m->dlen - m->done : 0;
	put_le32(m->csw, 0x53425355);
	put_le32(m->csw + 4, m->tag);
	put_le32(m->csw + 8, residue);
	m->csw[12] = m->status;
	m->stage = ST_CSW;
	m->io->send(m->io->ctx, m->csw, AIT_MSC_CSW_LEN);
}

static void sense(ait_msc_t *m, uint8_t key, uint8_t asc, uint8_t ascq)
{
	m->key = key;
	m->asc = asc;
	m->ascq = ascq;
}

/* Ends the data stage, then sends the CSW. On data-in, a transfer shorter than the host asked for already
 * ended with a short packet unless the bytes sent so far are an exact multiple of the packet size (zero
 * included), in which case a zero-length packet ends it; nothing is padded and the unsent bytes go in the
 * CSW residue. On data-out, what the host still sends is taken in and dropped. */
static void finish(ait_msc_t *m)
{
	uint32_t rest = m->dlen > m->done ? m->dlen - m->done : 0;
	if (rest && m->dir_in) {
		if (m->done % AIT_MSC_PACKET == 0) {
			m->stage = ST_ZLP;
			m->io->send(m->io->ctx, m->buf, 0);
			return;
		}
		send_csw(m);
		return;
	}
	if (rest && !m->dir_in) {
		m->pad = rest;
		m->stage = ST_SINK;
		m->io->recv(m->io->ctx, m->buf, out_len(m, rest));
		return;
	}
	send_csw(m);
}

static void fail(ait_msc_t *m, uint8_t key, uint8_t asc, uint8_t ascq)
{
	sense(m, key, asc, ascq);
	m->status = 1;
	finish(m);
}

static void phase_error(ait_msc_t *m)
{
	m->status = 2;
	send_csw(m);
}

/* Data-in of len bytes from buf: cut to the host's length (the allocation length); any remainder goes in the
 * CSW residue. */
static void respond(ait_msc_t *m, uint32_t len)
{
	if (m->dlen == 0) {
		m->status = 0;
		send_csw(m);
		return;
	}
	if (!m->dir_in) {
		phase_error(m);
		return;
	}
	if (len > m->dlen) {
		len = m->dlen;
	}
	m->status = 0;
	if (len == 0) {
		finish(m);
		return;
	}
	m->stage = ST_IN;
	m->chunk = len;
	m->io->send(m->io->ctx, m->buf, len);
}

static void read_next(ait_msc_t *m)
{
	m->chunk = m->left < AIT_MSC_CHUNK ? m->left : AIT_MSC_CHUNK;
	if (!m->io_failed && m->io->read(m->io->ctx, m->lba, m->chunk, m->buf) != 0) {
		m->io_failed = true;
	}
	if (m->io_failed) {
		memset(m->buf, 0, m->chunk * AIT_MSC_BLOCK);
		m->errors += m->chunk;
	}
	m->stage = ST_READ;
	m->io->send(m->io->ctx, m->buf, m->chunk * AIT_MSC_BLOCK);
}

static void write_next(ait_msc_t *m)
{
	m->chunk = m->left < AIT_MSC_CHUNK ? m->left : AIT_MSC_CHUNK;
	m->stage = ST_WRITE;
	m->io->recv(m->io->ctx, m->buf, m->chunk * AIT_MSC_BLOCK);
}

static void execute(ait_msc_t *m)
{
	const uint8_t *cb = m->cbw + 15;
	uint32_t blocks = m->io->blocks(m->io->ctx);
	uint8_t op = cb[0];

	m->done = 0;
	m->status = 0;
	m->io_failed = false;
	if (blocks && !m->had_medium) {
		m->attention = true;
	}
	m->had_medium = blocks != 0;
	if ((m->cbw[13] & 0x0F) != 0) {
		fail(m, 0x05, 0x25, 0x00);      /* LUN not supported */
		return;
	}
	if (m->attention && op != INQUIRY && op != REQUEST_SENSE) {
		m->attention = false;
		fail(m, 0x06, 0x28, 0x00);      /* not ready to ready change, medium may have changed */
		return;
	}
	switch (op) {
	case TEST_UNIT_READY:
		if (!blocks) {
			fail(m, 0x02, 0x3A, 0x00);
			return;
		}
		respond(m, 0);
		return;
	case REQUEST_SENSE:
		memset(m->buf, 0, 18);
		m->buf[0] = 0x70;
		m->buf[2] = m->key;
		m->buf[7] = 10;
		m->buf[12] = m->asc;
		m->buf[13] = m->ascq;
		sense(m, 0, 0, 0);
		respond(m, cb[4] < 18 ? cb[4] : 18);
		return;
	case INQUIRY: {
		if (cb[1] & 0x01) {
			fail(m, 0x05, 0x24, 0x00);  /* no vital product data pages */
			return;
		}
		memset(m->buf, ' ', 36);
		m->buf[0] = 0x00;               /* direct access */
		m->buf[1] = 0x80;               /* removable */
		m->buf[2] = 0x02;
		m->buf[3] = 0x02;
		m->buf[4] = 31;
		m->buf[5] = m->buf[6] = m->buf[7] = 0;
		const char *f[3] = { m->io->vendor, m->io->product, m->io->rev };
		const int at[3] = { 8, 16, 32 }, w[3] = { 8, 16, 4 };
		for (int i = 0; i < 3; i++) {
			size_t n = f[i] ? strlen(f[i]) : 0;
			memcpy(m->buf + at[i], f[i] ? f[i] : "", n < (size_t)w[i] ? n : (size_t)w[i]);
		}
		uint16_t alloc = (uint16_t)(cb[3] << 8 | cb[4]);
		respond(m, alloc < 36 ? alloc : 36);
		return;
	}
	case MODE_SENSE6:
		memset(m->buf, 0, 4);
		m->buf[0] = 3;
		respond(m, cb[4] < 4 ? cb[4] : 4);
		return;
	case MODE_SENSE10: {
		memset(m->buf, 0, 8);
		m->buf[1] = 6;
		uint16_t alloc = (uint16_t)(cb[7] << 8 | cb[8]);
		respond(m, alloc < 8 ? alloc : 8);
		return;
	}
	case START_STOP_UNIT:
		if ((cb[4] & 0x02) && !(cb[4] & 0x01) && m->io->eject) {
			m->io->eject(m->io->ctx);   /* load/eject, stop: the host let go of the disk */
		}
		respond(m, 0);
		return;
	case PREVENT_ALLOW:
	case VERIFY10:
		if (!blocks && op != PREVENT_ALLOW) {
			fail(m, 0x02, 0x3A, 0x00);
			return;
		}
		respond(m, 0);
		return;
	case SYNC_CACHE10:
		if (!blocks) {
			fail(m, 0x02, 0x3A, 0x00);
			return;
		}
		if (m->io->sync(m->io->ctx) != 0) {
			fail(m, 0x03, 0x03, 0x00);  /* write fault: the writes held back didn't reach the medium */
			return;
		}
		respond(m, 0);
		return;
	case READ_FORMAT_CAPACITIES: {
		if (!blocks) {
			fail(m, 0x02, 0x3A, 0x00);
			return;
		}
		memset(m->buf, 0, 12);
		m->buf[3] = 8;
		put_be32(m->buf + 4, blocks);
		m->buf[8] = 0x02;               /* formatted media */
		m->buf[10] = AIT_MSC_BLOCK >> 8;
		uint16_t alloc = (uint16_t)(cb[7] << 8 | cb[8]);
		respond(m, alloc < 12 ? alloc : 12);
		return;
	}
	case READ_CAPACITY10:
		if (!blocks) {
			fail(m, 0x02, 0x3A, 0x00);
			return;
		}
		put_be32(m->buf, blocks - 1);
		put_be32(m->buf + 4, AIT_MSC_BLOCK);
		respond(m, 8);
		return;
	case READ10:
	case WRITE10: {
		bool rd = op == READ10;
		uint32_t lba = be32(cb + 2);
		uint32_t n = (uint32_t)(cb[7] << 8 | cb[8]);
		if (!blocks) {
			fail(m, 0x02, 0x3A, 0x00);
			return;
		}
		if (lba >= blocks || n > blocks - lba) {
			fail(m, 0x05, 0x21, 0x00);  /* LBA out of range */
			return;
		}
		if (n == 0) {
			respond(m, 0);
			return;
		}
		if (m->dir_in != rd || m->dlen < n * AIT_MSC_BLOCK) {
			phase_error(m);
			return;
		}
		m->lba = lba;
		m->left = n;
		if (rd) {
			read_next(m);
		} else {
			write_next(m);
		}
		return;
	}
	case MODE_SELECT6:
	default:
		fail(m, 0x05, 0x20, 0x00);      /* invalid command */
		return;
	}
}

void ait_msc_init(ait_msc_t *m, const ait_msc_io_t *io)
{
	memset(m, 0, sizeof(*m));
	m->io = io;
	m->stage = ST_STALLED;
}

void ait_msc_reset(ait_msc_t *m)
{
	m->pad = 0;
	m->left = 0;
	wait_cbw(m);
}

void ait_msc_medium_changed(ait_msc_t *m)
{
	m->attention = true;
}

void ait_msc_out_done(ait_msc_t *m, uint32_t n)
{
	switch (m->stage) {
	case ST_CBW:
		if (n != AIT_MSC_CBW_LEN || le32(m->cbw) != 0x43425355 || (m->cbw[14] & 0x1F) < 1 ||
		    (m->cbw[14] & 0x1F) > 16) {
			m->stage = ST_STALLED;  /* an invalid CBW: stall until the host resets us */
			m->io->stall(m->io->ctx);
			return;
		}
		m->tag = le32(m->cbw + 4);
		m->dlen = le32(m->cbw + 8);
		m->dir_in = (m->cbw[12] & 0x80) != 0;
		execute(m);
		return;
	case ST_WRITE:
		if (n != m->chunk * AIT_MSC_BLOCK) {
			m->done += n;
			m->status = 2;
			send_csw(m);
			return;
		}
		if (!m->io_failed && m->io->write(m->io->ctx, m->lba, m->chunk, m->buf) != 0) {
			m->io_failed = true;
		}
		if (m->io_failed) {
			m->errors += m->chunk;
		} else {
			m->writes += m->chunk;
		}
		m->done += n;
		m->lba += m->chunk;
		m->left -= m->chunk;
		if (m->left) {
			write_next(m);
			return;
		}
		if (m->io_failed) {
			fail(m, 0x03, 0x03, 0x00);  /* write fault */
			return;
		}
		finish(m);
		return;
	case ST_SINK: {
		/* what the host still sends is dropped; it stays in the residue */
		m->pad = n < m->pad ? m->pad - n : 0;
		if (m->pad && n) {
			m->io->recv(m->io->ctx, m->buf, out_len(m, m->pad));
			return;
		}
		send_csw(m);
		return;
	}
	default:
		return;
	}
}

void ait_msc_in_done(ait_msc_t *m)
{
	switch (m->stage) {
	case ST_IN:
		m->done += m->chunk;
		finish(m);
		return;
	case ST_READ:
		m->done += m->chunk * AIT_MSC_BLOCK;
		if (!m->io_failed) {
			m->reads += m->chunk;
		}
		m->lba += m->chunk;
		m->left -= m->chunk;
		if (m->left) {
			read_next(m);
			return;
		}
		if (m->io_failed) {
			fail(m, 0x03, 0x11, 0x00);  /* unrecovered read error */
			return;
		}
		finish(m);
		return;
	case ST_ZLP:
		send_csw(m);
		return;
	case ST_CSW:
		wait_cbw(m);
		return;
	default:
		return;
	}
}
