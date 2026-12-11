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
# drawn. A draw buffer over the caller's own memory gets the same shape
# checks: lv_draw_buf_init() asks the memory to hold the colour rows, as LVGL
# sizes its canvas and display buffers, and lv_draw_buf_from_image() asks an
# image's data to hold all of it (an indexed image's palette, an RGB565A8
# image's alpha plane). So an RGB565A8 canvas set with lv_canvas_set_buffer(),
# which records only the colour rows, isn't drawn: give it a buffer from
# lv_draw_buf_create() with lv_canvas_set_draw_buf(). Two of LVGL's callers
# handed lv_draw_buf_init() a shape the header can't hold and relied on a
# later reshape, so the build compiles fixed copies of them too: the
# deprecated lv_snapshot_take_to_buf() (src/draw/snapshot/lv_snapshot.c)
# passed its buffer's size as a stride and ignored the result, and now starts
# with LV_STRIDE_AUTO and checks it; a display's buffers
# (src/display/lv_display.c) were described with the display's width and a
# height from their size, which LVGL never draws with (each use reshapes
# them), and are now described only as wide and high as their stride and size
# hold. Both take the same buffers as before, and a display keeps its buffers
# when it's handed ones lv_draw_buf_init() refuses, or a full-screen one it
# fits neither way round. lv_draw_buf_reshape() refuses a buffer of no known
# format, as a refused lv_draw_buf_init() leaves one.
# lv_draw_buf_adjust_stride() refuses RGB565A8, whose alpha plane it would
# leave behind.
#
# Only lvgl__lvgl, the lvgl/lvgl component, gets the fixed copies:
# cmake/lvgl_component.cmake stops a build whose LVGL is in another component.
#
# LVGL must be 9.6.0, each edit must match its file exactly once and each
# result must have its sha256 below, or the build stops. On an LVGL version
# bump, check whether the release fixes it (then drop this file) or re-derive
# the edits and the hashes. The host test tests/test_lvgl_draw_buf_fix.py runs
# the edits on 9.6.0's files (tests/vectors/lvgl/{draw_buf,snapshot,display}_9.6.0.c),
# and the simulator's muse_draw_buf test draws with them under AddressSanitizer.

set(MUSE_LVGL_DRAW_BUF_FIX_VERSION "9.6.0")
# sha256 of the fixed copy: 9.6.0's lv_draw_buf.c with the edits below.
set(MUSE_LVGL_DRAW_BUF_FIX_SHA256 "93d0ff7af3397258e5648d7c3fc71bcc63ccb5b6a27235082b13c94b8f6ebf72")
# sha256 of the fixed lv_snapshot.c and lv_display.c: 9.6.0's with the edits in
# muse_lvgl_snapshot_fix_text() and muse_lvgl_display_fix_text().
set(MUSE_LVGL_SNAPSHOT_FIX_SHA256 "9db14154922af1533e8870e395da396feba8a24494704b08d0c9c769f1a436d1")
set(MUSE_LVGL_DISPLAY_FIX_SHA256 "a2b9503e9d72f997663c7a61305a7643f998f12b8d1a60216775d7f4655234f1")
# The files fixed copies are compiled for, from the root of LVGL's tree.
set(MUSE_LVGL_DRAW_BUF_FIX_SOURCES src/draw/lv_draw_buf.c src/draw/snapshot/lv_snapshot.c src/display/lv_display.c)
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
        lv_memzero(buf, sizeof(lv_draw_buf_t));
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
        muse_lvgl_draw_buf_fix_once("${code}" "${old${i}}" "${new${i}}" "edit ${i} of lv_draw_buf.c" code)
    endforeach()
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# Replaces `old` with `new` in `code` into out_var, stopping the build unless
# `old` is in `code` exactly once (`what` names the edit for the message).
function(muse_lvgl_draw_buf_fix_once code old new what out_var)
    string(LENGTH "${code}" whole)
    string(REPLACE "${old}" "" without "${code}")
    string(LENGTH "${without}" rest)
    string(LENGTH "${old}" size)
    math(EXPR count "(${whole} - ${rest}) / ${size}")
    if(NOT count EQUAL 1)
        message(FATAL_ERROR
            "LVGL draw buffer fix: ${what} matches ${count} times, not once (not LVGL "
            "${MUSE_LVGL_DRAW_BUF_FIX_VERSION}'s text any more): re-check it and update or drop "
            "cmake/lvgl_draw_buf_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
    endif()
    string(REPLACE "${old}" "${new}" code "${code}")
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# Rewrites lv_snapshot.c's text (code) into out_var: lv_snapshot_take_to_buf()
# starts its 1x1 draw buffer with an automatic stride, the buffer's size only as
# its capacity, and returns lv_draw_buf_init()'s refusal.
function(muse_lvgl_snapshot_fix_text code out_var)
    muse_lvgl_draw_buf_fix_once("${code}" [=[
    lv_draw_buf_init(&draw_buf, 1, 1, cf, buf_size, buf, buf_size);
    lv_result_t res = lv_snapshot_take_to_draw_buf(obj, cf, &draw_buf);
]=] [=[
    /*A 1x1 start that lv_snapshot_take_to_draw_buf() reshapes to the object: the buffer's size is its
     *capacity, not a stride (the header can't hold one past 64 KB)*/
    lv_result_t res = lv_draw_buf_init(&draw_buf, 1, 1, cf, LV_STRIDE_AUTO, buf, buf_size);
    if(res != LV_RESULT_OK) return res;
    res = lv_snapshot_take_to_draw_buf(obj, cf, &draw_buf);
]=] "the edit of lv_snapshot.c" code)
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# Rewrites lv_display.c's text (code) into out_var. The display's buffers are
# reshaped to what they draw before each use (refr_area()): a partial one from
# its size alone, a full-screen one with its stride when the caller gave one,
# rows of the display's width or, turned a quarter, of its height. So they're
# described with the caller's stride (an automatic one where a partial buffer's
# can't be held), only as wide and as high as that stride and their size hold.
# The display takes new buffers only once lv_draw_buf_init() accepts them and,
# full-screen, once a trial reshape like a refresh's fits them one way round
# (as well as LVGL's own check against the display's height), shaped as it
# fits for both buffers; otherwise it keeps the ones it has.
function(muse_lvgl_display_fix_text code out_var)
    muse_lvgl_draw_buf_fix_once("${code}" [=[
    else {
        LV_CHECK_ARG_FORMAT_MSG(stride * h <= buf_size, return, "%s mode requires screen sized buffer(s)",
                                render_mode == LV_DISPLAY_RENDER_MODE_FULL ? "FULL" : "DIRECT");
    }

    lv_draw_buf_init(&disp->_static_buf1, w, h, cf, stride, buf1, buf_size);
]=] [=[
    else {
        LV_CHECK_ARG_FORMAT_MSG(stride * h <= buf_size, return, "%s mode requires screen sized buffer(s)",
                                render_mode == LV_DISPLAY_RENDER_MODE_FULL ? "FULL" : "DIRECT");
    }

    /*Each use reshapes the buffer to what it draws (refr_area()): a partial one from its size alone, a
     *full-screen one with this stride when it's given, rows of the display's width or, turned a quarter,
     *of its height. So keep the stride (an automatic one where a partial buffer's can't be held), with a
     *width and a height the stride, the size and the header hold*/
    uint32_t bpp = lv_color_format_get_bpp(cf);
    uint32_t hor = w;
    uint32_t ver = (uint32_t)lv_display_get_original_vertical_resolution(disp);
    if(render_mode == LV_DISPLAY_RENDER_MODE_PARTIAL && stride > 0xFFFF) {
        stride = lv_draw_buf_width_to_stride(w, cf);
    }
    if(bpp && (uint64_t)w * bpp > (uint64_t)stride * 8) w = (uint32_t)(((uint64_t)stride * 8) / bpp);
    if(stride && h > buf_size / stride) h = buf_size / stride;
    if(h > 0xFFFF) h = LV_MIN(ver, 0xFFFFu);

    lv_draw_buf_init(&disp->_static_buf1, w, h, cf, stride, buf1, buf_size);
]=] "edit 1 of lv_display.c" code)
    muse_lvgl_draw_buf_fix_once("${code}" [=[
    lv_draw_buf_init(&disp->_static_buf1, w, h, cf, stride, buf1, buf_size);
    if(buf2) {
        lv_draw_buf_init(&disp->_static_buf2, w, h, cf, stride, buf2, buf_size);
    }
    lv_display_set_draw_buffers(disp, &disp->_static_buf1, buf2 ? &disp->_static_buf2 : NULL);
]=] [=[
    /*Shaped aside first: buffers lv_draw_buf_init() refuses leave the display the ones it has, and so
     *does a full-screen one LVGL can't draw either way round (reshaped, as each refresh does, to the
     *display or to the display turned a quarter)*/
    lv_draw_buf_t new_buf1;
    lv_draw_buf_t new_buf2;
    lv_memzero(&new_buf2, sizeof(new_buf2));
    if(lv_draw_buf_init(&new_buf1, w, h, cf, stride, buf1, buf_size) != LV_RESULT_OK ||
       (buf2 && lv_draw_buf_init(&new_buf2, w, h, cf, stride, buf2, buf_size) != LV_RESULT_OK)) {
        LV_LOG_WARN("Buffers refused: the display keeps its own");
        return;
    }
    if(render_mode != LV_DISPLAY_RENDER_MODE_PARTIAL) {
        uint32_t draw_stride = is_auto_stride ? LV_STRIDE_AUTO : stride;
        uint32_t draw_w = hor;
        uint32_t draw_h = ver;
        lv_draw_buf_t probe = new_buf1;
        if(lv_draw_buf_reshape(&probe, cf, draw_w, draw_h, draw_stride) == NULL) {
            draw_w = ver;
            draw_h = hor;
            probe = new_buf1;
            if(lv_draw_buf_reshape(&probe, cf, draw_w, draw_h, draw_stride) == NULL) {
                LV_LOG_WARN("The buffer fits the display neither way round: the display keeps its own");
                return;
            }
        }
        /*Both shaped as LVGL draws them: the second is synchronized from the first before its own first
         *draw (refr_sync_areas())*/
        new_buf1 = probe;
        if(buf2) lv_draw_buf_reshape(&new_buf2, cf, draw_w, draw_h, draw_stride);
    }
    disp->_static_buf1 = new_buf1;
    if(buf2) {
        disp->_static_buf2 = new_buf2;
    }
    lv_display_set_draw_buffers(disp, &disp->_static_buf1, buf2 ? &disp->_static_buf2 : NULL);
]=] "edit 2 of lv_display.c" code)
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# Writes `code` to `out` unless it already holds it (so the copy isn't rebuilt).
function(muse_lvgl_draw_buf_fix_write out code)
    get_filename_component(parent "${out}" DIRECTORY)
    file(MAKE_DIRECTORY "${parent}")
    set(previous "")
    if(EXISTS "${out}")
        file(READ "${out}" previous)
    endif()
    if(NOT previous STREQUAL code)
        file(WRITE "${out}" "${code}")
    endif()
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

# Writes the fixed copies of MUSE_LVGL_DRAW_BUF_FIX_SOURCES (LVGL's tree at
# `lvgl_dir`) under `dir` and hands back their paths. Shared by the firmware
# build below and the simulator (simulator/CMakeLists.txt).
function(muse_lvgl_draw_buf_fix_file lvgl_dir dir out_var)
    muse_lvgl_draw_buf_version("${lvgl_dir}" ver)
    if(NOT ver STREQUAL MUSE_LVGL_DRAW_BUF_FIX_VERSION)
        message(FATAL_ERROR
            "LVGL is '${ver}', the draw buffer fix was made for ${MUSE_LVGL_DRAW_BUF_FIX_VERSION}: re-check "
            "lv_draw_buf.c, lv_snapshot.c and lv_display.c and update or drop cmake/lvgl_draw_buf_fix.cmake "
            "(esp32/AGENTS.md, Configuration gotchas).")
    endif()
    set(fixed "")
    foreach(rel IN LISTS MUSE_LVGL_DRAW_BUF_FIX_SOURCES)
        set(src "${lvgl_dir}/${rel}")
        if(NOT EXISTS "${src}")
            message(FATAL_ERROR "LVGL draw buffer fix: LVGL ${ver} has no ${src}: update cmake/lvgl_draw_buf_fix.cmake.")
        endif()
        file(READ "${src}" code)
        get_filename_component(name "${rel}" NAME_WE)    # lv_draw_buf, lv_snapshot, lv_display
        string(REGEX REPLACE "^lv_" "" part "${name}")
        if(part STREQUAL "draw_buf")
            muse_lvgl_draw_buf_fix_text("${code}" code)
        elseif(part STREQUAL "snapshot")
            muse_lvgl_snapshot_fix_text("${code}" code)
        elseif(part STREQUAL "display")
            muse_lvgl_display_fix_text("${code}" code)
        else()
            message(FATAL_ERROR "LVGL draw buffer fix: no edits for ${rel}.")
        endif()
        string(TOUPPER "${part}" part)
        string(SHA256 fixed_sha "${code}")
        if(NOT fixed_sha STREQUAL MUSE_LVGL_${part}_FIX_SHA256)
            message(FATAL_ERROR
                "LVGL draw buffer fix: the fixed copy of ${src} isn't the one this fix was made for: sha256 "
                "${fixed_sha}. Re-check ${rel} and cmake/lvgl_draw_buf_fix.cmake (esp32/AGENTS.md, "
                "Configuration gotchas).")
        endif()
        # At the original's path under `dir`, so the copy's relative includes,
        # tried first beside it, stay in `dir` and fall back to LVGL's tree.
        muse_lvgl_draw_buf_fix_write("${dir}/${rel}" "${code}")
        list(APPEND fixed "${dir}/${rel}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}")
    endforeach()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MUSE_LVGL_DRAW_BUF_FIX_FILE}")
    set(${out_var} "${fixed}" PARENT_SCOPE)
endfunction()

# Swaps the fixed copies (`fixed`, from muse_lvgl_draw_buf_fix_file()) into a
# target's sources, in place of LVGL's own under `lvgl_dir`, whose directories
# the copies still include from.
function(muse_lvgl_draw_buf_fix_target target fixed lvgl_dir)
    get_target_property(srcs ${target} SOURCES)
    set(i 0)
    foreach(copy IN LISTS fixed)   # in MUSE_LVGL_DRAW_BUF_FIX_SOURCES' order
        list(GET MUSE_LVGL_DRAW_BUF_FIX_SOURCES ${i} rel)
        math(EXPR i "${i} + 1")
        string(REPLACE "." "\\." pattern "${rel}")
        set(new_srcs "")
        set(swapped 0)
        foreach(s IN LISTS srcs)
            if(s MATCHES "(^|/)${pattern}$")
                list(APPEND new_srcs "${copy}")
                math(EXPR swapped "${swapped} + 1")
            else()
                list(APPEND new_srcs "${s}")
            endif()
        endforeach()
        if(NOT swapped EQUAL 1)
            message(FATAL_ERROR "LVGL draw buffer fix: ${rel} isn't in ${target}'s sources once "
                                "(${swapped}): update cmake/lvgl_draw_buf_fix.cmake.")
        endif()
        set(srcs ${new_srcs})
        # The copy is compiled outside LVGL's tree, so its own relative
        # includes need the original's directory, in the directory scope that
        # compiles the target.
        get_filename_component(src_dir "${lvgl_dir}/${rel}" DIRECTORY)
        set_source_files_properties("${copy}" TARGET_DIRECTORY ${target} PROPERTIES INCLUDE_DIRECTORIES "${src_dir}")
    endforeach()
    set_property(TARGET ${target} PROPERTY SOURCES ${srcs})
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
        muse_lvgl_draw_buf_fix_target(${_muse_lvgl_db_lib} "${_muse_lvgl_db_fixed}" "${_muse_lvgl_db_dir}")
        message(STATUS "LVGL ${MUSE_LVGL_DRAW_BUF_FIX_VERSION}: draw buffer sizes in 64 bits "
                       "(cmake/lvgl_draw_buf_fix.cmake)")
    endif()
endif()
