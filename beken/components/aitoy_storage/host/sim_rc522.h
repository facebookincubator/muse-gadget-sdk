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
 * A model of the MFRC522 as the core drives it (registers, FIFO, the
 * Transceive and MFAuthent commands, the timer's timeout) and ISO/IEC
 * 14443 A cards in its field: REQA/WUPA, anticollision through the cascade
 * levels with bit collisions, SELECT, HLTA, Type 2 READ (with NAK past the
 * end) and MIFARE Classic key A authentication (no Crypto1: a matching key
 * just opens the sector) and READ.
 */
#ifndef SIM_RC522_H
#define SIM_RC522_H

#include <stdbool.h>
#include <stdint.h>

#include "ait_rc522.h"

enum { SIM_T2 = 1, SIM_MFC };

typedef struct {
	int kind;
	uint8_t uid[10], uid_len, sak, atqa[2];
	uint8_t mem[1024];      /* Type 2: pages x 4; Classic: blocks x 16 */
	int mem_len;
	uint8_t key_a[40][6];   /* Classic, per sector */
	/* state */
	int st;                 /* 0 idle, 1 ready, 2 active, 3 halt */
	int level;              /* the cascade level a ready card is at */
	int auth_sector;        /* -1 none */
} sim_tag_t;

typedef struct {
	uint8_t reg[64];
	uint8_t fifo[64];
	int fifo_n, fifo_rd;
	sim_tag_t *tags[4];
	int ntags;
	bool absent;            /* no reader: every access fails */
	uint32_t now;           /* ms; every register access costs ms_per_op */
	uint32_t ms_per_op;
	long ops;
	int frames;             /* transceives run */
} sim_t;

void sim_init(sim_t *s);
void sim_io(sim_t *s, ait_rc522_io_t *io);
void sim_add(sim_t *s, sim_tag_t *t);
void sim_clear(sim_t *s);

/* Tag builders. */
void sim_tag_t2(sim_tag_t *t, const uint8_t *uid7, const uint8_t *ndef_tlv, int tlv_len, int data_bytes);
void sim_tag_mfc(sim_tag_t *t, const uint8_t *uid, int uid_len, const uint8_t *ndef_tlv, int tlv_len, bool ndef_key);

#endif
