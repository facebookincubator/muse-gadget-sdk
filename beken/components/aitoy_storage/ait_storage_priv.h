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

/* Shared between the aitoy_storage files (not for other components). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Task priorities (Beken scale, lower runs first): audio 3-4, the mg worker 5, the eyes UI 7. The
 * console and NFC beside the UI, the card's bulk work under it. */
#define AIT_PRIO_USB 7
#define AIT_PRIO_NFC 7
#define AIT_PRIO_SD 8
#define AIT_PRIO_EYES 8

/* SD (ait_sd.c) */
void ait_sd_start(void);
/* "mount", "umount", "format", "lend" (to the USB host), "return": runs on the SD task;
 * waits up to wait_ms for it (0: doesn't wait). <0 failed or busy. */
int ait_sd_request(const char *what, uint32_t wait_ms);
/* The same for the work in hand (a console line, a Muse call): taken only while its owner holds (ait_job_owner_ok,
 * -20 when it doesn't), checked in one hold of mg_bk_setup_owner_lock with the request's admission; work bound to an
 * owner (ait_job_owner_bound) is checked again as the SD task starts it, and refused (-20) once that owner changed. */
int ait_sd_request_owned(const char *what, uint32_t wait_ms);
int ait_sd_users(char *out, size_t cap);
typedef void (*ait_sd_entry_fn)(const char *name, uint64_t size, bool dir, void *arg);
/* Entries of a directory (path as aitoy_sd_path takes it): the count, fn called for the first max. */
int ait_sd_list(const char *path, ait_sd_entry_fn fn, void *arg, int max);
int ait_sd_stat(const char *vfs_path, uint64_t *size, bool *dir);
/* The card as a block device, only while lent (to the USB host). ait_sd_sync ends a write the driver holds open, so
 * every block written is on the card: 0, or < 0. */
bool ait_sd_lent(void);
uint32_t ait_sd_blocks(void);
int ait_sd_read_blocks(uint32_t lba, uint32_t n, uint8_t *buf);
int ait_sd_write_blocks(uint32_t lba, uint32_t n, const uint8_t *buf);
int ait_sd_sync(void);

/* Faces from the card (ait_eyes.c): once, before any play or stop. */
void ait_eyes_init(void);

/* NFC (ait_nfc.c) */
void ait_nfc_start(void);
void ait_nfc_scan(void);
void ait_nfc_probe(void);
void ait_nfc_set_poll(uint32_t ms);
/* An owner change (aitoy_storage_forget_owner): the last card read, the former owner's, is forgotten. */
void ait_nfc_forget_owner(void);

/* The console words (ait_storage_cmd.c), registered once. */
void ait_storage_words_init(void);
/* A log line can carry the owner's data (card names, NFC UIDs and records): no Bluetooth central that hasn't
 * proved it owns the gadget sees the log now. */
bool ait_owner_log_ok(void);
/* Under mg_bk_setup_owner_lock: the owner the work in hand came under (a Nordic UART line's, a Muse call's on the
 * command task) is still the gadget's; true for the wired consoles. Card plays and USB loans start only then. */
bool ait_job_owner_ok(void);
/* The work in hand is bound to the owner it came under (a Nordic UART line's, a Muse call's), so what it hands to
 * another task runs only while that owner holds; a wired console's isn't. */
bool ait_job_owner_bound(void);

/* USB (ait_usb.c) */
void ait_usb_set_echo(bool on);
/* The SD task ends a loan itself (the owner's files going): the disk's block I/O stops, a transfer under way first,
 * and the host sees the medium go. Never under the loan's own lock (a loan holds it while it waits for the SD task). */
void ait_usb_disk_drop(void);
