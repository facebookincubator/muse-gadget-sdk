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

/* display.*, voice.configure and device.discover for Muse (lc_cmds.h). */
#include <string.h>

#include "lc_cmds.h"
#include "lc_disc.h"

#define ROW_PARAM "\"row\":{\"type\":\"integer\",\"description\":\"Top row (default: centered).\"}"

const lc_cmd_desc_t lc_cmd_draw_url = {
	"display.draw_url",
	"Download an image to the toy's eyes (two round 160x160 screens; 1.5x as wide as tall spans both, 320x160): "
	"a JPEG (baseline or progressive), scaled to fit, or raw RGB565 (high byte first, 160x160 or 320-wide rows). "
	"Stays until display.show_animation.",
#if CONFIG_MG_AUTOMATION
	"{\"required\":{\"url\":{\"type\":\"string\",\"description\":\"http:// or https://.\"}},"
#else
	"{\"required\":{\"url\":{\"type\":\"string\",\"description\":\"https://.\"}},"
#endif
	"\"optional\":{" ROW_PARAM "}}",
	LC_DRAW_TIMEOUT_MS,
};

const lc_cmd_desc_t lc_cmd_draw_file = {
	"display.draw_file",
	"display.draw_url for a file on this VM: the toy reads it over its connection. Replies when shown.",
	"{\"required\":{\"path\":{\"type\":\"string\",\"description\":\"e.g. workspace/picture.jpg.\"}},"
	"\"optional\":{" ROW_PARAM "}}",
	LC_DRAW_TIMEOUT_MS,
};

const lc_cmd_desc_t lc_cmd_show_image = {
	"display.show_image",
	"Show a picture on the toy's eyes for duration_ms: how to show any picture here, one you make too (generate "
	"one if asked for a new or random picture). Save it on this VM as a JPEG, 160x160 (320x160 spans both eyes), "
	"baseline (it shows soonest), quality ~70, under 30 KB; pass its path. Keep the subject centered.",
	"{\"required\":{\"path\":{\"type\":\"string\",\"description\":\"e.g. workspace/picture.jpg.\"}},"
	"\"optional\":{\"duration_ms\":{\"type\":\"integer\",\"description\":\"1000-60000 (default 5000); 0 keeps it.\"}}}",
	LC_SHOW_TIMEOUT_MS,
};

const lc_cmd_desc_t lc_cmd_show_animation = {
	"display.show_animation",
	"Clear the picture and bring back the toy's own eyes.",
	NULL,
	0,
};

const lc_cmd_desc_t lc_cmd_voice = {
	"voice.configure",
	"Set the speaker volume. Without volume, reports the current one.",
	"{\"optional\":{\"volume\":{\"type\":\"integer\",\"description\":\"0 to 100; kept across restarts.\"}}}",
	0,
};

/* the ESP32 Home Link's description (esp32/main/noise_control.cpp), the same one Muse sees */
const lc_cmd_desc_t lc_cmd_discover = {
	"device.discover",
	"Scan local network for devices (ARP, mDNS, SSDP, WSD, SNMP, NetBIOS, vendor)",
	NULL,
	LC_DISC_TIMEOUT_MS,
};

bool lc_show_parse(const cJSON *params, char *path, size_t cap, int *duration_ms, const char **code, const char **message)
{
	const cJSON *p = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "path") : NULL;
	*code = "invalid_params";
	if (!cJSON_IsString(p) || !p->valuestring || !p->valuestring[0]) {
		*message = "path is required: the JPEG's path on this VM, e.g. workspace/picture.jpg";
		return false;
	}
	const char *s = p->valuestring;
	size_t n = strlen(s);
	if (n > LC_PATH_MAX || n + 1 > cap) {
		*message = "path is too long (at most 200 characters)";
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) {
			*message = "path has a control character";
			return false;
		}
	}
	if (!s[strspn(s, "/")]) {
		*message = "path names no file";
		return false;
	}
	int ms = LC_SHOW_DEFAULT_MS;
	const cJSON *d = cJSON_GetObjectItem(params, "duration_ms");
	if (d && !cJSON_IsNull(d)) {
		if (!cJSON_IsNumber(d)) {
			*message = "duration_ms must be a number of milliseconds";
			return false;
		}
		double v = d->valuedouble;
		if (v < 0) {
			*message = "duration_ms must be 0 (until dismissed) or 1000 to 60000";
			return false;
		}
		ms = v == 0 ? 0 : v < LC_SHOW_MIN_MS ? LC_SHOW_MIN_MS : v > LC_SHOW_MAX_MS ? LC_SHOW_MAX_MS : (int)v;
	}
	memcpy(path, s, n + 1);
	*duration_ms = ms;
	return true;
}

bool lc_draw_parse(const cJSON *params, bool file, char *target, size_t cap, int *row, const char **code,
		   const char **message)
{
	const cJSON *t = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, file ? "path" : "url") : NULL;
	const cJSON *r = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "row") : NULL;
	if (!cJSON_IsString(t) || !t->valuestring || !t->valuestring[0]) {
		*code = "missing_param";
		*message = file ? "path is required" : "url is required";
		return false;
	}
	if (strlen(t->valuestring) + 1 > cap) {
		*code = "invalid_params";
		*message = file ? "path is too long (at most 200 characters)" : "url is too long";
		return false;
	}
	strcpy(target, t->valuestring);
	*row = cJSON_IsNumber(r) ? r->valueint : -1;
	return true;
}

bool lc_voice_parse(const cJSON *params, int *volume, const char **message)
{
	const cJSON *v = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "volume") : NULL;
	*volume = -1;
	if (!v || cJSON_IsNull(v)) {
		return true;
	}
	if (!cJSON_IsNumber(v) || v->valueint < 0 || v->valueint > 100) {
		*message = "volume must be 0-100";
		return false;
	}
	*volume = v->valueint;
	return true;
}
