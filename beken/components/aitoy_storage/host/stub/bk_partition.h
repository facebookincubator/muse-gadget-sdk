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

/* The VFS partition ait_sd.c mounts. */
#pragma once

#define FATFS_DEVICE 0
#define FATFS_DEV_SDCARD "sdcard"

struct bk_fatfs_partition {
	int part_type;
	const char *mount_path;
	union {
		struct {
			const char *device_name;
		} part_dev;
	};
};
