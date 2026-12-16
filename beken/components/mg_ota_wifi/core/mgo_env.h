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
 * The update file's MCUboot envelope, read as it streams in (ota.url, docs/wifi.md): what the SMP core
 * (esp32/components/muse_gadget_ble/smp/mg_smp.c: up_header, up_feed, tlv_byte, up_check) reads from an upload, the
 * same rules, in the core's own terms (mg_smp_backend.h: its image id, its build id TLV, its error codes and its
 * SHA-256): the 32-byte header (magic 0x96f3b83d, header and image sizes, the version), the payload handed on by its
 * offset, the protected TLVs (the build id, MG_SMP_TLV_BUILD_ID, big-endian) and the TLV area (the SHA-256, 0x10), and
 * the SHA-256 over the header, its padding, the payload and the protected TLVs, which must equal the TLV's. The core
 * keeps its reader inside its upload (a vendored release), so this one follows it. Portable C99.
 */
#ifndef MGO_ENV_H
#define MGO_ENV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mg_smp_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MGO_MCUBOOT_MAGIC 0x96F3B83Du

typedef struct {
	void *ctx;
	/* The header is in (sizes checked against the file's length): 0 to go on, else the rc to stop with. */
	int (*header)(void *ctx, const mg_smp_version_t *v, uint32_t img_size);
	/* Payload bytes, strictly in order from offset 0: 0, or the rc to stop with. */
	int (*payload)(void *ctx, uint32_t off, const uint8_t *p, uint32_t n);
	void (*sha_init)(void *s);
	void (*sha_update)(void *s, const uint8_t *p, uint32_t n);
	void (*sha_final)(void *s, uint8_t out[32]);
} mgo_env_ops_t;

typedef struct {
	mgo_env_ops_t ops;
	uint64_t total;          /* the file's length (Content-Length) */
	uint32_t off;
	uint8_t hdr[32];
	uint16_t hdr_size, prot_size;
	uint32_t img_size;
	mg_smp_image_id_t id;    /* the header's version, the protected TLVs' build id */
	bool have_hash;
	uint8_t hash[32];
	uint8_t tlv_n, tlv_hb[4];
	uint16_t tlv_type, tlv_len, tlv_pos;
	uint64_t sha[(MG_SMP_SHA256_CTX_SIZE + 7) / 8];
} mgo_env_t;

void mgo_env_init(mgo_env_t *e, const mgo_env_ops_t *ops, uint64_t total);
/* The next bytes of the file: 0, or the rc to stop with (a hook's, or MG_SMP_EINVAL: not an envelope, sizes that
 * don't add up). */
int mgo_env_feed(mgo_env_t *e, const uint8_t *p, size_t n);
/* The whole file is in: 0 when it all came and its SHA-256 matched (the id then valid), else MG_SMP_EINVAL (cut short)
 * or MG_SMP_ECORRUPT (the SHA-256 doesn't match, or none). */
int mgo_env_end(mgo_env_t *e);

/* The version gate (ota.c ota_gate): force or a newer version installs; the running version with the running build
 * is the image itself, with another build an id clash (refused, never "not newer"); an older one is skipped. The
 * version compares major, minor, revision, then build (MCUmgr's X.Y.Z+B). build_known false: the file's build id
 * isn't read yet (it sits after the payload), so the running version answers MGO_GATE_PROBE: read on, write nothing. */
enum { MGO_GATE_INSTALL = 0, MGO_GATE_SAME, MGO_GATE_CLASH, MGO_GATE_OLDER, MGO_GATE_PROBE };
int mgo_gate(const mg_smp_version_t *cand, uint32_t cand_build, bool build_known, const mg_smp_version_t *cur,
	     uint32_t cur_build, bool force);
/* "X.Y.Z+B" (B left out when 0). */
void mgo_version_str(const mg_smp_version_t *v, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
