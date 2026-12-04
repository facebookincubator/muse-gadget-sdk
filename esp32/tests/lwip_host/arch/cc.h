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
/* The host port of ESP-IDF's lwIP for tests/test_lwip_tcp_options.py.
 * ESP-IDF keeps lwIP's assertions on (CONFIG_LWIP_ESP_LWIP_ASSERT, default y)
 * and routes a failed one to newlib's __assert_func, whose panic action
 * reboots the chip; here the same failure aborts the harness. */
#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#define LWIP_PLATFORM_DIAG(x)                                                                      \
    do {                                                                                           \
        printf x;                                                                                  \
    } while (0)

#define LWIP_PLATFORM_ASSERT(message)                                                              \
    do {                                                                                           \
        printf("LWIP ASSERTION FAILED: %s (%s:%d)\n", (message), __FILE__, __LINE__);              \
        fflush(stdout);                                                                            \
        abort();                                                                                   \
    } while (0)

#define LWIP_RAND() ((u32_t)rand())
