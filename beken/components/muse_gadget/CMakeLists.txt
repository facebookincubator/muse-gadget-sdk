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
# The Muse Gadget layer on the BK7258: the BLE protocol core shared with the
# ESP32 SDK (esp32/components/muse_gadget_ble) and the device session
# (xplat/mg_device_session), used in place, plus this board's glue
# (mg_bk_*.c: GATT, advertising, Link setup, flash records, console, updates). mbedTLS checks the updates'
# signatures; MG_GEN_DIR (tools/build.sh) holds the build id and the signing key's public half.
set(c ${MG_BLE_CORE})
set(srcs
	mg_app.c mg_bk_board.c mg_bk_ble.c mg_bk_setup.c mg_bk_store.c mg_bk_console.c mg_bk_line.c mg_bk_safe_key.c mg_bk_token_proof.c
	mg_bk_battery.c mg_bk_smp.c mg_bk_ota.c mg_bk_link.c mg_bk_wifi.c
	${c}/mg_proto.c ${c}/mg_linkpol.c ${c}/mg_session.c ${c}/mg_ui.c ${c}/mg_queue.c ${c}/mg_route.c
	${c}/mg_codec.c ${c}/mg_play.c ${c}/mg_resample.c ${c}/mg_chain.c ${c}/mg_voice.c ${c}/mg_link_answer.c
	${c}/mg_lct.c ${c}/mg_lct_fmt.c ${c}/smp/mg_smp.c ${c}/smp/mg_smp_sha256.c
	${MG_VSTREAM}/muse_vstream.c
	${MG_DEVICE_SESSION}/src/mg_session_seal.c ${MG_DEVICE_SESSION}/src/mg_device_session.c)
armino_component_register(SRCS "${srcs}" INCLUDE_DIRS include ${c}/include ${MG_PROTOCOLS}
	PRIV_INCLUDE_DIRS ${MG_CORE_INCS} $ENV{MG_GEN_DIR}
	PRIV_REQUIRES bk_common bk_bluetooth bk_cli mg_codecs mg_setup mg_wifi aitoy_ui bk_batt_monitor zlib lwip_intf_v2_1
	psa_mbedtls)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-function -Wno-format -Wno-unused-variable)
# The Nordic UART log mirror sees every log line (mg_bk_ble.c __wrap_bk_printf_ext).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=bk_printf_ext")
