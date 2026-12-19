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
 * The MFRC522 NFC reader and ISO/IEC 14443 A cards over it: register access
 * comes from the caller (the board's UART1 link, or the host checks' model),
 * everything above is here. Reads only: nothing on a card is ever written.
 *
 * Plain C, no SDK headers.
 */
#ifndef AIT_RC522_H
#define AIT_RC522_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ait_ndef.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Registers (MFRC522 datasheet, section 9). */
enum {
	RC_COMMAND = 0x01, RC_COMIEN = 0x02, RC_DIVIEN = 0x03, RC_COMIRQ = 0x04, RC_DIVIRQ = 0x05,
	RC_ERROR = 0x06, RC_STATUS1 = 0x07, RC_STATUS2 = 0x08, RC_FIFODATA = 0x09, RC_FIFOLEVEL = 0x0A,
	RC_WATERLEVEL = 0x0B, RC_CONTROL = 0x0C, RC_BITFRAMING = 0x0D, RC_COLL = 0x0E,
	RC_MODE = 0x11, RC_TXMODE = 0x12, RC_RXMODE = 0x13, RC_TXCONTROL = 0x14, RC_TXASK = 0x15,
	RC_TXSEL = 0x16, RC_RXSEL = 0x17, RC_RXTHRESHOLD = 0x18, RC_DEMOD = 0x19, RC_MFTX = 0x1C,
	RC_MFRX = 0x1D, RC_SERIALSPEED = 0x1F, RC_CRCRESULT_H = 0x21, RC_CRCRESULT_L = 0x22,
	RC_MODWIDTH = 0x24, RC_RFCFG = 0x26, RC_GSN = 0x27, RC_CWGSP = 0x28, RC_MODGSP = 0x29,
	RC_TMODE = 0x2A, RC_TPRESCALER = 0x2B, RC_TRELOAD_H = 0x2C, RC_TRELOAD_L = 0x2D,
	RC_VERSION = 0x37,
};

/* Commands (CommandReg). */
enum {
	RC_CMD_IDLE = 0x00, RC_CMD_CALCCRC = 0x03, RC_CMD_TRANSMIT = 0x04, RC_CMD_RECEIVE = 0x08,
	RC_CMD_TRANSCEIVE = 0x0C, RC_CMD_MFAUTHENT = 0x0E, RC_CMD_SOFTRESET = 0x0F,
};

/* SerialSpeedReg values (datasheet table 10). */
#define RC_SPEED_9600 0xEB
#define RC_SPEED_115200 0x7A

/* Results. */
#define AIT_RC_OK 0
#define AIT_RC_IO -1            /* the reader didn't answer */
#define AIT_RC_TIMEOUT -2       /* no card answered */
#define AIT_RC_COLLISION -3
#define AIT_RC_CRC -4
#define AIT_RC_ERR -5           /* parity, protocol, buffer, unexpected length */
#define AIT_RC_NAK -6
#define AIT_RC_NOROOM -7
#define AIT_RC_AUTH -8

typedef struct {
	/* 0, or < 0 when the reader didn't answer in time. */
	int (*rd)(void *ctx, uint8_t reg, uint8_t *val);
	int (*wr)(void *ctx, uint8_t reg, uint8_t val);
	void (*sleep_ms)(void *ctx, uint32_t ms);
	uint32_t (*now_ms)(void *ctx);
	void *ctx;
} ait_rc522_io_t;

/* CRC_A (ISO/IEC 14443-3): little endian on the air. */
uint16_t ait_crc_a(const uint8_t *p, size_t n);

/* VersionReg: 0x91 (v1.0), 0x92 (v2.0); clones answer 0x88, 0x12, 0xB2. */
bool ait_rc522_known_version(uint8_t v);
const char *ait_rc522_version_name(uint8_t v);
/* The register set after a soft reset (the caller already reset it and set the UART speed): timer,
 * 100 % ASK, no hardware CRC, the receiver gain. The antenna stays off. */
int ait_rc522_setup(const ait_rc522_io_t *io);
int ait_rc522_antenna(const ait_rc522_io_t *io, bool on);

/* One frame out and its answer. tx_last_bits: valid bits of the last byte sent (0 = 8); rx_align: the
 * bit the first received bit lands on. *nrx is the room in, the bytes out; *rx_bits the valid bits of
 * the last byte (0 = 8). AIT_RC_COLLISION returns what came in, and *coll_pos the 1-based collision
 * bit of the received frame counted from bit 0 of its first byte (0 if the reader can't tell). */
int ait_rc522_transceive(const ait_rc522_io_t *io, const uint8_t *tx, size_t ntx, uint8_t tx_last_bits,
			 uint8_t rx_align, uint8_t *rx, size_t *nrx, uint8_t *rx_bits, uint8_t *coll_pos);

/* ---- ISO/IEC 14443 A ---- */
typedef struct {
	uint8_t uid[10];
	uint8_t uid_len;        /* 4, 7 or 10 */
	uint8_t sak;
	uint8_t atqa[2];
} ait_picc_t;

/* REQA (wake) or WUPA (wake halted cards too): the ATQA. */
int ait_picc_request(const ait_rc522_io_t *io, bool wupa, uint8_t atqa[2]);
/* Anticollision and select through the cascade levels: one card ends ACTIVE, the others back to idle. */
int ait_picc_select(const ait_rc522_io_t *io, ait_picc_t *c);
int ait_picc_halt(const ait_rc522_io_t *io);

/* Type 2 (MIFARE Ultralight, NTAG2xx) READ: 4 pages (16 bytes) from page. */
int ait_t2_read(const ait_rc522_io_t *io, uint8_t page, uint8_t out[16]);
/* MIFARE Classic: key A authentication for block's sector, a block read, Crypto1 off. */
int ait_mfc_auth(const ait_rc522_io_t *io, uint8_t block, const uint8_t key[6], const ait_picc_t *c);
int ait_mfc_read(const ait_rc522_io_t *io, uint8_t block, uint8_t out[16]);
void ait_mfc_stop(const ait_rc522_io_t *io);

/* ---- a whole tag ---- */
typedef enum {
	AIT_TAG_NONE = 0,
	AIT_TAG_T2,             /* MIFARE Ultralight / NTAG2xx (NFC Forum Type 2) */
	AIT_TAG_MFC_1K,
	AIT_TAG_MFC_4K,
	AIT_TAG_MFC_MINI,
	AIT_TAG_ISO_DEP,        /* ISO/IEC 14443-4 (DESFire, a phone, Type 4): UID only */
	AIT_TAG_OTHER,
} ait_tag_type_t;

#define AIT_NFC_MAX_REC 3
#define AIT_NFC_AREA_MAX 512    /* the most of a data area read for NDEF */

typedef struct {
	ait_picc_t card;
	uint8_t type;           /* ait_tag_type_t */
	int ndef;               /* 0 records parsed; AIT_NDEF_NONE; AIT_NDEF_SHORT (cut at the read limit);
	                         * AIT_NDEF_BAD; an AIT_RC_* read error; 1 = not read (a card type without NDEF here) */
	uint16_t area_size;     /* the data area's size from its capability container (Type 2), 0 unknown */
	uint16_t area_read;     /* bytes read */
	int nrec;               /* records in the message (at most AIT_NFC_MAX_REC kept) */
	ait_ndef_record_t rec[AIT_NFC_MAX_REC];
} ait_nfc_tag_t;

const char *ait_tag_type_name(uint8_t type);
/* The card's UID as uppercase hex (2 * uid_len + 1 bytes). */
void ait_uid_hex(const ait_picc_t *c, char *out);
bool ait_picc_same(const ait_picc_t *a, const ait_picc_t *b);

/* With the antenna on: WUPA and select one card. AIT_RC_TIMEOUT when the field is empty. */
int ait_nfc_find(const ait_rc522_io_t *io, ait_picc_t *c);
/* After ait_nfc_find: classify the selected card, read its NDEF data area and parse it. */
void ait_nfc_read(const ait_rc522_io_t *io, const ait_picc_t *c, ait_nfc_tag_t *tag);

/* ---- presence: one card at a time, reported once when it comes and once when it goes ---- */
typedef enum { AIT_NFC_EV_NONE = 0, AIT_NFC_EV_ARRIVED, AIT_NFC_EV_LEFT } ait_nfc_event_t;

typedef struct {
	bool present;
	ait_picc_t card;
	uint32_t last_seen;
	uint32_t gone_ms;       /* unseen this long = left */
} ait_nfc_track_t;

void ait_nfc_track_init(ait_nfc_track_t *t, uint32_t gone_ms);
/* One poll's result: c = the card selected, or NULL for an empty field. A different card than the
 * present one is ARRIVED (it replaces it). */
int ait_nfc_track(ait_nfc_track_t *t, const ait_picc_t *c, uint32_t now);

#ifdef __cplusplus
}
#endif

#endif
