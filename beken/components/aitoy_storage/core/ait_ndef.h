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
 * NDEF on a tag's data area: the TLV that holds the message (NFC Forum Type 2
 * and the MIFARE Classic NDEF mapping use the same TLVs) and its records,
 * decoded to text where the record type says how (Text, URI, text-like MIME
 * types). Plain C, no SDK headers: the host checks drive the same code.
 */
#ifndef AIT_NDEF_H
#define AIT_NDEF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	AIT_NDEF_TEXT = 1,      /* well-known "T": value = the text (UTF-8), lang = its language code */
	AIT_NDEF_URI,           /* well-known "U": value = the whole URI, prefix expanded */
	AIT_NDEF_MIME,          /* TNF 2: type = the MIME type; value = the payload when it reads as text */
	AIT_NDEF_EXTERNAL,      /* TNF 4: type = "domain:type"; value as for MIME */
	AIT_NDEF_OTHER,         /* anything else: value = the payload when it reads as text, else hex */
} ait_ndef_kind_t;

#define AIT_NDEF_TYPE_MAX 40
#define AIT_NDEF_VALUE_MAX 192

typedef struct {
	uint8_t kind;           /* ait_ndef_kind_t */
	uint8_t tnf;
	bool truncated;         /* value was cut to fit */
	bool hex;               /* value is the payload's first bytes in hex */
	uint32_t payload_len;
	char type[AIT_NDEF_TYPE_MAX];
	char lang[8];
	char value[AIT_NDEF_VALUE_MAX];
} ait_ndef_record_t;

/* Errors (negative returns). */
#define AIT_NDEF_NONE -1        /* no NDEF message TLV (or an empty one) */
#define AIT_NDEF_SHORT -2       /* the area ends inside the TLV: read more */
#define AIT_NDEF_BAD -3         /* malformed TLV or record */

/* Finds the NDEF message TLV in a data area (from a Type 2 tag's page 4, or a
 * MIFARE Classic NDEF sector's first block). On success sets *msg / *msg_len
 * to the message inside the area and returns 0. AIT_NDEF_SHORT sets *need to
 * the area length the TLV needs. */
int ait_ndef_find(const uint8_t *area, size_t len, const uint8_t **msg, size_t *msg_len, size_t *need);

/* Parses up to max records of a message. Returns the number of records found
 * (all of them counted, at most max filled), or AIT_NDEF_BAD. */
int ait_ndef_parse(const uint8_t *msg, size_t len, ait_ndef_record_t *out, int max);

/* The URI identifier code's prefix (NFC Forum URI RTD), "" for an unknown code. */
const char *ait_ndef_uri_prefix(uint8_t code);
const char *ait_ndef_kind_name(uint8_t kind);

#ifdef __cplusplus
}
#endif

#endif
