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

#include "button.h"
#include "muse_local_press.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_ENABLED
#include "mg_ble.h"
#include "mg_press_src.h"
#endif
#include "link_pairing.h"
#include "muse_bootguard.h"
#include "stack_monitor.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "link.button";

#define BTN_GPIO           CONFIG_HOMEHUB_BUTTON_GPIO
#if CONFIG_HOMEHUB_BUTTON_ACTIVE_HIGH
#define BTN_PRESSED_LEVEL  1
#else
#define BTN_PRESSED_LEVEL  0
#endif
#if defined(CONFIG_HOMEHUB_BUTTON_POWER_GPIO) && CONFIG_HOMEHUB_BUTTON_POWER_GPIO >= 0
#define BTN_POWER_GPIO     CONFIG_HOMEHUB_BUTTON_POWER_GPIO
#endif
#define LONG_PRESS_MS      5000
#define SHORT_PRESS_MAX_MS 1000
#define DOUBLE_CLICK_MS    400
#define POLL_MS            50

static button_read_cb s_read = NULL;
static button_cb s_short_press_cb = NULL;
static button_cb s_double_press_cb = NULL;
static button_cb s_long_press_cb = NULL;
static button_claim_cb s_confirm_claim = NULL;
static uint32_t s_press_up_seq;   // the reported short press's last up poll (link_pairing_confirm_seq)
static TaskHandle_t s_task;
static volatile bool s_read_now;   // a prompt armed and couldn't read the button: the next read, at once, is its
// The button's reads, one at a time (s_read_lock): the task's polls, and one as a prompt arms (button_read_now). Where
// it was last read up: Link's prompt armings (link_pairing_confirm_seq) and the update prompt's showings
// (muse_local_press_seq), each read before that read.
static SemaphoreHandle_t s_read_lock;
static uint32_t s_up_seq;
static bool s_seen_up;   // a read since the task's last one found the button up (an arming's, button_read_now)
#if !CONFIG_MUSE_ENABLED
static uint32_t s_update_up;
#endif
#if CONFIG_HOMEHUB_VOICE
static volatile button_press_cb s_press_cb = NULL;

void button_set_press_cb(button_press_cb cb) {
    s_press_cb = cb;
}
#endif

void button_set_confirm(button_claim_cb confirm) {
    s_confirm_claim = confirm;
}

uint32_t button_press_up_seq(void) {
    return s_press_up_seq;
}

void button_set_reader(button_read_cb read) {
    s_read = read;
}

// The wait between reads: POLL_MS, or less when a prompt arms and couldn't read the button itself (button_read_now).
static void read_wait(void) {
    if (!s_read_now) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_MS));
}

static bool read_button(bool *pressed) {
    if (s_read) return s_read(pressed);
    *pressed = gpio_get_level(BTN_GPIO) == BTN_PRESSED_LEVEL;
    return true;
}

// One read of the button (s_read_lock held), with the prompts' counts read before it: up, it was seen up after them.
// False: it couldn't be read, which is neither up nor down. A read that worked is the button's read for Link's arming
// of that count (link_pairing_button_read), up or down.
static bool read_sample(bool *pressed) {
    uint32_t seq = link_pairing_confirm_seq();
#if !CONFIG_MUSE_ENABLED
    uint32_t update_seq = muse_local_press_seq();
#endif
    if (!read_button(pressed)) return false;
    if (!*pressed) {
        s_up_seq = seq;
        s_seen_up = true;
#if !CONFIG_MUSE_ENABLED
        s_update_up = update_seq;
#endif
    }
    link_pairing_button_read(seq);
    return true;
}

bool button_read_now(void) {
    if (!s_task || !s_read_lock) return true;   // no polls yet: the task's first read comes after this arming
    if (xSemaphoreTake(s_read_lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        bool pressed = true;
        bool read = read_sample(&pressed);   // its edges are the task's, at its next poll
        xSemaphoreGive(s_read_lock);
        if (read) return true;
    }
    s_read_now = true;   // a read under way holds it, or this one failed: the task reads again at once
    xTaskNotifyGive(s_task);
    return false;
}

// The update prompt's showings: its order check takes no press seen up only before a read under them.
static void sample_now(void) {
    (void)button_read_now();
}

static void button_task(void *arg) {
    stack_monitor_t stack = STACK_MONITOR_INIT;
    bool was_pressed = false;
    int64_t press_start = 0;
    uint32_t press_up = 0;      // s_up_seq before the current press
    bool fired = false;
#if !CONFIG_MUSE_ENABLED
    bool update_press = false;   // this press was the update prompt's: it does nothing else
#endif
    bool boot_press = false;
    int click_count = 0;
    int64_t last_release = 0;
#if CONFIG_HOMEHUB_VOICE
    bool claimed = false;
#endif

    while (1) {
        s_read_now = false;
        bool pressed = was_pressed;
        xSemaphoreTake(s_read_lock, portMAX_DELAY);
        bool read = read_sample(&pressed);
        uint32_t up_seq = s_up_seq;
#if !CONFIG_MUSE_ENABLED
        uint32_t update_up = s_update_up;
#endif
        bool seen_up = read && s_seen_up;
        if (read) s_seen_up = false;
        xSemaphoreGive(s_read_lock);
        if (pressed && was_pressed && seen_up) {
            // An arming's read found the button up between two polls that read it down: the press held at the last
            // poll ended there and this is a new one. This poll is its release; the next, at once, its press.
            pressed = false;
            s_read_now = true;
        }
        if (!read) {
            // No edge: drop any click or hold in progress.
            fired = true;
            click_count = 0;
            read_wait();
            continue;
        }

#if !CONFIG_MUSE_ENABLED
        // While an update over Bluetooth asks for its press (the light's confirm pattern, muse_local_press.h), a
        // press of the button itself (never an injected one) confirms it, and that press does nothing else (no tap,
        // hold, re-setup confirm or setup reset). A press at any other time never counts, nor one whose button was
        // last seen up before the prompt was on show: that press is the prompt's too, and does nothing.
        // Muse boards: muse_input.c.
        if (pressed && !was_pressed && muse_local_press_prompting()
            && (muse_local_press_note("a press of the button on the update prompt", update_up)
                || muse_local_press_on_show())) {
            update_press = true;
        }
        if (update_press) {
            if (!pressed) {
                update_press = false;
            }
            was_pressed = pressed;
            stack_monitor_poll(&stack);
            read_wait();
            continue;
        }
#endif
        if (pressed && !was_pressed) {
            press_start = esp_timer_get_time();
            press_up = up_seq;
            fired = false;
#if CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_ENABLED
            // The gadget's own key, the button's real edge (never an injected one), opens a client's start_mic for
            // its press window on a screenless board, as muse_glue's press hook does on Muse boards. Without it a
            // proven start_mic answered press_required forever on a release image.
            mg_ble_press(MG_PRESS_SRC_KEY);
#endif
            // A press in the boot's first 3 s is the way into SAFE
            // (muse_bootguard_entry_watch, 10 s): never the 5 s setup reset.
            boot_press = muse_bootguard_entry_open();
#if CONFIG_HOMEHUB_VOICE
            button_press_cb press_cb = s_press_cb;
            claimed = press_cb && press_cb(true);
            if (claimed) {
                // Not a tap or hold, and it ends any pending double click.
                fired = true;
                click_count = 0;
            }
        } else if (!pressed && was_pressed && claimed) {
            claimed = false;
            button_press_cb press_cb = s_press_cb;
            if (press_cb) press_cb(false);
#endif
        } else if (pressed && !fired) {
            int64_t held_ms = (esp_timer_get_time() - press_start) / 1000;
            if (held_ms >= LONG_PRESS_MS && !boot_press) {
                ESP_LOGI(TAG, "long press detected");
                if (s_long_press_cb) s_long_press_cb();
                fired = true;
                click_count = 0;
            }
        } else if (!pressed && was_pressed && !fired) {
            int64_t held_ms = (esp_timer_get_time() - press_start) / 1000;
            if (held_ms >= 50 && held_ms <= SHORT_PRESS_MAX_MS) {
                // A click waiting for its double whose button was last seen up before a prompt armed, while this
                // one's was seen up after: it was the prompt's and counts toward nothing, so this is a first click.
                if (click_count > 0 && press_up != s_press_up_seq) click_count = 0;
                if (click_count++ == 0) s_press_up_seq = press_up;
                last_release = esp_timer_get_time();
            }
        }

        if (pressed && !was_pressed && !fired && s_confirm_claim && s_confirm_claim(press_up)) {
            // The setup prompt's press (one press confirms): no tap, double tap or 5 s hold for it.
            fired = true;
            click_count = 0;
        }

        if (!pressed && click_count > 0) {
            int64_t since_release = (esp_timer_get_time() - last_release) / 1000;
            if (since_release >= DOUBLE_CLICK_MS) {
                if (click_count >= 2) {
                    ESP_LOGI(TAG, "double press detected");
                    if (s_double_press_cb) s_double_press_cb();
                } else {
                    ESP_LOGI(TAG, "short press detected");
                    if (s_short_press_cb) s_short_press_cb();
                }
                click_count = 0;
            }
        }

        was_pressed = pressed;
        stack_monitor_poll(&stack);
        read_wait();
    }
}

static bool button_raw_down(void) {
    return gpio_get_level(BTN_GPIO) == BTN_PRESSED_LEVEL;
}

// The button's input, pulled to its released level, and the module's supply.
static esp_err_t button_gpio_config(void) {
#ifdef BTN_POWER_GPIO
    // Some button modules (for example Grove Button) take VCC from a GPIO.
    gpio_config_t power_cfg = {
        .pin_bit_mask = 1ULL << BTN_POWER_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_config(&power_cfg) == ESP_OK) gpio_set_level(BTN_POWER_GPIO, 1);
#endif
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BTN_GPIO),
        .mode = GPIO_MODE_INPUT,
#if CONFIG_HOMEHUB_BUTTON_ACTIVE_HIGH
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
#else
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
#endif
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&cfg);
}

void button_safe_entry_watch(void) {
    // The way into SAFE (muse_bootguard.h) from the boot's start: the button
    // is read raw before button_init() runs, once BLE is up.
    if (button_gpio_config() == ESP_OK) {
        muse_bootguard_entry_watch(button_raw_down);
    }
}

bool button_init(button_cb on_short_press, button_cb on_double_press,
                 button_cb on_long_press) {
    link_pairing_set_arm_hook(button_read_now);      // a prompt's arming reads the button at once
    muse_local_press_set_sampler(sample_now);        // and the update prompt's showings
    s_short_press_cb = on_short_press;
    s_double_press_cb = on_double_press;
    s_long_press_cb = on_long_press;

    static StaticSemaphore_t read_lock;
    s_read_lock = xSemaphoreCreateMutexStatic(&read_lock);
    if (s_read) {
        xTaskCreate(button_task, "btn", 4096, NULL, 2, &s_task);
        ESP_LOGI(TAG, "button ready (tap=retry wifi, 2x=rescan, hold %ds=reset setup)",
                 LONG_PRESS_MS / 1000);
        return true;
    }

    esp_err_t err = button_gpio_config();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio config failed: %s", esp_err_to_name(err));
        return false;
    }

    xTaskCreate(button_task, "btn", 4096, NULL, 2, &s_task);
    ESP_LOGI(TAG, "button ready (GPIO %d: tap=retry wifi, 2x=rescan, hold %ds=reset setup)",
             BTN_GPIO, LONG_PRESS_MS / 1000);
    return true;
}
