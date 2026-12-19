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

/* The host side of the BK7258 update engine's tests: an 8 MiB NOR flash with
 * power cuts, the engine's port, and a model of the installed bootloader
 * (docs/ota.md, "How Beken's bootloader installs an update"). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "mg_bk_ota.h"

#define SIM_FLASH_SIZE 0x800000u

extern uint8_t sim_flash[SIM_FLASH_SIZE];

/* Flash: erase = 4 KiB to 0xFF, program = AND (NOR). sim_cut_at(n): the n-th
 * erase/program from now is torn (half of it lands) and every later one fails,
 * as after a power cut, until sim_power_on(). */
void sim_flash_erase_all(void);
void sim_cut_at(long n);
long sim_ops(void);
bool sim_dead(void);
void sim_power_on(void);
unsigned sim_violations(void);    /* engine writes outside the ota partition and the record sector */
/* The board port's claim (mg_bk_smp.c): while held, every erase and program is refused once sim_owner_gen moved from
 * the generation it was taken under (mg_bk_ota_claim_stale). */
extern bool sim_claim_held;
extern uint32_t sim_claim_gen, sim_owner_gen;
/* Faults the driver can't see: every Nth sector erase does nothing, every Nth program is dropped (0: none). */
extern unsigned sim_erase_skip_every, sim_program_drop_every;
unsigned sim_log_count(const char *needle);   /* the engine's last 32 log lines holding needle */
const char *sim_log_find(const char *needle);   /* the first such line, or "" */
void sim_log_clear(void);
unsigned sim_bad_programs(void);  /* programs that needed a 0 bit to become 1 (a missing erase) */
void sim_clear_counters(void);
/* The requests the board's flash client would send for the engine's flash calls since sim_req_reset() (it sends every
 * read and program as 512-byte requests, flash_client.c), the writer's pauses (mg_bk_ota_port_pause), and whether the
 * last of these calls was a pause. */
typedef struct {
	unsigned reads, programs, erases, pauses, pause_ms;
	bool last_pause;
} sim_req_t;
void sim_req_reset(void);
sim_req_t sim_req(void);

/* The bootloader region: a bootloader image with its partition table, CRC-16
 * per 32 bytes as the chip stores it; or the first 0x11000 bytes of a real
 * all-app.bin. */
void sim_bootloader_region(const uint8_t *phys, uint32_t n);
void sim_bootloader_synthetic(uint32_t download_off, bool download_crc);

/* The installed image: the app region [app, download) as the CPU sees it,
 * without CRCs. */
extern uint8_t *sim_app;
extern uint32_t sim_app_len, sim_app_cap;
void sim_install(const uint8_t *raw, uint32_t n);

enum { BL_NOTHING = 0, BL_INSTALLED, BL_REJECTED, BL_CUT, BL_LOOP, BL_BRICK, BL_OVERRUN };
const char *sim_bl_name(int r);
/* The bootloader at a reset. cut: power cut at its n-th flash op (-1: none). */
int sim_bootloader(long cut);
long sim_bl_ops(void);

/* What the running firmware reports: the id found in the installed image. */
const mg_bk_image_id_t *sim_running(void);

/* Tracked allocations; a reboot frees them all. */
uint32_t sim_held(void);
unsigned sim_allocs(void);
void sim_free_all(void);
void sim_mem_fail(unsigned n);    /* the n-th allocation from now fails, that one only (1: the next; 0: none) */

void sim_quiet(bool q);
uint32_t sim_fnv(const uint8_t *p, uint32_t n);
