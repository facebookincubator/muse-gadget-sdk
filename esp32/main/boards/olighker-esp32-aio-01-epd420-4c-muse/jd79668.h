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
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t jd79668_init_bus(void);
// Maximum height of a JPEG MCU on the ROM decoder.
#define JD79668_BAND_ROWS 16

esp_err_t jd79668_begin_frame(void);
esp_err_t jd79668_write_band(const uint8_t *data, size_t size);
esp_err_t jd79668_end_frame(bool refresh);
