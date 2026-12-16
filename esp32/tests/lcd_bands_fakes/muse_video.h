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

/* (the host harness's video build: the panel writer's two calls into muse_video, nothing behind them) */
static inline void muse_video_piece_sent(const void *p, int stride, int x, int y, int w, int h)
{
    (void)p, (void)stride, (void)x, (void)y, (void)w, (void)h;
}
static inline void muse_video_panel_timing(uint32_t wait_us, uint32_t write_us)
{
    (void)wait_us, (void)write_us;
}
