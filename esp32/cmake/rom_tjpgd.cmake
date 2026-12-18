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

# One global TJpgDec per image: the ROM's, for everything built against rom/tjpgd.h. Those callers are the face
# (main/mg_face_jpeg.c, CONFIG_MUSE_AVATAR_FACE), display.draw_url (main/image_fetch.c, unless the chip decodes
# with its JPEG peripheral) and the Watcher's camera (components/muse/boards/watcher_camera.c); apps decode with
# their own privately named copy of LVGL's (components/muse_apps/muse_apps_tjpgd.c). LVGL's own copy
# (CONFIG_LV_USE_TJPGD) is a newer TJpgDec whose JDEC is larger and laid out another way, under the same jd_prepare
# and jd_decomp. On the ESP32, S3 and C3 the ROM linker script only PROVIDEs those, so LVGL's replace them for every
# caller: the decoder writes past the caller's JDEC and hands its input function the wrong device pointer. On the
# C5, C6 and C61 the script assigns them, so the ROM's win and LVGL's own callers get them with LVGL's layout.
# Either way the pair can't link.
#
# Included by main/CMakeLists.txt, so every build, a product's too, runs both checks: the configure check here, and
# the link check on the image once project() has made it (deferred to the end of the top-level CMakeLists.txt).
if(CONFIG_LV_USE_TJPGD AND
   (CONFIG_ESP_ROM_HAS_JPEG_DECODE OR NOT CONFIG_SOC_JPEG_DECODE_SUPPORTED OR CONFIG_MUSE_AVATAR_FACE))
    message(FATAL_ERROR
        "CONFIG_LV_USE_TJPGD links LVGL's TJpgDec, whose jd_prepare and jd_decomp take another JDEC than the ROM's "
        "that the face, display.draw_url and the Watcher's camera decode with (rom/tjpgd.h). Turn it off: apps "
        "decode JPEG with their own copy (components/muse_apps/muse_apps_tjpgd.c). A generated sdkconfig keeps the "
        "old value; regenerate it.")
endif()

# The linked image: jd_prepare and jd_decomp are the ROM's (absolute symbols), or not linked at all. Where the script
# only PROVIDEs them (ESP32, S3, C3) this catches any other copy; where it assigns them (C5, C6, C61) nm shows the
# ROM's either way, and the ROM's are what rom/tjpgd.h callers need.
set_property(GLOBAL PROPERTY MUSE_ROM_TJPGD_CHECK "${CMAKE_CURRENT_LIST_DIR}/check_rom_tjpgd.cmake")
function(muse_rom_tjpgd_link_check)
    set(elf "${CMAKE_PROJECT_NAME}.elf")
    if(NOT TARGET "${elf}")
        message(FATAL_ERROR "rom_tjpgd.cmake: no ${elf} to check which TJpgDec it links")
    endif()
    if(NOT CMAKE_NM)
        message(FATAL_ERROR "rom_tjpgd.cmake: no nm (CMAKE_NM) to check which TJpgDec ${elf} links")
    endif()
    get_property(check GLOBAL PROPERTY MUSE_ROM_TJPGD_CHECK)
    add_custom_command(TARGET "${elf}" POST_BUILD
        COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}" "-DELF=$<TARGET_FILE:${elf}>" -P "${check}"
        VERBATIM)
endfunction()
get_property(deferred GLOBAL PROPERTY MUSE_ROM_TJPGD_DEFERRED)
if(CONFIG_ESP_ROM_HAS_JPEG_DECODE AND NOT CMAKE_SCRIPT_MODE_FILE AND NOT deferred)
    set_property(GLOBAL PROPERTY MUSE_ROM_TJPGD_DEFERRED TRUE)
    if(CMAKE_VERSION VERSION_LESS 3.19)
        message(WARNING "CMake ${CMAKE_VERSION} can't check which TJpgDec the image links (it needs 3.19).")
    else()
        cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL muse_rom_tjpgd_link_check)
    endif()
endif()
