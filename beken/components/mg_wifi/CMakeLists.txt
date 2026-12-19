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
# The gadget's Wi-Fi (docs/wifi.md): mg_wifi_bk.c drives the SDK's Wi-Fi API (the CP runs the radio), mg_wifi_muse.c
# the Muse account API over it, mg_wifi_link.c the gadget's own Noise session to its Muse VM (link/: WebSocket, the
# public noise_core used in place, the tunnel). core/ and link/ are portable and host-tested (host/run.sh).
armino_component_get_property(psa_dir psa_mbedtls COMPONENT_DIR)
get_filename_component(sdk_dir "${psa_dir}/../../.." ABSOLUTE)
# X25519 from HACL* (noise_core's src/X25519Hacl.c), compiled from the Everest copy the SDK ships with its CP's
# mbedTLS: the AP's mbedTLS profile has no Curve25519.
set(everest "${sdk_dir}/cp/components/tfm/tfm_mbedtls/mbedtls/3rdparty/everest")
foreach(f library/legacy/Hacl_Curve25519.c library/kremlib/FStar_UInt128_extracted.c
		library/kremlib/FStar_UInt64_FStar_UInt32_FStar_UInt16_FStar_UInt8.c include/everest/Hacl_Curve25519.h
		include/everest/kremlib.h)
	if(NOT EXISTS "${everest}/${f}")
		message(FATAL_ERROR "mg_wifi: no ${everest}/${f}: the SDK isn't the one tools/fetch_sdk.sh fetches")
	endif()
endforeach()
set(nc ${MG_NOISE}/src)
set(srcs
	mg_wifi_bk.c mg_wifi_muse.c mg_wifi_link.c mg_wifi_tunnel.c mg_wifi_tls.c mg_wifi_ca.c
	mg_wifi_lwip.c mg_wifi_lwip_hook.c core/mg_wifi_core.c core/mg_https_core.c core/mg_token_core.c
	link/mg_noise.cpp link/mg_link_core.c link/mg_link_session.c link/mg_link_carrier.c link/mg_tunnel_core.c
	${nc}/ClientSession.cpp ${nc}/InitiatorHandshake.cpp ${nc}/ServiceCodec.cpp ${nc}/Status.cpp
	${nc}/Transport.cpp ${nc}/TransportFrameCodec.cpp ${nc}/X25519Hacl.c
	# The SDK's own hkdf.c, unchanged: its mbedTLS profile defines MBEDTLS_HKDF_C but doesn't build the file.
	${psa_dir}/mbedtls/library/hkdf.c)
# The streaming GET serves the bench build's update by URL (components/mg_ota_wifi) only.
if(CONFIG_MG_AUTOMATION)
	list(APPEND srcs mg_wifi_https.c)
endif()
armino_component_register(SRCS "${srcs}"
	INCLUDE_DIRS include core
	PRIV_INCLUDE_DIRS link ${MG_NOISE}/include ${MG_PROTOCOLS}
	PRIV_REQUIRES bk_common bk_wifi bk_wifi_driver bk_netif bk_event lwip_intf_v2_1 psa_mbedtls json)
# printf formats checked here: the SDK turns the check off for every component
target_compile_options(${COMPONENT_LIB} PRIVATE -Wformat
	$<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics>)
set_source_files_properties(${nc}/X25519Hacl.c PROPERTIES
	INCLUDE_DIRECTORIES "${everest}/library;${everest}/include/everest;${everest}/include/everest/kremlib"
	# Generated (KreMLin) code: its unused helpers aren't ours to trim.
	COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-variable;-Wno-unused-parameter")
# Big state nothing DMA reads goes in PSRAM (MG_PSRAM_BSS): the AP's SRAM heap is what Wi-Fi sends from.
target_compile_definitions(${COMPONENT_LIB} PRIVATE "MG_PSRAM_BSS=__attribute__((section(\".psram.bss\")))")
# lwIP's received frames in PSRAM (mg_wifi_lwip.c): lwIP's heap calls come through mg_lwip_malloc().
armino_component_get_property(lwip_lib lwip_intf_v2_1 COMPONENT_LIB)
if(CONFIG_AIT1_LWIP_RX_PSRAM)
	target_compile_options(${lwip_lib} PRIVATE "-include" "${CMAKE_CURRENT_LIST_DIR}/include/mg_lwip_mem.h")
endif()
# lwIP's input check (mg_wifi_lwip_hook.c, include/mg_lwip_hook.h), in every build: ip4_input calls the hook first, and
# with CONFIG_IP_NAPT before NAPT, which reads a packet's TCP, UDP or ICMP header before lwIP checks it is there. The
# SDK's lwIP is checked for that hook, that order, and the call to NAPT's forward that the tunnel wraps.
armino_component_get_property(lwip_dir lwip_intf_v2_1 COMPONENT_DIR)
set(ip4_c "${lwip_dir}/lwip-2.1.2/src/core/ipv4/ip4.c")
set(hook_at -1)
set(napt_at -1)
set(fwd_at -1)
if(EXISTS "${ip4_c}")
	file(READ "${ip4_c}" ip4_src)
	string(FIND "${ip4_src}" "LWIP_HOOK_IP4_INPUT(p, inp)" hook_at)
	string(FIND "${ip4_src}" "ip_napt_recv(p, iphdr)" napt_at)
	string(FIND "${ip4_src}" "ip_napt_forward(p, iphdr, inp, netif)" fwd_at)
endif()
if(hook_at EQUAL -1)
	message(FATAL_ERROR "mg_wifi: ${ip4_c} doesn't call LWIP_HOOK_IP4_INPUT: the input check can't run there")
endif()
# SHELL: keeps this -include from being merged with the one above (CMake drops a repeated option)
target_compile_options(${lwip_lib} PRIVATE "SHELL:-include \"${CMAKE_CURRENT_LIST_DIR}/include/mg_lwip_hook.h\"")
if(CONFIG_IP_NAPT)
	if(NOT napt_at GREATER hook_at)
		message(FATAL_ERROR "mg_wifi: ${ip4_c} doesn't call LWIP_HOOK_IP4_INPUT before NAPT: the NAPT input check "
			"can't run there")
	endif()
	# NAPT's forward, wrapped (mg_wifi_lwip.c): ip4.c's call to ip4_napt.c's ip_napt_forward goes to the wrapper,
	# which binds what the tunnel sends and gets back to the gadget's owner. A wrap only reaches a call from another
	# object file: the call must be in ip4.c.
	if(fwd_at EQUAL -1)
		message(FATAL_ERROR "mg_wifi: ${ip4_c} doesn't call ip_napt_forward: the tunnel's owner binding can't run")
	endif()
	target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=ip_napt_forward")
endif()
# lwIP's input on the Wi-Fi driver task under the core lock (no message to the tcpip thread per frame). Defined for
# the whole build, not lwIP's library alone: the option takes a pool away (TCPIP_MSG_INPKT), so memp_t, memp_pools[]
# and lwip_stats are laid out by it in every unit that includes lwIP's headers (the SDK's bk_netif, bk_wifi, Wi-Fi
# driver and bk_cli among them), and each must index them as lwIP built them (mg_wifi_lwip.c checks its own).
if(CONFIG_AIT1_LWIP_CORE_INPUT)
	armino_build_set_property(COMPILE_DEFINITIONS "-DLWIP_TCPIP_CORE_LOCKING_INPUT=1" APPEND)
endif()
# Both need the driver's send entry (mg_wifi_lwip.c): a received PSRAM frame sent out again is copied to SRAM, and
# the driver task's own sends are queued without a message to itself.
if(CONFIG_AIT1_LWIP_RX_PSRAM OR CONFIG_AIT1_LWIP_CORE_INPUT)
	target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=wdrv_txdata_sender")
endif()
