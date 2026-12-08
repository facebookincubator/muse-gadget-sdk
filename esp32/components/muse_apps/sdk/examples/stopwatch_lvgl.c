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
 * The stopwatch example (stopwatch.c) written as LVGL's docs write code: an
 * arc, labels, shared styles, a flex column, event callbacks, an lv_timer for
 * the numbers, an lv_anim for the blink while paused, lv_label_set_text_fmt.
 * gadget.h gives it on_start and the gadget's buttons.
 *
 * A tap or the talk button starts and stops it; the second button (or the
 * button on screen) takes a lap while it runs and resets it while it's
 * stopped. Build from the SDK folder: python3 build.py examples/stopwatch_lvgl.c
 */
#include "../gadget.h"
#include "lvgl.h"

GADGET_MANIFEST("{\"api\":\"1.3\",\"name\":\"stopwatch-lvgl\",\"title\":\"Stopwatch\",\"icon\":\"timer\",\"color\":\"mint\"}");

#define MAX_LAPS 3

static lv_obj_t *ring, *time_label, *cents_label, *state_label, *lap_button, *lap_button_label;
static lv_obj_t *lap_labels[MAX_LAPS];
static lv_style_t style_text, style_button;
static lv_timer_t *ticker;
static bool running;
static uint32_t started_at, banked, last_lap_total, lap_count, laps[MAX_LAPS];

static uint32_t elapsed(void)
{
    return banked + (running ? lv_tick_elaps(started_at) : 0);
}

static void show_time(void)
{
    uint32_t e = elapsed();
    lv_label_set_text_fmt(time_label, "%02u:%02u", (unsigned)(e / 60000 % 100), (unsigned)(e / 1000 % 60));
    lv_label_set_text_fmt(cents_label, ".%02u", (unsigned)(e / 10 % 100));
    lv_arc_set_value(ring, (int32_t)(e % 60000 / 100));   /* tenths of a second into the minute */
}

static void tick_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    show_time();
}

static void show_laps(void)
{
    for (uint32_t i = 0; i < MAX_LAPS; i++) {
        if (i < lap_count) {
            lv_label_set_text_fmt(lap_labels[i], "LAP %u   %02u:%02u.%02u", (unsigned)(lap_count - i),
                                  (unsigned)(laps[i] / 60000 % 100), (unsigned)(laps[i] / 1000 % 60),
                                  (unsigned)(laps[i] / 10 % 100));
        } else {
            lv_label_set_text(lap_labels[i], "");
        }
    }
}

static void show_state(void)
{
    uint32_t e = elapsed();
    lv_color_t accent = lv_color_hex(running ? 0x5FA87D : e ? 0xC7A252 : 0x8E8CA8);
    lv_obj_set_style_arc_color(ring, accent, LV_PART_INDICATOR);
    lv_obj_set_style_text_color(cents_label, accent, 0);
    lv_obj_set_style_text_color(state_label, accent, 0);
    lv_label_set_text(state_label, running ? "RUNNING" : e ? "PAUSED" : "TAP TO START");
    lv_anim_delete(time_label, NULL);
    if (!running && e) {   /* paused: the time blinks */
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, time_label);
        lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_30);
        lv_anim_set_duration(&a, 700);
        lv_anim_set_reverse_duration(&a, 700);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
        lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_style_opa);
        lv_anim_start(&a);
    } else {
        lv_obj_set_style_opa(time_label, LV_OPA_COVER, 0);
    }
    lv_label_set_text(lap_button_label, running ? "LAP" : "RESET");
    lv_obj_set_state(lap_button, LV_STATE_DISABLED, !running && !e);
    if (running) {
        lv_timer_resume(ticker);
    } else {
        lv_timer_pause(ticker);
    }
    sys_keep_awake(running);
    show_time();
}

static void start_stop(void)
{
    if (running) {
        banked += lv_tick_elaps(started_at);
    } else {
        started_at = lv_tick_get();
    }
    running = !running;
    show_state();
}

static void lap_reset(void)
{
    if (running) {
        uint32_t total = elapsed();
        for (uint32_t i = MAX_LAPS - 1; i > 0; i--) laps[i] = laps[i - 1];
        laps[0] = total - last_lap_total;
        last_lap_total = total;
        lap_count++;
        show_laps();
        lv_obj_fade_in(lap_labels[0], 250, 0);
    } else {
        banked = last_lap_total = lap_count = 0;
        show_laps();
        show_state();
    }
}

static void screen_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    start_stop();
}

static void lap_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    lap_reset();
}

GADGET_EXPORT(on_start) void on_start(void)
{
    lv_obj_t *scr = lv_screen_active();
    int32_t side = LV_MIN(lv_display_get_horizontal_resolution(NULL), lv_display_get_vertical_resolution(NULL));
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x121214), 0);
    lv_obj_add_event_cb(scr, screen_clicked, LV_EVENT_CLICKED, NULL);

    lv_style_init(&style_text);
    lv_style_set_text_font(&style_text, &lv_font_montserrat_14);
    lv_style_set_text_color(&style_text, lv_color_hex(0x8E8CA8));
    lv_style_init(&style_button);
    lv_style_set_bg_color(&style_button, lv_color_hex(0x5E7FA6));
    lv_style_set_radius(&style_button, LV_RADIUS_CIRCLE);
    lv_style_set_pad_hor(&style_button, 18);

    /* A ring around the screen, filling clockwise from 12 o'clock once a minute. */
    ring = lv_arc_create(scr);
    lv_obj_set_size(ring, side - 16, side - 16);
    lv_obj_center(ring);
    lv_obj_set_clickable(ring, false);
    lv_arc_set_rotation(ring, 270);
    lv_arc_set_bg_angles(ring, 0, 360);
    lv_arc_set_range(ring, 0, 600);
    lv_obj_set_style_arc_color(ring, lv_color_hex(0x23232B), LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring, side / 30, LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring, side / 30, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, LV_PART_KNOB);

    time_label = lv_label_create(scr);
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xD8D5CC), 0);
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -side / 20);
    cents_label = lv_label_create(scr);
    lv_obj_add_style(cents_label, &style_text, 0);
    lv_obj_set_style_text_font(cents_label, &lv_font_montserrat_28, 0);
    lv_obj_align(cents_label, LV_ALIGN_CENTER, 0, -side / 20 + 44);
    state_label = lv_label_create(scr);
    lv_obj_add_style(state_label, &style_text, 0);
    lv_obj_align(state_label, LV_ALIGN_CENTER, 0, -side / 20 - 50);

    lap_button = lv_button_create(scr);
    lv_obj_add_style(lap_button, &style_button, 0);
    lv_obj_align(lap_button, LV_ALIGN_BOTTOM_MID, 0, -sys_info(INFO_SAFE_INSET) - 12);
    lv_obj_add_event_cb(lap_button, lap_clicked, LV_EVENT_CLICKED, NULL);
    lap_button_label = lv_label_create(lap_button);
    lv_obj_set_style_text_color(lap_button_label, lv_color_hex(0xD8D5CC), 0);

    /* The laps, in a column under the numbers. */
    lv_obj_t *col = lv_obj_create(scr);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, LV_PCT(80), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(col, LV_ALIGN_CENTER, 0, -side / 20 + 100);
    for (uint32_t i = 0; i < MAX_LAPS; i++) {
        lap_labels[i] = lv_label_create(col);
        lv_obj_add_style(lap_labels[i], &style_text, 0);
    }

    ticker = lv_timer_create(tick_cb, 33, NULL);
    show_laps();
    show_state();
}

/* The gadget's own buttons (gadget.h). */
GADGET_EXPORT(on_event) void on_event(int32_t type, int32_t a, int32_t b)
{
    if (type != EV_BUTTON || b != BTN_DOWN) {
        return;
    }
    if (a == BUTTON_PRIMARY || a == BUTTON_ENTER) {
        start_stop();
    } else if (a == BUTTON_SECONDARY || a == BUTTON_BACK || a == BUTTON_DOWN) {
        lap_reset();
    }
}
