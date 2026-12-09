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
 * Signals: LVGL's charts, grid layout, images and canvas drawing, written as
 * LVGL's docs write them. A grid holds a title (an image from pixels in the
 * app, a line under it), a line chart of two waves with a cursor, a gauge
 * drawn on a canvas with lv_draw_arc and lv_draw_label, and a bar chart. An
 * lv_timer moves everything along; a tap or the talk button pauses it.
 * Build from the SDK folder: python3 build.py examples/charts_lvgl.c
 */
#include "../gadget.h"
#include "lvgl.h"

GADGET_MANIFEST("{\"api\":\"1.3\",\"name\":\"signals\",\"title\":\"Signals\",\"icon\":\"chart\",\"color\":\"blue\"}");

#define POINTS 40
#define GAUGE 120
#define INK 0xD8D5CC
#define DIM 0x5B5A6E

static lv_obj_t *wave_chart, *bar_chart, *gauge;
static lv_chart_series_t *wave_a, *wave_b, *bars;
static lv_chart_cursor_t *cursor;
static lv_timer_t *ticker;
static uint32_t step;
static bool paused;

/* A 12x12 RGB565 icon: a green dot, made in the app and shown with lv_image_set_src. */
static uint16_t dot_pixels[12 * 12];
static lv_image_dsc_t dot = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = 12, .h = 12, .stride = 24},
    .data_size = sizeof(dot_pixels),
    .data = (const uint8_t *)dot_pixels,
};

static void make_dot(void)
{
    for (int y = 0; y < 12; y++) {
        for (int x = 0; x < 12; x++) {
            int dx = 2 * x - 11, dy = 2 * y - 11;
            dot_pixels[y * 12 + x] = dx * dx + dy * dy <= 121 ? 0x2E8B : 0x0000;   /* green on black */
        }
    }
}

/* The gauge: a background ring, a value arc and the value, drawn on the canvas. */
static void draw_gauge(int32_t value)
{
    lv_canvas_fill_bg(gauge, lv_color_hex(0x121214), LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(gauge, &layer);

    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.center.x = GAUGE / 2;
    arc.center.y = GAUGE / 2;
    arc.radius = GAUGE / 2 - 6;
    arc.width = 10;
    arc.rounded = 1;
    arc.start_angle = 135;
    arc.end_angle = 45;
    arc.color = lv_color_hex(0x23232B);
    lv_draw_arc(&layer, &arc);
    arc.end_angle = 135 + value * 270 / 100;
    arc.color = lv_color_hex(value > 80 ? 0xC7A252 : 0x5FA87D);
    lv_draw_arc(&layer, &arc);

    char text[8];
    lv_snprintf(text, sizeof(text), "%d", (int)value);
    lv_draw_label_dsc_t label;
    lv_draw_label_dsc_init(&label);
    label.text = text;
    label.font = &lv_font_montserrat_28;
    label.color = lv_color_hex(INK);
    label.align = LV_TEXT_ALIGN_CENTER;
    lv_area_t area = {0, GAUGE / 2 - 16, GAUGE - 1, GAUGE / 2 + 16};
    lv_draw_label(&layer, &label, &area);

    lv_canvas_finish_layer(gauge, &layer);
}

static void tick_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    step++;
    int32_t a = 50 + lv_trigo_sin((int16_t)(step * 9)) * 40 / LV_TRIGO_SIN_MAX;
    int32_t b = 50 + lv_trigo_sin((int16_t)(step * 4 + 90)) * 25 / LV_TRIGO_SIN_MAX;
    lv_chart_set_next_value(wave_chart, wave_a, a);
    lv_chart_set_next_value(wave_chart, wave_b, b);
    uint32_t latest = (lv_chart_get_x_start_point(wave_chart, wave_a) + POINTS - 1) % POINTS;
    lv_chart_set_cursor_point(wave_chart, cursor, wave_a, latest);
    if (step % 10 == 0) {
        int32_t values[5];
        for (int i = 0; i < 5; i++) {
            values[i] = 20 + (int32_t)((step / 10 * 37 + (uint32_t)i * 53) % 80);
        }
        lv_chart_set_series_values(bar_chart, bars, values, 5);
    }
    draw_gauge(a);
}

static void toggle(void)
{
    paused = !paused;
    if (paused) {
        lv_timer_pause(ticker);
    } else {
        lv_timer_resume(ticker);
    }
}

static void screen_clicked(lv_event_t *e)
{
    LV_UNUSED(e);
    toggle();
}

GADGET_EXPORT(on_event) void on_event(int32_t type, int32_t a, int32_t b)
{
    if (type == EV_BUTTON && a == BUTTON_PRIMARY && b == BTN_DOWN) {
        toggle();
    }
}

GADGET_EXPORT(on_start) void on_start(void)
{
    lv_obj_t *scr = lv_screen_active();
    int32_t side = LV_MIN(lv_display_get_horizontal_resolution(NULL), lv_display_get_vertical_resolution(NULL));
    int32_t inset = sys_info(INFO_SAFE_INSET);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x121214), 0);
    lv_obj_add_event_cb(scr, screen_clicked, LV_EVENT_CLICKED, NULL);

    /* A grid in the safe square: the title across, the waves across, then the gauge and the bars. */
    static const int32_t cols[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    static const int32_t rows[] = {LV_GRID_CONTENT, LV_GRID_FR(3), LV_GRID_FR(2), LV_GRID_TEMPLATE_LAST};
    lv_obj_t *panel = lv_obj_create(scr);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, side - 2 * inset, side - 2 * inset);
    lv_obj_center(panel);
    lv_obj_set_style_pad_row(panel, 8, 0);
    lv_obj_set_style_pad_column(panel, 8, 0);
    lv_obj_set_grid_dsc_array(panel, cols, rows);
    lv_obj_set_clickable(panel, false);

    /* The title: an image from the app's pixels, a label, and a line under them. */
    lv_obj_t *title = lv_obj_create(panel);
    lv_obj_remove_style_all(title);
    lv_obj_set_size(title, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(title, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(title, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(title, 8, 0);
    lv_obj_set_style_pad_bottom(title, 6, 0);
    lv_obj_set_grid_cell(title, LV_GRID_ALIGN_STRETCH, 0, 2, LV_GRID_ALIGN_START, 0, 1);
    make_dot();
    lv_obj_t *icon = lv_image_create(title);
    lv_image_set_src(icon, &dot);
    lv_obj_t *name = lv_label_create(title);
    lv_label_set_text(name, "SIGNALS");
    lv_obj_set_style_text_color(name, lv_color_hex(INK), 0);
    lv_obj_set_style_text_letter_space(name, 2, 0);
    static const lv_point_precise_t rule[] = {{0, 0}, {120, 0}};
    lv_obj_t *underline = lv_line_create(panel);
    lv_line_set_points(underline, rule, 2);
    lv_obj_set_style_line_color(underline, lv_color_hex(DIM), 0);
    lv_obj_set_style_line_width(underline, 2, 0);
    lv_obj_set_grid_cell(underline, LV_GRID_ALIGN_CENTER, 0, 2, LV_GRID_ALIGN_END, 0, 1);

    /* Two waves drawn like a scope's sweep, and a cursor on the newest point. */
    wave_chart = lv_chart_create(panel);
    lv_obj_set_grid_cell(wave_chart, LV_GRID_ALIGN_STRETCH, 0, 2, LV_GRID_ALIGN_STRETCH, 1, 1);
    lv_chart_set_type(wave_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(wave_chart, POINTS);
    lv_chart_set_update_mode(wave_chart, LV_CHART_UPDATE_MODE_CIRCULAR);
    lv_chart_set_axis_range(wave_chart, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
    lv_chart_set_div_line_count(wave_chart, 3, 0);
    lv_obj_set_style_bg_color(wave_chart, lv_color_hex(0x1B1B22), 0);
    lv_obj_set_style_border_width(wave_chart, 0, 0);
    lv_obj_set_style_line_color(wave_chart, lv_color_hex(0x2A2A33), 0);
    lv_obj_set_style_size(wave_chart, 0, 0, LV_PART_INDICATOR);   /* no point markers */
    wave_a = lv_chart_add_series(wave_chart, lv_color_hex(0x5E9FD6), LV_CHART_AXIS_PRIMARY_Y);
    wave_b = lv_chart_add_series(wave_chart, lv_color_hex(0xC77DBA), LV_CHART_AXIS_PRIMARY_Y);
    lv_chart_set_all_values(wave_chart, wave_a, 50);
    lv_chart_set_all_values(wave_chart, wave_b, 50);
    cursor = lv_chart_add_cursor(wave_chart, lv_color_hex(DIM), LV_DIR_BOTTOM);

    /* The gauge, drawn on a canvas (the gadget keeps the pixels: gauge_buf stays empty). */
    static uint8_t gauge_buf[LV_CANVAS_BUF_SIZE(GAUGE, GAUGE, 16, LV_DRAW_BUF_STRIDE_ALIGN)];
    gauge = lv_canvas_create(panel);
    lv_canvas_set_buffer(gauge, gauge_buf, GAUGE, GAUGE, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_grid_cell(gauge, LV_GRID_ALIGN_CENTER, 0, 1, LV_GRID_ALIGN_CENTER, 2, 1);
    draw_gauge(50);

    /* Five bars, set all at once. */
    bar_chart = lv_chart_create(panel);
    lv_obj_set_grid_cell(bar_chart, LV_GRID_ALIGN_STRETCH, 1, 1, LV_GRID_ALIGN_STRETCH, 2, 1);
    lv_chart_set_type(bar_chart, LV_CHART_TYPE_BAR);
    lv_chart_set_point_count(bar_chart, 5);
    lv_chart_set_div_line_count(bar_chart, 0, 0);
    lv_obj_set_style_bg_opa(bar_chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar_chart, 0, 0);
    bars = lv_chart_add_series(bar_chart, lv_color_hex(0x5FA87D), LV_CHART_AXIS_PRIMARY_Y);
    static const int32_t start[] = {30, 60, 45, 80, 55};
    lv_chart_set_series_values(bar_chart, bars, start, 5);

    ticker = lv_timer_create(tick_cb, 100, NULL);
    sys_keep_awake(1);
}
