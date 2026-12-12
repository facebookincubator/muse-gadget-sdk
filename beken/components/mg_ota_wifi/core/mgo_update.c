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

/* An update file by URL into the update engine (mgo_update.h). */
#include <stdio.h>
#include <string.h>

#include "mgo_update.h"

static int h_header(void *ctx, const mgo_version_t *v, uint32_t img_size)
{
	mgo_update_t *u = ctx;
	u->gate = mgo_gate(v, 0, false, &u->running, u->running_build, u->force);
	if (u->gate == MGO_GATE_OLDER) {
		snprintf(u->why, sizeof(u->why), "image not newer than running version");
		return MGO_SKIP;
	}
	if (u->gate == MGO_GATE_PROBE) {
		u->probe = true;   /* the running version: read on for its build id, write nothing */
		return 0;
	}
	uint32_t resume = 0;
	int rc = u->be->begin(u->be->ctx, img_size, &resume);
	if (rc) {
		snprintf(u->why, sizeof(u->why), "the update engine refused the file (rc %d%s)", rc,
			 rc == MG_SMP_ENOMEM ? ": no memory for its buffers" : "");
		return rc;
	}
	u->begun = true;
	return 0;
}

static int h_payload(void *ctx, uint32_t off, const uint8_t *p, uint32_t n)
{
	mgo_update_t *u = ctx;
	if (u->probe) {
		return 0;
	}
	int rc = u->be->write(u->be->ctx, off, p, n);
	if (rc) {
		if (rc == MG_SMP_EINVAL && off < 4096) {
			snprintf(u->why, sizeof(u->why), "refused: the package isn't this gadget's (see the log)");
		} else {
			snprintf(u->why, sizeof(u->why), "the update engine refused the file at byte %u (rc %d)", (unsigned)off, rc);
		}
	}
	return rc;
}

void mgo_update_init(mgo_update_t *u, const mg_smp_backend_t *be, const mgo_version_t *running, uint32_t running_build,
		     bool force, uint64_t total)
{
	memset(u, 0, sizeof(*u));
	u->be = be;
	u->running = *running;
	u->running_build = running_build;
	u->force = force;
	mgo_env_ops_t ops = {u, h_header, h_payload, mg_smp_sha256_init, mg_smp_sha256_update, mg_smp_sha256_final};
	mgo_env_init(&u->env, &ops, total);
}

int mgo_update_feed(mgo_update_t *u, const uint8_t *p, size_t n)
{
	int rc = mgo_env_feed(&u->env, p, n);
	if (rc && !u->rc) {
		u->rc = rc;
		if (!u->why[0]) {
			snprintf(u->why, sizeof(u->why),
				 rc == MGO_EINVAL ? "not an update file (no MCUboot envelope, or sizes that don't add up)"
						  : "the update engine refused the file (rc %d)",
				 rc);
		}
	}
	return rc;
}

int mgo_update_stopped(const mgo_update_t *u, int feed_rc)
{
	if (feed_rc == MGO_SKIP) {
		return MGO_SKIPPED;
	}
	return u->begun && u->rc == MG_SMP_EINVAL && u->env.off <= (uint32_t)u->env.hdr_size + 4096u ? MGO_REFUSED : MGO_FAILED;
}

int mgo_update_end(mgo_update_t *u, mg_smp_image_id_t *id)
{
	int er = mgo_env_end(&u->env);
	if (er) {
		snprintf(u->why, sizeof(u->why),
			 er == MGO_ECORRUPT ? "the file's SHA-256 doesn't match its envelope" : "the file stopped short");
		return MGO_FAILED;
	}
	if (u->probe) {
		int gate = mgo_gate(&u->env.version, u->env.build_id, true, &u->running, u->running_build, u->force);
		if (gate == MGO_GATE_CLASH) {
			snprintf(u->why, sizeof(u->why), "refused: the running version with another build (%08x, running %08x)",
				 (unsigned)u->env.build_id, (unsigned)u->running_build);
			return MGO_REFUSED;
		}
		snprintf(u->why, sizeof(u->why), "image not newer than running version (the running image itself)");
		return MGO_SKIPPED;
	}
	memset(id, 0, sizeof(*id));
	id->version.major = u->env.version.major;
	id->version.minor = u->env.version.minor;
	id->version.revision = u->env.version.revision;
	id->version.build = u->env.version.build;
	id->build_id = u->env.build_id;
	return MGO_APPLY;
}
