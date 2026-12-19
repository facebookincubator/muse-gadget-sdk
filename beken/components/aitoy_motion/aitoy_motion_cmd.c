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

/* sensors.read for the Muse (mg_cmd registry): the G-sensor's readings, {value, unit, age_s} each. */
#include <stdio.h>
#include <string.h>

#include "mg_bk_cmd.h"
#include "aitoy_motion.h"
#include "aitoy_motion_priv.h"

/* On the mg worker with its lock held (mg_bk_cmd.h: no waiting): the motion task reads the sensor and answers. */
static void sensors_read(uint32_t call, const cJSON *params, void *arg)
{
	(void)params;
	(void)arg;
	int r = aitoy_motion_read_later(call);
	if (r) {
		mg_bk_cmd_error(call, r == -1 ? "busy" : "no_readings");
	}
}

void aitoy_motion_read_answer(uint32_t call)
{
	char *buf = mg_bk_cmd_alloc(768);
	if (!buf) {
		mg_bk_cmd_error(call, "out of memory");
		return;
	}
	if (!aitoy_motion_sensors_json(buf, 768)) {
		mg_bk_cmd_free(buf);
		mg_bk_cmd_error(call, "no_readings");
		return;
	}
	mg_bk_cmd_ok(call, buf);
}

static const mg_bk_cmd_t SENSORS = {
	.name = "sensors.read",
	.description = "Read the toy's motion sensor: orientation (upright, face up, ...), tilt, acceleration in g, "
		       "moving or still, and its double-tap, shake and raise counts.",
	.params = NULL,
	.timeout_ms = 0,
	.fn = sensors_read,
};

void aitoy_motion_cmd_start(void)
{
	mg_bk_cmd_register(&SENSORS);
}
