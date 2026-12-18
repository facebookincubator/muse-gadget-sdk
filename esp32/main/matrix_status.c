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

// Link's status on a 16x16 one-bit LED matrix, in place of led_status.c: a
// picture for each state, and Muse's images thresholded to lit or dark. The
// matrix is an esp_lcd panel taking one bit per pixel, leftmost in each
// byte's top bit; the board supplies it in matrix_start().

#include "led_status.h"

#include <stdatomic.h>
#include <string.h>

#include "button.h"
#include "link_pairing.h"
#include "muse_local_press.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if CONFIG_HOMEHUB_LED_BACKEND_M5_COREMATRIX
#include "m5stack_corematrix.h"
#endif

static const char *TAG = "link.matrix";

#define SIZE     16
#define FRAME_MS 200

typedef uint8_t frame_t[SIZE][SIZE / 8];

static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_lock;    // s_frame, s_image, s_picture and s_restore
static frame_t s_frame;
static frame_t s_picture;           // the image, kept while the setup prompt has the matrix
static bool s_image;                // showing an image, not the status
static bool s_restore;              // s_picture isn't on the matrix yet: matrix_task puts it there, each frame until
                                    // it goes out, once no prompt has the matrix
static atomic_bool s_update_shown;  // the update's prompt has its "!" on the matrix (muse_local_press_set_shown)
static atomic_int s_state = LED_STATE_BOOT;
static unsigned s_draw_failures;

// ---- The board ---------------------------------------------------------------

#if CONFIG_HOMEHUB_LED_BACKEND_M5_COREMATRIX
static bool read_setup_button(bool *pressed) {
    return corematrix_button_read(COREMATRIX_BTN_A, pressed);
}

static esp_err_t matrix_start(esp_lcd_panel_handle_t *panel) {
    esp_err_t err = corematrix_init();
    if (err != ESP_OK) return err;
    // BtnA, on the power chip, is the setup button, matrix or no matrix.
    button_set_reader(read_setup_button);
    return corematrix_new_matrix(panel);
}
#endif

// ---- Pictures ----------------------------------------------------------------

static void pixel(frame_t f, int x, int y) {
    if ((unsigned)x < SIZE && (unsigned)y < SIZE) f[y][x / 8] |= (uint8_t)(0x80 >> (x % 8));
}

static void block(frame_t f, int x, int y, int w, int h) {
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) pixel(f, x + i, y + j);
    }
}

// Two eyes and a smile; X eyes and a flat mouth for an error.
static void draw_face(frame_t f, bool error) {
    if (error) {
        for (int i = 0; i < 5; i++) {
            pixel(f, 2 + i, 3 + i);
            pixel(f, 6 - i, 3 + i);
            pixel(f, 9 + i, 3 + i);
            pixel(f, 13 - i, 3 + i);
        }
    } else {
        block(f, 3, 4, 2, 2);
        block(f, 10, 4, 2, 2);
        pixel(f, 3, 10);
        pixel(f, 12, 10);
        pixel(f, 4, 11);
        pixel(f, 11, 11);
    }
    for (int x = 5; x <= 10; x++) pixel(f, x, 12);
}

static void draw_check(frame_t f) {
    for (int i = 0; i < 5; i++) block(f, 2 + i, 8 + i, 1, 2);
    for (int i = 0; i < 9; i++) block(f, 6 + i, 12 - i, 1, 2);
}

// Three dots chasing round a ring.
static void draw_spinner(frame_t f, unsigned phase) {
    static const int8_t ring[8][2] = {
        {7, 2}, {11, 3}, {13, 7}, {11, 11}, {7, 13}, {3, 11}, {2, 7}, {3, 3},
    };
    for (unsigned i = 0; i < 3; i++) {
        const int8_t *p = ring[(phase + i) % 8];
        block(f, p[0], p[1], 2, 2);
    }
}

static void draw_status(frame_t f, led_state_t state, unsigned phase) {
    memset(f, 0, sizeof(frame_t));
    switch (state) {
    case LED_STATE_BOOT:
    case LED_STATE_SETUP_IDLE:
    case LED_STATE_BLE_ADVERTISING:
        draw_face(f, false);
        break;
    case LED_STATE_PAIRING_CONFIRM_REQUIRED:
        // A flashing "!": press the button.
        if (phase & 1) {
            block(f, 7, 3, 2, 7);
            block(f, 7, 12, 2, 2);
        }
        break;
    case LED_STATE_WS_CONNECTED:
    case LED_STATE_VM_OK:
        draw_check(f);
        break;
    case LED_STATE_UNPAIRED:
    case LED_STATE_ERROR:
        draw_face(f, true);
        break;
    default:
        draw_spinner(f, phase);
        break;
    }
}

// A flashing arrow into a tray: an update asks for its press. The setup prompt's is the "!" (draw_status).
static void draw_update(frame_t f, unsigned phase) {
    memset(f, 0, sizeof(frame_t));
    if (!(phase & 1)) return;
    block(f, 7, 2, 2, 5);                                         // the shaft
    for (int i = 0; i < 4; i++) block(f, 4 + i, 7 + i, 8 - 2 * i, 1);   // the head, narrowing down
    block(f, 2, 13, 12, 1);                                       // the tray
    block(f, 2, 11, 1, 2);
    block(f, 13, 11, 1, 2);
}

// True if the frame went to the matrix.
static bool show(void) {
    esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, SIZE, SIZE, s_frame);
    if (err == ESP_OK) {
        s_draw_failures = 0;
    } else if (s_draw_failures++ % 50 == 0) {
        ESP_LOGW(TAG, "matrix draw failed: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

// The update's prompt comes on the matrix (shown): a new showing for the prompt asking now, once per prompt and again
// after anything took the matrix from it, so a press counts only if its key was seen up after its arrow lit.
static void update_cue(bool shown) {
    static bool was;
    static uint32_t gen;
    uint32_t now = muse_local_press_prompt_gen();
    if (shown && (!was || now != gen)) muse_local_press_light_shown(now);
    gen = now;
    was = shown;
    atomic_store(&s_update_shown, shown);
}

static bool update_shown(void) {
    return atomic_load(&s_update_shown);
}

static void matrix_task(void *arg) {
    (void)arg;
    bool prompt_was = false;
    bool presented = false;   // the setup prompt is on show: a frame with its "!" lit went out, and none failed since
    // Which prompt the matrix shows (setup_cue: the "!"; update_cue_on: the arrow), never both: one whose picture is up
    // keeps the matrix until it's over, and the other waits behind it, unshown (a press under one's picture is never
    // the other's), until it gets the matrix, a new showing from its first lit frame. Both at once: the update's, as
    // the Muse UI's card.
    bool setup_cue = false, update_cue_on = false;
    for (unsigned phase = 0;; phase++) {
        // Link's setup prompt, and an update over Bluetooth asking for its confirm press, have the matrix while they
        // wait for the press, over an image or a status that came in meanwhile, and take it once a frame with their
        // picture lit is on the matrix.
        led_state_t state = (led_state_t)atomic_load(&s_state);
        bool setup = state == LED_STATE_PAIRING_CONFIRM_REQUIRED || link_pairing_confirmation_armed();
        bool prompting = muse_local_press_prompting();
        bool prompt = setup || prompting;
        if (!(setup_cue && setup) && !(update_cue_on && prompting)) {
            update_cue_on = prompting;
            setup_cue = setup && !prompting;
        }
        bool lit = false, failed = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (prompt) {
            if (update_cue_on) {
                draw_update(s_frame, phase);
            } else {
                draw_status(s_frame, LED_STATE_PAIRING_CONFIRM_REQUIRED, phase);
            }
            failed = !show();
            lit = !failed && (phase & 1);
        } else if (!s_image) {
            draw_status(s_frame, state, phase);
            show();
        } else if (prompt_was || s_restore) {
            memcpy(s_frame, s_picture, sizeof(s_frame));   // the prompt is over, or an image held for it: the image
            s_restore = !show();
        }
        prompt_was = prompt;
        xSemaphoreGive(s_lock);
        // A prompt frame that failed to go out may leave the matrix dark (the off step still on it): neither prompt
        // is on show until a frame with its picture lit goes out again, a new showing then.
        if (presented && (failed || !setup_cue)) {
            if (setup) link_pairing_prompt_hidden();
            presented = false;
        }
        if (lit && setup_cue) {
            link_pairing_prompt_presented();
            presented = true;
        }
        if (!update_cue_on || failed) {
            update_cue(false);
        } else if (lit) {
            update_cue(true);
        }
        vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
    }
}

// ---- led_status.h --------------------------------------------------------------

bool led_status_init(void) {
    // A setup press counts once the "!" is lit, an update's once its arrow is (matrix_task). Set first: a matrix that
    // fails to start never lights them, so no press confirms either.
    link_pairing_set_late_prompt();
    muse_local_press_set_shown(update_shown);
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return false;
    esp_err_t err = matrix_start(&s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LED matrix unavailable: %s", esp_err_to_name(err));
        s_panel = NULL;
        return false;
    }
    draw_status(s_frame, LED_STATE_BOOT, 0);
    show();
    if (xTaskCreate(matrix_task, "matrix", 3072, NULL, 1, NULL) != pdPASS) {
        s_panel = NULL;
        return false;
    }
    ESP_LOGI(TAG, "LED status ready: 16x16 LED matrix");
    return true;
}

void led_status_set_state(led_state_t state) {
    atomic_store(&s_state, (int)state);
}

// 16x16 pixels can't show the agent's name.
void led_status_set_title(const char *title) {
    (void)title;
}

// ---- Images (display.draw_url, display.draw_file) ------------------------------

bool led_status_display_info(int *width, int *height) {
    if (!s_panel) return false;
    *width = SIZE;
    *height = SIZE;
    return true;
}

int led_status_display_bits(void) {
    return s_panel ? 1 : 0;
}

// RGB565, high byte first. A pixel lights if it's brighter than mid-gray:
// no dithering, which at 16x16 only breaks up icons.
bool led_status_draw_rect(int x, int y, int w, int h, const uint16_t *pixels) {
    if (!s_panel || !pixels || x < 0 || y < 0 || w <= 0 || h <= 0 || w > SIZE - x || h > SIZE - y) {
        return false;
    }
    const uint8_t *src = (const uint8_t *)pixels;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_image) {
        s_image = true;
        memset(s_picture, 0, sizeof(s_picture));
    }
    for (int r = 0; r < h; r++) {
        for (int i = 0; i < w; i++, src += 2) {
            unsigned px = (unsigned)src[0] << 8 | src[1];
            unsigned red = (px >> 11) * 255 / 31, green = (px >> 5 & 63) * 255 / 63,
                     blue = (px & 31) * 255 / 31;
            uint8_t *byte = &s_picture[y + r][(x + i) / 8], bit = (uint8_t)(0x80 >> ((x + i) % 8));
            if ((77 * red + 150 * green + 29 * blue) >> 8 >= 128) {
                *byte |= bit;
            } else {
                *byte &= (uint8_t)~bit;
            }
        }
    }
    // Shown at once, unless a prompt has the matrix: then by matrix_task once no prompt has it, however briefly the
    // prompt was up, and again each frame while it fails to go out.
    if (atomic_load(&s_state) != LED_STATE_PAIRING_CONFIRM_REQUIRED && !link_pairing_confirmation_armed()
        && !muse_local_press_prompting()) {
        memcpy(s_frame, s_picture, sizeof(s_frame));
        s_restore = !show();
    } else {
        s_restore = true;
    }
    xSemaphoreGive(s_lock);
    return true;
}

// Each draw is shown at once.
bool led_status_draw_done(void) {
    return true;
}

void led_status_show_animation(void) {
    if (!s_panel) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_image = false;    // the matrix task draws the status again
    s_restore = false;
    xSemaphoreGive(s_lock);
}
