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
/* JPEG stills for avatar sync, baseline or progressive, decoded with
 * stb_image v2.30 (licenses/stb_image.txt; the copy LVGL 9.5 ships).
 * Output as avatar_webp_decode: native RGB565 within max_edge, in
 * muse_webp_malloc memory (free with muse_webp_free). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "avatar_webp.h"

bool avatar_jpeg_decode(const uint8_t *bytes, size_t len, int max_edge, avatar_webp_result_t *out);
