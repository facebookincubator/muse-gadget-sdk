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

/* The SDK's AVI player's JPEG decode steps, for the host (test_eyes.c). */
#pragma once

#include <stdint.h>

#include "avi_player.h"

int avi_player_jpeg_hw_decode_init(int format, uint32_t width);
int avi_player_jpeg_hw_decode_start(bk_avi_player_t *h);
int avi_player_jpeg_hw_decode_deinit(int format);
