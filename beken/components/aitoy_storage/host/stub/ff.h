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

/* The FatFs calls ait_sd.c makes, on the host (test_sd.c): a volume that mounts, and a format counted. */
#pragma once

#include <stdint.h>

typedef uint8_t BYTE;
typedef unsigned int UINT;
typedef uint32_t DWORD;
typedef uint64_t FSIZE_t;
typedef char TCHAR;
typedef enum { FR_OK = 0, FR_DISK_ERR, FR_NO_FILE = 4 } FRESULT;

#define FF_MIN_SS 512
#define FF_MAX_SS 512
#define FS_FAT12 1
#define FS_FAT16 2
#define FS_FAT32 3
#define FS_EXFAT 4
#define FM_FAT 0x01
#define FM_FAT32 0x02
#define AM_DIR 0x10

typedef struct {
	BYTE fs_type;
	DWORD csize, n_fatent;
} FATFS;
typedef struct {
	int unused;
} DIR;
typedef struct {
	FSIZE_t fsize;
	BYTE fattrib;
	TCHAR fname[256];
} FILINFO;

FRESULT f_getfree(const TCHAR *path, DWORD *nclst, FATFS **fatfs);
FRESULT f_mkfs(const TCHAR *path, BYTE opt, DWORD au, void *work, UINT len);
FRESULT f_opendir(DIR *dp, const TCHAR *path);
FRESULT f_readdir(DIR *dp, FILINFO *fno);
FRESULT f_closedir(DIR *dp);
FRESULT f_stat(const TCHAR *path, FILINFO *fno);
