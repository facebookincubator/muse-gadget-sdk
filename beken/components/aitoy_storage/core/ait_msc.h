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
 * USB mass storage, Bulk-Only Transport with the SCSI block commands a host
 * uses for a removable disk, over a block device and a transport the board
 * supplies. Runs on one task: the transfers' completions come in through
 * ait_msc_out_done / ait_msc_in_done. Plain C.
 */
#ifndef AIT_MSC_H
#define AIT_MSC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AIT_MSC_BLOCK 512
#define AIT_MSC_CHUNK 8                 /* blocks per bulk transfer */
#define AIT_MSC_CBW_LEN 31
#define AIT_MSC_CSW_LEN 13
/* The bulk endpoints' packet size (full speed). A device controller may copy every packet it receives whole,
 * whatever length the read asked for, so every OUT read (recv) is a whole number of packets into a buffer
 * that holds them. */
#define AIT_MSC_PACKET 64

typedef struct {
	/* the medium: block count (0 = no medium now) and block I/O (0 = done) */
	uint32_t (*blocks)(void *ctx);
	int (*read)(void *ctx, uint32_t lba, uint32_t n, uint8_t *buf);
	int (*write)(void *ctx, uint32_t lba, uint32_t n, const uint8_t *buf);
	/* the writes so far on the medium itself, none held back (SYNCHRONIZE CACHE; 0 = done) */
	int (*sync)(void *ctx);
	/* the host ejected the medium (START STOP UNIT, load/eject) */
	void (*eject)(void *ctx);
	/* the transport: start one bulk transfer; it completes through ait_msc_*_done (send: len 0 sends a
	 * zero-length packet; recv: len is a multiple of AIT_MSC_PACKET; a short packet ends it early) */
	void (*send)(void *ctx, const uint8_t *buf, uint32_t len);
	void (*recv)(void *ctx, uint8_t *buf, uint32_t len);
	void (*stall)(void *ctx);       /* both bulk endpoints (an invalid CBW) */
	void *ctx;
	const char *vendor;             /* 8 chars of INQUIRY */
	const char *product;            /* 16 */
	const char *rev;                /* 4 */
} ait_msc_io_t;

typedef struct {
	const ait_msc_io_t *io;
	uint8_t stage;
	uint8_t cbw[AIT_MSC_PACKET];    /* a whole packet: a valid CBW is its first 31 bytes, alone */
	uint8_t csw[AIT_MSC_CSW_LEN];
	uint32_t tag, dlen, done;       /* the host's data length and the bytes moved so far */
	bool dir_in;
	uint8_t status;
	uint32_t lba, left;             /* blocks to go */
	uint32_t chunk;                 /* blocks in the transfer under way */
	bool io_failed;
	uint8_t key, asc, ascq;         /* sense */
	bool attention;                 /* the medium changed: UNIT ATTENTION once */
	bool had_medium;
	uint32_t pad;                   /* data-out bytes still to take in and drop */
	uint32_t reads, writes, errors; /* blocks */
	uint8_t buf[AIT_MSC_CHUNK * AIT_MSC_BLOCK] __attribute__((aligned(4)));
} ait_msc_t;

void ait_msc_init(ait_msc_t *m, const ait_msc_io_t *io);
/* Bus reset, configuration or the class's reset request: drop what's under way, wait for a CBW. */
void ait_msc_reset(ait_msc_t *m);
void ait_msc_out_done(ait_msc_t *m, uint32_t n);
void ait_msc_in_done(ait_msc_t *m);
/* The medium came or went (the board's own call): the next command gets UNIT ATTENTION. */
void ait_msc_medium_changed(ait_msc_t *m);

#ifdef __cplusplus
}
#endif

#endif
