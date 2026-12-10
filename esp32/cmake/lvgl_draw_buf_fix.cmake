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

# LVGL 9.6.0 can allocate a draw buffer smaller than its header says.
#
# lv_draw_buf.c computes a buffer's size in 32 bits and stores its width,
# height and stride in the image header's 16-bit fields without checking
# them. For a large enough shape the size wraps or a field is cut short, the
# allocation comes out far smaller than the shape, and clearing or drawing
# into it writes past the end. A transform layer is where the firmware meets
# it: an object much larger than the screen, transformed, gets a layer as
# large as itself.
#
# So the build compiles a copy of that file with the sizes in 64 bits:
# lv_draw_buf_create_ex() (behind lv_draw_buf_create()), lv_draw_buf_reshape()
# and lv_draw_buf_adjust_stride() refuse a shape whose width, height or stride
# doesn't fit the header, whose stride is shorter than one row of its pixels
# or, for RGB565A8, odd (LVGL lays out and reads its alpha plane in rows of
# half the stride), or whose size passes 2 GB (more than any board has; below
# it neither an allocator's alignment padding in a 32-bit size_t nor a signed
# 32-bit byte offset into the buffer can wrap). Every draw buffer LVGL
# allocates goes through lv_draw_buf_create_ex(). LVGL 9.6 skips a layer it
# can't allocate, as it does when memory runs out, so a refused layer isn't
# drawn. A draw buffer over the caller's own memory gets the same shape checks:
# lv_draw_buf_init() asks the memory to hold the colour rows, as LVGL sizes its
# canvas and display buffers, and lv_draw_buf_from_image() asks an image's data
# to hold all of it (an indexed image's palette, an RGB565A8 image's alpha
# plane). So an RGB565A8 canvas set with lv_canvas_set_buffer(), which records
# only the colour rows, isn't drawn: give it a buffer from lv_draw_buf_create()
# with lv_canvas_set_draw_buf(). The deprecated lv_snapshot_take_to_buf()
# passes its buffer's size as a stride, which the header can't hold past 64 KB,
# so it fails for such a buffer (lv_draw_buf_reshape() refuses the buffer of no
# format a refused lv_draw_buf_init() leaves): use
# lv_snapshot_take_to_draw_buf(). A partial display buffer with room for more
# than 65535 rows is refused the same way: give the display what it draws.
# lv_draw_buf_adjust_stride() refuses RGB565A8, whose alpha plane it would
# leave behind.
#
# Only lvgl__lvgl, the lvgl/lvgl component, gets the fixed copy:
# cmake/lvgl_component.cmake stops a build whose LVGL is in another component.
#
# LVGL must be 9.6.0, each edit must match its file exactly once and the
# result must have the sha256 below, or the build stops. On an LVGL version
# bump, check whether the release fixes it (then drop this file) or re-derive
# the edits and the hash. The host test tests/test_lvgl_draw_buf_fix.py runs
# the edits on 9.6.0's file (tests/vectors/lvgl/draw_buf_9.6.0.c), and the
# simulator's muse_draw_buf test draws such a layer under AddressSanitizer.

set(MUSE_LVGL_DRAW_BUF_FIX_VERSION "9.6.0")
# sha256 of the fixed copy: 9.6.0's lv_draw_buf.c with the edits below.
set(MUSE_LVGL_DRAW_BUF_FIX_SHA256 "be4666ec6b9f67e6515f5a1e034c9ebd363878bac4f8793869d0757cef2882e2")
set(MUSE_LVGL_DRAW_BUF_FIX_FILE "${CMAKE_CURRENT_LIST_FILE}")

# Rewrites lv_draw_buf.c's text (code) into out_var. Pure CMake, so the host
# test runs it with `cmake -P`.
function(muse_lvgl_draw_buf_fix_text code out_var)
    set(old1 [=[
static uint32_t _calculate_draw_buf_size(uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride);
]=])
    set(new1 [=[
static uint64_t _calculate_draw_buf_size(uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride);
static uint64_t draw_buf_layout_size(uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride);
static bool draw_buf_shape_fits(uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride, uint64_t size);
]=])
    set(old2 [=[
    LV_PROFILER_DRAW_BEGIN;
    lv_draw_buf_t * draw_buf = lv_malloc_zeroed(sizeof(lv_draw_buf_t));
    LV_ASSERT_MALLOC(draw_buf);
    if(draw_buf == NULL) {
        LV_PROFILER_DRAW_END;
        return NULL;
    }
    if(stride == LV_STRIDE_AUTO) stride = lv_draw_buf_width_to_stride(w, cf);

    uint32_t size = _calculate_draw_buf_size(w, h, cf, stride);

    void * buf = draw_buf_malloc(handlers, size, cf);
    /*Do not assert here as LVGL or the app might just want to try creating a draw_buf*/
    if(buf == NULL) {
        LV_LOG_WARN("No memory: %"LV_PRIu32"x%"LV_PRIu32", cf: %d, stride: %"LV_PRIu32", %"LV_PRIu32"Byte, ",
                    w, h, cf, stride, size);
]=])
    set(new2 [=[
    if(stride == LV_STRIDE_AUTO) stride = lv_draw_buf_width_to_stride(w, cf);

    uint64_t size = _calculate_draw_buf_size(w, h, cf, stride);
    if(!draw_buf_shape_fits(w, h, cf, stride, size)) {
        LV_LOG_WARN("Bad shape: %"LV_PRIu32"x%"LV_PRIu32", cf: %d, stride: %"LV_PRIu32, w, h, cf, stride);
        return NULL;
    }

    LV_PROFILER_DRAW_BEGIN;
    lv_draw_buf_t * draw_buf = lv_malloc_zeroed(sizeof(lv_draw_buf_t));
    LV_ASSERT_MALLOC(draw_buf);
    if(draw_buf == NULL) {
        LV_PROFILER_DRAW_END;
        return NULL;
    }

    void * buf = draw_buf_malloc(handlers, (size_t)size, cf);
    /*Do not assert here as LVGL or the app might just want to try creating a draw_buf*/
    if(buf == NULL) {
        LV_LOG_WARN("No memory: %"LV_PRIu32"x%"LV_PRIu32", cf: %d, stride: %"LV_PRIu32", %"LV_PRIu32"Byte, ",
                    w, h, cf, stride, (uint32_t)size);
]=])
    set(old3 [=[
    draw_buf->data_size = size;
    draw_buf->handlers = handlers;
]=])
    set(new3 [=[
    draw_buf->data_size = (uint32_t)size;
    draw_buf->handlers = handlers;
]=])
    set(old4 [=[
    uint32_t size = _calculate_draw_buf_size(w, h, cf, stride);

    if(size > draw_buf->data_size) {
]=])
    set(new4 [=[
    uint64_t size = _calculate_draw_buf_size(w, h, cf, stride);

    /*A buffer of no known format (as a refused lv_draw_buf_init() leaves it) has nothing to reshape*/
    if(cf == LV_COLOR_FORMAT_UNKNOWN || !draw_buf_shape_fits(w, h, cf, stride, size) || size > draw_buf->data_size) {
]=])
    set(old5 [=[
    uint32_t new_size = _calculate_draw_buf_size(w, h, header->cf, stride);
    if(new_size > src->data_size) {
]=])
    set(new5 [=[
    uint64_t new_size = _calculate_draw_buf_size(w, h, header->cf, stride);
    if(!draw_buf_shape_fits(w, h, header->cf, stride, new_size) || new_size > src->data_size) {
]=])
    set(old6 [=[
 * allocation size rather than the bytes actually in use).
 */
static uint32_t _calculate_draw_buf_size(uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride)
{
    uint32_t size;

    if(stride == 0) stride = lv_draw_buf_width_to_stride(w, cf);

    size = stride * h;
    if(cf == LV_COLOR_FORMAT_RGB565A8) {
        size += (stride / 2) * h; /*A8 mask*/
    }
    else if(LV_COLOR_FORMAT_IS_INDEXED(cf)) {
        /*@todo we have to include palette right before image data*/
        size += LV_COLOR_INDEXED_PALETTE_SIZE(cf) * 4;
    }

    return LV_ROUND_UP(size, LV_DRAW_BUF_ALIGN);
}
]=])
    set(new6 [=[
 * allocation size rather than the bytes actually in use).
 * The result is 64 bit: in 32 bits a large shape's size wraps and describes a far smaller buffer.
 */
static uint64_t _calculate_draw_buf_size(uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride)
{
    return LV_ROUND_UP(draw_buf_layout_size(w, h, cf, stride), LV_DRAW_BUF_ALIGN);
}

/**
 * The bytes a draw buffer's layout takes, not rounded: an indexed format's palette, the rows, and an
 * RGB565A8 buffer's alpha plane.
 */
static uint64_t draw_buf_layout_size(uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride)
{
    uint64_t size;

    if(stride == 0) stride = lv_draw_buf_width_to_stride(w, cf);

    size = (uint64_t)stride * h;
    if(cf == LV_COLOR_FORMAT_RGB565A8) {
        size += (uint64_t)(stride / 2) * h; /*A8 mask*/
    }
    else if(LV_COLOR_FORMAT_IS_INDEXED(cf)) {
        /*@todo we have to include palette right before image data*/
        size += LV_COLOR_INDEXED_PALETTE_SIZE(cf) * 4;
    }

    return size;
}

/**
 * Whether a draw buffer of this shape can be described and allocated: the header's width, height
 * and stride are 16 bit, a row of pixels fits the stride, an RGB565A8 stride is even (its alpha
 * plane is sized and read in rows of half the stride), and under 2 GB neither the allocator's
 * alignment padding in a 32 bit size_t nor a signed 32 bit byte offset into the buffer can wrap.
 */
static bool draw_buf_shape_fits(uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride, uint64_t size)
{
    uint64_t row = ((uint64_t)w * lv_color_format_get_bpp(cf) + 7) >> 3;
    bool planes = cf != LV_COLOR_FORMAT_RGB565A8 || stride % 2 == 0;
    return w <= 0xFFFF && h <= 0xFFFF && stride <= 0xFFFF && stride >= row && planes && size <= 0x7FFFFFFF;
}
]=])
    set(old7 [=[
    LV_CHECK_ARG_FORMAT_MSG(data_size >= stride * h,
                            return LV_RESULT_INVALID,
                            "Data size too small, required: %" LV_PRId32 ", provided: %" LV_PRId32,
                            stride * h, data_size);
]=])
    set(new7 [=[
    /*The caller's memory holds the colour rows, as LVGL sizes its canvas and display buffers (an
     *image's palette and alpha plane are lv_draw_buf_from_image()'s to check); in 64 bits, and
     *only for a shape the header below can hold*/
    uint64_t size = (uint64_t)stride * h;
    if(!draw_buf_shape_fits(w, h, cf, stride, size) || size > data_size) {
        LV_LOG_WARN("Bad shape or data size: %"LV_PRIu32"x%"LV_PRIu32", cf: %d, stride: %"LV_PRIu32", %"LV_PRIu32
                    " bytes", w, h, cf, stride, data_size);
        return LV_RESULT_INVALID;
    }
]=])
    set(old8 [=[
    const lv_result_t res = lv_draw_buf_init(buf, img->header.w, img->header.h, img->header.cf, img->header.stride,
                                             (void *)img->data, img->data_size);
]=])
    set(new8 [=[
    /*An image's data holds all of it: an indexed image's palette before its rows, an RGB565A8
     *image's alpha plane after them (the renderer reads both)*/
    uint32_t stride = img->header.stride;
    if(stride == LV_STRIDE_AUTO) stride = lv_draw_buf_width_to_stride(img->header.w, img->header.cf);
    uint64_t size = draw_buf_layout_size(img->header.w, img->header.h, img->header.cf, stride);
    if(!draw_buf_shape_fits(img->header.w, img->header.h, img->header.cf, stride, size) || size > img->data_size) {
        LV_LOG_WARN("Data size too small for the image: %"LV_PRIu32" bytes", img->data_size);
        return LV_RESULT_INVALID;
    }

    const lv_result_t res = lv_draw_buf_init(buf, img->header.w, img->header.h, img->header.cf, img->header.stride,
                                             (void *)img->data, img->data_size);
]=])
    set(old9 [=[
    /*Calculate the minimal stride allowed from bpp*/
    uint32_t bpp = lv_color_format_get_bpp(header->cf);
]=])
    set(new9 [=[
    /*RGB565A8 keeps its alpha plane after the colour rows, in rows of half the stride: moving only
     *the colour rows would leave it behind. (LVGL's image decoder never adjusts its stride.)*/
    if(header->cf == LV_COLOR_FORMAT_RGB565A8) {
        LV_LOG_WARN("An RGB565A8 stride can't be adjusted");
        LV_PROFILER_DRAW_END;
        return LV_RESULT_INVALID;
    }

    /*Calculate the minimal stride allowed from bpp*/
    uint32_t bpp = lv_color_format_get_bpp(header->cf);
]=])
    foreach(i 1 2 3 4 5 6 7 8 9)
        string(LENGTH "${code}" whole)
        string(REPLACE "${old${i}}" "" without "${code}")
        string(LENGTH "${without}" rest)
        string(LENGTH "${old${i}}" size)
        math(EXPR count "(${whole} - ${rest}) / ${size}")
        if(NOT count EQUAL 1)
            message(FATAL_ERROR
                "LVGL draw buffer fix: edit ${i} matches lv_draw_buf.c ${count} times, not once (not LVGL "
                "${MUSE_LVGL_DRAW_BUF_FIX_VERSION}'s text any more): re-check it and update or drop "
                "cmake/lvgl_draw_buf_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
        endif()
        string(REPLACE "${old${i}}" "${new${i}}" code "${code}")
    endforeach()
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# LVGL's version from the root of its tree (`lvgl_dir`), "" when unknown.
# 9.6 moved the defines to include/lvgl/lv_version.h; the root file only
# forwards to it.
function(muse_lvgl_draw_buf_version lvgl_dir out_var)
    set(ver "")
    foreach(f "${lvgl_dir}/include/lvgl/lv_version.h" "${lvgl_dir}/lv_version.h")
        if(ver STREQUAL "" AND EXISTS "${f}")
            file(STRINGS "${f}" lines REGEX "define LVGL_VERSION_(MAJOR|MINOR|PATCH) ")
            if(lines MATCHES "MAJOR +([0-9]+).*MINOR +([0-9]+).*PATCH +([0-9]+)")
                set(ver "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
            endif()
        endif()
    endforeach()
    set(${out_var} "${ver}" PARENT_SCOPE)
endfunction()

# Writes the fixed copy of LVGL's src/draw/lv_draw_buf.c (LVGL's tree at
# `lvgl_dir`) under `dir` and hands back its path. Shared by the firmware
# build below and the simulator (simulator/CMakeLists.txt).
function(muse_lvgl_draw_buf_fix_file lvgl_dir dir out_var)
    muse_lvgl_draw_buf_version("${lvgl_dir}" ver)
    if(NOT ver STREQUAL MUSE_LVGL_DRAW_BUF_FIX_VERSION)
        message(FATAL_ERROR
            "LVGL is '${ver}', the draw buffer fix was made for ${MUSE_LVGL_DRAW_BUF_FIX_VERSION}: re-check "
            "lv_draw_buf.c and update or drop cmake/lvgl_draw_buf_fix.cmake (esp32/AGENTS.md, Configuration "
            "gotchas).")
    endif()
    set(src "${lvgl_dir}/src/draw/lv_draw_buf.c")
    if(NOT EXISTS "${src}")
        message(FATAL_ERROR "LVGL draw buffer fix: LVGL ${ver} has no ${src}: update cmake/lvgl_draw_buf_fix.cmake.")
    endif()
    file(READ "${src}" code)
    muse_lvgl_draw_buf_fix_text("${code}" code)
    string(SHA256 fixed_sha "${code}")
    if(NOT fixed_sha STREQUAL MUSE_LVGL_DRAW_BUF_FIX_SHA256)
        message(FATAL_ERROR
            "LVGL draw buffer fix: the fixed copy of ${src} isn't the one this fix was made for: sha256 "
            "${fixed_sha}. Re-check lv_draw_buf.c and cmake/lvgl_draw_buf_fix.cmake (esp32/AGENTS.md, "
            "Configuration gotchas).")
    endif()
    set(out "${dir}/lv_draw_buf.c")
    set(previous "")
    if(EXISTS "${out}")
        file(READ "${out}" previous)
    endif()
    if(NOT previous STREQUAL code)
        file(WRITE "${out}" "${code}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}" "${MUSE_LVGL_DRAW_BUF_FIX_FILE}")
    set(${out_var} "${out}" PARENT_SCOPE)
endfunction()

# Swaps the fixed copy into a target's sources, in place of LVGL's own
# (`src`, whose directory the copy still includes from).
function(muse_lvgl_draw_buf_fix_target target fixed src)
    get_target_property(srcs ${target} SOURCES)
    set(new_srcs "")
    set(swapped 0)
    foreach(s IN LISTS srcs)
        if(s MATCHES "(^|/)src/draw/lv_draw_buf\\.c$")
            list(APPEND new_srcs "${fixed}")
            math(EXPR swapped "${swapped} + 1")
        else()
            list(APPEND new_srcs "${s}")
        endif()
    endforeach()
    if(NOT swapped EQUAL 1)
        message(FATAL_ERROR "LVGL draw buffer fix: lv_draw_buf.c isn't in ${target}'s sources once "
                            "(${swapped}): update cmake/lvgl_draw_buf_fix.cmake.")
    endif()
    set_property(TARGET ${target} PROPERTY SOURCES ${new_srcs})
    # The copy is compiled outside LVGL's tree, so its own relative includes
    # need the original's directory, in the directory scope that compiles the
    # target.
    get_filename_component(src_dir "${src}" DIRECTORY)
    set_source_files_properties("${fixed}" TARGET_DIRECTORY ${target} PROPERTIES INCLUDE_DIRECTORIES "${src_dir}")
endfunction()

# In an ESP-IDF project build (after project()): compile the fixed copy in
# LVGL's library, when the build has LVGL at all (cmake/lvgl_component.cmake
# has stopped a build whose LVGL is another component). The host test includes
# this file with `cmake -P`, and the simulator calls the functions above
# itself, so neither reaches here.
if(NOT CMAKE_SCRIPT_MODE_FILE AND COMMAND idf_build_get_property)
    idf_build_get_property(_muse_lvgl_db_components BUILD_COMPONENTS)
    if(lvgl__lvgl IN_LIST _muse_lvgl_db_components)
        idf_component_get_property(_muse_lvgl_db_lib lvgl__lvgl COMPONENT_LIB)
        idf_component_get_property(_muse_lvgl_db_dir lvgl__lvgl COMPONENT_DIR)
        muse_lvgl_draw_buf_fix_file("${_muse_lvgl_db_dir}" "${CMAKE_BINARY_DIR}/lvgl_draw_buf_fix"
                                    _muse_lvgl_db_fixed)
        muse_lvgl_draw_buf_fix_target(${_muse_lvgl_db_lib} "${_muse_lvgl_db_fixed}"
                                      "${_muse_lvgl_db_dir}/src/draw/lv_draw_buf.c")
        message(STATUS "LVGL ${MUSE_LVGL_DRAW_BUF_FIX_VERSION}: draw buffer sizes in 64 bits "
                       "(cmake/lvgl_draw_buf_fix.cmake)")
    endif()
endif()
