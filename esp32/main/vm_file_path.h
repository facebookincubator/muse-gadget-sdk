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
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif

/* A file on the VM, read on Link's session. A gadget on its own network reads
 * it from the Gadget API, GET /api/gadget/files?path=<home-relative path>,
 * opened with noise_ctrl_req_open_gadget_api(). The device session over BLE
 * (CONFIG_MUSE_GADGET_BLE_SESSION) keeps the daemon's GET /fs/raw/<path>: the
 * phone's relay passes on requests to the daemon only. Both take one Range. */
#if CONFIG_MUSE_GADGET_BLE_SESSION
#define VM_FILE_GADGET_API false
#define VM_FILE_PREFIX "/fs/raw/"
#else
#define VM_FILE_GADGET_API true
#define VM_FILE_PREFIX "/api/gadget/files?path="
#endif

/* Used by temporary image downloads; callers own the result. The path, without
 * its leading slashes, after VM_FILE_PREFIX, percent-encoded but for its
 * slashes (a query value or a path's segments alike). */
static inline char *vm_file_request_path(const char *path) {
    if (!path) return NULL;
    while (*path == '/') path++;
    size_t len = strlen(path), prefix = sizeof(VM_FILE_PREFIX) - 1;
    if (len > (SIZE_MAX - prefix - 1) / 3) return NULL;
    char *out = malloc(prefix + len * 3 + 1);
    if (!out) return NULL;
    memcpy(out, VM_FILE_PREFIX, prefix);
    char *p = out + prefix;
    for (const unsigned char *c = (const unsigned char *)path; *c; c++) {
        if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
            (*c >= '0' && *c <= '9') || strchr("-._~/", *c)) *p++ = (char)*c;
        else {
            *p++ = '%'; *p++ = "0123456789ABCDEF"[*c >> 4]; *p++ = "0123456789ABCDEF"[*c & 15];
        }
    }
    *p = 0;
    return out;
}
