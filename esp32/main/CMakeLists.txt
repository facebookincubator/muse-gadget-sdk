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

set(GADGET_SRCS
    "main.c"
    "app.c"
    "ble_server.c"
    "ble_basic.c"
    "ble_central.c"
    "ble_client.c"
    "ble_commands_task.c"
    "ble_coex.c"
    "pipeline_bench.cpp"
    "ghash32.c"
    "fast_gcm.c"
    "wifi_mgr.c"
    "wifi_known.c"
    "identity.c"
    "token_fp.c"
    "config_store.c"
    "device_key.c"
    "owner_data.c"
    "vm_api.c"
    "diagnostic_log.c"
    "link_events.c"
    "link_probe.c"
    "stack_monitor.c"
    "bug_report.c"
    "ota.c"
    "image_fetch.c"
    "session_image.c"
    "mg_face.c"
    "mg_face_core.c"
    "mg_face_jpeg.c"
    "session_image_core.c"
    "daily_wake.c"
    "daily_wake_core.c"
    "../avatar/happy_anim.c"
    "pixel_font.c"
    "button.c"
    "tunnel_netif.c"
    "tunnel_relay.c"
    "net_discovery.c"
    "noise_control.cpp"
    "noise_tunnel.cpp"
    "link_pairing.c"
    "pairing_signer_policy.c"
    "pairing_transcript.c"
    "factory_test.c"
)

if(CONFIG_GADGET_SDK_TOKEN_CONSOLE)
    list(APPEND GADGET_SRCS "sdk_token_console.c")
endif()

# The ble.* commands, shared with the other firmwares (xplat/ble_commands).
if(CONFIG_HOMEHUB_BLE_COMMANDS)
    list(APPEND GADGET_SRCS "../../xplat/ble_commands/src/ble_commands.c")
endif()

if(CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE)
    list(APPEND GADGET_SRCS "pair_confirm_console.c")
endif()

set(GADGET_REQUIRES
    muse_wakeword   # empty unless MUSE_WAKEWORD_ENABLE (wake_word.c)
    nvs_flash
    network_proxy
    muse_server_trust   # the certificates Muse's servers must chain to
    muse_restart
    log_tee   # the support log's lines (diagnostic_log.c)
    secure_random
    esp_wifi
    esp_event
    esp_netif
    esp_http_client
    app_update
    bootloader_support   # otadata entries (commit_pending_image)
    esp_app_format
    esp-tls
    noise_core
    noise_device_key_auth
    product_info
    bt
    esp_psram
    esp_coex
    driver
    esp_adc
    esp_driver_gpio
    esp_driver_i2c
    esp_driver_ledc
    esp_driver_spi
    esp_driver_uart
    esp_driver_usb_serial_jtag
    esp_lcd
    lwip
    mbedtls
    efuse
    muse
    muse_gadget_ble
    muse_image_id
    # WebAssembly apps (CONFIG_MUSE_WASM_APPS); without them it builds nothing.
    muse_apps
    # The M5Stack CoreMatrix's board support; it builds nothing on other boards.
    m5stack_corematrix
    # The voice board's. Requirements are resolved before the configuration
    # is loaded, so this is unconditional; unused code is not linked.
    esp_driver_i2s
    esp_driver_pcnt
)

if(CONFIG_MUSE_AVATAR_SYNC)
    list(APPEND GADGET_SRCS "avatar_sync.c")
endif()
if(CONFIG_MUSE_PIXEL_AVATAR)
    list(APPEND GADGET_SRCS "pixel_avatar.c")
endif()

# A product component can add control commands, not replace the shared OTA
# engine or setup/rollback integration. Validate the complete selection during
# early requirements expansion too, before component registration returns.
idf_build_get_property(control_component PRODUCT_CONTROL_COMPONENT)
idf_build_get_property(control_header PRODUCT_CONTROL_EXTENSION_HEADER)
idf_build_get_property(control_impl PRODUCT_CONTROL_EXTENSION_IMPL)
if(control_component OR control_header OR control_impl)
    if(NOT control_component OR NOT control_header OR NOT control_impl)
        message(FATAL_ERROR "Product control extension requires COMPONENT, HEADER and IMPL together")
    endif()
    if(NOT control_component MATCHES "^[A-Za-z0-9_]+$" OR control_component STREQUAL "main")
        message(FATAL_ERROR "PRODUCT_CONTROL_COMPONENT must name one external component")
    endif()
    list(APPEND GADGET_REQUIRES ${control_component})
endif()

# E-paper has its own status screen in place of led_status.c, with
# a per-panel driver behind epd_panel.h; so does a 16x16 LED matrix, which
# the board supplies as an esp_lcd panel.
if(CONFIG_HOMEHUB_LED_MATRIX)
    list(APPEND GADGET_SRCS "matrix_status.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C)
    list(APPEND GADGET_SRCS "boards/olighker-esp32-aio-01-epd420-4c-muse/status.c"
                           "boards/olighker-esp32-aio-01-epd420-4c-muse/jd79668.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179)
    list(APPEND GADGET_SRCS "epaper_status.c" "epd_uc8179.c" "reterminal_battery.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_SPECTRA6)
    list(APPEND GADGET_SRCS "epaper_status.c" "epd_spectra6.c" "reterminal_battery.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951)
    list(APPEND GADGET_SRCS "epaper_status.c" "epd_it8951.c" "reterminal_battery.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_STICKY_SSD1677)
    list(APPEND GADGET_SRCS "epaper_status.c" "epd_ssd1677.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_WAVESHARE_SSD1681)
    list(APPEND GADGET_SRCS "epaper_status.c" "epd_ssd1681.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_WAVESHARE_EPD154G)
    list(APPEND GADGET_SRCS "epaper_status.c" "epd_154g.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_XVF3800)
    list(APPEND GADGET_SRCS "led_status.c" "xvf3800.c")
else()
    list(APPEND GADGET_SRCS "led_status.c")
endif()

if(CONFIG_MUSE_ENABLED)
    list(APPEND GADGET_SRCS "muse_glue.c")
endif()

# A product component can implement error_report.h in place of
# error_report.c (docs/product-integration.md).
idf_build_get_property(error_report_component PRODUCT_ERROR_REPORT_COMPONENT)
if(error_report_component)
    if(NOT error_report_component MATCHES "^[A-Za-z0-9_]+$" OR error_report_component STREQUAL "main")
        message(FATAL_ERROR "PRODUCT_ERROR_REPORT_COMPONENT must name one external component")
    endif()
    list(APPEND GADGET_REQUIRES ${error_report_component})
# Just before ota.c: libmain's objects link in this order (main.c pulls this
# one in), so ota.c's retained OTA boot request links after the crash record and
# does not move it. An image that an OTA or rollback moves to reads the record
# at the address the last one wrote it.
elseif(CONFIG_HOMEHUB_ERROR_REPORT)
    list(FIND GADGET_SRCS "ota.c" ota_index)
    list(INSERT GADGET_SRCS ${ota_index} "error_report.c")
endif()

if(CONFIG_MUSE_GADGET_BLE_AUDIO)
    list(APPEND GADGET_SRCS "mg_glue.c")
endif()

if(CONFIG_MUSE_GATT_DBHASH)
    list(APPEND GADGET_SRCS "gatt_dbhash.c" "gatt_dbhash_core.c")
endif()

# image_fetch.c: the P4 has no JPEG decoder in ROM, so it uses the peripheral.
# Kconfig is not loaded yet when requirements expand.
if(IDF_TARGET STREQUAL "esp32p4")
    list(APPEND GADGET_REQUIRES esp_driver_jpeg)
endif()

if(CONFIG_HOMEHUB_LED_BACKEND_DEVKIT_GPIO27 OR CONFIG_HOMEHUB_LED_BACKEND_VOICE_RING OR CONFIG_HOMEHUB_LED_BACKEND_RESPEAKER_LITE OR CONFIG_HOMEHUB_LED_BACKEND_SATELLITE1)
    list(APPEND GADGET_REQUIRES led_strip)
endif()

if(CONFIG_HOMEHUB_LED_BACKEND_CYD_ILI9341)
    list(APPEND GADGET_REQUIRES esp_lcd_ili9341)
endif()

if(CONFIG_HOMEHUB_LED_BACKEND_WAVESHARE_S3_ST7796)
    list(APPEND GADGET_REQUIRES esp_lcd_st7796)
endif()

if(CONFIG_HOMEHUB_SENSECAP_SENSORS)
    list(APPEND GADGET_SRCS "sensecap_sensors.c")
endif()
if(CONFIG_HOMEHUB_RETERMINAL_SHT4X)
    list(APPEND GADGET_SRCS "reterminal_sht4x.c")
endif()
if(CONFIG_HOMEHUB_WAVESHARE_154G_SHTC3)
    list(APPEND GADGET_SRCS "waveshare_154g_shtc3.c")
endif()

if(CONFIG_HOMEHUB_VOICE)
    list(APPEND GADGET_SRCS
        "voice.c"
        "voice_muse_chat.c"
        "voice_player.c"
    )
    include("voice_board_select.cmake")
    if(CONFIG_MUSE_WAKEWORD_ENABLE AND NOT CONFIG_MUSE_ENABLED)
        # "Hey Muse" on the Link voice path: the runner and session helpers
        # come from components/muse_wakeword (it registers empty when the
        # wake word is off, so the requirement below is always safe).
        list(APPEND GADGET_SRCS "wake_word.c")
    endif()
endif()

idf_component_register(
    SRCS ${GADGET_SRCS}
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "../avatar" "../../xplat/ble_commands/include"
    REQUIRES ${GADGET_REQUIRES}
)

if(CONFIG_MUSE_WIFI_PORTAL)
    target_sources(${COMPONENT_LIB} PRIVATE "wifi_portal.c" "portal_wire.c" "portal_server.c")
    target_add_binary_data(${COMPONENT_LIB} "wifi_portal.html" TEXT)
endif()

# Apply only to main; the selected component exports the include directories.
if(control_component)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        "PRODUCT_CONTROL_EXTENSION_HEADER=\"${control_header}\""
        "PRODUCT_CONTROL_EXTENSION_IMPL=\"${control_impl}\"")
endif()

# device.guide's Markdown, embedded as muse_device_guide_md (NUL-terminated).
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/device_guide.cmake")
idf_build_get_property(gadget_project_dir PROJECT_DIR)
muse_device_guide_assemble("${CMAKE_CURRENT_BINARY_DIR}/muse_device_guide.md" "${gadget_project_dir}")
target_add_binary_data(${COMPONENT_LIB} "${CMAKE_CURRENT_BINARY_DIR}/muse_device_guide.md" TEXT)
if(CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C)
    target_add_binary_data(${COMPONENT_LIB}
        "boards/olighker-esp32-aio-01-epd420-4c-muse/epd420_cjk.bin" BINARY)
endif()

# One global TJpgDec per image, the ROM's, for everything built against
# rom/tjpgd.h: checked from here, so a product's build is checked too, at
# configure time and on the linked image (cmake/rom_tjpgd.cmake).
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/rom_tjpgd.cmake")

# A peer must not be able to resize an established TCP connection below the
# output already queued for it: lwIP asserts in its writer and the chip
# reboots (lwip_hooks/tcp_resize_guard.h, tests/test_lwip_tcp_options.py).
# Every build with lwIP gets the hook; the tunnel's hooks below join it in
# lwip_hooks/gadget_hooks.h.
idf_component_get_property(lwip_lib lwip COMPONENT_LIB)
target_include_directories(${lwip_lib} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/lwip_hooks")
target_compile_definitions(${lwip_lib} PRIVATE "ESP_IDF_LWIP_HOOK_FILENAME=\"gadget_hooks.h\"")

# Two of lwIP's compile-time defaults and an input check, for the tunnel.
# ESP-IDF has no option for these, so they're compiled into its lwIP; that
# leans on its sources, so each applies on ESP-IDF v6.0.x only, while lwIP
# still lets it be overridden (or still calls the input hook before NAPT).
# Elsewhere the build warns and lwIP keeps its own.
if(CONFIG_HOMEHUB_TUNNEL)
    set(lwip_inc "${IDF_PATH}/components/lwip/lwip/src/include/lwip")
    set(idf_ver "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}")
    set(napt_udp_default "")
    set(arp_table_default "")
    set(napt_input_hook "")
    if(NOT idf_ver VERSION_LESS 6.0 AND idf_ver VERSION_LESS 6.1)
        if(EXISTS "${lwip_inc}/lwip_napt.h")
            file(STRINGS "${lwip_inc}/lwip_napt.h" napt_udp_default
                 REGEX "^#ifndef IP_NAPT_TIMEOUT_MS_UDP")
        endif()
        if(EXISTS "${lwip_inc}/opt.h")
            file(STRINGS "${lwip_inc}/opt.h" arp_table_default
                 REGEX "^#if !defined ARP_TABLE_SIZE")
        endif()
        set(ip4_c "${IDF_PATH}/components/lwip/lwip/src/core/ipv4/ip4.c")
        if(EXISTS "${ip4_c}")
            file(READ "${ip4_c}" ip4_src)
            string(FIND "${ip4_src}" "LWIP_HOOK_IP4_INPUT(p, inp)" hook_at)
            string(FIND "${ip4_src}" "ip_napt_recv(p, iphdr)" napt_at)
            if(hook_at GREATER -1 AND napt_at GREATER hook_at)
                set(napt_input_hook TRUE)
            endif()
        endif()
    endif()
    # NAPT keeps idle UDP mappings for IP_NAPT_TIMEOUT_MS_UDP, 2 s unless
    # defined; only ip4_napt.c reads it. A live mapping is what lets a short
    # packet reach NAPT's rewrite, so the longer time comes only with the
    # input check below.
    if(napt_udp_default AND napt_input_hook)
        math(EXPR napt_udp_ms "${CONFIG_HOMEHUB_TUNNEL_UDP_IDLE_S} * 1000")
        target_compile_definitions(${lwip_lib} PRIVATE "IP_NAPT_TIMEOUT_MS_UDP=${napt_udp_ms}")
    elseif(NOT CMAKE_BUILD_EARLY_EXPANSION)
        message(WARNING "HOMEHUB_TUNNEL_UDP_IDLE_S needs ESP-IDF v6.0.x's lwIP and the NAPT "
                        "input check (this is v${idf_ver}): NAPT keeps lwIP's 2 s for idle UDP")
    endif()
    # 64 ARP entries, not lwIP's 10 (24 bytes each): device.discover's sweep
    # reads replies from the table, and a full one overwrites replies not yet
    # read (entries age in whole seconds). NAPT to many LAN hosts re-resolves
    # less too. Below 0x80, so struct netif keeps its layout; main reads the
    # table (net_discovery.c), so it gets the same size.
    if(arp_table_default)
        target_compile_definitions(${lwip_lib} PRIVATE "ARP_TABLE_SIZE=64")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE "ARP_TABLE_SIZE=64")
    elseif(NOT CMAKE_BUILD_EARLY_EXPANSION)
        message(WARNING "The 64-entry ARP table is checked on ESP-IDF v6.0.x only "
                        "(this is v${idf_ver}): device.discover's ARP sweep may miss replies")
    endif()
    # NAPT rewrites a packet to the station before lwIP checks its TCP, UDP or
    # ICMP header is there, and lwIP routes LAN packets for the tunnel's subnet
    # to the VM; lwip_hooks/tunnel_napt_guard.h drops both first, from the
    # input hook lwIP calls before NAPT, with TCP for a TCP forward from outside
    # the home network.
    if(napt_input_hook)
        target_compile_definitions(${lwip_lib} PRIVATE "HOMEHUB_LWIP_NAPT_GUARD=1")
        # TCP forwards wait for it (tunnel_relay.c).
        target_compile_definitions(${COMPONENT_LIB} PRIVATE "HOMEHUB_NAPT_INPUT_GUARD=1")
    elseif(NOT CMAKE_BUILD_EARLY_EXPANSION)
        message(WARNING "The NAPT input check is verified on ESP-IDF v6.0.x only "
                        "(this is v${idf_ver}): short packets to the station reach NAPT unchecked, "
                        "LAN packets for the tunnel's subnet reach the VM, and idle UDP keeps 2 s")
    endif()
endif()

# fast_gcm.c takes over ESP-IDF's one-shot AES-GCM entry points (PSA's AES-GCM
# driver calls them across archives, so the linker can redirect them).
if(CONFIG_HOMEHUB_FAST_GCM)
    # -u pulls fast_gcm.o out of libmain: nothing else in main references it,
    # and the references the wrap creates come from later archives.
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=esp_aes_gcm_crypt_and_tag"
        "-Wl,--wrap=esp_aes_gcm_auth_decrypt"
        "-Wl,-u,__wrap_esp_aes_gcm_crypt_and_tag"
        "-Wl,-u,__wrap_esp_aes_gcm_auth_decrypt")
endif()

# error_report.c records the fault in retained RAM before ESP-IDF's panic
# handler prints and resets.
if(CONFIG_HOMEHUB_ERROR_REPORT)
    # error_report.c, or the product's PRODUCT_ERROR_REPORT_COMPONENT, notes the
    # fault from muse_restart's panic wrapper (muse_crashrec_panic_hook): a
    # second --wrap=esp_panic_handler would define the wrapper twice.
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,-u,muse_crashrec_panic_hook")
endif()

# ble_coex.c sits between the BLE controller and the coexistence scheduler
# (both in prebuilt archives, so the linker can redirect the calls).
if(CONFIG_HOMEHUB_BLE_COEX)
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=coex_schm_status_bit_set"
        "-Wl,--wrap=coex_schm_status_bit_clear"
        "-Wl,-u,__wrap_coex_schm_status_bit_set"
        "-Wl,-u,__wrap_coex_schm_status_bit_clear")
endif()

if(CONFIG_MUSE_AVATAR_SYNC)
    target_sources(${COMPONENT_LIB} PRIVATE "avatar_webp.c" "avatar_identity.c" "avatar_cache.c" "avatar_files.c" "avatar_request.c")
    if(CONFIG_MUSE_AVATAR_ANIMATIONS)
        target_sources(${COMPONENT_LIB} PRIVATE "avatar_clip_refs.c" "avatar_motion_console.c")
    endif()
    include("${CMAKE_CURRENT_LIST_DIR}/../cmake/avatar_webp.cmake")
    muse_avatar_add_webp(${COMPONENT_LIB})
    idf_component_get_property(avatar_littlefs joltwallet__littlefs COMPONENT_LIB)
    target_link_libraries(${COMPONENT_LIB} PRIVATE ${avatar_littlefs})
elseif(CONFIG_MUSE_PIXEL_AVATAR)
    # The avatar face's pixel pack (pixel_avatar.c) keeps its pack on "files".
    target_sources(${COMPONENT_LIB} PRIVATE "avatar_files.c")
    idf_component_get_property(avatar_littlefs joltwallet__littlefs COMPONENT_LIB)
    target_link_libraries(${COMPONENT_LIB} PRIVATE ${avatar_littlefs})
endif()
