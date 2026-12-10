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

# The UI's LVGL must be the lvgl/lvgl component (lvgl__lvgl in ESP-IDF): the
# build compiles fixed copies of some of its files (cmake/lvgl_transform_fix.cmake,
# cmake/lvgl_draw_buf_fix.cmake) into that component only. LVGL in a component
# of another name, alone or beside lvgl__lvgl (a copy in a product's
# components/, a renamed fork), would build unfixed, so the build stops
# instead. A component holds LVGL when its directory, or a directory one level
# below it, has LVGL's src/lv_init.c (a tree at another registered component's
# top is that component's); LVGL deeper in a component, or prebuilt, isn't
# seen. components/muse checks before it uses LVGL, and the check stays
# when either fix is dropped. The host test is tests/test_lvgl_component.py.

# Stops the build unless its LVGL, if it has one, is lvgl__lvgl with LVGL's
# sources at its top. ESP-IDF knows every component's directory before any is
# processed, so the check doesn't depend on the order components are added in.
function(muse_lvgl_check_component)
    idf_build_get_property(components BUILD_COMPONENTS)
    set(found "")
    set(tops "")
    # LVGL at a component's top first: a tree there is that component's, even
    # when it sits one level below another component's directory too (each
    # tree counts once, by its real path).
    foreach(where "src/lv_init.c" "*/src/lv_init.c")
        foreach(component IN LISTS components)
            idf_component_get_property(dir ${component} COMPONENT_DIR)
            if(NOT dir)
                continue()
            endif()
            file(GLOB inits "${dir}/${where}")
            foreach(init IN LISTS inits)
                get_filename_component(tree "${init}" DIRECTORY)
                get_filename_component(tree "${tree}/.." REALPATH)
                list(FIND tops "${tree}" top)
                if(where STREQUAL "src/lv_init.c")
                    list(APPEND tops "${tree}")
                elseif(NOT top EQUAL -1)
                    continue()
                endif()
                list(FIND found ${component} known)
                if(known EQUAL -1)
                    list(APPEND found ${component})
                endif()
            endforeach()
        endforeach()
    endforeach()
    if(NOT found STREQUAL "" AND NOT found STREQUAL "lvgl__lvgl")
        list(JOIN found ", " names)
        message(FATAL_ERROR
            "LVGL is in the component(s) ${names}: the build's LVGL fixes (cmake/lvgl_transform_fix.cmake, "
            "cmake/lvgl_draw_buf_fix.cmake) only reach lvgl__lvgl, the lvgl/lvgl component, so this LVGL would "
            "build unfixed. Use lvgl/lvgl as components/muse/idf_component.yml pins it (esp32/AGENTS.md, "
            "Configuration gotchas).")
    endif()
    if(found STREQUAL "lvgl__lvgl")
        idf_component_get_property(dir lvgl__lvgl COMPONENT_DIR)
        if(NOT EXISTS "${dir}/src/lv_init.c")
            message(FATAL_ERROR
                "lvgl__lvgl (${dir}) holds LVGL below its top, not at it: the build's LVGL fixes look for LVGL's "
                "sources at the component's top. Use lvgl/lvgl as components/muse/idf_component.yml pins it.")
        endif()
    endif()
endfunction()
