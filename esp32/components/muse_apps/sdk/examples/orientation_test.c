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
#include <string.h>

#include "../gadget.h"

GADGET_MANIFEST("{\"api\":\"1.3\",\"name\":\"orientation-test\",\"title\":\"Orientation Test\","
                "\"requires\":[\"orientation\"],\"uses\":[\"accel\"]}");

#define RATE_TIMER 1
#define SAMPLE_HZ 100
#define ACCENT 0x65E6C4
#define MUTED 0xA8B9C8

static const char *const poses[] = {
    [DEV_ACCEL_FACE_UP] = "Face up",
    [DEV_ACCEL_FACE_DOWN] = "Face down",
    [DEV_ACCEL_TILT_LEFT] = "Tilt left",
    [DEV_ACCEL_TILT_RIGHT] = "Tilt right",
    [DEV_ACCEL_UPRIGHT] = "Upright",
    [DEV_ACCEL_UPSIDE_DOWN] = "Upside down",
};

static int32_t orientation, accel, roll, pitch, yaw, meter, rate, pose;
static uint32_t sample_count, window_start;
static bool logged_stream;
static gadget_reading_t batch[16];

static int32_t label(const char *text, int32_t font, int32_t color, int32_t y)
{
    int32_t obj = ui_create(W_LABEL, UI_ROOT);
    ui_set(obj, P_TEXT_FONT, font);
    ui_set(obj, P_TEXT_COLOR, color);
    ui_set_text(obj, P_TEXT, text);
    ui_align(obj, ALIGN_CENTER, 0, y);
    return obj;
}

/* Append a number in the sensor's range without importing stdio. */
static char *append_number(char *out, uint32_t n)
{
    if (n >= 100) *out++ = (char)('0' + n / 100);
    if (n >= 10) *out++ = (char)('0' + n / 10 % 10);
    *out++ = (char)('0' + n % 10);
    return out;
}

static void show_angle(int32_t obj, const char *name, int32_t degrees)
{
    char text[24];
    char *out = text;
    while (*name) *out++ = *name++;
    *out++ = ' ';
    *out++ = degrees < 0 ? '-' : '+';
    out = append_number(out, (uint32_t)(degrees < 0 ? -degrees : degrees));
    *out++ = '\xC2';
    *out++ = '\xB0';
    *out = '\0';
    ui_set_text(obj, P_TEXT, text);
}

GADGET_EXPORT(on_start) void on_start(void)
{
    ui_set(UI_ROOT, P_BG_COLOR, 0x101A25);
    ui_set(UI_ROOT, P_BG_OPA, OPA_COVER);
    ui_set(UI_ROOT, P_SCROLLABLE, 0);
    label("ORIENTATION", FONT_14, MUTED, -67);
    roll = label("Roll --", FONT_28, ACCENT, -38);

    meter = ui_create(W_BAR, UI_ROOT);
    ui_set(meter, P_WIDTH, 126);
    ui_set(meter, P_HEIGHT, 8);
    ui_set(meter, P_MIN_VALUE, -180);
    ui_set(meter, P_MAX_VALUE, 180);
    ui_set(meter, P_BAR_MODE, BAR_SYMMETRICAL);
    ui_style(meter, PART_MAIN, P_BG_COLOR, 0x405061);
    ui_style(meter, PART_INDICATOR, P_BG_COLOR, ACCENT);
    ui_align(meter, ALIGN_CENTER, 0, -15);

    pitch = label("Pitch --", FONT_16, 0xFFFFFF, 6);
    yaw = label("Yaw --", FONT_16, 0xFFFFFF, 28);
    pose = label("Pose --", FONT_14, MUTED, 50);
    rate = label("Waiting for IMU", FONT_14, MUTED, 69);

    orientation = dev_find(DEV_ORIENTATION);
    if (orientation <= 0 || dev_open(orientation, SAMPLE_HZ) < 0) {
        ui_set_text(rate, P_TEXT, "IMU open failed");
        sys_log("orientation stream could not be opened");
        return;
    }
    accel = dev_find(DEV_ACCEL);
    if (accel <= 0 || dev_open(accel, 0) < 0) {
        ui_set_text(pose, P_TEXT, "Pose unavailable");
    }
    window_start = (uint32_t)sys_millis();
    sys_timer(RATE_TIMER, 1000, 1);
}

GADGET_EXPORT(on_event) void on_event(int32_t type, int32_t a, int32_t b)
{
    if (type == EV_DEV_DATA && a == orientation) {
        gadget_reading_t latest;
        int32_t count = dev_take(orientation, batch, sizeof batch);
        if (count <= 0) return;
        do {
            sample_count += (uint32_t)count;
            latest = batch[count - 1];
            count = dev_take(orientation, batch, sizeof batch);
        } while (count > 0);
        if (latest.count <= DEV_ORIENTATION_YAW) return;

        int32_t angle = (int32_t)latest.v[DEV_ORIENTATION_ROLL];
        show_angle(roll, "Roll", angle);
        ui_set(meter, P_VALUE, -angle);
        show_angle(pitch, "Pitch", (int32_t)latest.v[DEV_ORIENTATION_PITCH]);
        show_angle(yaw, "Yaw", (int32_t)latest.v[DEV_ORIENTATION_YAW]);
    } else if (type == EV_DEV_EVENT && a == accel && b >= 0 &&
               (uint32_t)b < sizeof poses / sizeof poses[0] && poses[b]) {
        ui_set_text(pose, P_TEXT, poses[b]);
    } else if (type == EV_TIMER && a == RATE_TIMER) {
        uint32_t now = (uint32_t)sys_millis();
        uint32_t elapsed = now - window_start;
        uint32_t hz = elapsed ? (sample_count * 1000 + elapsed / 2) / elapsed : 0;
        window_start = now;
        sample_count = 0;
        if (!hz) {
            ui_set_text(rate, P_TEXT, "No IMU samples");
            return;
        }
        char text[24];
        char *out = append_number(text, hz > 999 ? 999 : hz);
        const char suffix[] = " Hz received";
        memcpy(out, suffix, sizeof suffix);
        ui_set_text(rate, P_TEXT, text);
        if (!logged_stream) {
            sys_log(text);
            logged_stream = true;
        }
    }
}
