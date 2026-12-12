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

/* Host check for the eyes UI's outside-face hook (aitoy_ui_set_face_source): the face rests with a phone linked or
 * none (a Home Link picture or a card's face shows with the phone away), a hold ring and listening are the drawn eyes,
 * and the mic dot and the camera indicator still draw over a picture (ait_scene_draw_over, the call the UI makes for
 * a card's face). Built against components/aitoy_ui's own scene and drawing code (host/run.sh). */
#include <stdio.h>
#include <string.h>

#include "ait_gfx.h"
#include "ait_scene.h"

static int fails, checks;
#define CHECK(c, ...)                                               \
	do {                                                        \
		checks++;                                           \
		if (!(c)) {                                         \
			fails++;                                    \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
		}                                                   \
	} while (0)

static uint32_t t;

static void step(uint32_t ms)
{
	uint32_t next;
	for (uint32_t end = t + ms; t < end; t += 10) {
		ait_scene_step(t, &next);
		for (int p = 0; p < AIT_PANELS; p++) {
			ait_scene_drawn(p);
		}
	}
	ait_scene_step(t, &next);
}

int main(void)
{
	static uint16_t fb[AIT_W * AIT_H];
	t = 1000;
	ait_scene_init(t);
	ait_scene_set_link(true, true, t);
	ait_scene_set_battery(80, false);
	ait_scene_set_state(AITOY_UI_IDLE, t);
	step(1000);
	CHECK(ait_scene_resting(), "idle rests");

	ait_scene_set_hold(AITOY_UI_HOLD_RESET_PAIRING, 3000, 10000, t);
	step(50);
	CHECK(!ait_scene_resting(), "a hold ring");
	ait_scene_set_hold(AITOY_UI_HOLD_NONE, 0, 0, t);
	step(400);

	ait_scene_set_state(AITOY_UI_LISTENING, t);
	ait_scene_set_mic(true, t);
	step(400);
	CHECK(!ait_scene_resting(), "listening is the drawn eyes");
	/* the overlay still carries the dot on whatever picture is there */
	for (int i = 0; i < AIT_W * AIT_H; i++) {
		fb[i] = 0x1234;
	}
	ait_scene_draw_over(AIT_DOT_PANEL, fb);
	int x = (int)(ait_dot_cx + 0.5f), y = (int)(ait_dot_cy + 0.5f);
	uint16_t dot = fb[y * AIT_W + x];
#ifdef AIT_FB_SWAP
	dot = (uint16_t)(dot << 8 | dot >> 8);
#endif
	CHECK(dot == AIT_DOT_COLOR, "the dot over the picture (%04x)", dot);
	ait_scene_set_mic(false, t);
	ait_scene_set_state(AITOY_UI_IDLE, t);
	step(1500);

	/* the camera indicator still draws over an outside picture, and the face still rests */
	ait_scene_set_camera(true, t);
	step(100);
	CHECK(ait_scene_resting() && ait_scene_has_cam(AIT_CAM_PANEL), "camera live, face resting");
	for (int i = 0; i < AIT_W * AIT_H; i++) {
		fb[i] = 0x1234;
	}
	ait_scene_draw_over(AIT_CAM_PANEL, fb);
	int cam_px = 0;
	for (int i = (AIT_H / 2) * AIT_W; i < AIT_W * AIT_H; i++) {
		cam_px += fb[i] != 0x1234;
	}
	CHECK(cam_px > 200, "the camera indicator over the picture (%d px)", cam_px);
	ait_scene_set_camera(false, t);

	/* the phone goes (set up, no link): connecting, still resting; not set up never rests */
	ait_scene_set_link(false, true, t);
	step(1000);
	CHECK(ait_scene_state() == AITOY_UI_CONNECTING && ait_scene_resting(), "set up, no phone: the face rests");
	ait_scene_set_wifi(2, -50);
	step(100);
	CHECK(ait_scene_resting(), "the Wi-Fi session up, no phone: the face rests");
	ait_scene_set_state(AITOY_UI_LISTENING, t);
	step(400);
	CHECK(!ait_scene_resting(), "a turn over Wi-Fi is the drawn eyes");
	ait_scene_set_state(AITOY_UI_CONNECTING, t);
	step(1500);
	CHECK(ait_scene_resting(), "and the face rests again after it");
	ait_scene_set_link(false, false, t);
	step(1000);
	CHECK(ait_scene_state() == AITOY_UI_NOT_SET_UP && !ait_scene_resting(), "not set up: the drawn eyes");
	printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "ok", checks, fails);
	return fails ? 1 : 0;
}
