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

#include <stdlib.h>

void *sound_test_malloc(size_t size);
void *sound_test_calloc(size_t count, size_t size);
void sound_test_free(void *ptr);
void *heap_caps_realloc(void *ptr, size_t size, int caps);

// Only the sound_play.c wrapper includes this, so the harness can count every
// buffer the command allocates with the real allocator behind it.
#define malloc sound_test_malloc
#define calloc sound_test_calloc
#define free sound_test_free
