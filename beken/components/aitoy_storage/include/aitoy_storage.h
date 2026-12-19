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
 * The AI Toy's storage, NFC and USB (docs/storage.md):
 *   - the on-board SD NAND (SDIO on P14-P19, FatFs mounted at /sd0 without holding up the boot),
 *     its console words and Muse commands, and faces / eye animations from it on the eyes;
 *   - the MFRC522 NFC reader on UART1 (P0/P1): tap a card, the eyes react, the Muse can read it;
 *   - the chip's own USB port (USB1): a serial console with the same words (and the AP's log), the
 *     1200-baud restart, and the SD NAND as a USB disk on request.
 *
 * The board glue starts them (mg_bk_board.c / mg_app.c): aitoy_usb_start() early, in SAFE mode too;
 * aitoy_storage_start() with the eyes. All calls are safe from any task.
 */
#ifndef AITOY_STORAGE_H
#define AITOY_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ait_rc522.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- start ---- */
/* The SD mount and the NFC probe, each on its own task; returns at once. */
void aitoy_storage_start(void);
/* The USB console: comes up when USB power is present (5V_DET) and stays up. */
void aitoy_usb_start(void);

/* ---- SD NAND ---- */
#define AITOY_SD_ROOT "/sd0"

typedef enum {
	AITOY_SD_STARTING = 0,  /* the mount task hasn't finished */
	AITOY_SD_MOUNTED,
	AITOY_SD_NO_CARD,       /* the card didn't answer */
	AITOY_SD_NO_FS,         /* the card answers; no FAT filesystem on it (sd format yes) */
	AITOY_SD_LENT,          /* the USB host has it as a disk */
	AITOY_SD_UNMOUNTED,     /* sd umount */
	AITOY_SD_FORMATTING,
} aitoy_sd_state_t;

typedef struct {
	uint8_t state;          /* aitoy_sd_state_t */
	uint8_t fs_type;        /* 1 FAT12, 2 FAT16, 3 FAT32, 4 exFAT, 0 unknown */
	uint32_t card_blocks;   /* 512-byte blocks on the card (0 unknown) */
	uint64_t total_bytes, free_bytes;
	uint32_t card_type;     /* the driver's: SDSC/SDHC... */
	int users;              /* holders of the card (aitoy_sd_acquire) */
} aitoy_sd_info_t;

void aitoy_sd_info(aitoy_sd_info_t *out);
bool aitoy_sd_mounted(void);
const char *aitoy_sd_state_name(uint8_t state);
const char *aitoy_sd_fs_name(uint8_t fs_type);
/* A component reading or writing files on the card holds it, so it's never lent to a USB host
 * meanwhile. acquire fails (false) when the card isn't mounted. */
bool aitoy_sd_acquire(const char *who);
void aitoy_sd_release(const char *who);
/* "faces/fox.avi" or "/sd0/faces/fox.avi" -> "/sd0/faces/fox.avi"; false for ".." or too long. */
bool aitoy_sd_path(const char *in, char *out, size_t cap);
/* The card's owner may have changed (every change of the set): the SD task checks the card's owner record against the
 * set that stands (mg_bk_setup_card_due) and, when the card is another owner's, its files go: all of them, faces
 * included, as the card is the owner's file store. From any task, under mg_lock too; returns at once: 0 once queued
 * (also while the storage starts: found before its first mount), -1 when the storage hasn't started (its start makes
 * the same check, this boot's or the next's). The SD task stops the card's face on the eyes, ends a loan to the USB
 * host (the host sees the disk's medium go), formats the card and records the set as its owner. Until the owner is
 * settled nobody takes the card or lends it, and it's tried again every 5 s, 12 times at most (while something holds
 * the card, with no card, after a failed format or record, while the set can't be read), and then the card stays
 * unused until a restart. */
int aitoy_storage_forget_owner(void);

/* ---- faces and eye animations from the card (on the resting eyes) ---- */
/* AVI with MJPEG video (320x160: left half = left eye; or 160x160: both eyes the same), or a raw
 * picture: .rgb565 / .rgb, RGB565 high byte first, 160x160 (both eyes) or 320x160 (both halves).
 * Plays while the face rests (IDLE, or CONNECTING with no phone linked); loop repeats it, else the
 * last frame stays. One at a time: play stops what plays first, and answers -9 (busy) if an animation
 * hasn't stopped within 2 s, -20 if the gadget's owner changed since the Nordic UART line or the Muse
 * call asking for it came. */
int aitoy_eyes_play(const char *path, bool loop);
/* true once nothing plays; false: the animation's task hasn't ended within 2 s (it ends by itself). */
bool aitoy_eyes_stop(void);
/* The same, and once nothing plays then(arg) runs before any play or stop can start: another face source (the
 * Home Link's pictures) sets its face there, so a play never slips in between the stop and that face. */
bool aitoy_eyes_stop_and(void (*then)(void *arg), void *arg);
bool aitoy_eyes_status(char *line, size_t cap);

/* ---- NFC ---- */
typedef enum {
	AITOY_NFC_STARTING = 0,
	AITOY_NFC_READY,        /* the reader answered; polling */
	AITOY_NFC_ABSENT,       /* no answer on UART1: not fitted, unpowered, or strapped for I2C/SPI */
	AITOY_NFC_OFF,          /* nfc poll off */
} aitoy_nfc_state_t;

typedef struct {
	uint8_t state;          /* aitoy_nfc_state_t */
	uint8_t version;        /* VersionReg */
	uint32_t baud;
	uint32_t poll_ms;
	uint32_t polls, reads, errors;
	bool present;           /* a card is on the reader now */
	uint32_t seq;           /* cards seen since boot (0 = none yet) */
	uint32_t last_ms;       /* when the last card arrived (mg_now_ms clock) */
} aitoy_nfc_info_t;

void aitoy_nfc_info(aitoy_nfc_info_t *out);
/* The last card read (false when none yet). */
bool aitoy_nfc_last(ait_nfc_tag_t *out);
const char *aitoy_nfc_state_name(uint8_t state);

/* Eyes feedback on a card (default on): a bounce and the card's first text as a caption. */
void aitoy_nfc_set_eyes(bool on);

/* ---- USB ---- */
typedef struct {
	bool vbus, open, configured, dtr, disk;
	uint32_t rx_bytes, tx_bytes, dropped;
	uint32_t disk_reads, disk_writes;       /* blocks */
} aitoy_usb_info_t;

void aitoy_usb_info(aitoy_usb_info_t *out);
/* Lends the SD NAND to the USB host as a disk (unmounted here meanwhile), or takes it back. A Nordic UART
 * line's loan starts only while the owner it came under holds. */
int aitoy_usb_disk(bool on, char *why, size_t cap);
/* A host's 1200-baud restart against the work it must never cut: an update's engine claim, a mic turn and a camera
 * capture take a hold as they start (false: the gadget is restarting, don't start) and give it back when they end.
 * Never called inside a critical section. */
bool aitoy_restart_hold(void);
void aitoy_restart_release(void);

/* ---- Muse commands ----
 * storage.info, storage.list, eyes.play, eyes.stop, nfc.last: registered with the device session's
 * registry (mg_bk_cmd_register, components/mg_cmd) by aitoy_storage_start, run on the storage component's
 * own command task (nothing blocks the mg worker). storage.list, eyes.play and nfc.last read the owner's data:
 * a release build answers them only to a proven central, the gadget's own Wi-Fi session or the console's cmd
 * word (while no unproven central sees the log: docs/storage.md).
 * The table is here for the console's "cmd" word and tests:
 * run writes the whole result ({"ok":true,"payload":{...}} or {"ok":false,"error":{...}}) into out and
 * returns its length; params is the invoke's params object text (NULL or "{}" for none). */
typedef struct {
	const char *name;
	const char *description;
	const char *params;     /* {"required":{...},"optional":{...}}, or NULL */
	uint32_t timeout_ms;
	size_t (*run)(const char *params, char *out, size_t cap);
	bool owner;             /* reads the owner's data: release builds answer it only to a proven caller */
} aitoy_cmd_t;

extern const aitoy_cmd_t aitoy_storage_cmds[];
extern const int aitoy_storage_cmd_count;

/* ---- console words (sd, nfc, usb, eyes), for the UART shell's, the USB console's and the Nordic UART's lines;
 * in a release build the words that read or change the owner's data need the token proof over the Nordic UART ---- */
bool aitoy_storage_console_line(const char *line);

#ifdef __cplusplus
}
#endif

#endif
