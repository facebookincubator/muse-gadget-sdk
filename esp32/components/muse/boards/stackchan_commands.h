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

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Muse's stackchan.look, stackchan.gesture and stackchan.lights
 * (CONFIG_MUSE_STACKCHAN_COMMANDS, main/app.c): head moves and the LEDs'
 * colour, planned for the motion task (board_m5stack_stackchan.c), which
 * stays their only writer. Neither call blocks. They're called from one
 * task at a time (the Link command handler): the wake that ends the plans
 * from before a dark screen isn't made for two callers at once. A dark
 * screen wakes for them, as a person's touch would wake it.
 *
 * Degrees are from the head's resting pose: yaw negative to Stack-Chan's own
 * left, positive to its right; pitch positive up. A goal past the servos'
 * window is clamped to it.
 */

#define STACKCHAN_YAW_LIMIT_DEG   80    /* each way */
#define STACKCHAN_PITCH_DOWN_DEG  15
#define STACKCHAN_PITCH_UP_DEG    55

typedef enum { STACKCHAN_LOOK, STACKCHAN_NOD, STACKCHAN_SHAKE, STACKCHAN_LOOK_AROUND } stackchan_move_kind_t;

typedef struct {
    int yaw_deg, pitch_deg;   /* a look's goal as the window took it */
    bool clamped;             /* a look's goal was past the window */
    int starts_in_ms;         /* behind the moves queued before it */
    int duration_ms;          /* its travel, or the gesture's repeats */
} stackchan_move_result_t;

/* Queues a move: a look (yaw_deg, pitch_deg, move_ms, hold_ms) or a gesture (count). ESP_ERR_INVALID_STATE when
 * the head can't move now (no base, powering off, a low battery, listening), ESP_ERR_NO_MEM when four moves
 * already wait; *why says which. */
esp_err_t stackchan_move(stackchan_move_kind_t kind, int yaw_deg, int pitch_deg, int move_ms, int hold_ms, int count,
                         stackchan_move_result_t *out, const char **why);
/* The LEDs (two strips of 6 on the head) in one colour (0-255 each) for hold_ms, then its own colours again;
 * hold_ms 0 gives them back now. ESP_ERR_INVALID_STATE (no base, powering off, a low battery) with *why. */
esp_err_t stackchan_lights(int r, int g, int b, int hold_ms, const char **why);

#ifdef __cplusplus
}
#endif
