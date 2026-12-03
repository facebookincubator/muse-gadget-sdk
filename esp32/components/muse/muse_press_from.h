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

#include <stdint.h>

/* From a board's poll_buttons() (the input task): a press it reports in this poll began after from_us (esp_timer's
 * clock), for a source whose report can lag its press by more than the polls muse_board_t.press_polls counts (a
 * PMU's latched edge, a touch LVGL read). The earliest of these and the polls' own count is where the press began,
 * for the pairing prompt (muse_link_confirm_press). Defined in muse_input.c. */
void muse_input_press_from(int64_t from_us);
