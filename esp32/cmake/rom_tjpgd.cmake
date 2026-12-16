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


# One TJpgDec per image: the ROM's. The face (main/mg_face_jpeg.c), display.draw_url (main/image_fetch.c), the
# Watcher's camera (components/muse/boards/watcher_camera.c) and apps (components/muse_apps/muse_apps_ui.c) are
# built against rom/tjpgd.h, whose jd_prepare and jd_decomp the ROM linker script only PROVIDEs. Any other
# definition linked in, such as LVGL's (CONFIG_LV_USE_TJPGD, a newer TJpgDec with a larger JDEC laid out another
# way), replaces them for every caller: the decoder then writes past the caller's JDEC and hands its input
# function the wrong device pointer. Include after project().
if(CONFIG_ESP_ROM_HAS_JPEG_DECODE AND CONFIG_LV_USE_TJPGD)
    message(FATAL_ERROR
        "CONFIG_LV_USE_TJPGD links LVGL's TJpgDec, whose jd_prepare and jd_decomp replace the ROM's that the face, "
        "display.draw_url and apps decode with (rom/tjpgd.h). Turn it off: apps decode JPEG with the ROM's. "
        "${GADGET_CONFIG_REGEN_HINT}")
endif()
if(CONFIG_ESP_ROM_HAS_JPEG_DECODE)
    # The linked image itself: jd_prepare and jd_decomp are the ROM's (absolute symbols), or not linked at all.
    if(NOT CMAKE_NM)
        message(FATAL_ERROR "rom_tjpgd.cmake: no nm (CMAKE_NM) to check which TJpgDec the image links")
    endif()
    add_custom_command(TARGET "${CMAKE_PROJECT_NAME}.elf" POST_BUILD
        COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}" "-DELF=$<TARGET_FILE:${CMAKE_PROJECT_NAME}.elf>"
                -P "${CMAKE_CURRENT_LIST_DIR}/check_rom_tjpgd.cmake"
        VERBATIM)
endif()
