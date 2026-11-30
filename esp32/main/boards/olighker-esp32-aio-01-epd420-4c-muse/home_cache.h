// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void epd420_home_init(void);
void epd420_home_capture(void);
void epd420_home_band(const uint8_t *data, size_t bytes);
void epd420_home_finish(bool displayed);
bool epd420_home_available(void);
void epd420_home_clear(void);
bool epd420_home_read(size_t offset, uint8_t *data, size_t bytes);
