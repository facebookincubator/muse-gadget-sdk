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

# LVGL 9.6.0 reads and writes outside a transformed image's row.
#
# lv_draw_sw_transform.c works out in 64-bit arithmetic which part of a row
# is wholly inside the source (transform_safe_interval), then walks that part
# with `base + ((step * x_abs) >> 8)` in int32_t, where step is 2^24/scale and
# x_abs is the destination pixel's coordinate in the image's own space. A
# large source at a small scale overflows that product, the walk lands far
# outside the image, and the renderer reads whatever is there: a 1024x8 image
# at 1% reads about 120 KB before its pixels (AddressSanitizer on the host,
# every colour format, and a fault when the address is not mapped). LVGL 9.5
# took the coordinate from the destination's width, which is small after a
# downscale, and stayed in range.
#
# The interval itself is narrowed to int32_t afterwards with only its upper
# end clamped, so an interval that starts far below the row wraps into a large
# positive x; the checked part of the row before it then runs past the
# destination's width and writes outside it.
#
# Clamping the scales the firmware sets is not enough: LVGL itself computes a
# scale for LV_IMAGE_ALIGN_STRETCH/CONTAIN/COVER, the same walk serves object
# transforms and rotation, and a scale set before an image is attached outlives
# the check. So the build compiles a copy of that file whose row walks keep the
# product wide, which is the fix upstream needs.
#
# On an LVGL version bump, check whether upstream widened the arithmetic (then
# drop this file) or re-derive the edit. The host test
# tests/test_lvgl_transform_fix.py runs muse_lvgl_transform_fix_text() on
# upstream's row walks.

set(MUSE_LVGL_TRANSFORM_FIX_VERSION "9.6.0")

# Rewrites lv_draw_sw_transform.c's text (code) into out_var. Pure CMake, so
# the host test runs it with `cmake -P`.
# How many times `needle` occurs in `text` (a list would split on its `;`).
function(muse_lvgl_transform_count text needle out_var)
    string(LENGTH "${text}" whole)
    string(REPLACE "${needle}" "" without "${text}")
    string(LENGTH "${without}" rest)
    string(LENGTH "${needle}" size)
    math(EXPR count "(${whole} - ${rest}) / ${size}")
    set(${out_var} "${count}" PARENT_SCOPE)
endfunction()

function(muse_lvgl_transform_fix_text code out_var)
    # Every row walk in the file, interior and checked alike, in both axes.
    set(found 0)
    foreach(axis xs ys)
        set(old "((${axis}_step * x_abs) >> 8)")
        # muse fix: 2^24/scale times a coordinate in the image's own space
        # overflows int32_t for a large source at a small scale.
        set(new "((int32_t)(((int64_t)${axis}_step * x_abs) >> 8))")
        string(REGEX MATCHALL "\\(\\(${axis}_step \\* x_abs\\) >> 8\\)" walks "${code}")
        list(LENGTH walks n)
        math(EXPR found "${found} + ${n}")
        string(REPLACE "${old}" "${new}" code "${code}")
    endforeach()
    # The interval those walks are trusted inside is worked out in 64 bits and
    # then narrowed to int32_t. Its lower endpoint is clamped from above only,
    # so a very negative one wraps into a large positive x: the checked part of
    # the row before it then runs past the destination's width and writes
    # outside it. Clamp both endpoints to the row, in 64 bits, before narrowing.
    set(interval_old "        if(from > x_to) from = x_to;
        if(to < x_from - 1) to = x_from - 1;")
    set(interval_new "        if(from < x_from) from = x_from;
        if(from > x_to) from = x_to;
        if(to < (int64_t)x_from - 1) to = (int64_t)x_from - 1;
        if(to > (int64_t)x_to) to = (int64_t)x_to;")
    muse_lvgl_transform_count("${code}" "${interval_old}" interval_count)
    if(interval_count GREATER 0)
        string(REPLACE "${interval_old}" "${interval_new}" code "${code}")
        muse_lvgl_transform_count("${code}" "${interval_new}" fixed_interval_count)
        if(NOT fixed_interval_count EQUAL interval_count)
            message(FATAL_ERROR
                "LVGL transform fix: ${fixed_interval_count} of ${interval_count} interval clamps rewritten. "
                "Upstream changed transform_safe_interval: re-check it and update or drop "
                "cmake/lvgl_transform_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
        endif()
    endif()
    set(MUSE_LVGL_TRANSFORM_FIX_INTERVALS "${interval_count}" PARENT_SCOPE)
    if(found EQUAL 0)
        message(FATAL_ERROR
            "LVGL transform fix: no row walk to widen. Upstream changed the walk, or widened it "
            "itself: re-check lv_draw_sw_transform.c and update or drop cmake/lvgl_transform_fix.cmake "
            "(esp32/AGENTS.md, Configuration gotchas).")
    endif()
    foreach(axis xs ys)
        string(FIND "${code}" "((${axis}_step * x_abs) >> 8)" left)
        if(NOT left EQUAL -1)
            message(FATAL_ERROR "LVGL transform fix: a ${axis} row walk is still 32-bit.")
        endif()
    endforeach()
    set(MUSE_LVGL_TRANSFORM_FIX_WALKS "${found}" PARENT_SCOPE)
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# Writes the fixed copy of `src` under `dir` and hands back its path. Shared by
# the firmware build below and the simulator (simulator/CMakeLists.txt).
function(muse_lvgl_transform_fix_file src dir out_var)
    file(READ "${src}" code)
    muse_lvgl_transform_fix_text("${code}" code)
    # 9.6.0 has two interval clamps, one for each sign of the step.
    if(NOT MUSE_LVGL_TRANSFORM_FIX_INTERVALS EQUAL 2)
        message(FATAL_ERROR
            "LVGL transform fix: ${src} has ${MUSE_LVGL_TRANSFORM_FIX_INTERVALS} interval clamps, not 2. LVGL "
            "isn't ${MUSE_LVGL_TRANSFORM_FIX_VERSION} any more: re-check transform_safe_interval and update or "
            "drop cmake/lvgl_transform_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
    endif()
    # 17 walks an axis in LVGL 9.6.0: another number means another file.
    if(NOT MUSE_LVGL_TRANSFORM_FIX_WALKS EQUAL 34)
        message(FATAL_ERROR
            "LVGL transform fix: ${src} has ${MUSE_LVGL_TRANSFORM_FIX_WALKS} row walks, not 34. LVGL isn't "
            "${MUSE_LVGL_TRANSFORM_FIX_VERSION} any more: re-check lv_draw_sw_transform.c and update or drop "
            "cmake/lvgl_transform_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
    endif()
    set(out "${dir}/lv_draw_sw_transform.c")
    set(previous "")
    if(EXISTS "${out}")
        file(READ "${out}" previous)
    endif()
    if(NOT previous STREQUAL code)
        file(WRITE "${out}" "${code}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}" "${CMAKE_CURRENT_LIST_FILE}")
    set(${out_var} "${out}" PARENT_SCOPE)
endfunction()

# Swaps the fixed copy into a target's sources, in place of LVGL's own
# (`src`, whose directory the copy still includes from).
function(muse_lvgl_transform_fix_target target fixed src)
    get_target_property(srcs ${target} SOURCES)
    set(new_srcs "")
    set(swapped 0)
    foreach(s IN LISTS srcs)
        if(s MATCHES "(^|/)draw/sw/lv_draw_sw_transform\\.c$")
            list(APPEND new_srcs "${fixed}")
            math(EXPR swapped "${swapped} + 1")
        else()
            list(APPEND new_srcs "${s}")
        endif()
    endforeach()
    if(NOT swapped EQUAL 1)
        message(FATAL_ERROR "LVGL transform fix: lv_draw_sw_transform.c isn't in ${target}'s sources "
                            "once (${swapped}): update cmake/lvgl_transform_fix.cmake.")
    endif()
    set_property(TARGET ${target} PROPERTY SOURCES ${new_srcs})
    # The copy is compiled outside LVGL's tree, so its own includes
    # ("lv_draw_sw.h", "blend/...") need the original's directory, in the
    # directory scope that compiles the target.
    get_filename_component(src_dir "${src}" DIRECTORY)
    set_source_files_properties("${fixed}" TARGET_DIRECTORY ${target} PROPERTIES INCLUDE_DIRECTORIES "${src_dir}")
endfunction()

# In an ESP-IDF project build (after project()): compile the fixed copy in
# LVGL's library, when the build has LVGL at all. The host test includes this
# file with `cmake -P`, and the simulator calls the functions above itself,
# so neither reaches here.
if(NOT CMAKE_SCRIPT_MODE_FILE AND COMMAND idf_build_get_property)
    idf_build_get_property(_muse_lvgl_components BUILD_COMPONENTS)
    if(lvgl__lvgl IN_LIST _muse_lvgl_components)
        idf_component_get_property(_muse_lvgl_lib lvgl__lvgl COMPONENT_LIB)
        idf_component_get_property(_muse_lvgl_dir lvgl__lvgl COMPONENT_DIR)
        # 9.6 moved the public headers: the root lv_version.h only forwards to
        # the one under include/lvgl, so look there first.
        set(_muse_lvgl_version "${_muse_lvgl_dir}/include/lvgl/lv_version.h")
        if(NOT EXISTS "${_muse_lvgl_version}")
            set(_muse_lvgl_version "${_muse_lvgl_dir}/lv_version.h")
        endif()
        if(EXISTS "${_muse_lvgl_version}")
            file(STRINGS "${_muse_lvgl_version}" _muse_lvgl_major REGEX "define LVGL_VERSION_MAJOR")
            file(STRINGS "${_muse_lvgl_version}" _muse_lvgl_minor REGEX "define LVGL_VERSION_MINOR")
            file(STRINGS "${_muse_lvgl_version}" _muse_lvgl_patch REGEX "define LVGL_VERSION_PATCH")
            string(REGEX MATCH "[0-9]+" _muse_lvgl_major "${_muse_lvgl_major}")
            string(REGEX MATCH "[0-9]+" _muse_lvgl_minor "${_muse_lvgl_minor}")
            string(REGEX MATCH "[0-9]+" _muse_lvgl_patch "${_muse_lvgl_patch}")
            if(NOT "${_muse_lvgl_major}.${_muse_lvgl_minor}.${_muse_lvgl_patch}" STREQUAL
               "${MUSE_LVGL_TRANSFORM_FIX_VERSION}")
                message(FATAL_ERROR
                    "LVGL is ${_muse_lvgl_major}.${_muse_lvgl_minor}.${_muse_lvgl_patch}, the transform fix was "
                    "made for ${MUSE_LVGL_TRANSFORM_FIX_VERSION}: re-check lv_draw_sw_transform.c and update "
                    "cmake/lvgl_transform_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
            endif()
        endif()
        muse_lvgl_transform_fix_file("${_muse_lvgl_dir}/src/draw/sw/lv_draw_sw_transform.c"
                                     "${CMAKE_BINARY_DIR}/lvgl_transform_fix" _muse_lvgl_fixed)
        muse_lvgl_transform_fix_target(${_muse_lvgl_lib} "${_muse_lvgl_fixed}"
                                       "${_muse_lvgl_dir}/src/draw/sw/lv_draw_sw_transform.c")
        message(STATUS "LVGL ${MUSE_LVGL_TRANSFORM_FIX_VERSION}: image transform reads kept inside the source "
                       "(cmake/lvgl_transform_fix.cmake)")
    endif()
endif()
