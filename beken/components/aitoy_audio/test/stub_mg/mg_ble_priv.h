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

/* Host stand-in for the BLE core's private calls the audio glue makes (test/host_mg.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "mg_proto.h"

bool mg_active(void);
void mg_lock(void);
void mg_unlock(void);
mg_proto_t *mg_proto_get(void);
uint32_t mg_now_ms(void);
