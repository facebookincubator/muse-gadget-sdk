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

# Shared build-profile checks. Include after project().
set(GADGET_CONFIG_REGEN_HINT
    "Generated sdkconfig values override newer defaults; regenerate the active isolated profile configuration.")

string(LENGTH "${CONFIG_MUSE_DEVICE_MODEL_ID}" model_id_len)
if(NOT CONFIG_MUSE_DEVICE_MODEL_ID MATCHES "^[a-z0-9-]+$" OR model_id_len GREATER 64)
    message(FATAL_ERROR
        "CONFIG_MUSE_DEVICE_MODEL_ID \"${CONFIG_MUSE_DEVICE_MODEL_ID}\" must be 1 to 64 lowercase letters, digits and hyphens.")
endif()
# Printable ASCII without " or \, so link.register's JSON never escapes it
# and its size test can count the name at its maximum.
string(LENGTH "${CONFIG_MUSE_DEVICE_MODEL_NAME}" model_name_len)
string(FIND "${CONFIG_MUSE_DEVICE_MODEL_NAME}" "\"" model_name_quote)
string(FIND "${CONFIG_MUSE_DEVICE_MODEL_NAME}" "\\" model_name_backslash)
if(model_name_len GREATER 128 OR NOT CONFIG_MUSE_DEVICE_MODEL_NAME MATCHES "^[ -~]+$" OR
   NOT model_name_quote EQUAL -1 OR NOT model_name_backslash EQUAL -1)
    message(FATAL_ERROR
        "CONFIG_MUSE_DEVICE_MODEL_NAME must be 1 to 128 printable ASCII characters, without \" or \\.")
endif()

if(NOT CONFIG_CJSON_NESTING_LIMIT EQUAL 16)
    message(FATAL_ERROR
        "ESP32 Device SDK requires cJSON nesting limit 16. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# Old generated profiles retain 64 KiB TCP buffers and can exhaust the DMA heap
# during tunnel bursts even when sdkconfig.defaults has been updated.
# TCP limits: the no-PSRAM Cardputer and AI Passport have no tunnel and use
# 5760-byte windows.
# The C5 may use up to 96 KiB (sdkconfig.defaults.esp32c5), and only with the
# setup that was measured: PSRAM with lwIP and Wi-Fi buffers preferring it, a
# receive path that takes a whole window (at least 64 dynamic RX buffers and a
# 64-entry TCP receive mailbox up to 64 KiB; past that, window scaling, PSRAM
# required at boot and at least 96 of each) and a bounded out-of-order queue
# (1 to 12 segments; 0 means unlimited). Without window scaling ESP-IDF caps
# the mailbox at 64 and drops a larger value back to its default of 6.
# The data-path bench (CONFIG_HOMEHUB_PIPELINE_BENCH, never shipped) may try
# any window.
if((NOT CONFIG_LWIP_TCP_SND_BUF_DEFAULT EQUAL 16384 OR
    NOT CONFIG_LWIP_TCP_WND_DEFAULT EQUAL 16384) AND
   NOT CONFIG_HOMEHUB_PIPELINE_BENCH AND
   NOT (CONFIG_IDF_TARGET_ESP32C5 AND CONFIG_SPIRAM AND CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP AND
        CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS GREATER 0 AND
        CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS LESS_EQUAL 12 AND
        CONFIG_LWIP_TCP_SND_BUF_DEFAULT GREATER_EQUAL 16384 AND
        CONFIG_LWIP_TCP_WND_DEFAULT GREATER_EQUAL 16384 AND
        ((CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM GREATER_EQUAL 64 AND
          CONFIG_LWIP_TCP_RECVMBOX_SIZE GREATER_EQUAL 64 AND
          CONFIG_LWIP_TCP_SND_BUF_DEFAULT LESS_EQUAL 65535 AND
          CONFIG_LWIP_TCP_WND_DEFAULT LESS_EQUAL 65535) OR
         (CONFIG_LWIP_WND_SCALE AND NOT CONFIG_SPIRAM_IGNORE_NOTFOUND AND
          CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM GREATER_EQUAL 96 AND
          CONFIG_LWIP_TCP_RECVMBOX_SIZE GREATER_EQUAL 96 AND
          CONFIG_LWIP_TCP_SND_BUF_DEFAULT LESS_EQUAL 98304 AND
          CONFIG_LWIP_TCP_WND_DEFAULT LESS_EQUAL 98304))) AND
   NOT ((CONFIG_MUSE_BOARD_M5STACK_CARDPUTER_ADV OR CONFIG_MUSE_BOARD_M5STACK_CARDPUTER_V11 OR CONFIG_MUSE_BOARD_AI_PASSPORT) AND NOT CONFIG_SPIRAM AND
        NOT CONFIG_HOMEHUB_TUNNEL AND CONFIG_LWIP_TCP_SND_BUF_DEFAULT EQUAL 5760 AND
        CONFIG_LWIP_TCP_WND_DEFAULT EQUAL 5760))
    message(FATAL_ERROR
        "ESP32 Device SDK requires TCP send buffer and receive window 16384 (up to 65535 on the C5 with PSRAM, CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP, 64+ dynamic RX buffers, a 64+ entry TCP receive mailbox and 1-12 out-of-order segments, or up to 98304 as in sdkconfig.defaults.esp32c5, adding window scaling, PSRAM required at boot, 96+ dynamic RX buffers and a 96+ entry mailbox; 5760 on the no-tunnel Cardputer ADV, Cardputer v1.1 and AI Passport) for DMA headroom. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# A generated sdkconfig from before keeps lwIP's 1440-byte MSS, whose uploads
# stall on paths narrower than 1480 bytes (sdkconfig.defaults).
if(CONFIG_LWIP_TCP_MSS GREATER 1200 AND NOT CONFIG_HOMEHUB_PIPELINE_BENCH)
    message(FATAL_ERROR
        "ESP32 Device SDK requires a TCP MSS of at most 1200. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# Both watchdogs on in every BLE gadget profile (the overlays that turn on
# CONFIG_MUSE_GADGET_BLE_AUDIO): a generated sdkconfig from before keeps them
# off, so a rebuild in an old build directory would ship a gadget that stays
# hung. Tighter values are fine; off or looser are not. Other boards keep
# sdkconfig.defaults' (off).
if(CONFIG_MUSE_GADGET_BLE_AUDIO AND
   (NOT CONFIG_ESP_INT_WDT OR CONFIG_ESP_INT_WDT_TIMEOUT_MS GREATER 1500 OR
    (CONFIG_FREERTOS_NUMBER_OF_CORES GREATER 1 AND NOT CONFIG_ESP_INT_WDT_CHECK_CPU1) OR
    NOT CONFIG_ESP_TASK_WDT_EN OR NOT CONFIG_ESP_TASK_WDT_INIT OR NOT CONFIG_ESP_TASK_WDT_PANIC OR
    CONFIG_ESP_TASK_WDT_TIMEOUT_S GREATER 15 OR NOT CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0 OR
    (CONFIG_FREERTOS_NUMBER_OF_CORES GREATER 1 AND NOT CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1)))
    message(FATAL_ERROR
        "ESP32 Device SDK requires both watchdogs on in a musegadgets BLE build: the interrupt watchdog at 1.5 s or less on every core, the task watchdog at 15 s or less with a panic, watching every idle task. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# With BLE kept up after setup, the gadget keeps advertising a connectable
# service. Any nearby device may connect to it and hold the connection, so a
# single NimBLE connection would let it lock out everything else on BLE (the
# Link's own central connections). Peripheral links stay at one (advertising
# stops while one is up), so two or more leave room.
if(CONFIG_HOMEHUB_BLE_PERSISTENT AND CONFIG_BT_NIMBLE_MAX_CONNECTIONS LESS 2)
    message(FATAL_ERROR
        "CONFIG_HOMEHUB_BLE_PERSISTENT needs CONFIG_BT_NIMBLE_MAX_CONNECTIONS of at least 2, so a device holding the advertised service can't take the only BLE connection (tools/coexist/sdkconfig.ble-persist sets it). ${GADGET_CONFIG_REGEN_HINT}")
endif()

# Skipping TLS server verification is only for the data-path bench, whose
# LAN host has a throwaway self-signed certificate (tools/coexist/sdkconfig.bench).
# Anywhere else it would let anyone on the path impersonate the VM.
if((CONFIG_ESP_TLS_INSECURE OR CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY) AND
   NOT CONFIG_HOMEHUB_PIPELINE_BENCH)
    message(FATAL_ERROR
        "CONFIG_ESP_TLS_INSECURE / CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY are only allowed in the data-path bench (CONFIG_HOMEHUB_PIPELINE_BENCH). ${GADGET_CONFIG_REGEN_HINT}")
endif()

# A token from gadgets.muse.ai is mgst_ plus 43 canonical base64url characters.
# Manufacturer builds pair with fleet attestation instead, and builds that ship
# without a token disable CONFIG_GADGET_SDK_TOKEN_WARN.
if("${CONFIG_GADGET_SDK_TOKEN}" STREQUAL "")
    if(CONFIG_GADGET_SDK_TOKEN_WARN AND NOT CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH)
        set(GADGET_SDK_TOKEN_WARNING
            "No SDK token: put yours from gadgets.muse.ai in ~/.config/muse-gadgets/sdkconfig.sdk_token"
            "(README.md, Build), not in sdkconfig or menuconfig. Gadgets without one will stop pairing.")
        list(GET GADGET_SDK_TOKEN_WARNING 0 GADGET_SDK_TOKEN_LINE1)
        list(GET GADGET_SDK_TOKEN_WARNING 1 GADGET_SDK_TOKEN_LINE2)
        string(JOIN " " GADGET_SDK_TOKEN_WARNING_TEXT ${GADGET_SDK_TOKEN_WARNING})
        message(WARNING "${GADGET_SDK_TOKEN_WARNING_TEXT}")
        # Configure-time warnings vanish on incremental builds, so repeat the
        # banner after the app links on every build.
        set(GADGET_SDK_TOKEN_BANNER
            "################################################################################")
        add_custom_target(gadget_sdk_token_warning ALL
            COMMAND ${CMAKE_COMMAND} -E echo ""
            COMMAND ${CMAKE_COMMAND} -E echo "${GADGET_SDK_TOKEN_BANNER}"
            COMMAND ${CMAKE_COMMAND} -E echo "##  WARNING: ${GADGET_SDK_TOKEN_LINE1}"
            COMMAND ${CMAKE_COMMAND} -E echo "##  ${GADGET_SDK_TOKEN_LINE2}"
            COMMAND ${CMAKE_COMMAND} -E echo "${GADGET_SDK_TOKEN_BANNER}"
            COMMAND ${CMAKE_COMMAND} -E echo ""
            COMMENT "Checking SDK token"
            VERBATIM)
        if(TARGET app)
            add_dependencies(gadget_sdk_token_warning app)
        endif()
    endif()
else()
    string(LENGTH "${CONFIG_GADGET_SDK_TOKEN}" GADGET_SDK_TOKEN_LENGTH)
    if(NOT GADGET_SDK_TOKEN_LENGTH EQUAL 48 OR
       NOT CONFIG_GADGET_SDK_TOKEN MATCHES "^mgst_[A-Za-z0-9_-]*[AEIMQUYcgkosw048]$")
        message(FATAL_ERROR
            "CONFIG_GADGET_SDK_TOKEN is not a valid SDK token. Copy it again from gadgets.muse.ai.")
    endif()
endif()

# Skipping VM attestation is a bench-only escape hatch (Kconfig makes it
# depend on the dev build; this also catches a -D or stale-config override).
if(CONFIG_HOMEHUB_DEV_SKIP_ATTESTATION AND NOT CONFIG_HOMEHUB_DEV_BUILD)
    message(FATAL_ERROR
        "HOMEHUB_DEV_SKIP_ATTESTATION is only allowed in dev builds. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# The test-rig console confirms a setup with no button (Kconfig makes it depend on the dev build; this also catches a
# -D or stale-config override), and says so at every build that has it.
if(CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE)
    if(NOT CONFIG_HOMEHUB_DEV_BUILD)
        message(FATAL_ERROR
            "HOMEHUB_PAIR_CONFIRM_CONSOLE is only allowed in dev builds. ${GADGET_CONFIG_REGEN_HINT}")
    endif()
    message(WARNING "HOMEHUB_PAIR_CONFIRM_CONSOLE is on: the console confirms setups with no button press. "
                    "Test rigs only; never flash this image to a person's device.")
endif()

# A VM attestation verifier only means something with device-key auth.
# (The product sets DEVICE_KEY_ATTESTATION_COMPONENT before project.cmake.)
if(DEVICE_KEY_ATTESTATION_COMPONENT AND NOT CONFIG_HOMEHUB_DEVICE_KEY_AUTH)
    message(FATAL_ERROR
        "DEVICE_KEY_ATTESTATION_COMPONENT needs CONFIG_HOMEHUB_DEVICE_KEY_AUTH=y. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# Manufacturer attestation must remain inaccessible to unsigned firmware.
# Community pairing is independent of logging, OTA signing, and board selection.
if(CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH)
    if(NOT CONFIG_SECURE_BOOT)
        message(FATAL_ERROR
            "The hardware eFuse pairing key requires Secure Boot. ${GADGET_CONFIG_REGEN_HINT}")
    endif()
    if(NOT CONFIG_HOMEHUB_PAIRING_AUTH_EPOCH EQUAL 1)
        message(FATAL_ERROR
            "Manufacturer pairing builds must use production epoch 1. ${GADGET_CONFIG_REGEN_HINT}")
    endif()
endif()

# Cross-signed bundle verification: before v6.0.3, ESP-IDF's bundle callback
# allocates the subject of each root it offers and nothing frees it, so every
# TLS handshake, including one with a forged certificate, leaks heap. Those
# releases also reject every bundle-anchored chain with it on once
# CONFIG_MBEDTLS_HAVE_TIME_DATE is set.
if(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY AND
   "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}" VERSION_LESS 6.0.3)
    message(FATAL_ERROR
        "CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY needs ESP-IDF v6.0.3 or later (this is v${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}): earlier releases leak heap on every TLS handshake with it on.")
endif()

# One internal DMA reserve: the firmware's (main/main.c) or, on the classic
# ESP32, ESP-IDF's (sdkconfig.defaults.esp32), never both. From v6.0.3
# ESP-IDF's also serves malloc() and reads as empty in the minimum free size.
if(CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL AND CONFIG_HOMEHUB_DMA_RESERVE_KB)
    message(FATAL_ERROR
        "Two internal DMA reserves are on: set CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=0 to keep the firmware's (CONFIG_HOMEHUB_DMA_RESERVE_KB), or CONFIG_HOMEHUB_DMA_RESERVE_KB=0 to keep ESP-IDF's. ${GADGET_CONFIG_REGEN_HINT}")
endif()

# Stale bundle choice: a build directory configured before sdkconfig.defaults
# picked the common bundle still trusts the full one.
if(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL)
    message(WARNING
        "This build trusts ESP-IDF's full root CA bundle, but sdkconfig.defaults picks the common one. If you didn't choose it in menuconfig: ${GADGET_CONFIG_REGEN_HINT}")
endif()

# Production builds never sign with the repository's dev key (cmake/signing_key.cmake).
include("${CMAKE_CURRENT_LIST_DIR}/signing_key.cmake")
muse_check_signing_key("${CONFIG_HOMEHUB_DEV_BUILD}" "${CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES}"
                       "${CONFIG_SECURE_BOOT_SIGNING_KEY}" "${CMAKE_SOURCE_DIR}")
