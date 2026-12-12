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

/* The SDK flash driver: test_store.c's host flash. */
#pragma once
#include <stdint.h>
#include <os/os.h>
bk_err_t bk_flash_erase_sector(uint32_t addr);
bk_err_t bk_flash_write_bytes(uint32_t addr, const uint8_t *data, uint32_t len);
bk_err_t bk_flash_read_bytes(uint32_t addr, uint8_t *data, uint32_t len);
