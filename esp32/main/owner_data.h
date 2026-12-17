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

#pragma once

#include <stdbool.h>

#include "sdkconfig.h"

/*
 * What an owner leaves on the gadget beside the pairing goes when it changes hands (an unpair, a reset, a new owner's
 * setup, a boot finishing one), on every image, with or without the Muse UI, apps, the avatar or the offline queue: the
 * next image may read what this one never touches.
 *
 * NVS: every entry in the Muse's partition but a short keep list (components/muse/muse_owner_keys.h: the unit's
 * calibration and firmware state, its maker's SDK token, this wipe's marks, and on a setup's owner change the network it brings), whichever image
 * or component wrote it, so a setting added later goes too. The passcode lock, the avatar's face and Link's own store
 * go only once the pairing's erase is verified (owner_data_forget_late()); Link's pairing itself is config_store.c's,
 * erased in its own order. The phones bonded over BLE are ble_server.c's.
 *
 * Partitions: every data partition but firmware state (otadata, PHY init data, NVS keys), NVS partitions (the Muse's
 * own is wiped entry by entry; the others are their vendors') and the kept labels (product parameters, vendors'
 * assets): installed apps ("apps"), the gadget's files ("files"), the offline clips ("mg_queue"), a crash dump (a
 * panic's dump of RAM holds whatever the owner's tasks did) and any partition a table adds. App slots aren't touched.
 *
 * What the owner's settings left in RAM goes at a restart: every owner change restarts the gadget before a new owner
 * uses it (owner_data_restart_owed()). Flash an erase leaves behind (erased NVS entries, LittleFS blocks the apps'
 * store freed) stays until reused: an owner change doesn't encrypt or scrub it.
 */

/*
 * The wipe, before the pairing's erase. First the wake word, photo notes and voice notes turn off, live, and the WG1200's weather
 * task drops its copies (it writes them back on its own). Then every NVS entry but the keep list, the late ones and
 * Link's store, erased and read back; the entries they free make room for the marks. Then the marks, kept in NVS
 * until the wipe is done: the apps' store's (muse_apps_store.c) for apps and files, the offline queue's (mg_ble.c)
 * for the clips, this file's for every other partition and for the late part, so whichever image boots next finishes
 * it before showing anything (a mark it can't read is one owed). A partition this image keeps mounted is wiped by its
 * owner: the apps' store (muse_apps_forget_all(): through LittleFS, as the store keeps both mounted and serving reads),
 * the offline queue in a BLE audio build (mg_glue_queue_forget(), asked from the wipe task). The avatar's files
 * (avatar sync's, or the pixel pack's on a face-only build) close to it until the next boot, and are erased here unless it has them mounted, else at the next boot before it mounts
 * them. Any other is erased here on a low-priority task, a sector at a time, skipping blank ones. A failure is logged
 * and the mark stays for the next boot. Never waits on flash, except for an avatar mount already under way. Call it
 * before the pairing's erase and again once the old session is gone. forget_wifi: an unpair or reset, so the Wi-Fi
 * driver's and Muse's own copies of the network go too; a setup's owner change keeps them. false: an entry stayed or a mark
 * couldn't be recorded (the wipe still starts); a reset doesn't go ahead without them.
 */
bool owner_data_forget(const char *why, bool forget_wifi);

/* The same wipe for an unset gadget's first setup, keeping Wi-Fi: whatever was set by hand before it goes, records and
 * partitions alike, but there was no owner whose RAM a restart must clear (the caller drops the hand-set account
 * live), so none is owed for it; one that closed the avatar's files still owes one. */
bool owner_data_forget_unowned(const char *why);

/* The late part, once the pairing's erase is verified (or a setup has committed): the passcode lock (its marker
 * first), the avatar's face, and Link's store but what config_store.c keeps there (config_store_owns()) and the keep
 * list; erased and read back. bonds: no phone to keep (the gadget isn't set up), so the BLE stack's bonds in NVS go
 * too, and the mark stays until they have. A reset that fails keeps them (the live lock is the caller's:
 * muse_passcode_forget()). false: one stayed, and the mark owner_data_forget() left stays for a boot to finish
 * (owner_data_late_owed()). */
bool owner_data_forget_late(bool bonds);

/* True while a late part is owed: owner_data_forget() ran and owner_data_forget_late() hasn't finished. A boot that
 * finds the gadget no longer set up finishes it; one still set up (a reset that failed, a new owner's setup) leaves
 * it. A mark it can't read is one owed. */
bool owner_data_late_owed(void);

/* At boot, after NVS and before anything mounts these partitions: a wipe the
 * last run left marked starts again. */
void owner_data_resume(void);

/* True when the last forget failed only because NVS had no room for a mark: erasing more of the last owner's
 * entries (the pairing's credentials) makes it. */
bool owner_data_short_of_room(void);

/* True once an owner's forget ran this boot (owner_data_forget()), or any forget closed the avatar's files: the gadget
 * restarts before a new owner uses it (an unpair or reset, once its answer is out; a setup, once auth_ok is; a
 * re-setup that failed; a boot that forgot an owner), so nothing the last owner's settings left in RAM is used or
 * saved again. */
bool owner_data_restart_owed(void);

/* That restart, asked for: once a forget ran, the restart's last step erases again whatever a component wrote back
 * meanwhile from what it held in RAM (a setting saved whole), before the RAM goes. */
void owner_data_sweep_at_restart(void);
/* A re-setup that restarts once a new owner has its answer (auth_ok): what was written back since the forget goes now,
 * before that answer, and the restart doesn't sweep again, so what the new owner's phone writes in the meantime (its
 * clock, its keymap) stays. False: not all erased (no forget ran: true). The setup then fails, with no auth_ok: the
 * restart sweeps again, and would take what the new owner's phone wrote after an answer. */
bool owner_data_sweep_before_answer(void);
/* A boot that finishes an owner change a power cut stopped with the gadget unpaired (app.c boot_finish_late()): what a
 * component wrote back after its forget, before the cut, goes as the restart would have taken it, the Wi-Fi driver's
 * and Muse's copies of the networks included (an unpair takes them). False: not all erased. */
bool owner_data_sweep_early(void);
/* The Wi-Fi driver's and Muse's own copies of the networks (MUSE_KEEP_WIFI_KEYS), alone, read back: for a boot that
 * finishes an unpair a power cut stopped, before its record goes (one older firmware left kept them). False: one
 * stayed, or NVS couldn't be read. */
bool owner_data_forget_wifi_copies(void);

#if (CONFIG_MUSE_AVATAR_SYNC || CONFIG_MUSE_PIXEL_AVATAR) && !CONFIG_MUSE_WASM_APPS
/* True while the avatar may not mount or read "files": from a forget until the next boot, and during a boot's
 * wipe until it is blank and unmarked. */
bool owner_data_files_busy(void);
#endif
