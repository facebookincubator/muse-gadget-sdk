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

/* network_proxy_tls_harness.c defines it: the check for the host each
 * connection goes to. test_muse_server_trust.py tests the real choice. */
typedef int (*muse_server_trust_attach_t)(void *ssl_conf);
muse_server_trust_attach_t muse_server_trust_for_host(const char *host);
