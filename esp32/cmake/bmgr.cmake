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

set(muse_bmgr_defaults "${GADGET_SOURCE_DIR}/components/gen_bmgr_codes/board_manager.defaults")
set(MUSE_BMGR_GENERATED OFF)
set(muse_defaults "${SDKCONFIG_DEFAULTS}")
if(NOT muse_defaults)
    set(muse_defaults "$ENV{SDKCONFIG_DEFAULTS}")
endif()

# A standalone build with no explicit defaults follows the last selection.
# Existing Link and legacy builds keep their own board even after selection.
get_filename_component(muse_existing_config "${SDKCONFIG}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
if(NOT muse_defaults AND CMAKE_SOURCE_DIR STREQUAL GADGET_SOURCE_DIR AND EXISTS "${muse_bmgr_defaults}")
    set(muse_existing_board "")
    if(EXISTS "${muse_existing_config}" AND NOT IS_DIRECTORY "${muse_existing_config}")
        file(STRINGS "${muse_existing_config}" muse_existing_board
            REGEX "^CONFIG_MUSE_BOARD_(ID=\"[^\"]*\"|NONE=y)$")
        list(REMOVE_ITEM muse_existing_board "CONFIG_MUSE_BOARD_ID=\"bmgr_generic\"")
    endif()
    if(NOT muse_existing_board)
        set(muse_defaults "sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-bmgr")
    endif()
endif()

if(MUSE_BMGR_BOOTSTRAP OR NOT muse_defaults MATCHES "(^|[;/])sdkconfig[.]muse-bmgr(;|$)")
    list(APPEND EXCLUDE_COMPONENTS gen_bmgr_codes)
    return()
endif()

if(NOT EXISTS "${muse_bmgr_defaults}")
    message(FATAL_ERROR "BMGR board data is missing. Run idf.py bmgr -b <board>.")
endif()
file(STRINGS "${muse_bmgr_defaults}" muse_bmgr_board_line REGEX "^CONFIG_ESP_BOARD_NAME=\"[^\"]+\"$")
file(STRINGS "${muse_bmgr_defaults}" muse_bmgr_target_line REGEX "^CONFIG_IDF_TARGET=\"[^\"]+\"$")
string(REGEX REPLACE "^.*=\"([^\"]+)\"$" "\\1" muse_bmgr_board "${muse_bmgr_board_line}")
string(REGEX REPLACE "^.*=\"([^\"]+)\"$" "\\1" muse_bmgr_target "${muse_bmgr_target_line}")
if(NOT muse_bmgr_board OR NOT muse_bmgr_target)
    message(FATAL_ERROR "Invalid ${muse_bmgr_defaults}. Run idf.py bmgr -b <board> again.")
endif()

if(EXISTS "${muse_existing_config}" AND NOT IS_DIRECTORY "${muse_existing_config}")
    file(STRINGS "${muse_existing_config}" muse_old_board REGEX "^CONFIG_ESP_BOARD_NAME=\"[^\"]+\"$")
    if(muse_old_board AND NOT muse_old_board STREQUAL "CONFIG_ESP_BOARD_NAME=\"${muse_bmgr_board}\"")
        message(FATAL_ERROR
            "${muse_existing_config} still has ${muse_old_board}, but BMGR selected '${muse_bmgr_board}'. "
            "Run idf.py fullclean or remove the stale sdkconfig before building.")
    endif()
endif()
if((IDF_TARGET AND NOT IDF_TARGET STREQUAL muse_bmgr_target) OR
   (NOT "$ENV{IDF_TARGET}" STREQUAL "" AND NOT "$ENV{IDF_TARGET}" STREQUAL muse_bmgr_target))
    message(FATAL_ERROR
        "BMGR board '${muse_bmgr_board}' requires IDF_TARGET=${muse_bmgr_target}. "
        "Run idf.py fullclean or use another -B build directory.")
endif()
set(IDF_TARGET "${muse_bmgr_target}")

# Insert once, before the product overlays. They take precedence over the
# hardware defaults for flash, partitions, PSRAM and the console.
set(SDKCONFIG_DEFAULTS "")
set(muse_bmgr_inserted OFF)
foreach(defaults IN LISTS muse_defaults)
    get_filename_component(defaults_path "${defaults}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    if(defaults_path STREQUAL muse_bmgr_defaults)
        continue()
    endif()
    list(APPEND SDKCONFIG_DEFAULTS "${defaults}")
    if(NOT muse_bmgr_inserted AND defaults_path STREQUAL "${CMAKE_SOURCE_DIR}/sdkconfig.defaults")
        list(APPEND SDKCONFIG_DEFAULTS "${muse_bmgr_defaults}")
        set(muse_bmgr_inserted ON)
    endif()
endforeach()
if(NOT muse_bmgr_inserted)
    list(PREPEND SDKCONFIG_DEFAULTS "${muse_bmgr_defaults}")
endif()
set(MUSE_BMGR_GENERATED ON)
