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

// led_status.h on e-paper boards: a still status screen (the agent's name,
// the character and a line of status text), redrawn only when the text
// changes. The panel driver is behind epd_panel.h; this file never touches
// a GPIO or sends a command.
//
// Everything is drawn into a PSRAM canvas (8-bit gray on mono panels,
// RGB565 on colour panels), then dithered to the panel's inks just before
// the refresh, so photos keep their tones and the inks themselves stay exact.

#include "led_status.h"
#include "daily_wake.h"
#include "link_pairing.h"
#include "muse_bootguard.h"
#include "epd_panel.h"
#include "sdkconfig.h"
#if CONFIG_HOMEHUB_DAILY_WAKE
#include "config_store.h"
#include "daily_wake_core.h"
#endif

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "happy_anim.h"
#include "pixel_font.h"
#include "stack_monitor.h"

static const char *TAG = "link.led";

// ---- Pixels (host-tested) ---------------------------------------------------

static inline uint16_t rgb565_from_be(const uint8_t *src) {
    return (uint16_t)((uint16_t)src[0] << 8 | src[1]);
}

// Gray level of a native RGB565 pixel, 0 (black) to 255 (white).
static inline uint8_t luma565(uint16_t px) {
    int r = (px >> 11) & 0x1F, g = (px >> 5) & 0x3F, b = px & 0x1F;
    r = r << 3 | r >> 2;
    g = g << 2 | g >> 4;
    b = b << 3 | b >> 2;
    return (uint8_t)((77 * r + 150 * g + 29 * b + 128) >> 8);
}

// Dither w x h gray pixels to 1 bit with Floyd-Steinberg, packed 8 to a byte,
// most significant bit leftmost, 1 for white (the controller's order). `w`
// is a multiple of 8. `err` holds 2 * (w + 2) values.
static inline void dither_frame(const uint8_t *gray, uint8_t *bits, int w, int h, int16_t *err) {
    int16_t *cur = err, *next = err + w + 2;
    memset(err, 0, 2 * (size_t)(w + 2) * sizeof(*err));
    for (int y = 0; y < h; y++) {
        const uint8_t *row = gray + (size_t)y * w;
        uint8_t *out = bits + (size_t)y * (w / 8);
        memset(next, 0, (size_t)(w + 2) * sizeof(*next));
        for (int x = 0; x < w; x += 8) {
            uint8_t byte = 0;
            for (int k = 0; k < 8; k++) {
                // cur and next are offset by one so that x - 1 stays in range.
                int i = x + k;
                int v = row[i] + cur[i + 1];
                bool white = v >= 128;
                int e = v - (white ? 255 : 0);
                cur[i + 2] += (int16_t)(e * 7 / 16);
                next[i] += (int16_t)(e * 3 / 16);
                next[i + 1] += (int16_t)(e * 5 / 16);
                next[i + 2] += (int16_t)(e / 16);
                byte = (uint8_t)(byte << 1 | white);
            }
            out[x / 8] = byte;
        }
        int16_t *t = cur;
        cur = next;
        next = t;
    }
}

static void dither_gray4(const uint8_t *gray, uint8_t *codes, int w, int h, int16_t *err) {
    int16_t *cur = err, *next = err + w + 2;
    memset(err, 0, 2 * (size_t)(w + 2) * sizeof(*err));
    for (int y = 0; y < h; y++) {
        memset(next, 0, (size_t)(w + 2) * sizeof(*next));
        for (int x = 0; x < w; x += 4) {
            uint8_t byte = 0;
            for (int k = 0; k < 4; k++) {
                int i = x + k;
                int v = gray[(size_t)y * w + i] + cur[i + 1];
                int level = (v + 42) / 85;
                if (level < 0) level = 0;
                if (level > 3) level = 3;
                int e = v - level * 85;
                cur[i + 2] += (int16_t)(e * 7 / 16);
                next[i] += (int16_t)(e * 3 / 16);
                next[i + 1] += (int16_t)(e * 5 / 16);
                next[i + 2] += (int16_t)(e / 16);
                byte = (uint8_t)(byte << 2 | level);
            }
            codes[(size_t)y * (w / 4) + x / 4] = byte;
        }
        int16_t *t = cur;
        cur = next;
        next = t;
    }
}

// The Spectra 6 inks: the controller's 4-bit code and exact RGB primaries.
// Black and white come first and win ties; 2-bit panels use the first four.
static const struct {
    uint8_t code, r, g, b;
} s_inks[] = {
    {0, 0, 0, 0},        // black
    {1, 255, 255, 255},  // white
    {2, 255, 255, 0},    // yellow
    {3, 255, 0, 0},      // red
    {5, 0, 0, 255},      // blue
    {6, 0, 255, 0},      // green
};

static const uint8_t s_ink_targets[][3] = {
    {17, 16, 14}, {250, 250, 250}, {245, 225, 35},
    {225, 55, 70}, {0, 138, 225}, {45, 160, 60},
};

// The ink nearest an RGB colour, using the Spectra 6 pigment references.
// Black and white come first and win ties; gray input is limited to them.
// A direct RGB distance over all six inks would turn mid grays green,
// so color dithering handles neutral pixels separately.
static int nearest_ink(int r, int g, int b, int ink_count) {
    int best = 0, best_d = 0;
    for (int i = 0; i < ink_count; i++) {
        int dr = r - s_ink_targets[i][0];
        int dg = g - s_ink_targets[i][1];
        int db = b - s_ink_targets[i][2];
        int d = dr * dr + dg * dg + db * db;
        if (i == 0 || d < best_d) {
            best = i;
            best_d = d;
        }
    }
    return best;
}

static int exact_ink(uint16_t px) {
    switch (px) {
        case 0x0000: return 0;
        case 0xFFFF: return 1;
        case 0xFFE0: return 2;
        case 0xF800: return 3;
        case 0x001F: return 4;
        case 0x07E0: return 5;
        default: return -1;
    }
}

// Dither w x h native RGB565 pixels to the inks with Floyd-Steinberg, packed
// 2 or 4 to a byte, leftmost pixel in the top bits (the controller's order).
// `w` is a multiple of pixels per byte. `err` holds 6 * (w + 2) values.
static void dither_color(const uint16_t *rgb, uint8_t *codes, int w, int h, int16_t *err, int bits_per_pixel) {
    int pixels_per_byte = 8 / bits_per_pixel;
    int ink_count = bits_per_pixel == 2 ? 4 : (int)(sizeof(s_inks) / sizeof(s_inks[0]));
    int16_t *cur = err, *next = err + 3 * (w + 2);
    memset(err, 0, 6 * (size_t)(w + 2) * sizeof(*err));
    for (int y = 0; y < h; y++) {
        const uint16_t *row = rgb + (size_t)y * w;
        uint8_t *out = codes + (size_t)y * (w / pixels_per_byte);
        bool rtl = y & 1;
        int forward = rtl ? -1 : 1;
        memset(next, 0, 3 * (size_t)(w + 2) * sizeof(*next));
        memset(out, 0, (size_t)w / pixels_per_byte);
        for (int xi = 0; xi < w; xi++) {
            int x = rtl ? w - 1 - xi : xi;
            int ink = exact_ink(row[x]);
            if (ink < 0 || ink >= ink_count) {
                int r = (row[x] >> 11) & 0x1F, g = (row[x] >> 5) & 0x3F, b = row[x] & 0x1F;
                // cur and next are offset by one pixel so that x - 1 stays in range.
                int c[3] = {r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2};
                int lo = c[0], hi = c[0];
                for (int k = 1; k < 3; k++) {
                    if (c[k] < lo) lo = c[k];
                    if (c[k] > hi) hi = c[k];
                }
                bool neutral = hi - lo <= 12;
                for (int k = 0; k < 3; k++) {
                    c[k] += cur[3 * (x + 1) + k];
                    // Bright or dark runs would otherwise pile up error that
                    // bleeds far into the next area.
                    if (c[k] < -255) c[k] = -255;
                    if (c[k] > 510) c[k] = 510;
                }
                ink = neutral ? ((77 * c[0] + 150 * c[1] + 29 * c[2]) >> 8) >= 128
                              : nearest_ink(c[0], c[1], c[2], ink_count);
                for (int k = 0; k < 3; k++) {
                    int target = neutral ? (ink ? 255 : 0) : s_ink_targets[ink][k];
                    int e = c[k] - target;
                    cur[3 * (x + 1 + forward) + k] += (int16_t)(e * 7 / 16);
                    next[3 * (x + 1 - forward) + k] += (int16_t)(e * 3 / 16);
                    next[3 * (x + 1) + k] += (int16_t)(e * 5 / 16);
                    next[3 * (x + 1 + forward) + k] += (int16_t)(e / 16);
                }
            }
            int shift = 8 - bits_per_pixel * (x % pixels_per_byte + 1);
            out[x / pixels_per_byte] |= (uint8_t)(s_inks[ink].code << shift);
        }
        int16_t *t = cur;
        cur = next;
        next = t;
    }
}

// Seeed_GFX2 UC8179 gray mode uses two 1-bit data planes. Dither the
// 8-bit canvas to four levels, then pack each plane MSB-first.
static void dither_gray4_planes(const uint8_t *gray, uint8_t *old_plane, uint8_t *new_plane,
                                int w, int h, int16_t *err) {
    int16_t *cur = err, *next = err + w + 2;
    memset(err, 0, 2 * (size_t)(w + 2) * sizeof(*err));
    for (int y = 0; y < h; y++) {
        const uint8_t *row = gray + (size_t)y * w;
        uint8_t *old_row = old_plane + (size_t)y * (w / 8);
        uint8_t *new_row = new_plane + (size_t)y * (w / 8);
        memset(next, 0, (size_t)(w + 2) * sizeof(*next));
        for (int x = 0; x < w; x += 8) {
            uint8_t old_byte = 0, new_byte = 0;
            for (int k = 0; k < 8; k++) {
                int i = x + k;
                int v = row[i] + cur[i + 1];
                int level = (v + 42) / 85;
                if (level < 0) level = 0;
                if (level > 3) level = 3;
                int e = v - level * 85;
                cur[i + 2] += (int16_t)(e * 7 / 16);
                next[i] += (int16_t)(e * 3 / 16);
                next[i + 1] += (int16_t)(e * 5 / 16);
                next[i + 2] += (int16_t)(e / 16);
                // E1001 hardware test: plane code 00 shows white and 11
                // shows black. Invert the nominal 0=black..3=white level.
                int panel_level = 3 - level;
                old_byte = (uint8_t)(old_byte << 1 | (panel_level & 1));
                new_byte = (uint8_t)(new_byte << 1 | (panel_level >> 1));
            }
            old_row[x / 8] = old_byte;
            new_row[x / 8] = new_byte;
        }
        int16_t *tmp = cur;
        cur = next;
        next = tmp;
    }
}


// ---- Panel state ------------------------------------------------------------

static const epd_panel_t *s_panel;

#define EPD_W       (s_panel->width)
#define EPD_H       (s_panel->height)
#define EPD_COLOR   (s_panel->bits_per_pixel > 1)
#define EPD_ROW_BYTES (EPD_W * s_panel->bits_per_pixel / 8)
#define EPD_FRAME_BYTES (EPD_ROW_BYTES * EPD_H)

// A status change waits this long for the next, so that the burst while
// connecting costs one refresh.
#define STATUS_SETTLE_MS 1500
#define FULL_REFRESH_EVERY 10

static uint8_t *s_canvas;   // what is being drawn (gray or RGB565)
static size_t s_canvas_bytes;
static uint8_t *s_frame;    // s_canvas dithered, about to be shown
static uint8_t *s_gray4_frame;
static uint8_t *s_gray4_old;
static uint8_t *s_shown;    // what the panel shows (mono panels only)
static int16_t *s_err;      // dithering error rows
static bool s_ready;

static SemaphoreHandle_t s_panel_lock;
static int s_fast_refreshes = FULL_REFRESH_EVERY;

static SemaphoreHandle_t s_lock;
static bool s_image_mode;
// The picture kept from before a daily-wake sleep or restart, until an image
// is drawn: it gives way to the setup screen if the boot ends up unpaired.
#if CONFIG_HOMEHUB_DAILY_WAKE
static bool s_kept_panel;
// What the last image refresh did, for led_status_take_shown(): 1 showed it,
// -1 failed, 0 none since it last looked.
static int s_shown_for_wake;
// Whether the status screen interrupted the image under way (dw_draw_t).
static dw_draw_t s_draw;
#endif
static bool s_image_dirty;
static bool s_status_drawn;
static bool s_refreshing;   // the status drawn is going to the panel now
static const char *s_drawn_label;
static char s_drawn_title[48];

static SemaphoreHandle_t s_mutex;
static led_state_t s_state = LED_STATE_BOOT;
static bool s_bench;          // the bench switch on for the central: "Bench" before the status
static bool s_drawn_bench;
static char s_title[48];
static TaskHandle_t s_task;

static void epd_dither(void) {
    if (EPD_COLOR) {
        dither_color((const uint16_t *)s_canvas, s_frame, EPD_W, EPD_H, s_err, s_panel->bits_per_pixel);
    } else {
        dither_frame(s_canvas, s_frame, EPD_W, EPD_H, s_err);
    }
}

// ---- Status screen ----------------------------------------------------------

static const char *status_label(led_state_t state) {
    switch (state) {
        case LED_STATE_BOOT:                     return "Starting";
        case LED_STATE_SETUP_IDLE:
            return "Press " CONFIG_HOMEHUB_BUTTON_LABEL " to set up";
        case LED_STATE_BLE_ADVERTISING:          return "Ready to pair over Bluetooth";
        case LED_STATE_BLE_CONNECTED:            return "Pairing";
        case LED_STATE_PAIRING_CONFIRM_REQUIRED:
            return "Press " CONFIG_HOMEHUB_BUTTON_LABEL " to confirm";
        case LED_STATE_WIFI_CONNECTING:
        case LED_STATE_WIFI_CONNECTED:
        case LED_STATE_AUTH_OK:
        case LED_STATE_VM_SWITCHING:
        case LED_STATE_VM_OK:                    return "Connecting";
        case LED_STATE_WS_CONNECTED:             return "Connected";
        case LED_STATE_WS_DISCONNECTED:          return "Reconnecting";
        case LED_STATE_UNPAIRED:                 return "Not paired";
        case LED_STATE_ERROR:                    return "Error";
        case LED_STATE_DEVICE_RELINK_NEEDED:     return "Pair again";
        case LED_STATE_DEVICE_WAITING_UNLOCK:    return "Unlock your VM in the app";
        case LED_STATE_DEVICE_REJECTED:          return "VM refused this device";
        case LED_STATE_DEVICE_AUTH_UNAVAILABLE:  return "Reconnecting";
        case LED_STATE_VM_PROOF_MISMATCH:
        case LED_STATE_ATTESTATION_FAILED:       return "VM failed its security check";
    }
    return "";
}

static void draw_text(const char *text, int y, int max_scale) {
    const int adv = PIXEL_FONT_WIDTH + 1;
    const int min_scale = EPD_W >= 400 ? 2 : 1;
    int n = (int)strlen(text);
    int scale = max_scale;
    while (scale > min_scale && n * adv * scale - scale > EPD_W) scale--;
    if (n > (EPD_W + scale) / (adv * scale)) n = (EPD_W + scale) / (adv * scale);
    int x0 = (EPD_W - (n * adv * scale - scale)) / 2;
    y += (max_scale - scale) * PIXEL_FONT_HEIGHT / 2;
    int pixel_bytes = EPD_COLOR ? 2 : 1;
    for (int i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < PIXEL_FONT_FIRST || ch > PIXEL_FONT_LAST) ch = '?';
        const uint8_t *glyph = pixel_font[ch - PIXEL_FONT_FIRST];
        for (int gx = 0; gx < PIXEL_FONT_WIDTH; gx++) {
            for (int gy = 0; gy < PIXEL_FONT_HEIGHT; gy++) {
                if (!(glyph[gx] >> gy & 1)) continue;
                int px = x0 + (i * adv + gx) * scale, py = y + gy * scale;
                for (int r = 0; r < scale; r++) {
                    memset(s_canvas + ((size_t)(py + r) * EPD_W + px) * pixel_bytes,
                           0, scale * pixel_bytes);
                }
            }
        }
    }
}

static void draw_character(void) {
    int anim_scale = s_panel->anim_scale;
    int anim_w = HAPPY_ANIM_WIDTH * anim_scale;
    int anim_x = (EPD_W - anim_w) / 2;
    int anim_y = s_panel->anim_y;
    int pixel_bytes = EPD_COLOR ? 2 : 1;
    const uint8_t *cells = happy_anim_frames[0];
    for (int cy = 0; cy < HAPPY_ANIM_HEIGHT; cy++) {
        uint8_t *line = s_canvas + (size_t)(anim_y + cy * anim_scale) * EPD_W * pixel_bytes
                        + anim_x * pixel_bytes;
        for (int cx = 0; cx < HAPPY_ANIM_WIDTH; cx++) {
            uint8_t c = cells[cy * HAPPY_ANIM_WIDTH + cx];
            uint16_t be = happy_anim_palette[c];
            uint16_t px = (uint16_t)(be >> 8 | be << 8);
            if (EPD_COLOR) {
                uint16_t v = c == 0 ? 0xFFFF : px;
                for (int k = 0; k < anim_scale; k++) {
                    uint16_t *p = (uint16_t *)line + cx * anim_scale + k;
                    *p = v;
                }
            } else {
                uint8_t v = c == 0 ? 255 : luma565(px);
                memset(line + cx * anim_scale, v, anim_scale);
            }
        }
        for (int k = 1; k < anim_scale; k++) {
            memcpy(line + k * EPD_W * pixel_bytes, line, anim_w * pixel_bytes);
        }
    }
}

// The pairing prompt is on the panel: its words drawn and refreshed, an image only staged over them included (its
// refresh hasn't started: image_over_prompt). *epoch: Link's hidings counted in the same step, under s_lock, which an
// image takes to hide the prompt, so a report made after an image hid it is stale (link_pairing_prompt_presented_at).
static bool prompt_on_show(uint32_t *epoch) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const char *confirm = status_label(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    bool on = s_status_drawn && !s_refreshing && s_drawn_label == confirm;
    *epoch = link_pairing_prompt_epoch();
    xSemaphoreGive(s_lock);
    return on;
}

// Link's setup prompt waits for its press: it has the panel, over an image or a status that came in meanwhile, so
// it's never left waiting for words that aren't there.
static bool prompt_waiting(led_state_t state) {
    return state == LED_STATE_PAIRING_CONFIRM_REQUIRED || link_pairing_confirmation_armed();
}

// While the prompt waits but isn't on the panel (a refresh that failed, or one still to come): look again this
// often, doubling to the most.
#define PROMPT_RETRY_MS 1000
#define PROMPT_RETRY_MAX_MS 8000

static void epd_task(void *arg) {
    (void)arg;
    stack_monitor_t stack = STACK_MONITOR_INIT;
    int retry_ms = 0;
    for (;;) {
        if (!ulTaskNotifyTake(pdTRUE, retry_ms ? pdMS_TO_TICKS(retry_ms) : portMAX_DELAY)) {
            retry_ms = retry_ms * 2 > PROMPT_RETRY_MAX_MS ? PROMPT_RETRY_MAX_MS : retry_ms * 2;
        }
        while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(STATUS_SETTLE_MS))) {
        }
        xSemaphoreTake(s_panel_lock, portMAX_DELAY);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        // The state is read in the same s_lock step that marks the refresh under way, so a prompt asked for after
        // this read finds s_refreshing set and is never reported on show over the card this one replaces.
        char title[sizeof(s_title)];
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        led_state_t state = s_state;
        bool bench = s_bench;
        memcpy(title, s_title, sizeof(title));
        xSemaphoreGive(s_mutex);
        // A slow panel shows a setup connection as it shows advertising: a refresh for it would still be running when
        // the prompt came, and the prompt's own would have to wait for it.
        if (s_panel->slow && state == LED_STATE_BLE_CONNECTED) state = LED_STATE_BLE_ADVERTISING;
        bool prompt = prompt_waiting(state);
        const char *confirm = status_label(LED_STATE_PAIRING_CONFIRM_REQUIRED);
        const char *label = prompt ? confirm : status_label(state);
        if (prompt && s_image_mode) {
            s_image_mode = false;   // the setup prompt takes the panel from the image (its card still there if the
            s_image_dirty = false;  // image never refreshed: draw_done)
        }
        bool redraw = !s_image_mode && (!s_status_drawn || label != s_drawn_label
                                        || bench != s_drawn_bench || strcmp(title, s_drawn_title) != 0);
        bool full = !s_status_drawn || s_fast_refreshes >= FULL_REFRESH_EVERY;
        // Any refresh over the prompt's card takes it off the panel as it starts (below), the prompt's card redrawn
        // with a new title or mark too: the prompt takes a press again only once a refresh of its card is done.
        bool over_prompt = redraw && s_drawn_label == confirm;
        if (redraw) {
            memset(s_canvas, 255, s_canvas_bytes);
            // The title may sit in the character's blank top rows.
            draw_character();
            draw_text(title, s_panel->title_y, s_panel->title_max_scale);
            char line[64];
            snprintf(line, sizeof(line), "%s%s", bench ? "Bench - " : "", label);   // the "Bench" mark
            draw_text(line, s_panel->status_y, s_panel->status_scale);
            epd_dither();
            s_status_drawn = true;
            s_drawn_label = label;
            s_drawn_bench = bench;
            memcpy(s_drawn_title, title, sizeof(s_drawn_title));
            s_refreshing = true;
        }
        xSemaphoreGive(s_lock);
        if (redraw) {
            if (over_prompt) link_pairing_prompt_hidden();   // the refresh starts: the card on the panel until now
            esp_err_t err = s_panel->update(s_frame, s_shown, full);
            if (err == ESP_OK) {
                if (s_shown) memcpy(s_shown, s_frame, EPD_FRAME_BYTES);
                s_fast_refreshes = full ? 0 : s_fast_refreshes + 1;
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (err != ESP_OK) s_status_drawn = false;
            s_refreshing = false;
            xSemaphoreGive(s_lock);
        }
        xSemaphoreGive(s_panel_lock);
        uint32_t epoch;
        if (!prompt) {
            retry_ms = 0;
        } else if (prompt_on_show(&epoch)) {
            link_pairing_prompt_presented_at(epoch);   // its refresh is done: the prompt takes a press
            retry_ms = state == LED_STATE_PAIRING_CONFIRM_REQUIRED ? 0 : PROMPT_RETRY_MAX_MS;   // held: till it ends
        } else if (!retry_ms) {
            retry_ms = PROMPT_RETRY_MS;   // not on the panel: drawn again until it is
        }
        stack_monitor_poll(&stack);
    }
}

// ---- led_status.h -----------------------------------------------------------

bool led_status_init(void) {
    // A press counts once the prompt's refresh is done. Set first: a panel that fails to start never shows the
    // prompt, so no press confirms.
    link_pairing_set_late_prompt();
    s_panel = epd_panel_get();
    int pixel_bytes = EPD_COLOR ? 2 : 1;
    s_canvas_bytes = (size_t)EPD_W * EPD_H * pixel_bytes;
    s_canvas = heap_caps_malloc(s_canvas_bytes, MALLOC_CAP_SPIRAM);
    s_frame = heap_caps_malloc(EPD_FRAME_BYTES, MALLOC_CAP_SPIRAM);
    if (s_panel->update_gray4) {
        s_gray4_frame = heap_caps_malloc((size_t)EPD_W * EPD_H / 4, MALLOC_CAP_SPIRAM);
    }
    if (s_panel->update_gray4_planes) {
        s_gray4_old = heap_caps_malloc(EPD_FRAME_BYTES, MALLOC_CAP_SPIRAM);
    }
    size_t err_values;
    if (EPD_COLOR) {
        s_shown = NULL;
        err_values = 6 * (EPD_W + 2);
    } else {
        s_shown = heap_caps_calloc(1, EPD_FRAME_BYTES, MALLOC_CAP_SPIRAM);
        err_values = 2 * (EPD_W + 2);
    }
    s_err = heap_caps_malloc(err_values * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    s_panel_lock = xSemaphoreCreateMutex();
    s_lock = xSemaphoreCreateMutex();
    s_mutex = xSemaphoreCreateMutex();
    bool ok = s_canvas && s_frame && s_err && s_panel_lock && s_lock && s_mutex;
    if (!EPD_COLOR) ok = ok && s_shown;
    if (s_panel->update_gray4) ok = ok && s_gray4_frame;
    if (s_panel->update_gray4_planes) ok = ok && s_gray4_old;
    if (!ok) {
        ESP_LOGE(TAG, "e-paper buffer alloc failed");
        return false;
    }
    esp_err_t err = s_panel->init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s init failed: %s", s_panel->name, esp_err_to_name(err));
        return false;
    }
    if (xTaskCreate(epd_task, "epd", 3072, NULL, 2, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the e-paper task");
        return false;
    }
    s_ready = true;
#if CONFIG_HOMEHUB_DAILY_WAKE
    if (daily_wake_keep_panel()) {
        // Back from the daily sleep: the panel still shows the last image (or
        // status), and redrawing it would cost a 30 s refresh and the picture.
        // A command's image or display.show_animation takes over as usual.
        // The RAM canvas starts white, as a first image's would: a partial
        // first draw leaves white around it, never uninitialized memory.
        s_image_mode = true;
        s_kept_panel = true;
        memset(s_canvas, 255, s_canvas_bytes);
        ESP_LOGI(TAG, "keeping the panel's picture from before the sleep");
    } else {
        xTaskNotifyGive(s_task);
    }
#else
    xTaskNotifyGive(s_task);
#endif
    ESP_LOGI(TAG, "LED status ready: %s %dx%d e-paper, %s",
             s_panel->name, EPD_W, EPD_H, s_panel->depth);
    return true;
}

void led_status_set_state(led_state_t state) {
    if (!s_ready) return;
#if CONFIG_MUSE_BOOTGUARD_SAFE_LINK_QUIET
    if (muse_bootguard_mode() == MUSE_BOOT_SAFE) state = LED_STATE_ERROR;   // SAFE shows the error state throughout
#endif
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool changed = s_state != state;
    s_state = state;
    xSemaphoreGive(s_mutex);
#if CONFIG_HOMEHUB_DAILY_WAKE
    // The boot's checks cleared setup after the panel was kept (a revoked or
    // unreadable pairing): the setup screen replaces the old picture.
    // A companion's BLE connection to a board that is still set up isn't
    // setup; a pairing confirmation always is (a re-setup asks it of a board
    // still set up, and the prompt has to show).
    bool setup = state == LED_STATE_SETUP_IDLE || state == LED_STATE_BLE_ADVERTISING
                 || (state == LED_STATE_BLE_CONNECTED && !config_setup_complete())
                 || state == LED_STATE_PAIRING_CONFIRM_REQUIRED || state == LED_STATE_UNPAIRED;
    if (setup) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_kept_panel) {
            s_kept_panel = false;
            s_image_mode = false;
            changed = true;
        }
        xSemaphoreGive(s_lock);
    }
#endif
    uint32_t epoch;
    if (state == LED_STATE_PAIRING_CONFIRM_REQUIRED && prompt_on_show(&epoch)) {
        link_pairing_prompt_presented_at(epoch);   // a new prompt (a takeover) over the one already on the panel
        xTaskNotifyGive(s_task);   // epd_task looks again, so the prompt's card stays while it waits
    } else if (changed) {
        xTaskNotifyGive(s_task);
    }
}

void led_status_set_bench(bool on) {
    if (!s_ready) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool changed = s_bench != on;
    s_bench = on;
    xSemaphoreGive(s_mutex);
    if (changed) xTaskNotifyGive(s_task);
}

void led_status_set_title(const char *title) {
    if (!s_ready) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    snprintf(s_title, sizeof(s_title), "%s", title ? title : "");
    xSemaphoreGive(s_mutex);
    xTaskNotifyGive(s_task);
}

bool led_status_display_info(int *width, int *height) {
    if (!s_ready) return false;
    *width = EPD_W;
    *height = EPD_H;
    return true;
}

int led_status_display_bits(void) {
    if (!s_ready) return 0;
    return s_panel->update_gray4 ? 2 : s_panel->bits_per_pixel;
}

bool led_status_display_round(void) {
    return false;
}

// An image's refresh is starting (s_lock held, as it marks the status gone from the panel): a setup prompt waiting
// there is covered (no press counts) until epd_task draws it back over the image once that refresh is done
// (draw_done wakes it). Until then, while the image is only staged, its card is still on the panel and takes a
// press. Hidden in the same step, so a report of the prompt on show checked before it is stale.
static void image_over_prompt(void) {
    s_status_drawn = false;
    link_pairing_prompt_hidden();
}

bool led_status_draw_rect(int x, int y, int w, int h, const uint16_t *pixels) {
    if (!s_ready || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > EPD_W || y + h > EPD_H) {
        return false;
    }
    const uint8_t *src = (const uint8_t *)pixels;
    int pixel_bytes = EPD_COLOR ? 2 : 1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_image_mode) {
        s_image_mode = true;   // staged: the panel shows the status until the image's refresh (draw_done)
        memset(s_canvas, 255, s_canvas_bytes);
    }
#if CONFIG_HOMEHUB_DAILY_WAKE
    dw_draw_rows(&s_draw);
#endif
    for (int r = 0; r < h; r++) {
        uint8_t *line = s_canvas + ((size_t)(y + r) * EPD_W + x) * pixel_bytes;
        if (EPD_COLOR) {
            uint16_t *dst = (uint16_t *)line;
            for (int i = 0; i < w; i++, src += 2) dst[i] = rgb565_from_be(src);
        } else {
            for (int i = 0; i < w; i++, src += 2) {
                line[i] = luma565(rgb565_from_be(src));
            }
        }
    }
    s_image_dirty = true;
    xSemaphoreGive(s_lock);
    return true;
}

static bool draw_done(int gray_levels) {
    if (!s_ready) return false;
    if ((gray_levels == 4 && !s_panel->update_gray4_planes) ||
        (gray_levels == 16 && !s_panel->update_gray16)) return false;
    // Nothing staged (an empty image, or one a page's own refresh showed) is
    // nothing that failed; a grayscale image always stages its frame.
    esp_err_t err = gray_levels == 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_panel_lock, portMAX_DELAY);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool show = s_image_mode && s_image_dirty;
    if (show) {
        s_image_dirty = false;
        if (gray_levels == 4) {
            dither_gray4_planes(s_canvas, s_gray4_old, s_frame, EPD_W, EPD_H, s_err);
        } else if (gray_levels == 0) {
            if (s_panel->update_gray4)
                dither_gray4(s_canvas, s_gray4_frame, EPD_W, EPD_H, s_err);
            else
                epd_dither();
        }
        image_over_prompt();   // its refresh starts now: the prompt's card, if it was there, goes
    }
    xSemaphoreGive(s_lock);
    if (show) {
        if (gray_levels == 4) {
            err = s_panel->update_gray4_planes(s_gray4_old, s_frame);
            // A grayscale image cannot supply the previous mono plane. The
            // next status repaint takes the full waveform from a white base.
            memset(s_shown, 255, EPD_FRAME_BYTES);
            s_fast_refreshes = FULL_REFRESH_EVERY;
        } else if (gray_levels == 16) {
            err = s_panel->update_gray16(s_canvas);
        } else {
            err = s_panel->update_gray4 ? s_panel->update_gray4(s_gray4_frame)
                                        : s_panel->update(s_frame, s_shown, true);
        }
        if (gray_levels == 0 && err == ESP_OK && s_shown && !s_panel->update_gray4) {
            memcpy(s_shown, s_frame, EPD_FRAME_BYTES);
        }
    }
    xSemaphoreGive(s_panel_lock);
#if CONFIG_HOMEHUB_DAILY_WAKE
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (show && err == ESP_OK) s_kept_panel = false;
    // Not counted if the status screen took the panel during its rows or
    // its refresh (it redraws over it once the panel's lock is free).
    int shown = dw_draw_finish(&s_draw, show, err == ESP_OK);
    if (show) s_shown_for_wake = shown;
    xSemaphoreGive(s_lock);
#endif
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    led_state_t state = s_state;
    xSemaphoreGive(s_mutex);
    if (show && prompt_waiting(state)) xTaskNotifyGive(s_task);   // the setup prompt back over the image
    return err == ESP_OK;
}

bool led_status_draw_done(void) {
    return draw_done(0);
}

#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
void led_status_draw_gray_begin(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_image_mode = true;   // staged: the panel shows the status until the image's refresh (draw_done)
    s_image_dirty = false;
    memset(s_canvas, 255, s_canvas_bytes);
#if CONFIG_HOMEHUB_DAILY_WAKE
    dw_draw_rows(&s_draw);
#endif
    xSemaphoreGive(s_lock);
}

bool led_status_draw_gray_done(int levels) {
    return (levels == 4 || levels == 16) && draw_done(levels);
}
#endif

#if CONFIG_HOMEHUB_DAILY_WAKE
// daily_wake.h: what the last image refresh did since the last call.
// image_fetch.c asks after each download.
int led_status_take_shown(bool counts) {
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int shown = s_shown_for_wake;
    s_shown_for_wake = 0;
    // Marked under the panel's lock: a status screen over it comes before
    // (clearing the result) or after (its image_gone undoes this), never
    // between the take and the mark.
    if (shown > 0 && counts) daily_wake_drawn();
    xSemaphoreGive(s_lock);
    return shown;
}

// daily_wake.h: the daily wake holds the panel's lock into its deep sleep.
bool led_status_claim_panel(void) {
    return !s_ready || xSemaphoreTake(s_panel_lock, 0) == pdTRUE;
}

void led_status_release_panel(void) {
    if (s_ready) xSemaphoreGive(s_panel_lock);
}
#endif

void led_status_show_animation(void) {
    if (!s_ready) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was_image = s_image_mode;
    s_image_mode = false;
    s_image_dirty = false;
#if CONFIG_HOMEHUB_DAILY_WAKE
    dw_draw_replaced(&s_draw);
    s_shown_for_wake = 0;   // a refresh already done, not yet taken, no longer shows either
#endif
    xSemaphoreGive(s_lock);
    if (was_image) {
        daily_wake_image_gone();
        xTaskNotifyGive(s_task);
    }
}
