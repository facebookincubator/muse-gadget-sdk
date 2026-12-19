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
 * An update file by URL (ota.url, docs/wifi.md) into the update engine: the envelope (mgo_env.h) read as it streams in, the
 * version gate at its header, the payload into the engine's backend (mg_smp_backend_t: the same begin/write calls
 * the SMP core makes for a Bluetooth upload), and what the end of the file decides. Portable: the board downloads,
 * claims the engine, runs the engine's finish/verify/commit and answers; the host test runs it over the engine on
 * its simulated flash.
 */
#ifndef MGO_UPDATE_H
#define MGO_UPDATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mg_smp_backend.h"
#include "mgo_env.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MGO_SKIP (-100)   /* mgo_update_feed: the gate skipped the file at its header (nothing written) */

enum { MGO_APPLY = 0, MGO_SKIPPED, MGO_FAILED, MGO_REFUSED };

typedef struct {
	const mg_smp_backend_t *be;
	mg_smp_version_t running;
	uint32_t running_build;
	bool force;
	mgo_env_t env;
	int gate;
	bool begun, probe;
	int rc;              /* the first stop's rc */
	char why[120];
} mgo_update_t;

void mgo_update_init(mgo_update_t *u, const mg_smp_backend_t *be, const mg_smp_version_t *running, uint32_t running_build,
		     bool force, uint64_t total);
/* The next bytes of the file: 0, MGO_SKIP (older: skipped at the header), or another rc (why says it). */
int mgo_update_feed(mgo_update_t *u, const uint8_t *p, size_t n);
/* All of it came: MGO_APPLY (the engine holds the whole package: run its finish with *id, then commit), or
 * MGO_SKIPPED / MGO_REFUSED / MGO_FAILED (why says it). */
int mgo_update_end(mgo_update_t *u, mg_smp_image_id_t *id);
/* A stop before the end (a download that failed, a feed's rc): what to answer (MGO_SKIPPED, MGO_REFUSED or
 * MGO_FAILED). Abort the engine if u->begun. */
int mgo_update_stopped(const mgo_update_t *u, int feed_rc);

#ifdef __cplusplus
}
#endif

#endif
