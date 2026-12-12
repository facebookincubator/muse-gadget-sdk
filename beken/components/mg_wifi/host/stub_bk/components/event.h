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

/* The SDK's event registration as mg_wifi_bk.c uses it, on the host (test_bk.c). */
#pragma once

#include <stdint.h>

typedef int bk_err_t;
#define BK_OK 0
#define BK_FAIL (-1)
#define BK_ERR_EVENT_CB_EXIST (-100)
typedef int event_module_t;
enum { EVENT_MOD_WIFI = 1, EVENT_MOD_NETIF };
#define EVENT_ID_ALL (-1)
enum { EVENT_WIFI_STA_CONNECTED = 1, EVENT_WIFI_STA_DISCONNECTED, EVENT_WIFI_SCAN_DONE };
enum { EVENT_NETIF_GOT_IP4 = 1, EVENT_NETIF_DHCP_TIMEOUT };
typedef bk_err_t (*event_cb_t)(void *arg, event_module_t m, int id, void *data);
bk_err_t bk_event_register_cb(event_module_t m, int id, event_cb_t cb, void *arg);
