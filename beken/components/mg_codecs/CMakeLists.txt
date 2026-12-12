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
# The BLE audio codecs shared with the other device SDKs, used in place:
# Google's libsbc (xplat/libsbc) and the fixed-point LC3 (xplat/lc3fx).
set(x ${MG_XPLAT})
set(srcs
	${x}/libsbc/src/sbc.c ${x}/libsbc/src/bits.c
	${x}/lc3fx/src/attdet.c ${x}/lc3fx/src/bits.c ${x}/lc3fx/src/bwdet.c ${x}/lc3fx/src/energy.c
	${x}/lc3fx/src/lc3.c ${x}/lc3fx/src/ltpf.c ${x}/lc3fx/src/mdct.c ${x}/lc3fx/src/plc.c
	${x}/lc3fx/src/sns.c ${x}/lc3fx/src/spec.c ${x}/lc3fx/src/tables.c ${x}/lc3fx/src/tns.c)
armino_component_register(SRCS "${srcs}"
	INCLUDE_DIRS ${x}/libsbc/include ${x}/lc3fx/include
	PRIV_INCLUDE_DIRS ${x}/libsbc/src ${x}/lc3fx/src)
target_compile_definitions(${COMPONENT_LIB} PUBLIC SBC_MAX_CHANNELS=1 SBC_WITH_4SB=0 SBC_SMALL_CRC=1 SBC_FAST_DCT=1
	LC3_DEC_LTPF=0 LC3_DT_MASK=8 LC3_SR_MASK=6 MG_WITH_LC3=1 MG_LC3_24K=0)
# Upstream code as it ships: libsbc trips a false maybe-uninitialized, and
# GCC 10 can't apply lc3fx's unroll pragmas to loops that may exit early.
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-function -Wno-maybe-uninitialized)
set_source_files_properties(${x}/lc3fx/src/sns.c PROPERTIES COMPILE_OPTIONS -Wno-error)
