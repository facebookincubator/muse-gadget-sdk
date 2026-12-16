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


# cmake -DNM=<nm> -DELF=<image.elf> -P check_rom_tjpgd.cmake: fails unless the image's jd_prepare and jd_decomp are
# the ROM's (absolute symbols from its linker script) or absent (rom_tjpgd.cmake says why).
execute_process(COMMAND "${NM}" "${ELF}" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "check_rom_tjpgd: ${NM} ${ELF} failed (${rc}): ${err}")
endif()
string(REGEX MATCHALL "[^\n]* [A-Za-z] jd_(prepare|decomp)\n" found "${out}\n")
foreach(line IN LISTS found)
    string(STRIP "${line}" line)
    if(NOT line MATCHES " [AU] jd_(prepare|decomp)$")
        message(FATAL_ERROR
            "check_rom_tjpgd: ${ELF} defines its own TJpgDec (${line}), which replaces the ROM's that the face, "
            "display.draw_url and the Watcher's camera call through rom/tjpgd.h (cmake/rom_tjpgd.cmake)")
    endif()
endforeach()
