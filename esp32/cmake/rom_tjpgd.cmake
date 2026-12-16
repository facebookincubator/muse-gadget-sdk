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

# One TJpgDec per image: the ROM's, wherever anything is built against rom/tjpgd.h. Those callers are the face
# (main/mg_face_jpeg.c, CONFIG_MUSE_AVATAR_FACE), display.draw_url (main/image_fetch.c, unless the chip decodes
# with its JPEG peripheral), the Watcher's camera (components/muse/boards/watcher_camera.c) and apps on a chip
# with the ROM's decoder (components/muse_apps/muse_apps_ui.c). LVGL's own copy (CONFIG_LV_USE_TJPGD) is a newer
# TJpgDec whose JDEC is larger and laid out another way, under the same jd_prepare and jd_decomp. On the ESP32, S3
# and C3 the ROM linker script only PROVIDEs those, so LVGL's replace them for every caller: the decoder writes past
# the caller's JDEC and hands its input function the wrong device pointer. On the C5, C6 and C61 the script assigns
# them, so the ROM's win and LVGL's own callers get them with LVGL's layout. Either way the pair can't link.
#
# Included by main/CMakeLists.txt, so every build (a product's too) runs the configure check, and after project()
# by the app's CMakeLists.txt, which also adds the link check.
if(CONFIG_LV_USE_TJPGD AND
   (CONFIG_ESP_ROM_HAS_JPEG_DECODE OR NOT CONFIG_SOC_JPEG_DECODE_SUPPORTED OR CONFIG_MUSE_AVATAR_FACE))
    message(FATAL_ERROR
        "CONFIG_LV_USE_TJPGD links LVGL's TJpgDec, whose jd_prepare and jd_decomp take another JDEC than the ROM's "
        "that the face, display.draw_url and apps decode with (rom/tjpgd.h). Turn it off: apps decode JPEG with the "
        "ROM's. A generated sdkconfig keeps the old value; regenerate it.")
endif()
if(CONFIG_ESP_ROM_HAS_JPEG_DECODE AND TARGET "${CMAKE_PROJECT_NAME}.elf")
    # The linked image itself: jd_prepare and jd_decomp are the ROM's (absolute symbols), or not linked at all. Where
    # the script only PROVIDEs them (ESP32, S3, C3) this catches any other copy; where it assigns them (C5, C6, C61)
    # nm shows the ROM's either way, and the ROM's are what rom/tjpgd.h callers need.
    if(NOT CMAKE_NM)
        message(FATAL_ERROR "rom_tjpgd.cmake: no nm (CMAKE_NM) to check which TJpgDec the image links")
    endif()
    add_custom_command(TARGET "${CMAKE_PROJECT_NAME}.elf" POST_BUILD
        COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}" "-DELF=$<TARGET_FILE:${CMAKE_PROJECT_NAME}.elf>"
                -P "${CMAKE_CURRENT_LIST_DIR}/check_rom_tjpgd.cmake"
        VERBATIM)
endif()
