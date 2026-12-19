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

/* The partitions mg_bk_store.c places its records in, on test_store.c's host flash. */
#pragma once
#define CONFIG_USR_CONFIG_PARTITION_OFFSET 0x100000
#define CONFIG_USR_CONFIG_PARTITION_SIZE 0xF000
#define CONFIG_OTA_PARTITION_OFFSET 0x200000
#define CONFIG_OTA_PARTITION_SIZE 0x1000
