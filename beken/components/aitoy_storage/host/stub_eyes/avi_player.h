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

/* The SDK's legacy AVI player as ait_eyes.c uses it, for the host (test_eyes.c): the types and calls only. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define AVI_MEM_PSRAM 1
#define AVI_VIDEO_MAX_JPEG_FRAME_LEN (100 * 1024)
#define AVI_PLAYER_OUTPUT_FORMAT_RGB565 0

typedef struct {
	int width, height;
	double fps;
} avi_t;

typedef struct {
	avi_t *avi;
	uint32_t video_num, frame_size, pos, video_len;
	int output_format;
	bool swap_flag;
	uint8_t *video_frame, *framebuffer;
} bk_avi_player_t;

avi_t *AVI_open_input_file(const char *path, int getindex, int mem);
int AVI_close(avi_t *a);
char *AVI_video_compressor(avi_t *a);
long AVI_video_frames(avi_t *a);
int AVI_video_width(avi_t *a);
int AVI_video_height(avi_t *a);
double AVI_video_frame_rate(avi_t *a);
int AVI_set_video_read_index(avi_t *a, long frame, long *len);
long AVI_read_next_video_frame(avi_t *a, char *buf, long len);
