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
 * The eyes UI's model: what each panel shows at a given time. Plain C, no
 * SDK headers: the board's UI task and the host renderer drive the same code.
 *
 * Panel 0 is the left eye as a person facing the board sees it, panel 1 the
 * right eye. Times are milliseconds on any monotonic clock.
 */
#ifndef AIT_SCENE_H
#define AIT_SCENE_H

#include <stdbool.h>
#include <stdint.h>
#include "aitoy_ui.h"

#define AIT_PANELS 2
#define AIT_FRAME_MS 33         /* >= 30 fps while anything moves */
#define AIT_NEVER 0xFFFFFFFFu

void ait_scene_init(uint32_t now);

void ait_scene_set_state(aitoy_ui_state_t st, uint32_t now);
aitoy_ui_state_t ait_scene_state(void);
void ait_scene_set_level(int level, uint32_t now);
void ait_scene_set_mic(bool on, uint32_t now);
bool ait_scene_mic(void);
/* The camera indicator, shown exactly while the camera is powered: a camera on a green disc on the right
 * eye, mirroring the mic dot's place. */
void ait_scene_set_camera(bool on, uint32_t now);
bool ait_scene_camera(void);
void ait_scene_set_link(bool linked, bool set_up, uint32_t now);
void ait_scene_set_name(const char *name);
void ait_scene_set_battery(int percent, bool charger);
void ait_scene_set_volume(int volume);
void ait_scene_set_wifi(int wifi, int rssi);
void ait_scene_caption(const char *text, uint32_t ms, uint32_t now);
/* Whether a caption of text shows it whole: laid out without a cut (one no layout holds is drawn cut, with an
 * ellipsis). */
bool ait_scene_caption_fits(const char *text);
/* A warning that owns the screen (aitoy_ui_warning) for ms (0: the caption's 2.5 s), NULL clears it: on the right eye
 * over every face, the pairing prompt (not drawn while it's up) and the gesture's ring. */
void ait_scene_set_warning(const char *text, uint32_t ms, uint32_t now);
bool ait_scene_warning_up(void);
void ait_scene_bounce(uint32_t now);
/* The long gesture's ring; NONE (or total_ms 0) ends the gesture. A ring set while a prompt or a warning is up, or
 * covered by one later, is spent: it stays off until the gesture ends (ait_scene_hold_spent). */
void ait_scene_set_hold(aitoy_ui_hold_t kind, uint32_t held_ms, uint32_t total_ms, uint32_t now);
bool ait_scene_hold_spent(void);
/* The ring left the lit panels some other way (a dark screen, a failed frame): spent too. */
void ait_scene_spend_hold(void);
/* The key the pair prompt names ("S3"); empty or NULL: any key. */
void ait_scene_set_confirm_key(const char *key);
/* A pairing prompt is up: PAIR_CONFIRM's panels over every face (the state underneath keeps going; only a warning
 * covers it) until off; a ring it covers is spent. */
void ait_scene_set_prompt(bool on, uint32_t now);
bool ait_scene_prompt(void);
aitoy_ui_hold_t ait_scene_hold(void);
/* The eyes' offset toward the toy's tilt, px (+x right, +y down; aitoy_ui_set_gaze). */
void ait_scene_set_gaze(float x, float y, uint32_t now);
/* The screen came back on: an off face opens again. */
void ait_scene_wake(uint32_t now);
/* The panels lost their pictures: the next step redraws both. */
void ait_scene_invalidate(void);

/* Works out both panels at now. Returns a bit per panel whose picture differs
 * from the last one drawn (ait_scene_drawn), and in *next the earliest time
 * anything can change by itself (AIT_NEVER when only a setter can). */
int ait_scene_step(uint32_t now, uint32_t *next);
/* Draws panel p's picture from the last step into fb (AIT_W x AIT_H). */
void ait_scene_draw(int p, uint16_t *fb);
/* Panel p's picture from the last step is on the panel now. */
void ait_scene_drawn(int p);
/* Panel p's picture didn't reach it (a failed transfer): the next step draws it again. */
void ait_scene_lost(int p);
/* Panel p is drawn again at the next step though its picture is the same (an indicator's change, which only a frame
 * drawn after it acknowledges); what the panels show (ait_scene_shown_prompt, ait_scene_shown_hold) stays. */
void ait_scene_redraw(int p);
/* What the panels show now (the last pictures ait_scene_drawn marked): the pairing prompt on both, and the long
 * gesture's ring on the right eye. */
bool ait_scene_shown_prompt(void);
aitoy_ui_hold_t ait_scene_shown_hold(void);
/* The last step's picture of panel p carries the mic dot. */
bool ait_scene_has_dot(int p);
/* The last step's face rests: IDLE or CONNECTING (set up, with a phone linked or not), both eyes drawn plain (no
 * text, disc, bounce or dark). An outside picture may stand in for the eyes then (aitoy_ui_set_face_source). */
bool ait_scene_resting(void);
/* Draws panel p's status line, mic dot and camera indicator from the last step over the picture already in fb. */
void ait_scene_draw_over(int p, uint16_t *fb);
/* Draws only panel p's mic dot and camera indicator from the last step over the picture in fb. */
void ait_scene_draw_indicators(int p, uint16_t *fb);
/* The face finished closing (OFF) and neither the mic dot, the camera indicator, a pairing prompt nor a warning is
 * due: the screen may go dark. */
bool ait_scene_wants_dark(void);

const char *ait_state_name(aitoy_ui_state_t st);
int ait_state_from_name(const char *name);

/* Geometry the checks need. */
#define AIT_SAFE_INSET 10       /* text keeps this far from the glass */
#define AIT_DOT_PANEL 0
extern const float ait_dot_cx, ait_dot_cy, ait_dot_r;
#define AIT_DOT_COLOR 0xE1C7    /* #E53935 in RGB565 */
#define AIT_CAM_PANEL 1
#define AIT_CAM_COLOR 0x2E2B    /* #2FC55A: green, as phones show a camera in use */
/* The last step's picture of panel p carries the camera indicator. */
bool ait_scene_has_cam(int p);

#endif
