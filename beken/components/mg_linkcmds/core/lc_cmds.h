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
 * What Muse sees of display.*, voice.configure and device.discover (link.register), and their parameters' checks,
 * portable for the host tests.
 */
#ifndef LC_CMDS_H
#define LC_CMDS_H

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"
#include "lc_ble.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LC_SHOW_DEFAULT_MS 5000
#define LC_SHOW_MIN_MS 1000
#define LC_SHOW_MAX_MS 60000
#define LC_PATH_MAX 200
#define LC_SHOW_TIMEOUT_MS 90000   /* display.show_image's: the download over Bluetooth */
#define LC_DRAW_TIMEOUT_MS 60000
#define LC_DISC_TIMEOUT_MS 90000   /* device.discover's, the ESP32 Home Link's */

extern const lc_cmd_desc_t lc_cmd_draw_url, lc_cmd_draw_file, lc_cmd_show_image, lc_cmd_show_animation,
	lc_cmd_voice, lc_cmd_discover;

/* display.show_image's parameters (the ESP32 Home Link's simg_parse): path (required, at most 200, no control
 * characters, naming a file) and duration_ms (0 until dismissed, else clamped to 1000-60000; default 5000). */
bool lc_show_parse(const cJSON *params, char *path, size_t cap, int *duration_ms, const char **code, const char **message);
/* display.draw_url / draw_file: url or path (required), row (a number; absent: centered). */
bool lc_draw_parse(const cJSON *params, bool file, char *target, size_t cap, int *row, const char **code,
		   const char **message);
/* voice.configure: volume (absent: -1), or false with the ESP32 Home Link's message. */
bool lc_voice_parse(const cJSON *params, int *volume, const char **message);

#ifdef __cplusplus
}
#endif

#endif
