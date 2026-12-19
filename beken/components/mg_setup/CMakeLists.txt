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
# Muse Link setup: the portable core shared with the other device SDKs
# (xplat/mg_link_setup), used in place, with its builtin crypto (P-256 on
# micro-ecc, AES-GCM, SHA-256) and the two-slot flash store.
set(ls ${MG_LINK_SETUP})
set(srcs ${ls}/src/mg_link_setup.c ${ls}/src/mgls_util.c ${ls}/src/mgls_store.c ${ls}/src/mg_token_proof.c
	${ls}/src/crypto/mgls_crypto_builtin.c ${ls}/src/crypto/mgls_uecc.c)
armino_component_register(SRCS "${srcs}"
	INCLUDE_DIRS ${ls}/include ${MG_PROTOCOLS}
	PRIV_INCLUDE_DIRS ${ls}/src ${ls}/src/crypto)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -std=gnu99)
# The Wi-Fi step (the gadget joins Wi-Fi itself). Public: it changes the core's structs.
target_compile_definitions(${COMPONENT_LIB} PUBLIC MGLS_ENABLE_WIFI=1)
# Bench builds take the console's pair.confirm (mgls_simulated_press, MGLS_RELEASE 0); a release build
# can't. Public: the define changes the header, so every user sees the same.
if(CONFIG_MG_AUTOMATION)
	target_compile_definitions(${COMPONENT_LIB} PUBLIC MGLS_ENABLE_SIMULATED_PRESS=1)
endif()
