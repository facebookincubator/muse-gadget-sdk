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

#include "esp_crt_bundle.h"

/* Host stand-in: every server gets the CA bundle's stand-in, which these
 * harnesses never call. test_muse_server_trust.py tests the real choice. */
static inline void *muse_server_trust_for_host(const char *host) {
    (void)host;
    return esp_crt_bundle_attach;
}

static inline void *muse_server_trust_for_url(const char *url) {
    (void)url;
    return esp_crt_bundle_attach;
}
