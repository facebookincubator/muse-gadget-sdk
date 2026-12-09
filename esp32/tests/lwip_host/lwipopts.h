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
/* Builds ESP-IDF's lwIP for the host test (tests/test_lwip_tcp_options.py):
 * TCP only, no OS, and the firmware's hooks (main/lwip_hooks/gadget_hooks.h) installed the
 * way ESP-IDF installs it. */
#pragma once

#define NO_SYS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_NETCONN 0
#define LWIP_SOCKET 0
#define LWIP_IPV6 0
#define LWIP_ARP 0
#define LWIP_ETHERNET 0
#define LWIP_DHCP 0
#define LWIP_AUTOIP 0
#define LWIP_ACD 0
#define DHCP_DOES_ARP_CHECK 0
#define LWIP_DNS 0
#define LWIP_IGMP 0
#define LWIP_RAW 0
#define LWIP_UDP 0
#define LWIP_TCP 1
#define LWIP_NETIF_HOSTNAME 0
#define LWIP_NETIF_STATUS_CALLBACK 0
#define LWIP_NETIF_LINK_CALLBACK 0
#define LWIP_STATS 0
#define LWIP_TCP_KEEPALIVE 1

/* What a Wi-Fi gadget runs with: CONFIG_LWIP_TCP_MSS, CONFIG_LWIP_TCP_SND_BUF_DEFAULT
 * and CONFIG_LWIP_TCP_WND_DEFAULT from esp32/sdkconfig.defaults, which the test
 * passes in. */
#if !defined(GADGET_TCP_MSS) || !defined(GADGET_TCP_SND_BUF) || !defined(GADGET_TCP_WND)
#error "test_lwip_tcp_options.py passes the gadget's TCP sizes from sdkconfig.defaults"
#endif
#define TCP_MSS GADGET_TCP_MSS
#define TCP_SND_BUF GADGET_TCP_SND_BUF
#define TCP_WND GADGET_TCP_WND
#define TCP_SND_QUEUELEN (4 * (TCP_SND_BUF) / (TCP_MSS))
#define TCP_OVERSIZE TCP_MSS
/* ESP-IDF's port sets this, and it is what leaves a part-filled preallocated
 * tail on the unsent queue (lwipopts.h, LWIP_NETIF_TX_SINGLE_PBUF 1). */
#define LWIP_NETIF_TX_SINGLE_PBUF 1
#define MEMP_NUM_TCP_SEG 64
#define MEM_SIZE (128 * 1024)
#define MEM_ALIGNMENT 8
#define PBUF_POOL_SIZE 32

#define CHECKSUM_CHECK_IP 1
#define CHECKSUM_CHECK_TCP 1

/* esp-lwip's own knobs, as ESP-IDF sets them without DHCP, IGMP, DNS or IPv6. */
#define ESP_LWIP 1
#define ESP_LWIP_ARP 0
#define ESP_LWIP_DHCP_FINE_CLOSE 0
#define ESP_LWIP_DHCP_FINE_TIMERS_ONDEMAND 0
#define ESP_LWIP_DHCP_FINE_TIMER_START_ONCE 0
#define ESP_LWIP_DNS_TIMERS_ONDEMAND 0
#define ESP_LWIP_FALLBACK_DNS_PREFER_IPV4 0
#define ESP_LWIP_IGMP_TIMERS_ONDEMAND 0
#define ESP_LWIP_IP4_REASSEMBLY_TIMERS_ONDEMAND 0
#define ESP_LWIP_IP6_REASSEMBLY_TIMERS_ONDEMAND 0
#define ESP_LWIP_MLD6_TIMERS_ONDEMAND 0

/* ESP-IDF reaches the firmware's hooks through its own lwip_default_hooks.h
 * (ESP_IDF_LWIP_HOOK_FILENAME); here lwIP includes the same header directly. */
#define LWIP_HOOK_FILENAME "gadget_hooks.h"
