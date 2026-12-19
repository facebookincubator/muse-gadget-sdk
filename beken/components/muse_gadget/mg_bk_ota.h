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
 * The BK7258 update engine under the shared MCUmgr SMP core: the
 * backend table (stage, verify, commit), the record store and the running
 * image's id. Portable C99: the board glue (mg_bk_smp.c) and the host tests
 * (host/ota/) provide the port functions below. docs/ota.md explains the
 * package and the bootloader it feeds.
 *
 * The SMP payload is the build's RBL package (app_pack.rbl, re-labeled by
 * tools/package_ota.py) and the signature block after it, which the verify
 * checks with the key this image was built with. It streams into the ota
 * partition from its second sector on; the first sector (the RBL header)
 * stays erased, and in RAM, until the commit programs it, magic last. Before
 * that the bootloader sees an empty download partition and boots the running
 * image.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "mg_smp.h"
#include "mg_smp_backend.h"
#include "partitions_gen.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MG_BK_OTA_SECTOR 4096u
#define MG_BK_OTA_RBL_HDR 96u
/* The SMP record: usr_config sector 6 (sectors 0-5 are mg_bk_store.c's). */
#define MG_BK_OTA_REC_ADDR (CONFIG_USR_CONFIG_PARTITION_OFFSET + 6u * MG_BK_OTA_SECTOR)

/* The SMP server's config, shared by the board and the host tests. */
#define MG_BK_SMP_SLOT 512        /* the largest request, and the image state response */
#define MG_BK_SMP_BUF 512         /* buf_size: the core's ceiling (Android refuses longer writes) */
/* buf_count: the apps keep min(3, buf_count) requests in flight, mg_ble_client min(2, buf_count - 2); no
 * client goes past 3, and the worker queue holds three requests' writes (max_writes) at any MTU. */
#define MG_BK_SMP_BUF_COUNT 4
#define MG_BK_SMP_MAX_WRITES 48   /* writes the worker queue may hold for SMP (of its 64) */
#define MG_BK_SMP_RESUME_S 120    /* fleet value */

/* What an image says it is: one per firmware, found by the packer and by the
 * verify in the inflated image (40 bytes). */
typedef struct {
	char magic[8];      /* MG_BK_IMAGE_ID_MAGIC */
	char model[8];      /* "AIT1" */
	char version[16];   /* "X.Y.Z" or "X.Y.Z+B" */
	uint32_t build_id;  /* tools/build.sh: a hash of the sources; 0 = none */
	uint32_t rsv;
} mg_bk_image_id_t;

#define MG_BK_IMAGE_ID_MAGIC "MGIMGID1"

/* ---- port: the board (mg_bk_smp.c) or the host harness provides these ---- */
int mg_bk_ota_port_read(uint32_t addr, void *buf, uint32_t n);
int mg_bk_ota_port_erase(uint32_t addr);   /* one 4 KiB sector */
int mg_bk_ota_port_program(uint32_t addr, const void *buf, uint32_t n);
/* dma: the flash driver reads it (internal RAM on the board); else any memory (PSRAM). */
void *mg_bk_ota_port_alloc(uint32_t n, bool dma);
void mg_bk_ota_port_free(void *p);
void mg_bk_ota_port_log(const char *line);
const mg_bk_image_id_t *mg_bk_ota_port_self(void);
/* Sleeps this long (the board: rtos_delay_milliseconds): the writer's pause after each sector it stores. */
void mg_bk_ota_port_pause(uint32_t ms);

/* ---- the engine ---- */
extern const mg_smp_backend_t mg_bk_ota_backend;

/* From the engine holder's context (the SMP core's, or the other front end's after mg_bk_ota_set_front), every round
 * while it may be busy: runs one step of a pending verify (at most 16 KiB of the package) and completes it through
 * mg_smp_backend_done() or the front end's done. True while a verify is under way. */
bool mg_bk_ota_service(void);

/* mg_smp_platform_t hooks. */
int mg_bk_ota_record_get(void *ctx, uint8_t key, void *buf, uint16_t cap, uint16_t *len);
int mg_bk_ota_record_put(void *ctx, uint8_t key, const void *buf, uint16_t len);
void mg_bk_ota_running_id(void *ctx, mg_smp_image_id_t *out);

/* A front end other than the SMP core drives the engine (ota.url over Wi-Fi on bench builds, components/mg_ota_wifi): the
 * envelope's id the verify compares with the image's own (the SMP core's staged id otherwise), and where the
 * verify's end goes (mg_smp_backend_done otherwise). NULL, NULL: the SMP core again. */
void mg_bk_ota_set_front(const mg_smp_image_id_t *env, void (*done)(int rc));

/* "X.Y.Z[+B]" to an MCUmgr version; false (zeros) when malformed. */
bool mg_bk_ota_parse_version(const char *s, mg_smp_version_t *out);

enum {
	MG_BK_OTA_IDLE = 0,
	MG_BK_OTA_RECEIVING,
	MG_BK_OTA_VERIFYING,
	MG_BK_OTA_STAGED,      /* verified: finish returned OK, the commit comes next */
	MG_BK_OTA_COMMITTED,   /* the bootloader installs it at the next boot */
};
typedef struct {
	uint8_t phase;     /* MG_BK_OTA_* */
	uint32_t done;     /* bytes staged (receiving) or package bytes checked (verifying) */
	uint32_t total;
} mg_bk_ota_status_t;
void mg_bk_ota_status(mg_bk_ota_status_t *out);

/* The ota partition as the installed bootloader sees it (its own partition
 * table, read from the bootloader region): 0 when it agrees with this image's
 * table, else a negative reason; capacity = bytes the bootloader may install. */
int mg_bk_ota_layout(uint32_t *capacity);

/* AES-256-CBC decryption (the bootloader's fixed package key), exposed for the host tests. */
typedef struct {
	uint8_t rk[240];
	uint8_t sbox[256], inv[256];
	uint8_t m9[256], m11[256], m13[256], m14[256];
} mg_bk_aes_t;
void mg_bk_aes_init(mg_bk_aes_t *a, const uint8_t key[32]);
void mg_bk_aes_cbc_decrypt(const mg_bk_aes_t *a, uint8_t iv[16], const uint8_t *in, uint8_t *out, uint32_t n);

/* The engine holder's claim (mg_bk_smp.c's port, and the host server's): taken under the owner generation of the
 * request that started the update (mg_bk_setup_owner_gen). Once the generation moved, the port lets no erase or
 * program through, so a former owner's update stores and marks nothing more; on the board the check and the write
 * run in one hold of the lock every owner change takes. */
static inline bool mg_bk_ota_claim_stale(bool held, uint32_t claim_gen, uint32_t gen)
{
	return held && claim_gen != gen;
}

/* The owner changed (a re-setup, Forget, unpair or a revoked refresh token) while the BLE link stays: the SMP core
 * forgets that this connection was allowed (it skips may_change for the rest of a transfer it allowed: its chunks,
 * its test mark, the reset after its commit) and aborts an upload not yet committed. On the SMP core's context
 * (mg_bk_smp.c: the mg worker), before the core handles anything more. */
static inline void mg_bk_smp_owner_changed(const mg_smp_env_t *env)
{
	if (mg_smp_upload_active()) {
		mg_smp_abort(env);
		mg_smp_disconnect(env);
	}
}

#ifdef MG_BK_OTA_TEST_HOOKS
/* Host harnesses: forget the engine's RAM state, as a reboot does (the harness frees its blocks). */
void mg_bk_ota_test_reboot(void);
/* The range guard every erase and program goes through. */
int mg_bk_ota_test_guard(uint32_t addr, const uint8_t *p, uint32_t n, bool erase);
#endif

#ifdef __cplusplus
}
#endif
