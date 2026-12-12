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

/* Shared inside components/mg_wifi. */
#pragma once

#include "mg_wifi.h"

const mg_wifi_ops_t *mgw_ops(void);
/* The VM the setup preferred, saved with its record (mg_wifi_save): true with it in out; false when none. */
bool mgw_preferred_vm(char *out, size_t cap);
/* Wi-Fi came up: the VM session's next try now, else the Muse check (at most once a
 * minute), if the gadget is set up. */
void mg_wifi_muse_auto(void);
/* The station's link now (each link up, and each re-setup's trial begun, is a new one; 0: the station isn't up), and
 * a Muse API answer (its HTTP status) that came over the link that was current once its connection was made (TLS
 * up): a re-setup's network on trial is kept once Muse answers over it (mg_wifi_bk.c). Link 0 posts nothing. */
uint32_t mgw_link_now(void);
void mgw_muse_answered(uint32_t link);
/* mg_wifi_muse.c's locks, before any task that uses them starts. 0 on success. */
int mg_wifi_muse_init(void);

/* The account's default VM (fetch_vms). token is malloc'd (or NULL): mgw_vm_free() wipes it. */
typedef struct {
	int count;
	char id[MGW_VM_SESSION_ID_MAX + 1];
	char name[48];
	char *token;
} mgw_vm_t;
/* GET {api_url_v2}/fetch_vms now, on the caller's task: MG_MUSE_OK, MG_MUSE_AUTH_REFUSED, MG_MUSE_NO_SETUP or
 * MG_MUSE_FAILED; mg_wifi_muse_status() follows it. */
int mgw_fetch_vm(mgw_vm_t *vm);
void mgw_vm_free(mgw_vm_t *vm);

/* The home-network tunnel's netif (mg_wifi_tunnel.c): started at the first session (NULL: SAFE mode, or no
 * memory). */
struct mgtun;
struct mgtun *mg_wifi_tunnel_ensure(void);
/* NAPT's forward of a packet from the tunnel (mg_wifi_lwip.c, lwIP's core lock held): false when the tunnel's stream
 * isn't the current owner's (drop it); gen the owner it is. Then the flow NAPT made for it (mgtun_flow_opened). */
bool mg_wifi_tunnel_may_forward(uint32_t *gen);
void mg_wifi_tunnel_flow_opened(uint32_t gen, int flow);

/* The VM session (mg_wifi_link.c). */
void mg_wifi_link_kick(void);
bool mg_wifi_link_enabled(void);
/* The setup the running (or last) try started under (ops->setup_gen): the owner its session is for. */
uint32_t mg_wifi_link_gen(void);
