/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

/* The pinned roots, generated from pinned_roots.pem by gen_pinned_roots.py. */

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *der;     /* the whole certificate, parsed in place */
    uint16_t der_len;
    uint16_t subject_off;   /* its subject Name within der, tag and length included */
    uint16_t subject_len;
} muse_pinned_root_t;

extern const muse_pinned_root_t muse_pinned_roots[];
extern const size_t muse_pinned_root_count;
