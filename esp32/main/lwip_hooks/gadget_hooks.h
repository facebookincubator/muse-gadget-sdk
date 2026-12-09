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

// Every hook the firmware compiles into ESP-IDF's lwIP: ESP-IDF includes this
// one file (ESP_IDF_LWIP_HOOK_FILENAME, set in main/CMakeLists.txt), so a hook
// that needs its own build condition is included from here, not named there.

#include "tcp_resize_guard.h"

#ifdef HOMEHUB_LWIP_NAPT_GUARD
#include "tunnel_napt_guard.h"
#endif
