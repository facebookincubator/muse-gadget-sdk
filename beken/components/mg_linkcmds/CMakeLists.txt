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
	core/lc_ble_cmds.c core/lc_disc.c core/lc_img.c core/lc_http.c core/lc_cmds.c core/lc_jpeg.c)
armino_component_register(SRCS "${srcs}" INCLUDE_DIRS include
	PRIV_INCLUDE_DIRS core
	PRIV_REQUIRES bk_common bk_bluetooth bk_cli lwip_intf_v2_1 psa_mbedtls json mg_cmd mg_wifi muse_gadget aitoy_ui
		aitoy_storage)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format)
