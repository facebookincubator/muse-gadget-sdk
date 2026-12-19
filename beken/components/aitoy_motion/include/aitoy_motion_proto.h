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

/* The motion component's protocol hook for mg_bk_ble.c (needs mg_proto.h first): before mg_proto_init, it lists the
 * vibration motor (haptics_enabled, the ptt_buzz settings, haptics_actuator, haptic_play / haptic_stop) and the
 * app's power_off. Nothing in SAFE mode. */
#pragma once

void aitoy_motion_proto(mg_proto_config_t *cfg, mg_proto_ops_t *ops);
/* From the disconnect event, mg_lock held, right after mg_proto_disconnect: a client's haptic pattern stops with its
 * link (the ESP32's mg_ble.c does the same), before another central can connect. */
void aitoy_haptics_link_drop(void);
