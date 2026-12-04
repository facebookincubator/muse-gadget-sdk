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
 * The flash partitions an owner's things live in beside the pairing, found by
 * label: installed apps ("apps"), the gadget's files ("files") and the offline
 * clips ("mg_queue"). Every 16 MB Muse table has them, whatever the image does
 * with them, and an update keeps the table, so the gadget's next image may read
 * what this one never touches. When the gadget changes hands (an unpair, a
 * reset, a new owner's setup) every image wipes them, with or without apps,
 * the avatar or the offline queue. Nothing else is touched: not the app slots,
 * otadata or the factory data, and in NVS only the owner's records below.
 */

/*
 * The wipe. First the owner's NVS records beside the pairing (muse_owner_keys.h: the Muse server, VM and token
 * set by hand, the WG1200's station fix, rain and card prompt), erased and read back on every image (the Muse
 * settings' live copy is the caller's: muse_settings_forget_server()); the entries they free make room for the
 * marks. Then the marks, kept in NVS until the wipe is done: the apps' store's (muse_apps_store.c) for apps and
 * files, the offline queue's (mg_ble.c) for the clips, so whichever image boots next finishes it before showing
 * anything. A partition this image keeps mounted is wiped by its owner: the apps' store (muse_apps_forget_all()),
 * the offline queue in a BLE audio build (mg_glue_queue_forget(), asked from the wipe task). The avatar's files
 * close to it until the next boot (owner_data_restart_owed()), and are erased here unless it has them mounted,
 * else at the next boot before it mounts them. Any other is erased here on a low-priority task, a sector at a
 * time, skipping blank ones. A failure is logged and the mark stays for the next boot. Never waits on flash,
 * except for an avatar mount already under way. Call it before the pairing's erase and again once the old
 * session is gone. false: a record stayed or a mark couldn't be recorded (the wipe still starts); a reset doesn't
 * go ahead without them.
 */
bool owner_data_forget(const char *why);

/* At boot, after NVS and before anything mounts these partitions: a wipe the
 * last run left marked starts again. */
void owner_data_resume(void);

/* True when the last forget failed only because NVS had no room for a mark: erasing more of the last owner's
 * entries (the pairing's credentials) makes it. */
bool owner_data_short_of_room(void);

/* True once a forget closed the avatar's files until the next boot: the gadget restarts before it takes a new
 * owner. Always false without the avatar (or with apps, whose store wipes them live). */
bool owner_data_restart_owed(void);

#if CONFIG_MUSE_AVATAR_SYNC && !CONFIG_MUSE_WASM_APPS
/* True while the avatar may not mount or read "files": from a forget until the next boot, and during a boot's
 * wipe until it is blank and unmarked. */
bool owner_data_files_busy(void);
#endif
