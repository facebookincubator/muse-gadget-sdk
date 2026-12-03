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

# The device-key Noise handshake with optional VM attestation and trusted time,
# shared by the device control session (main) and Muse chat (components/muse).
# The attestation verifier is the product's: name its component in the build
# property DEVICE_KEY_ATTESTATION_COMPONENT (docs/product-integration.md).
idf_build_get_property(attestation_component DEVICE_KEY_ATTESTATION_COMPONENT)
set(srcs
    "noise_device_key_auth.c"
    "noise_device_key_handshake.cpp"
    "noise_device_key_time.c")
set(priv_requires esp_netif esp_timer nvs_flash)
if(attestation_component)
    list(LENGTH attestation_component attestation_component_count)
    if(NOT attestation_component_count EQUAL 1)
        message(FATAL_ERROR "DEVICE_KEY_ATTESTATION_COMPONENT must name one component")
    endif()
    list(APPEND srcs "noise_device_key_attestation_worker.cpp")
    list(APPEND priv_requires ${attestation_component})
endif()
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    REQUIRES noise_core
    PRIV_REQUIRES ${priv_requires}
)
if(attestation_component)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC NOISE_DEVICE_KEY_ATTESTATION=1)
endif()

# Time floor: the build time less a day for build-host clock skew, never below
# this source's own minimum (2026-12-01 UTC), so SOURCE_DATE_EPOCH=0 or a build
# host clock in the past can't lower it. CMake takes SOURCE_DATE_EPOCH when it
# is set, for reproducible builds.
set(noise_device_key_min_floor 1796083200)
string(TIMESTAMP noise_device_key_build_time "%s" UTC)
math(EXPR noise_device_key_build_time_floor "${noise_device_key_build_time} - 86400")
if(noise_device_key_build_time_floor LESS noise_device_key_min_floor)
    set(noise_device_key_build_time_floor ${noise_device_key_min_floor})
endif()
set_source_files_properties("noise_device_key_time.c" PROPERTIES
    COMPILE_DEFINITIONS "NOISE_DEVICE_KEY_BUILD_TIME_FLOOR=${noise_device_key_build_time_floor}ULL")

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)
