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

/* The SDK's netif calls as mg_wifi_bk.c uses them, on the host (test_bk.c). */
#pragma once

#include "components/event.h"

typedef enum { NETIF_IF_STA = 0, NETIF_IF_AP } netif_if_t;
typedef struct {
	netif_if_t netif_if;
} netif_event_got_ip4_t;
typedef struct {
	char ip[16], mask[16], gateway[16], dns[16];
} netif_ip4_config_t;
bk_err_t bk_netif_get_ip4_config(netif_if_t ifx, netif_ip4_config_t *config);
