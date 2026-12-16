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

/* The SDK's station calls as mg_wifi_bk.c uses them, on the host (test_bk.c). */
#pragma once

#include "components/event.h"
#include "modules/wifi_types.h"

bk_err_t bk_wifi_sta_set_config(const wifi_sta_config_t *c);
bk_err_t bk_wifi_sta_start(void);
bk_err_t bk_wifi_sta_stop(void);
bk_err_t bk_wifi_sta_get_link_status(wifi_link_status_t *ls);
bk_err_t bk_wifi_sta_get_mac(uint8_t *mac);
bk_err_t bk_wifi_scan_start(const void *config);
bk_err_t bk_wifi_scan_get_result(wifi_scan_result_t *r);
void bk_wifi_scan_free_result(wifi_scan_result_t *r);
