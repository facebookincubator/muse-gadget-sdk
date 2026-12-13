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

/*
 * The avatar face's white matte (CONFIG_MUSE_AVATAR_WHITE_MATTE): the
 * personal avatar's uniform-white matte (components/muse/muse_avatar_matte.h)
 * on the stored picture as drawn, before the face's Size, scrim and black
 * surround. The stored JPEG is never changed.
 */
#pragma once

#include <stdint.h>

#include "muse_avatar_matte.h"

/* On a panel_w x panel_h panel that mg_face_jpeg_decode() just drew an
 * image_w x image_h JPEG into at 1/scale: the picture's own rectangle has its
 * border-connected white background composited over black. Left as decoded,
 * taking no memory, when the picture isn't drawn whole, its size doesn't
 * divide by its scale, it's over MUSE_AVATAR_MAX_EDGE (466) pixels on a side
 * as decoded, or its border isn't uniformly white. NULL in every such case;
 * "out of memory" when a white-bordered picture's buffers (7 bytes per pixel
 * of it) can't be had, with the panel untouched and nothing held. stats may
 * be NULL. */
const char *mg_face_matte_render(uint16_t *panel, int panel_w, int panel_h, int image_w, int image_h, int scale,
                                 muse_avatar_matte_stats_t *stats);
