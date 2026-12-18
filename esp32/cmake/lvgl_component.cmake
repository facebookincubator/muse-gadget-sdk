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
# top is that component's). Once every target exists, the build also stops
# when a target other than lvgl__lvgl's compiles LVGL's library sources, or
# any target hands them to the targets linking it: an lv_init.c anywhere, or a
# source file under lvgl__lvgl's src/ (a component holding lvgl__lvgl's
# directory could compile its files too; its demos and examples are another
# target's to build). A prebuilt LVGL, or a source added through a generator
# expression, isn't seen. components/muse checks before it uses LVGL, and the
# check stays when either fix is dropped. The host test is
# tests/test_lvgl_component.py. One exception it can't see: muse_apps_tjpgd.c
# #includes LVGL's TJpgDec under private names (components/muse_apps/AGENTS.md),
# so a fix to that file must cover the copy too.

# Stops the build unless its LVGL, if it has one, is lvgl__lvgl with LVGL's
# sources at its top. ESP-IDF knows every component's directory before any is
# processed, so the check doesn't depend on the order components are added in;
# the check of what each target compiles waits for the end of the configure
# (muse_lvgl_check_sources()).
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
    get_property(deferred GLOBAL PROPERTY MUSE_LVGL_CHECK_SOURCES_DEFERRED)
    if(NOT CMAKE_SCRIPT_MODE_FILE AND NOT deferred)
        set_property(GLOBAL PROPERTY MUSE_LVGL_CHECK_SOURCES_DEFERRED TRUE)
        if(CMAKE_VERSION VERSION_LESS 3.19)
            message(WARNING "CMake ${CMAKE_VERSION} can't check which targets compile LVGL's sources (it needs 3.19).")
        else()
            cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL muse_lvgl_check_sources)
        endif()
    endif()
endfunction()

# The targets defined in `dir` and the directories below it, into out_var.
function(muse_lvgl_targets dir out_var)
    get_property(targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(sub IN LISTS subdirs)
        muse_lvgl_targets("${sub}" below)
        list(APPEND targets ${below})
    endforeach()
    set(${out_var} "${targets}" PARENT_SCOPE)
endfunction()

# Stops the build when a target other than lvgl__lvgl's compiles LVGL's
# library sources, or hands them to the targets linking it (INTERFACE_SOURCES):
# an lv_init.c, or a source file under lvgl__lvgl's src/. Only targets that
# compile count, and only what they compile (not the headers or the
# HEADER_FILE_ONLY files they list). Runs once every target exists
# (cmake_language(DEFER)).
function(muse_lvgl_check_sources)
    idf_build_get_property(components BUILD_COMPONENTS)
    set(lvgl_lib "")
    unset(lvgl_tree)
    list(FIND components lvgl__lvgl at)
    if(NOT at EQUAL -1)
        idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
        idf_component_get_property(dir lvgl__lvgl COMPONENT_DIR)
        get_filename_component(lvgl_tree "${dir}/src" REALPATH)
    endif()
    muse_lvgl_targets("${CMAKE_SOURCE_DIR}" targets)
    set(found "")
    foreach(target IN LISTS targets)
        get_target_property(type ${target} TYPE)
        get_target_property(src_dir ${target} SOURCE_DIR)
        # What a target compiles itself (lvgl__lvgl's own: the fixed copies), and what it hands every
        # target linking it to compile (lvgl__lvgl's too: those would be the originals).
        set(lists INTERFACE_SOURCES)
        if(NOT target STREQUAL lvgl_lib AND
           type MATCHES "^(STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|OBJECT_LIBRARY|EXECUTABLE)$")
            list(APPEND lists SOURCES)
        endif()
        foreach(list_name IN LISTS lists)
            get_target_property(srcs ${target} ${list_name})
            if(NOT srcs)
                continue()
            endif()
            foreach(s IN LISTS srcs)
                if(s MATCHES "\\$<" OR NOT s MATCHES "\\.(c|cc|cpp|cxx|S|s)$")   # generator expressions, headers
                    continue()
                endif()
                if(NOT IS_ABSOLUTE "${s}")
                    set(s "${src_dir}/${s}")
                endif()
                get_source_file_property(header_only "${s}" TARGET_DIRECTORY ${target} HEADER_FILE_ONLY)
                if(header_only)   # listed, not compiled
                    continue()
                endif()
                get_filename_component(s "${s}" REALPATH)
                set(in_tree -1)
                if(DEFINED lvgl_tree)
                    string(FIND "${s}/" "${lvgl_tree}/" in_tree)
                endif()
                if(s MATCHES "/src/lv_init\\.c$" OR in_tree EQUAL 0)
                    list(APPEND found ${target})
                    break()
                endif()
            endforeach()
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES found)
    if(NOT found STREQUAL "")
        list(JOIN found ", " names)
        message(FATAL_ERROR
            "LVGL's sources are compiled by the target(s) ${names}: the build's LVGL fixes "
            "(cmake/lvgl_transform_fix.cmake, cmake/lvgl_draw_buf_fix.cmake) only reach lvgl__lvgl's, so those "
            "would build unfixed. Leave LVGL's files to lvgl/lvgl as components/muse/idf_component.yml pins it "
            "(esp32/AGENTS.md, Configuration gotchas).")
    endif()
endfunction()
