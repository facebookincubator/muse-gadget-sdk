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

/* lwIP's pbuf as mg_wifi_lwip_hook.c reads it. */
#pragma once

#include <stdint.h>

struct pbuf {
	struct pbuf *next;
	void *payload;
	uint16_t tot_len, len;
};

uint8_t pbuf_free(struct pbuf *p);
