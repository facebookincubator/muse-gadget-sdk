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
# Chat and voice notes over the gadget's own VM session (docs/wifi.md): core/ is portable and host-tested
# (host/run.sh); mg_chat_bk.c runs it on the command path's daemon requests (components/mg_cmd).
armino_component_register(SRCS mg_chat_bk.c core/mgch_core.c
	INCLUDE_DIRS include
	PRIV_INCLUDE_DIRS core ${MG_PROTOCOLS}
	PRIV_REQUIRES bk_common bk_cli json mg_cmd muse_gadget aitoy_ui)
# printf formats checked here: the SDK turns the check off for every component
target_compile_options(${COMPONENT_LIB} PRIVATE -Wformat)
# Big state nothing DMA reads goes in PSRAM (MG_PSRAM_BSS): the AP's SRAM heap is what Wi-Fi sends from.
target_compile_definitions(${COMPONENT_LIB} PRIVATE "MG_PSRAM_BSS=__attribute__((section(\".psram.bss\")))")
