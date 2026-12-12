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
 * The flash layout the host tests build the update engine for: the values the firmware build generates from the
 * solution's partitions/bk7258/auto_partitions.csv (its partitions_gen.h), only those the engine and the tests use.
 * run.sh checks each against a build's own when there is one.
 */
#pragma once

#define CONFIG_BOOTLOADER_PARTITION_SIZE 0x00011000
#define CONFIG_APPLICATION_PARTITION_OFFSET 0x00011000
#define CONFIG_OTA_PARTITION_OFFSET 0x00495000
#define CONFIG_OTA_PARTITION_SIZE 0x0031f000
#define CONFIG_USR_CONFIG_PARTITION_OFFSET 0x007b4000
#define CONFIG_USR_CONFIG_PARTITION_SIZE 0x0000f000
