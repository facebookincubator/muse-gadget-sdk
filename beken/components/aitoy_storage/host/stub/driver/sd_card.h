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

/* The SD card driver on the host: a card that answers (test_sd.c). */
#pragma once

#include <stdint.h>

typedef struct {
	uint32_t card_version;
	uint32_t card_type;
	uint32_t class;
	uint32_t relative_card_addr;
} sd_card_info_t;

int bk_sd_card_init(void);
int bk_sd_card_get_card_info(sd_card_info_t *info);
uint32_t bk_sd_card_get_card_size(void);
int bk_sd_card_read_blocks(uint8_t *buf, uint32_t lba, uint32_t n);
int bk_sd_card_write_blocks(const uint8_t *buf, uint32_t lba, uint32_t n);
int bk_sd_card_rw_sync(void);
