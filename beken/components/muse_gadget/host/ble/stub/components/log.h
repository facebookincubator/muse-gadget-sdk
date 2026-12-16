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
#include <stdarg.h>
void host_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define BK_LOGI(tag, ...) host_log(__VA_ARGS__)
#define BK_LOGW(tag, ...) host_log(__VA_ARGS__)
#define BK_LOGE(tag, ...) host_log(__VA_ARGS__)
#define BK_LOG_INFO 3
void bk_vprintf_ext(int level, const char *tag, const char *fmt, va_list ap);
