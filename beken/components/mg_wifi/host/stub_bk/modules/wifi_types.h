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

/* The SDK's Wi-Fi types as mg_wifi_bk.c uses them, on the host (test_bk.c). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
	WIFI_SECURITY_NONE,
	WIFI_SECURITY_WEP,
	WIFI_SECURITY_WPA_TKIP,
	WIFI_SECURITY_WPA_AES,
	WIFI_SECURITY_WPA_MIXED,
	WIFI_SECURITY_WPA2_TKIP,
	WIFI_SECURITY_WPA2_AES,
	WIFI_SECURITY_WPA2_MIXED,
	WIFI_SECURITY_WPA3_SAE,
	WIFI_SECURITY_WPA3_WPA2_MIXED,
	WIFI_SECURITY_EAP,
	WIFI_SECURITY_OWE,
	WIFI_SECURITY_AUTO,
} wifi_security_t;
typedef enum {
	WIFI_REASON_TIMEOUT = 1,
	WIFI_REASON_NO_AP_FOUND,
	WIFI_REASON_WRONG_PASSWORD,
	WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT,
	WIFI_REASON_IEEE_802_1X_AUTH_FAILED,
	WIFI_REASON_GROUP_CIPHER_NOT_VALID,
	WIFI_REASON_PAIRWISE_CIPHER_NOT_VALID,
	WIFI_REASON_AKMP_NOT_VALID,
	WIFI_REASON_UNSUPPORTED_RSN_IE_VERSION,
	WIFI_REASON_INVALID_RSN_IE_CAPAB,
	WIFI_REASON_CIPHER_SUITE_REJECTED,
	WIFI_REASON_BAD_CIPHER_OR_AKM,
	WIFI_REASON_DHCP_TIMEOUT,
} wifi_err_reason_t;
typedef enum { WIFI_LINKSTATE_STA_IDLE, WIFI_LINKSTATE_STA_CONNECTED, WIFI_LINKSTATE_STA_GOT_IP } wifi_link_state_t;
typedef struct {
	char ssid[33];
	uint8_t bssid[6];
	uint8_t channel;
	wifi_security_t security;
	char password[65];
	bool is_not_support_auto_fci;
	int auto_reconnect_count;
	bool disable_auto_reconnect_after_disconnect;
} wifi_sta_config_t;
typedef struct {
	wifi_link_state_t state;
	char ssid[33];
	uint8_t bssid[6];
	uint8_t channel;
	int rssi;
	wifi_security_t security;
	char password[65];
} wifi_link_status_t;
typedef struct {
	char ssid[33];
	uint8_t bssid[6];
	int rssi;
	uint8_t channel;
	wifi_security_t security;
} wifi_scan_ap_info_t;
typedef struct {
	int ap_num;
	wifi_scan_ap_info_t *aps;
} wifi_scan_result_t;
typedef struct {
	int disconnect_reason;
	bool local_generated;
} wifi_event_sta_disconnected_t;
