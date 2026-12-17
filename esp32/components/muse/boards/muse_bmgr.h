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

#include "muse_board.h"

typedef struct {
    unsigned buffer_height;
    unsigned stack_size;
} muse_bmgr_display_opts_t;

esp_err_t muse_bmgr_init(void);
void *muse_bmgr_get_device(const char *name);

esp_err_t muse_bmgr_display_start(const muse_bmgr_display_opts_t *opts,
                                 lv_display_t **disp, lv_indev_t **touch);
bool muse_bmgr_display_lock(int timeout_ms);
void muse_bmgr_display_unlock(void);
void muse_bmgr_panel_sleep(bool sleep);

esp_err_t muse_bmgr_backlight_init(void);
void muse_bmgr_set_brightness(int pct);

esp_err_t muse_bmgr_audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic);
gpio_num_t muse_bmgr_boot_pin(bool *active_high);
