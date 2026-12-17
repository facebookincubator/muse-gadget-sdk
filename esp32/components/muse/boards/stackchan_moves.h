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
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Muse's moves of Stack-Chan's head and the colour of its 12 LEDs, as plans the
 * motion task follows on its own clock (board_m5stack_stackchan.c, the only
 * writer of the servos and the LEDs). Plain C, no locks and no hardware: the
 * board holds its lock around every call, and the host tests run it as is.
 * Positions are raw servo steps (0.3125 degrees each), times microseconds.
 *
 * A head plan is a queue of moves. A look travels to a pose and holds it; a
 * gesture plays around the pose it starts from and ends there. A look's hold
 * lasts through the gestures queued after it; a look queued after it waits it
 * out. Once nothing runs and the hold is over, the head blends back to what
 * the motion task's own patterns ask for, and the plan lets go of it, its hold
 * with it.
 */

#define SC_STEPS_PER_5_DEG 16   /* 0.3125 degrees a step */
#define SC_MOVES_MAX 4          /* moves waiting behind the running one */
#define SC_BLEND_MS 600         /* from Muse's pose back to the motion task's own */

typedef enum { SC_MOVE_LOOK, SC_MOVE_NOD, SC_MOVE_SHAKE, SC_MOVE_LOOK_AROUND } sc_move_kind_t;

typedef struct {
    int min, center, max;
} sc_axis_t;

typedef struct {
    sc_axis_t yaw, pitch;
} sc_window_t;

typedef struct {
    sc_move_kind_t kind;
    int yaw, pitch;   /* a look's goal, clamped into the window when it's queued */
    int move_ms;      /* a look's travel */
    int hold_ms;      /* how long a look's pose stays after it arrives */
    int count;        /* a gesture's repeats */
} sc_move_t;

typedef struct {
    sc_window_t win;
    sc_move_t queue[SC_MOVES_MAX];
    int first, n;
    bool running;
    sc_move_t cur;
    int64_t cur_start_us;
    int from_yaw, from_pitch;   /* where the running move set out from */
    int base_yaw, base_pitch;   /* a gesture's centre, inside the window by its amplitude */
    bool owned;                 /* a move runs, a pose holds or the head blends back */
    int pose_yaw, pose_pitch;   /* the pose the last finished move left */
    int64_t hold_until_us;
    unsigned starts;            /* moves started, ever (for the board's log) */
    bool blending;
    int64_t blend_start_us;
    int out_yaw, out_pitch;     /* the pose the last step gave */
} sc_head_plan_t;

void sc_head_init(sc_head_plan_t *p, const sc_window_t *win);
/* Degrees from the centre to steps (to the nearest). */
int sc_deg_to_steps(int deg);
/* A move's own time: a look's travel, a gesture's repeats. */
int sc_move_duration_ms(const sc_move_t *m);
/* Queues m (a look's goal clamped into the window first). False when SC_MOVES_MAX wait already. *starts_in_ms:
 * when it starts, after the running move and the ones before it, a look after the hold of the look before it too
 * (an estimate). */
bool sc_head_push(sc_head_plan_t *p, sc_move_t m, int64_t now_us, int *starts_in_ms);

/* Room for another move. */
bool sc_head_has_room(const sc_head_plan_t *p);
/* A move waits and nothing of Muse's has the head: the next step needs where the head really is. */
bool sc_head_needs_pose(const sc_head_plan_t *p);
/* The pose for now. head_*: where the head is (only read when sc_head_needs_pose); auto_*: what the motion task's
 * own patterns ask for. True while the plan has the head, with the pose in *yaw, *pitch. */
bool sc_head_step(sc_head_plan_t *p, int64_t now_us, int head_yaw, int head_pitch, int auto_yaw, int auto_pitch,
                  int *yaw, int *pitch);
/* Drops every move and lets go of the head at once. */
void sc_head_cancel(sc_head_plan_t *p);
bool sc_head_busy(const sc_head_plan_t *p);

/* The LEDs' colour: one colour Muse set, for a while. */
typedef struct {
    bool on, shown, ended;
    uint8_t r, g, b;
    int64_t until_us;
} sc_light_t;

typedef enum {
    SC_LIGHT_NONE,   /* not Muse's: the motion task's own colours */
    SC_LIGHT_SHOW,   /* write this colour */
    SC_LIGHT_HOLD,   /* Muse's colour, already shown */
    SC_LIGHT_END,    /* Muse's colour just ended: the motion task's own colours again (black when it shows none) */
} sc_light_step_t;

/* hold_ms 0: Muse's colour ends now (if it was on). */
void sc_light_set(sc_light_t *l, uint8_t r, uint8_t g, uint8_t b, int hold_ms, int64_t now_us);
sc_light_step_t sc_light_step(sc_light_t *l, int64_t now_us, uint8_t rgb[3]);
/* As if it had run out: the next step reports the end once, if it was on. */
void sc_light_cancel(sc_light_t *l);
/* Something else wrote the LEDs: the next step shows Muse's colour again, if it's on. */
void sc_light_redraw(sc_light_t *l);

#ifdef __cplusplus
}
#endif
