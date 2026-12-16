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

/* Forced into lwIP's own sources in every build (components/mg_wifi/CMakeLists.txt): ip4_input's input hook, which it
 * calls first (before NAPT, with CONFIG_IP_NAPT), is mg_wifi_lwip_hook.c's check. */
#pragma once
struct pbuf;
struct netif;
int mg_lwip_ip4_input(struct pbuf *p, struct netif *inp);
#define LWIP_HOOK_IP4_INPUT(p, inp) mg_lwip_ip4_input((p), (inp))
