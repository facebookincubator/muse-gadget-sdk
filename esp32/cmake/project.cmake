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

# Shared setup for the standalone application and a project that includes it.
# Include before project(); source lists and dependencies stay in the components.
get_filename_component(GADGET_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# Keep each build's generated configuration beside its build artifacts.
# Explicit -DSDKCONFIG paths, including the flash helper's, still take priority.
if(NOT SDKCONFIG)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig" CACHE FILEPATH "Project configuration")
endif()

if(NOT CMAKE_SOURCE_DIR STREQUAL GADGET_SOURCE_DIR)
    list(APPEND EXTRA_COMPONENT_DIRS
        "${GADGET_SOURCE_DIR}/main"
        "${GADGET_SOURCE_DIR}/components"
    )
endif()

include("${CMAKE_CURRENT_LIST_DIR}/bmgr.cmake")
if(MUSE_BMGR_GENERATED)
    list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/bmgr_dependencies")
endif()

# ESP-Mosaico: Espressif's ESP-Iris and the app side of its retained Vibe Mode
# firmware, from an esp-mosaico-utils checkout (tools/muse/board.sh passes it).
if(MOSAICO_UTILS)
    # Vibe Mode 0.2 checkouts keep the app side in esp-mosaico-vibe-mode
    # (with esp_mosaico_boot), 0.1 ones in esp-mosaico-recovery.
    set(MOSAICO_APP_COMPONENTS "${MOSAICO_UTILS}/esp-mosaico-recovery/components")
    if(EXISTS "${MOSAICO_UTILS}/esp-mosaico-vibe-mode")
        set(MOSAICO_APP_COMPONENTS "${MOSAICO_UTILS}/esp-mosaico-vibe-mode/components")
    endif()
    list(APPEND EXTRA_COMPONENT_DIRS
        "${MOSAICO_UTILS}/ESP-Iris/components/esp_iris"
        "${MOSAICO_APP_COMPONENTS}"
        "${GADGET_SOURCE_DIR}/components_mosaico/muse_mosaico_iris"
    )
endif()

# The firmware version (cmake/version.cmake): version.txt's release number,
# plus +g<commit>[.dirty] unless this is the tagged release. It sets
# PROJECT_VER, which ESP-IDF then uses instead of reading version.txt itself,
# except in a project with its own version.txt, whose version that stays.
include("${CMAKE_CURRENT_LIST_DIR}/version.cmake")
muse_version_setup()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MUSE_BMGR_GENERATED "${MUSE_BMGR_GENERATED}")

# Product integration is explicit and per project. Build properties carry it
# into ESP-IDF's separate early component-requirements expansion as well.
foreach(property PRODUCT_CONTROL_COMPONENT PRODUCT_CONTROL_EXTENSION_HEADER PRODUCT_CONTROL_EXTENSION_IMPL
                 DEVICE_KEY_ATTESTATION_COMPONENT PRODUCT_ERROR_REPORT_COMPONENT)
    idf_build_set_property(${property} "${${property}}")
endforeach()
