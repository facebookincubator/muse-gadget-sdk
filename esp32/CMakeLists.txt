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

cmake_minimum_required(VERSION 3.16)
include("${CMAKE_CURRENT_LIST_DIR}/cmake/project.cmake")
project(muse-gadget)
include("${CMAKE_CURRENT_LIST_DIR}/cmake/validate_config.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/esp_lvgl_adapter_fix.cmake")   # its pause handshake (AGENTS.md)
# esp_lvgl_adapter 0.6.4's ESP32-P4 PPA bridge includes LVGL's public headers
# from src/, which LVGL 9.6 deprecates with a #warning: keep that a warning in
# the adapter, not an error.
idf_build_get_property(_muse_components BUILD_COMPONENTS)
if(espressif__esp_lvgl_adapter IN_LIST _muse_components)
    idf_component_get_property(_muse_adapter_lib espressif__esp_lvgl_adapter COMPONENT_LIB)
    target_compile_options(${_muse_adapter_lib} PRIVATE -Wno-error=cpp)
endif()
