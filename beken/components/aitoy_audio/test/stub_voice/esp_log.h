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

/* Host stand-in for ESP-IDF's log macros, for the BLE core's voice path (test/host_voice.c). */
#pragma once
#include <stdio.h>
/* never printed, but their arguments stay used */
#define ESP_LOG_NONE_(tag, ...) do { if (0) { (void)(tag); printf(__VA_ARGS__); } } while (0)
#define ESP_LOGI(tag, ...) ESP_LOG_NONE_(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) ESP_LOG_NONE_(tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) ESP_LOG_NONE_(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) ESP_LOG_NONE_(tag, __VA_ARGS__)
