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

#include <stdbool.h>
#include <stdint.h>

#include "../gadget.h"

GADGET_MANIFEST("{\"api\":\"1.3\",\"name\":\"capacitive-touch-test\","
                "\"title\":\"Capacitive Touch Test\",\"requires\":[\"capacitive_touch\"]}");

#define TRACK_WIDTH 216
#define ACCENT 0x64E5CD
#define MUTED 0x9DAFC0

static int32_t device, marker, status, pad_a, pad_b, last_event, previous_event;
static int32_t last_x;
static int last_percent = -2;
static const char *last_event_text;

static struct {
    const char *name;
    const char *text;
    int32_t id;
} events[] = {
    {"pad_a_press", "Pad A pressed", -1},
    {"pad_a_release", "Pad A released", -1},
    {"pad_b_press", "Pad B pressed", -1},
    {"pad_b_release", "Pad B released", -1},
    {"swipe_a_to_b", "Swipe A to B", -1},
    {"swipe_b_to_a", "Swipe B to A", -1},
};

static int32_t label(const char *text, int32_t font, int32_t color, int32_t x, int32_t y)
{
    int32_t obj = ui_create(W_LABEL, UI_ROOT);
    ui_set(obj, P_TEXT_FONT, font);
    ui_set(obj, P_TEXT_COLOR, color);
    ui_set_text(obj, P_TEXT, text);
    ui_align(obj, ALIGN_CENTER, x, y);
    return obj;
}

static int32_t pill(int32_t width, int32_t height, int32_t color, int32_t y)
{
    int32_t obj = ui_create(W_OBJ, UI_ROOT);
    ui_set(obj, P_WIDTH, width);
    ui_set(obj, P_HEIGHT, height);
    ui_set(obj, P_BG_COLOR, color);
    ui_set(obj, P_BG_OPA, OPA_COVER);
    ui_set(obj, P_BORDER_WIDTH, 0);
    ui_set(obj, P_RADIUS, RADIUS_CIRCLE);
    ui_set(obj, P_CLICKABLE, 0);
    ui_align(obj, ALIGN_CENTER, 0, y);
    return obj;
}

static void show_position(const gadget_reading_t *sample)
{
    if (sample->count < 2) return;
    if (sample->v[0] == 0) {
        if (last_percent != -1) {
            ui_set(marker, P_HIDDEN, 1);
            ui_set_text(status, P_TEXT, "No contact");
            last_percent = -1;
        }
        return;
    }

    float position = sample->v[1];
    if (position < 0) position = 0;
    if (position > 100) position = 100;
    int32_t x = (int32_t)(position * TRACK_WIDTH / 100.0f + 0.5f) - TRACK_WIDTH / 2;
    if (last_percent < 0) ui_set(marker, P_HIDDEN, 0);
    if (last_percent < 0 || x != last_x) {
        ui_align(marker, ALIGN_CENTER, x, -27);
        last_x = x;
    }

    int percent = (int)(position + 0.5f);
    if (percent == last_percent) return;
    last_percent = percent;
    char text[5];
    char *out = text;
    if (percent >= 100) *out++ = '1';
    if (percent >= 10) *out++ = (char)('0' + percent / 10 % 10);
    *out++ = (char)('0' + percent % 10);
    *out++ = '%';
    *out = '\0';
    ui_set_text(status, P_TEXT, text);
}

GADGET_EXPORT(on_start) void on_start(void)
{
    ui_set(UI_ROOT, P_BG_COLOR, 0x101A25);
    ui_set(UI_ROOT, P_BG_OPA, OPA_COVER);
    ui_set(UI_ROOT, P_SCROLLABLE, 0);
    label("CAPACITIVE TOUCH", FONT_20, 0xFFFFFF, 0, -103);
    status = label("Touch the slider", FONT_16, ACCENT, 0, -58);
    pill(TRACK_WIDTH, 8, 0x405061, -27);
    marker = pill(24, 24, ACCENT, -27);
    ui_set(marker, P_HIDDEN, 1);
    pad_a = label("Pad A", FONT_16, MUTED, -96, 5);
    pad_b = label("Pad B", FONT_16, MUTED, 96, 5);
    last_event = label("Tap, hold, or swipe", FONT_20, 0xFFFFFF, 0, 57);
    previous_event = label("", FONT_16, MUTED, 0, 88);

    device = dev_find("capacitive_touch");
    if (device <= 0 || dev_open(device, 30) < 0) {
        ui_set_text(status, P_TEXT, "Slider unavailable");
        sys_log("Capacitive touch unavailable");
        return;
    }
    for (unsigned i = 0; i < sizeof events / sizeof events[0]; i++) {
        events[i].id = dev_event(device, events[i].name);
        if (events[i].id < 0) {
            ui_set_text(last_event, P_TEXT, "Event unavailable");
            sys_log("Capacitive event unavailable");
            dev_close(device);
            return;
        }
    }
    sys_log("Capacitive touch opened");
}

GADGET_EXPORT(on_event) void on_event(int32_t type, int32_t a, int32_t b)
{
    if (a != device) return;
    if (type == EV_DEV_DATA) {
        static bool received_sample;
        gadget_reading_t readings[8];
        gadget_reading_t latest;
        int count = dev_take(device, readings, sizeof readings);
        if (count <= 0) return;
        do {
            latest = readings[count - 1];
            count = dev_take(device, readings, sizeof readings);
        } while (count > 0);
        if (!received_sample && latest.count >= 2) {
            sys_log("Slider position stream received");
            received_sample = true;
        }
        show_position(&latest);
    } else if (type == EV_DEV_EVENT) {
        for (unsigned i = 0; i < sizeof events / sizeof events[0]; i++) {
            if (b != events[i].id) continue;
            if (i < 4) {
                ui_set(i < 2 ? pad_a : pad_b, P_TEXT_COLOR, i % 2 ? MUTED : ACCENT);
            }
            if (last_event_text) {
                ui_set_text(previous_event, P_TEXT, last_event_text);
                ui_align(previous_event, ALIGN_CENTER, 0, 88);
            }
            last_event_text = events[i].text;
            ui_set_text(last_event, P_TEXT, last_event_text);
            ui_align(last_event, ALIGN_CENTER, 0, 57);
            sys_log(events[i].name);
            return;
        }
    }
}
