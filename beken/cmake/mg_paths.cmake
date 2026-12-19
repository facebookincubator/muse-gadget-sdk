# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# The code this firmware shares with the other device SDKs, used in place
# from this repository (never copied into beken/).
get_filename_component(MG_REPO "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(MG_PROTOCOLS ${MG_REPO}/protocols)
set(MG_BLE_CORE ${MG_REPO}/esp32/components/muse_gadget_ble)
set(MG_LINK_SETUP ${MG_REPO}/xplat/mg_link_setup)
set(MG_DEVICE_SESSION ${MG_REPO}/xplat/mg_device_session)
set(MG_RNG ${MG_REPO}/xplat/mg_rng)
set(MG_NOISE ${MG_REPO}/esp32/components/noise_core)
set(MG_VSTREAM ${MG_REPO}/esp32/components/muse_vstream)
set(MG_XPLAT ${MG_REPO}/xplat)
set(MG_BLE_COMMANDS ${MG_XPLAT}/ble_commands)
# The ESP32 Home Link's device.discover (lwIP sockets and ARP), over the compat layer below and wifi_mgr's two
# calls (components/mg_linkcmds/lc_net_bk.c).
set(MG_NET_DISCOVERY ${MG_REPO}/esp32/main/net_discovery.c)
set(MG_BEKEN ${MG_REPO}/beken)

# The BLE core's headers, as every component that reads mg_proto.h or
# mg_play.h needs them: compat/ maps the ESP-IDF names the core uses
# (esp_log.h, esp_timer.h, heap_caps, FreeRTOS) onto Armino. The core's
# build options are its MG_* defaults (mg_config.h), with LC3 on from
# mg_codecs' public definitions, so every reader sees the same layouts.
set(MG_CORE_INCS
	${MG_BEKEN}/components/muse_gadget
	${MG_BEKEN}/components/muse_gadget/compat
	${MG_BLE_CORE} ${MG_BLE_CORE}/include ${MG_BLE_CORE}/smp ${MG_BLE_CORE}/haptics ${MG_BLE_CORE}/seal
	${MG_VSTREAM}/include ${MG_PROTOCOLS} ${MG_DEVICE_SESSION}/include)
