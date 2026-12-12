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
# Updates by URL over Wi-Fi, a bench build word (`ota.url`, docs/wifi.md): the update file downloaded over the
# gadget's own Wi-Fi (components/mg_wifi) into the same update engine as the Bluetooth updates
# (muse_gadget/mg_bk_ota.c). A release build has only the word's answer. core/ is portable and host-tested
# (host/run.sh).
set(srcs mg_ota_wifi.c)
if(CONFIG_MG_AUTOMATION)
	list(APPEND srcs core/mgo_env.c core/mgo_update.c)
endif()
armino_component_register(SRCS "${srcs}"
	PRIV_INCLUDE_DIRS core ${MG_CORE_INCS}
	PRIV_REQUIRES bk_common bk_cli json muse_gadget mg_wifi mg_setup mg_codecs)
# printf formats checked here: the SDK turns the check off for every component
target_compile_options(${COMPONENT_LIB} PRIVATE -Wformat)
# Big state nothing DMA reads goes in PSRAM (MG_PSRAM_BSS): the AP's SRAM heap is what Wi-Fi sends from.
target_compile_definitions(${COMPONENT_LIB} PRIVATE "MG_PSRAM_BSS=__attribute__((section(\".psram.bss\")))")
