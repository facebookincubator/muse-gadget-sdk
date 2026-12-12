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

/* ESP-IDF logging names on Armino's logger. */
#pragma once
#include <components/log.h>
#define ESP_LOGE(tag, fmt, ...) BK_LOGE((char *)(tag), fmt "\r\n", ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) BK_LOGW((char *)(tag), fmt "\r\n", ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) BK_LOGI((char *)(tag), fmt "\r\n", ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) BK_LOGD((char *)(tag), fmt "\r\n", ##__VA_ARGS__)
#define ESP_LOGV(tag, fmt, ...) BK_LOGV((char *)(tag), fmt "\r\n", ##__VA_ARGS__)
