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
# destination's width and writes outside it. Its `lo - base`, the per-row
# bases and the anchors' pivot sums are int32_t too, and overflow for an image
# wider than 32768 px at scale 1.
#
# Clamping the scales the firmware sets is not enough: LVGL itself computes a
# scale for LV_IMAGE_ALIGN_STRETCH/CONTAIN/COVER, the same walk serves object
# transforms and rotation, and a scale set before an image is attached outlives
# the check. So the build compiles a copy of that file with upstream's fix, the
# file exactly as lvgl/lvgl#11134 has it at fbed1bc (the build checks its
# sha256): each run of a row walk starts from a coordinate computed
# in 64 bits and then adds the step to the remaining fraction in 32 bits,
# split where |step| * length could leave int32_t. A 64-bit product for every
# pixel would be as exact, but a 32-bit core keeps it as a 64-bit induction
# variable: scaled and rotated draws then cost 17-38% more instructions than
# 9.6.0 on RV32. The sums are taken in 64 bits and narrowed at the end, and the
# interval is clamped to the row at both ends while still 64 bits.
#
# On an LVGL version bump, check whether upstream has the fix (then drop this
# file) or re-derive the edit. The host test tests/test_lvgl_transform_fix.py
# runs muse_lvgl_transform_fix_text() on upstream's row walks.

set(MUSE_LVGL_TRANSFORM_FIX_VERSION "9.6.0")
# sha256 of lv_draw_sw_transform.c at lvgl/lvgl#11134's head fbed1bc, which the
# edit below must reproduce from 9.6.0's file byte for byte.
set(MUSE_LVGL_TRANSFORM_FIX_SHA256 "401aebfc716d8e24e86614bac953a37247562ec00234fde3151e291872d4455c")

# How many times `needle` occurs in `text` (a list would split on its `;`).
function(muse_lvgl_transform_count text needle out_var)
    string(LENGTH "${text}" whole)
    string(REPLACE "${needle}" "" without "${text}")
    string(LENGTH "${without}" rest)
    string(LENGTH "${needle}" size)
    math(EXPR count "(${whole} - ${rest}) / ${size}")
    set(${out_var} "${count}" PARENT_SCOPE)
endfunction()

# Replaces every `old` in the variable `code_var` names with `new`, and appends
# how many there were to the list the variable `edits_var` names.
function(muse_lvgl_transform_edit code_var edits_var old new)
    muse_lvgl_transform_count("${${code_var}}" "${old}" n)
    string(REPLACE "${old}" "${new}" text "${${code_var}}")
    set(counts ${${edits_var}})
    list(APPEND counts ${n})
    set(${code_var} "${text}" PARENT_SCOPE)
    set(${edits_var} "${counts}" PARENT_SCOPE)
endfunction()

# Rewrites lv_draw_sw_transform.c's text (code) into out_var. Pure CMake, so
# the host test runs it with `cmake -P`. Sets MUSE_LVGL_TRANSFORM_FIX_WALKS
# (row walks rewritten), MUSE_LVGL_TRANSFORM_FIX_INTERVALS (interval clamps)
# and MUSE_LVGL_TRANSFORM_FIX_EDITS (how many times each other edit matched, a
# list in the order below) for the caller to check.
function(muse_lvgl_transform_fix_text code out_var)
    set(edits "")

    # The run of a row walk, next to the transform's own descriptor.
    muse_lvgl_transform_edit(code edits [=[
    int32_t angle;
    int32_t pivot_x_256;
    int32_t pivot_y_256;
    lv_point_t pivot;
} point_transform_dsc_t;
]=] [=[
    int32_t angle;
    lv_point_t pivot;
} point_transform_dsc_t;

/**
 * A run of a row walk: destination pixels next to each other whose source coordinates
 * (see `transform_coord()`) are produced by stepping. The run's first coordinate is
 * computed in 64 bits; after it `step` is added to the remaining fraction in 32 bits,
 * which is exact while |step| * (pixels - 1) <= INT32_MAX - 255.
 */
typedef struct {
    int32_t xq;     /**< x coordinate of the run's first pixel without its fraction */
    int32_t yq;     /**< y coordinate of the run's first pixel without its fraction */
    uint32_t xa;    /**< that x fraction (0..255) plus `xs_step` for each pixel since the first */
    uint32_t ya;    /**< that y fraction (0..255) plus `ys_step` for each pixel since the first */
    int32_t end;    /**< the first x after the run */
} transform_walk_t;
]=])
    muse_lvgl_transform_edit(code edits [=[
/**********************
 *  STATIC PROTOTYPES
 **********************/
]=] [=[
/**********************
 *  STATIC PROTOTYPES
 **********************/
/**
 * The source coordinate of the `x`-th destination pixel of a row. It gives the per-row
 * base, and the row walks step to the same values (see `transform_walk_start()`).
 * `step` is about 2^24 at scale 1 and `x` can reach the image's own width, so the
 * product needs 64 bits. The sum is narrowed only at the end: the fast walks only
 * run where `transform_safe_interval()` proved it lies inside the image.
 */
static inline int32_t transform_coord(int32_t base, int32_t step, int32_t x)
{
    return (int32_t)(base + (((int64_t)step * x) >> 8));
}

/**
 * Start a run at the destination pixel `x` (`x + x_offs` in the image's own space).
 * It ends at `x_to`, or earlier where 32 bit steps could overflow: where the run spans
 * more than about 32767 source pixels on either axis (over 128 pixels at scale 1).
 */
static inline void transform_walk_start(transform_walk_t * tw, int32_t x, int32_t x_to, int32_t x_offs,
                                        int32_t xs_base, int32_t xs_step, int32_t ys_base, int32_t ys_step)
{
    int64_t xp = (int64_t)xs_step * (x + x_offs);
    int64_t yp = (int64_t)ys_step * (x + x_offs);
    tw->xq = (int32_t)(xs_base + (xp >> 8));
    tw->yq = (int32_t)(ys_base + (yp >> 8));
    tw->xa = (uint32_t)(xp & 0xFF);
    tw->ya = (uint32_t)(yp & 0xFF);

    uint32_t sx = xs_step < 0 ? 0u - (uint32_t)xs_step : (uint32_t)xs_step;
    uint32_t sy = ys_step < 0 ? 0u - (uint32_t)ys_step : (uint32_t)ys_step;
    uint32_t s = LV_MAX(sx, sy);
    const uint32_t limit = (uint32_t)INT32_MAX - 255;
    if(s == 0 || (uint64_t)s * (uint32_t)(x_to - x - 1) <= limit) tw->end = x_to;
    else tw->end = x + (int32_t)(limit / s) + 1;
}

/**
 * The source coordinate of a run's current pixel, from one axis' `xq`/`xa` or `yq`/`ya`.
 * Unsigned addition wraps like the narrowing in `transform_coord()`.
 */
static inline int32_t transform_walk_coord(int32_t q, uint32_t a)
{
    return (int32_t)((uint32_t)q + (uint32_t)((int32_t)a >> 8));
}

]=])
    # The anchors and the per-row bases: sums in 64 bits, narrowed at the end.
    muse_lvgl_transform_edit(code edits [=[
    tr_dsc.pivot_x_256 = tr_dsc.pivot.x * 256;
    tr_dsc.pivot_y_256 = tr_dsc.pivot.y * 256;
]=] "")
    muse_lvgl_transform_edit(code edits
        "int32_t x0_ups = (int32_t)(((cosma * xin0 - sinma * yin0) * 64) / tr_dsc.scale_x) + tr_dsc.pivot_x_256 + 0x80;"
        "int32_t x0_ups = (int32_t)(((cosma * xin0 - sinma * yin0) * 64) / tr_dsc.scale_x - xin0 * 256 + 0x80);")
    muse_lvgl_transform_edit(code edits
        "int32_t y0_ups = (int32_t)(((sinma * xin0 + cosma * yin0) * 64) / tr_dsc.scale_y) + tr_dsc.pivot_y_256 + 0x80;"
        "int32_t y0_ups = (int32_t)(((sinma * xin0 + cosma * yin0) * 64) / tr_dsc.scale_y - yin0 * 256 + 0x80);")
    muse_lvgl_transform_edit(code edits "xs_ups = x0_ups + (int32_t)(((int64_t)sxy * y_abs) >> 8);"
                             "xs_ups = transform_coord(x0_ups, sxy, y_abs);")
    muse_lvgl_transform_edit(code edits "ys_ups = y0_ups + (int32_t)(((int64_t)syy * y_abs) >> 8);"
                             "ys_ups = transform_coord(y0_ups, syy, y_abs);")
    # transform_safe_interval: subtract in 64 bits, clamp both ends to the row before narrowing.
    muse_lvgl_transform_edit(code edits [=[
    /*Multiply instead of shifting: the difference can be negative and
     *left shifting a negative value is undefined behavior*/
    int64_t lo_n = (int64_t)(lo - base) * 256;
    int64_t hi_n = (int64_t)(hi - base) * 256 + 255;
]=] [=[
    /*Subtract in 64 bit: `base` can be anywhere in the int32_t range.
     *Multiply instead of shifting: the difference can be negative and
     *left shifting a negative value is undefined behavior.
     *Both ends are clamped to [x_from, x_to] while they are still 64 bit:
     *an end far outside that range would wrap when narrowed to int32_t.*/
    int64_t lo_n = ((int64_t)lo - base) * 256;
    int64_t hi_n = ((int64_t)hi - base) * 256 + 255;
]=])
    set(interval_old [=[
        if(from > x_to) from = x_to;
        if(to < x_from - 1) to = x_from - 1;
        if((int32_t)from > xa) xa = (int32_t)from;
        if((int32_t)(to + 1) < xb) xb = (int32_t)(to + 1);
]=])
    set(interval_new [=[
        if(from < x_from) from = x_from;
        if(from > x_to) from = x_to;
        if(to < (int64_t)x_from - 1) to = (int64_t)x_from - 1;
        if(to > x_to) to = x_to;
        if((int32_t)from > xa) xa = (int32_t)from;
        if(to + 1 < xb) xb = (int32_t)(to + 1);
]=])
    muse_lvgl_transform_count("${code}" "${interval_old}" interval_count)
    string(REPLACE "${interval_old}" "${interval_new}" code "${code}")

    # The row walks: `for(x = A; x < B; x++) { int32_t x_abs = x + OFFS;` followed by
    # the two coordinates `BX + ((xs_step * x_abs) >> 8)` and `BY + ((ys_step * x_abs) >> 8)`
    # become runs (transform_walk_start) whose pixels step in 32 bits. The loop's body
    # keeps its text, one level in; the run's loop closes at the line that closed the walk.
    set(done "")
    set(rest "${code}")
    set(walks 0)
    set(walk_re
        "\n( *)for\\(x = ([^;\n]+); x < ([^;\n]+); x\\+\\+\\) {\n *int32_t x_abs = x \\+ ([A-Za-z0-9_]+);\n([^\n]*)\n([^\n]*)\n")
    string(REGEX MATCH "${walk_re}" m "${rest}")
    while(m)
        set(ind "${CMAKE_MATCH_1}")
        set(from "${CMAKE_MATCH_2}")
        set(to "${CMAKE_MATCH_3}")
        set(offs "${CMAKE_MATCH_4}")
        set(line_x "${CMAKE_MATCH_5}")
        set(line_y "${CMAKE_MATCH_6}")
        if(NOT line_x MATCHES "([A-Za-z0-9_]+) \\+ \\(\\(xs_step \\* x_abs\\) >> 8\\)")
            message(FATAL_ERROR "LVGL transform fix: a row walk's first line isn't its x coordinate: ${line_x}")
        endif()
        set(base_x "${CMAKE_MATCH_1}")
        if(NOT line_y MATCHES "([A-Za-z0-9_]+) \\+ \\(\\(ys_step \\* x_abs\\) >> 8\\)")
            message(FATAL_ERROR "LVGL transform fix: a row walk's second line isn't its y coordinate: ${line_y}")
        endif()
        set(base_y "${CMAKE_MATCH_1}")
        string(REPLACE "${base_x} + ((xs_step * x_abs) >> 8)" "transform_walk_coord(tw.xq, tw.xa)" line_x "${line_x}")
        string(REPLACE "${base_y} + ((ys_step * x_abs) >> 8)" "transform_walk_coord(tw.yq, tw.ya)" line_y "${line_y}")

        string(FIND "${rest}" "${m}" at)
        string(LENGTH "${m}" m_len)
        string(SUBSTRING "${rest}" 0 ${at} before)
        math(EXPR body_at "${at} + ${m_len}")
        string(SUBSTRING "${rest}" ${body_at} -1 after)
        # The walk closes at the first line holding only `}` at the loop's own indent.
        string(FIND "${after}" "\n${ind}}\n" close)
        if(close EQUAL -1)
            message(FATAL_ERROR "LVGL transform fix: no closing brace for the row walk at `for(x = ${from}`")
        endif()
        string(SUBSTRING "${after}" 0 ${close} body)
        string(SUBSTRING "${after}" ${close} -1 tail)
        muse_lvgl_transform_count("${body}" "{" opens)
        muse_lvgl_transform_count("${body}" "}" closes)
        if(NOT opens EQUAL closes OR body MATCHES "x_abs")
            message(FATAL_ERROR "LVGL transform fix: the row walk at `for(x = ${from}` isn't the shape it was "
                                "made for: re-check lv_draw_sw_transform.c and update cmake/lvgl_transform_fix.cmake.")
        endif()
        # The body moves one level in, as upstream's formatter left it; empty lines stay empty.
        string(REPLACE "\n" "\n    " body "    ${line_x}\n${line_y}\n${body}")
        string(REPLACE "\n    \n" "\n\n" body "${body}")
        string(REPLACE "\n    \n" "\n\n" body "${body}")
        string(APPEND done "${before}\n${ind}for(x = ${from}; x < ${to};) {\n"
                           "${ind}    transform_walk_t tw;\n"
                           "${ind}    transform_walk_start(&tw, x, ${to}, ${offs}, ${base_x}, xs_step, ${base_y}, ys_step);\n"
                           "${ind}    for(; x < tw.end; x++, tw.xa += (uint32_t)xs_step, tw.ya += (uint32_t)ys_step) {\n"
                           "${body}\n${ind}    }")
        set(rest "${tail}")
        math(EXPR walks "${walks} + 1")
        string(REGEX MATCH "${walk_re}" m "${rest}")
    endwhile()
    string(APPEND done "${rest}")
    set(code "${done}")

    if(walks EQUAL 0)
        message(FATAL_ERROR
            "LVGL transform fix: no row walk to rewrite. Upstream changed the walk, or fixed it itself: "
            "re-check lv_draw_sw_transform.c and update or drop cmake/lvgl_transform_fix.cmake "
            "(esp32/AGENTS.md, Configuration gotchas).")
    endif()
    if(code MATCHES "\\(\\((xs|ys)_step \\* x_abs\\) >> 8\\)")
        message(FATAL_ERROR "LVGL transform fix: a row walk is still a 32-bit product.")
    endif()
    set(MUSE_LVGL_TRANSFORM_FIX_WALKS "${walks}" PARENT_SCOPE)
    set(MUSE_LVGL_TRANSFORM_FIX_INTERVALS "${interval_count}" PARENT_SCOPE)
    set(MUSE_LVGL_TRANSFORM_FIX_EDITS "${edits}" PARENT_SCOPE)
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# Writes the fixed copy of `src` under `dir` and hands back its path. Shared by
# the firmware build below and the simulator (simulator/CMakeLists.txt).
function(muse_lvgl_transform_fix_file src dir out_var)
    file(READ "${src}" code)
    muse_lvgl_transform_fix_text("${code}" code)
    # LVGL 9.6.0 has 17 row walks, two interval clamps (one for each sign of the
    # step) and exactly one place for each of the 8 other edits: another count
    # means another file.
    if(NOT MUSE_LVGL_TRANSFORM_FIX_WALKS EQUAL 17 OR NOT MUSE_LVGL_TRANSFORM_FIX_INTERVALS EQUAL 2
       OR NOT MUSE_LVGL_TRANSFORM_FIX_EDITS STREQUAL "1;1;1;1;1;1;1;1")
        message(FATAL_ERROR
            "LVGL transform fix: ${src} has ${MUSE_LVGL_TRANSFORM_FIX_WALKS} row walks (17), "
            "${MUSE_LVGL_TRANSFORM_FIX_INTERVALS} interval clamps (2) and matches the other edits "
            "${MUSE_LVGL_TRANSFORM_FIX_EDITS} times (each once). LVGL isn't ${MUSE_LVGL_TRANSFORM_FIX_VERSION} any "
            "more: re-check lv_draw_sw_transform.c and update or drop cmake/lvgl_transform_fix.cmake "
            "(esp32/AGENTS.md, Configuration gotchas).")
    endif()
    string(SHA256 fixed_sha "${code}")
    if(NOT fixed_sha STREQUAL MUSE_LVGL_TRANSFORM_FIX_SHA256)
        message(FATAL_ERROR
            "LVGL transform fix: the fixed copy of ${src} isn't upstream's file (lvgl/lvgl#11134 at fbed1bc): "
            "sha256 ${fixed_sha}. Re-check lv_draw_sw_transform.c and cmake/lvgl_transform_fix.cmake "
            "(esp32/AGENTS.md, Configuration gotchas).")
    endif()
    muse_lvgl_fix_write("${src}" "${dir}/lv_draw_sw_transform.c" "${code}")
    set(${out_var} "${dir}/lv_draw_sw_transform.c" PARENT_SCOPE)
endfunction()

# Writes a fixed copy's text to `out` when it changed (so its object rebuilds only
# then), and makes `src` and this file configure dependencies. The hash is of the
# text: on Windows file(WRITE) stores it with CRLF line ends, which compile the
# same, so the file on disk isn't hashed.
function(muse_lvgl_fix_write src out code)
    set(previous "")
    if(EXISTS "${out}")
        file(READ "${out}" previous)
    endif()
    if(NOT previous STREQUAL code)
        file(WRITE "${out}" "${code}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}" "${CMAKE_CURRENT_LIST_FILE}")
endfunction()

# LVGL 9.6.0's lv_image_buf_get_transformed_area transforms the image's last
# pixel's own corner, (w - 1, h - 1), where 9.5 transformed its outer corner,
# (w, h), and took one off after. 9.6 made that change together with its pivot
# (a percentage of w - 1) and pixel-centre sampling, which suit it for turned
# and shrunk images. But an image enlarged without turning ends one source
# pixel short of its far edge: nothing under its last column and row is drawn
# (an 8 px picture stretched over 232 px drew 203 of them). The build compiles a
# copy of lv_draw_image.c (muse_lvgl_image_area_fix_text), as for the row walks
# above, that takes the outer corner on each axis an unturned image is enlarged
# along, where the renderer repeats the last pixel up to it; a turned image and
# a shrunk axis keep 9.6.0's corners. The build checks the copy's sha256 (9.6.0's
# file with only that edit). LVGL's master still has the last-pixel corners: on
# an LVGL version bump, check the release (then drop the fix) or re-derive the
# edit and the hash.
set(MUSE_LVGL_IMAGE_AREA_FIX_SHA256 "681e2a2abaf9cca57377258196d0886d78722207b7863653108968b703c77c66")
set(_muse_lvgl_area_old "    lv_point_t p[4] = {
        {0, 0},
        {w - 1, 0},
        {0, h - 1},
        {w - 1, h - 1},
    };
    lv_point_transform(&p[0], angle, scale_x, scale_y, pivot, true);
    lv_point_transform(&p[1], angle, scale_x, scale_y, pivot, true);
    lv_point_transform(&p[2], angle, scale_x, scale_y, pivot, true);
    lv_point_transform(&p[3], angle, scale_x, scale_y, pivot, true);
    res->x1 = LV_MIN4(p[0].x, p[1].x, p[2].x, p[3].x);
    res->x2 = LV_MAX4(p[0].x, p[1].x, p[2].x, p[3].x);
    res->y1 = LV_MIN4(p[0].y, p[1].y, p[2].y, p[3].y);
    res->y2 = LV_MAX4(p[0].y, p[1].y, p[2].y, p[3].y);")
set(_muse_lvgl_area_new "    /* muse fix: an unturned image enlarged along an axis ends at its last pixel's far edge there, as in LVGL 9.5
     * (the renderer repeats the last pixel up to it; the last pixel's own corner leaves a whole source pixel's extent
     * out). A turned image and a shrunk axis keep 9.6.0's corners, which match its pivot and sampling. */
    bool far_x = angle == 0 && scale_x > LV_SCALE_NONE;
    bool far_y = angle == 0 && scale_y > LV_SCALE_NONE;
    lv_point_t p[4] = {
        {0, 0},
        {far_x ? w : w - 1, 0},
        {0, far_y ? h : h - 1},
        {far_x ? w : w - 1, far_y ? h : h - 1},
    };
    lv_point_transform(&p[0], angle, scale_x, scale_y, pivot, true);
    lv_point_transform(&p[1], angle, scale_x, scale_y, pivot, true);
    lv_point_transform(&p[2], angle, scale_x, scale_y, pivot, true);
    lv_point_transform(&p[3], angle, scale_x, scale_y, pivot, true);
    res->x1 = LV_MIN4(p[0].x, p[1].x, p[2].x, p[3].x);
    res->x2 = LV_MAX4(p[0].x, p[1].x, p[2].x, p[3].x) - (far_x ? 1 : 0);
    res->y1 = LV_MIN4(p[0].y, p[1].y, p[2].y, p[3].y);
    res->y2 = LV_MAX4(p[0].y, p[1].y, p[2].y, p[3].y) - (far_y ? 1 : 0);")

function(muse_lvgl_image_area_fix_text code out_var)
    muse_lvgl_transform_count("${code}" "${_muse_lvgl_area_old}" n)
    if(NOT n EQUAL 1)
        message(FATAL_ERROR
            "LVGL image area fix: lv_image_buf_get_transformed_area's corners found ${n} times, not once. "
            "Upstream changed it (or fixed it): re-check lv_draw_image.c and update or drop the fix in "
            "cmake/lvgl_transform_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
    endif()
    string(REPLACE "${_muse_lvgl_area_old}" "${_muse_lvgl_area_new}" code "${code}")
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# Writes the fixed copy of lv_draw_image.c (`src`) under `dir` and hands back its path.
function(muse_lvgl_image_area_fix_file src dir out_var)
    file(READ "${src}" code)
    muse_lvgl_image_area_fix_text("${code}" code)
    string(SHA256 fixed_sha "${code}")
    if(NOT fixed_sha STREQUAL MUSE_LVGL_IMAGE_AREA_FIX_SHA256)
        message(FATAL_ERROR
            "LVGL image area fix: the fixed copy of ${src} isn't LVGL ${MUSE_LVGL_TRANSFORM_FIX_VERSION}'s file with "
            "the corner edit: sha256 ${fixed_sha}. Re-check lv_draw_image.c and cmake/lvgl_transform_fix.cmake "
            "(esp32/AGENTS.md, Configuration gotchas).")
    endif()
    muse_lvgl_fix_write("${src}" "${dir}/lv_draw_image.c" "${code}")
    set(${out_var} "${dir}/lv_draw_image.c" PARENT_SCOPE)
endfunction()

# Both fixes for a target that compiles LVGL from `lvgl_dir` (its source tree), their copies under `dir`.
function(muse_lvgl_fixes_target target lvgl_dir dir)
    muse_lvgl_transform_fix_file("${lvgl_dir}/src/draw/sw/lv_draw_sw_transform.c" "${dir}" fixed)
    muse_lvgl_transform_fix_target(${target} "${fixed}" "${lvgl_dir}/src/draw/sw/lv_draw_sw_transform.c")
    muse_lvgl_image_area_fix_file("${lvgl_dir}/src/draw/lv_draw_image.c" "${dir}" fixed)
    muse_lvgl_transform_fix_target(${target} "${fixed}" "${lvgl_dir}/src/draw/lv_draw_image.c")
endfunction()

# Swaps the fixed copy into a target's sources, in place of LVGL's own
# (`src`, whose directory the copy still includes from): the source whose path
# ends in src's own directory and name (draw/sw/lv_draw_sw_transform.c,
# draw/lv_draw_image.c).
function(muse_lvgl_transform_fix_target target fixed src)
    get_target_property(srcs ${target} SOURCES)
    get_filename_component(src_name "${src}" NAME)
    get_filename_component(src_parent "${src}" DIRECTORY)
    get_filename_component(src_parent "${src_parent}" NAME)
    string(REPLACE "." "\\." src_tail "${src_parent}/${src_name}")
    set(new_srcs "")
    set(swapped 0)
    foreach(s IN LISTS srcs)
        if(s MATCHES "(^|/)${src_tail}$")
            list(APPEND new_srcs "${fixed}")
            math(EXPR swapped "${swapped} + 1")
        else()
            list(APPEND new_srcs "${s}")
        endif()
    endforeach()
    if(NOT swapped EQUAL 1)
        message(FATAL_ERROR "LVGL fix: ${src_name} isn't in ${target}'s sources "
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
                    "LVGL is ${_muse_lvgl_major}.${_muse_lvgl_minor}.${_muse_lvgl_patch}, the transform fixes were "
                    "made for ${MUSE_LVGL_TRANSFORM_FIX_VERSION}: re-check lv_draw_sw_transform.c and lv_draw_image.c "
                    "and update cmake/lvgl_transform_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
            endif()
        endif()
        muse_lvgl_fixes_target(${_muse_lvgl_lib} "${_muse_lvgl_dir}" "${CMAKE_BINARY_DIR}/lvgl_transform_fix")
        message(STATUS "LVGL ${MUSE_LVGL_TRANSFORM_FIX_VERSION}: image transform reads kept inside the source, "
                       "enlarged images drawn to their far edge (cmake/lvgl_transform_fix.cmake)")
    endif()
endif()
