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
# The AI Toy's vibration motor, accelerometer, status LEDs and power off (docs/motion.md): the board files,
# the portable core (core/, host-checked by host/run.sh) and the haptics core they drive (the BLE core's
# haptics/, built in place from esp32/components/muse_gadget_ble).
set(srcs
	aitoy_motion.c aitoy_haptics.c aitoy_gsensor.c aitoy_leds.c aitoy_power.c aitoy_motion_cmd.c
	core/aitoy_motion_core.c
	${MG_BLE_CORE}/haptics/mg_haptics.c ${MG_BLE_CORE}/haptics/mg_haptic_test.c)
# mg_proto.h, mg_ble_priv.h and mg_bk_priv.h are muse_gadget's private headers: read with its include dirs, so
# mg_proto_t has its layout (as aitoy_audio does).
armino_component_register(SRCS "${srcs}" INCLUDE_DIRS include
	PRIV_INCLUDE_DIRS . core ${MG_CORE_INCS}
	PRIV_REQUIRES bk_common bk_cli driver muse_gadget mg_codecs aitoy_ui mg_cmd json)
target_compile_definitions(${COMPONENT_LIB} PRIVATE MGH_MGCOMMANDS_H="mgcommands.h")
