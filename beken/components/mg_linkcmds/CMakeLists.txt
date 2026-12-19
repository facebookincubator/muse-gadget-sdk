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

include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/mg_paths.cmake)
# The Home Link commands on the AI Toy (docs/linkcmds.md): what the open-source ESP32 Home Link does on the network,
# as Muse Gadget commands: ble.* (the BLE central beside the phone's link), device.discover (LAN discovery),
# display.* (pictures on the eyes from a URL or Muse's files), voice.configure. core/ is portable and host-tested
# (host/run.sh); core/lc_jpeg.c decodes the JPEGs.
set(srcs
	lc_bk.c lc_ble_bk.c lc_net_bk.c lc_eyes_bk.c lc_fetch_bk.c lc_trust.c
	core/lc_img.c core/lc_http.c core/lc_cmds.c core/lc_jpeg.c)
# ble.*: the ESP32 Home Link's xplat/ble_commands over lc_ble_bk.c's central.
# Lift this guard when tools/sdk_pins.sh moves to a corrected libbluetooth_host_dm_dual_ap.a.
if(CONFIG_MG_BLE_COMMANDS AND NOT CONFIG_MG_AUTOMATION)
	message(FATAL_ERROR
		"mg_linkcmds: ble.* (CONFIG_MG_BLE_COMMANDS) is bench-only: the vendor's prebuilt Bluetooth host archive "
		"(libbluetooth_host_dm_dual_ap.a) mishandles malformed replies from a connected device (a device lookup can "
		"write past its table), so a release build refuses it until tools/sdk_pins.sh moves to a corrected archive.")
endif()
if(CONFIG_MG_BLE_COMMANDS)
	list(APPEND srcs core/lc_ble.c ${MG_BLE_COMMANDS}/src/ble_commands.c)
endif()
# device.discover: the ESP32 Home Link's, built in place over the compat layer (lc_net_bk.c)
if(CONFIG_MG_HOME_TUNNEL)
	list(APPEND srcs ${MG_NET_DISCOVERY})
endif()
armino_component_register(SRCS "${srcs}" INCLUDE_DIRS include
	PRIV_INCLUDE_DIRS core ${MG_BLE_COMMANDS}/include ${MG_BEKEN}/components/muse_gadget/compat
	PRIV_REQUIRES bk_common bk_bluetooth bk_cli lwip_intf_v2_1 psa_mbedtls json mg_cmd mg_wifi muse_gadget aitoy_ui
		aitoy_storage)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format)
