// SPDX-License-Identifier: Apache-2.0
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
