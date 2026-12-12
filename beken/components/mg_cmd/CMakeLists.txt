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
# Muse commands over the BLE device session (link.register / link.invoke through the Muse app) or the gadget's own
# Wi-Fi (components/mg_wifi): the portable core (core/, host-tested: host/run.sh) and its BK7258 glue (mg_cmd_bk.c). Other components add commands
# with mg_bk_cmd_register() (include/mg_bk_cmd.h, docs/camera.md).
armino_component_register(SRCS mg_cmd_bk.c core/mgc_core.c core/mgc_wire.c core/mgc_json.c
	INCLUDE_DIRS include core
	PRIV_INCLUDE_DIRS ${MG_CORE_INCS}
	REQUIRES json
	PRIV_REQUIRES bk_common bk_cli muse_gadget mg_setup mg_codecs mg_wifi)
# printf formats checked here: the SDK turns the check off for every component
target_compile_options(${COMPONENT_LIB} PRIVATE -Wformat)
# The SDK's cJSON with the ESP32 SDK's nesting limit, 16 instead of its 1000: it recurses once per nested array or
# object, and JSON from outside (the VM, Muse's API, chat) is parsed on small task stacks. cJSON.h takes the define
# (#ifndef); the SDK's files stay unchanged. core/mgc_json.h refuses the same before the parse, with its own log line.
# Its sprintf goes to mgc_cjson_sprintf (core/mgc_json.c), bounded to print_number's buffer: the SDK's printf prints a
# number past 1e99 in up to 34 characters, which then fails the print instead of overrunning that buffer.
armino_component_get_property(json_lib json COMPONENT_LIB)
target_compile_definitions(${json_lib} PRIVATE CJSON_NESTING_LIMIT=16 sprintf=mgc_cjson_sprintf)
# Big state in PSRAM (MG_PSRAM_BSS: the AP's SRAM goes to what DMA reads and to the CP; docs/wifi.md "Throughput").
target_compile_definitions(${COMPONENT_LIB} PRIVATE "MG_PSRAM_BSS=__attribute__((section(\".psram.bss\")))")
