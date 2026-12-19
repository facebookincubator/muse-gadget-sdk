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

# esp_lvgl_adapter's pause handshake and interrupt-mode touch read, fixed at
# build time (AGENTS.md, Configuration gotchas).
#
# espressif/esp_lvgl_adapter 0.6.4's esp_lv_adapter_pause() marks the adapter
# paused and only then clears any pending acknowledgement from the pause
# semaphore. The LVGL worker acknowledges as soon as it sees the mark, so an
# acknowledgement landing between the two is taken by the clear, and the
# pause then waits for one that never comes: forever with -1, or until its
# timeout, which un-marks the adapter but leaves the worker asleep in
# ulTaskNotifyTake(portMAX_DELAY) with nobody to wake it (LVGL frozen). On a
# gadget that hung whatever paused LVGL (the video show task, the screen-off
# path) until the task watchdog reset the chip.
#
# Its interrupt-mode touch read (src/input/esp_lv_adapter_input_touch.c,
# lvgl_touch_read) also reads the controller only when its ISR has signalled
# touch_sem, and otherwise returns the last state again: a finger lift
# reported with no interrupt (or a missed one) leaves LVGL pressed until the
# next touch's interrupt. Multi-control mode (lvgl_multi_touch_read) is
# unpatched and unused by any board.
#
# The fixes are applied to copies of the managed component's esp_lv_adapter.c
# and esp_lv_adapter_input_touch.c in the build directory (the managed
# component stays as downloaded, so the component manager's hashes still
# match), which the adapter's library then compiles in place of the originals:
#   1. the stale acknowledgement is cleared before the adapter is marked
#      paused, so the worker's acknowledgement can only come after it;
#   2. a pause that times out wakes the worker as it un-marks the adapter,
#      so LVGL runs on instead of sleeping for good;
#   3. while the last touch state is pressed and forced reads remain enabled,
#      every interrupt-mode read reads the panel so a lift is seen at the next
#      valid report; at rest the interrupt gates reads as before (no idle I2C
#      polling). If a forced read returns an error (on either
#      esp_lcd_touch_read_data() or custom_touch_read), keep the previous state
#      for that tick and skip esp_lcd_touch_get_data(); on ESP_ERR_NOT_FINISHED
#      (CST9220 no-usable-sample return: ACK-only, malformed header, or invalid
#      point count) keep polling up to 2 consecutive ticks and pause on the 3rd
#      in a row, and on every other error (including ESP_ERR_INVALID_RESPONSE)
#      pause immediately until the next interrupt-signalled read (touch_sem
#      taken in lvgl_touch_read) clears the flag. While paused, a lift with no
#      interrupt waits for the next interrupt, matching upstream.
# Our callers never wait unbounded on top of that: components/muse/
# muse_lvgl_hold.c pauses with a 500 ms timeout, retries once and then gives
# up the pause.
#
# Each edit must match the upstream text the expected number of times, or the
# build stops: on an adapter version bump (note: esp_lcd_touch_cst9220's README
# cites esp_lvgl_adapter >= 0.7.7 for skipped-sample recovery), check whether
# upstream fixed both the pause handshake and the interrupt-mode touch read
# (then drop this file) or re-derive the edits from the new sources. The host
# tests tests/test_lvgl_adapter_fix.py and tests/test_lvgl_adapter_touch_fix.py
# run muse_lvgl_adapter_fix_text() and muse_lvgl_adapter_touch_fix_text() on
# upstream's functions.

set(MUSE_LVGL_ADAPTER_FIX_VERSION "0.6.4")

# Rewrites esp_lv_adapter.c's text (code) into out_var. Pure CMake, so the
# host test runs it with `cmake -P`.
function(muse_lvgl_adapter_fix_text code out_var)
    # 1. clear the stale acknowledgement first, then mark the adapter paused
    set(old1 [=[
    s_ctx.pause_ack = false;
    s_ctx.paused = true;
]=])
    set(new1 [=[
    s_ctx.pause_ack = false;
    /* muse fix: clear a stale acknowledgement BEFORE marking the adapter
     * paused. The worker acknowledges as soon as it sees the mark; clearing
     * after it could take that acknowledgement, and the pause then waited
     * for good (cmake/esp_lvgl_adapter_fix.cmake). */
    if (s_ctx.pause_done_sem) {
        xSemaphoreTake(s_ctx.pause_done_sem, 0);
    }
    s_ctx.paused = true;
]=])
    # ... and the late clear goes
    set(old2 [=[
    xSemaphoreTake(s_ctx.pause_done_sem, 0); /* clear pending */
]=])
    set(new2 [=[
    /* muse fix: the stale acknowledgement was cleared before the mark */
]=])
    # 2. a timed-out pause wakes the worker it un-marks
    set(old3 [=[
    if (xSemaphoreTake(s_ctx.pause_done_sem, ticks) != pdTRUE) {
        s_ctx.paused = false;
        return ESP_ERR_TIMEOUT;
    }
]=])
    set(new3 [=[
    if (xSemaphoreTake(s_ctx.pause_done_sem, ticks) != pdTRUE) {
        s_ctx.paused = false;
        /* muse fix: the worker may already sleep in its paused wait: wake
         * it, or LVGL stays stopped with the adapter marked running */
        xTaskNotifyGive(s_ctx.task);
        return ESP_ERR_TIMEOUT;
    }
]=])
    foreach(i 1 2 3)
        string(FIND "${code}" "${old${i}}" first)
        string(FIND "${code}" "${old${i}}" last REVERSE)
        if(first EQUAL -1 OR NOT first EQUAL last)
            message(FATAL_ERROR
                "esp_lvgl_adapter pause fix: edit ${i} doesn't match esp_lv_adapter.c exactly once. "
                "The adapter isn't ${MUSE_LVGL_ADAPTER_FIX_VERSION} any more: re-check its pause handshake "
                "and update or drop cmake/esp_lvgl_adapter_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
        endif()
        string(REPLACE "${old${i}}" "${new${i}}" code "${code}")
    endforeach()
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# Rewrites esp_lv_adapter_input_touch.c's text (code) into out_var, requiring
# every edit to match `expected` times (2 in the component: LVGL v9 and v8;
# 1 in the host test vector). Pure CMake, so the host test runs it with
# `cmake -P`.
#
# In espressif/esp_lvgl_adapter 0.6.4's interrupt mode, lvgl_touch_read() reads
# the controller only when its ISR has signalled touch_sem, and otherwise
# hands LVGL the last state again: a lift reported with no interrupt (or a
# missed one) leaves the finger pressed until the next touch's interrupt.
# While the last state is pressed, read the panel on every LVGL read so a lift
# is seen at the next valid report; at rest the interrupt gates reads as before.
# If a forced read returns an error (esp_lcd_touch_read_data() or
# custom_touch_read), keep the previous state and skip esp_lcd_touch_get_data();
# keep polling across isolated ESP_ERR_NOT_FINISHED returns (pausing after 3 in
# a row) and pause immediately on every other error until the next
# interrupt-signalled read clears the flag.
function(muse_lvgl_adapter_touch_fix_text code expected out_var)
    set(old1 [=[
    lv_indev_state_t last_state;        /*!< Last touch state */
]=])
    set(new1 [=[
    lv_indev_state_t last_state;        /*!< Last touch state (muse fix below) */
    bool forced_read_paused;            /*!< muse fix: pause forced reads after an error until next interrupt-signalled read */
    bool forced_read_gone;              /*!< muse fix: keep forced reads while a lost press waits for a 0-point lift */
    uint8_t forced_not_finished;        /*!< muse fix: consecutive forced ESP_ERR_NOT_FINISHED count (pause at 3) */
]=])
    set(old2 [=[
    bool should_read = true;
    if (touch_ctx->with_irq) {
        /* In IRQ mode, only read if semaphore is available (signaled by ISR) */
        should_read = (xSemaphoreTake(touch_ctx->touch_sem, 0) == pdTRUE);
    }
]=])
    set(new2 [=[
    bool should_read = true;
    bool forced_read = false;
    if (touch_ctx->with_irq) {
        /* In IRQ mode, only read if semaphore is available (signaled by ISR) */
        should_read = (xSemaphoreTake(touch_ctx->touch_sem, 0) == pdTRUE);
        /* muse fix: while forced reads remain enabled, a finger down is read at
         * every read until it lifts so a no-interrupt lift is seen at the next
         * valid report. A failed forced read pauses forced reads (falling back
         * to upstream interrupt gating) until the next interrupt-signalled read
         * clears the flag (cmake/esp_lvgl_adapter_fix.cmake). */
        if (should_read) {
            touch_ctx->forced_read_paused = false;
            touch_ctx->forced_not_finished = 0;
        } else if ((touch_ctx->last_state == LV_INDEV_STATE_PRESSED || touch_ctx->forced_read_gone) &&
                   !touch_ctx->forced_read_paused) {
            should_read = true;
            forced_read = true;
        }
    }
]=])
    set(old3 [=[
        } else {
            esp_lcd_touch_read_data(touch_ctx->handle);
]=])
    set(new3 [=[
            if (ret == ESP_ERR_INVALID_STATE && count == 0) {
                /* muse fix: a lost press waiting for a 0-point lift
                 * (muse_lcd_touch_read): release LVGL now while keeping
                 * forced reads active (error-bounded by the callback) until a
                 * 0-point report clears gone. */
                touch_ctx->forced_read_gone = true;
                touch_ctx->forced_not_finished = 0;
                ret = ESP_OK;
            } else {
                if (forced_read && ret != ESP_OK) {
                    /* muse fix: same error-safe guard on custom_touch_read. */
                    if (ret != ESP_ERR_NOT_FINISHED || ++touch_ctx->forced_not_finished >= 3) {
                        touch_ctx->forced_read_paused = true;
                    }
                    data->point.x = touch_ctx->last_point.x;
                    data->point.y = touch_ctx->last_point.y;
                    data->state = touch_ctx->last_state;
                    return;
                }
                touch_ctx->forced_read_gone = false;
                touch_ctx->forced_not_finished = 0;
            }
        } else {
            esp_err_t read_ret = esp_lcd_touch_read_data(touch_ctx->handle);
            if (forced_read && read_ret != ESP_OK) {
                /* muse fix: keep the previous state for this tick and skip
                 * get_data(). Keep polling on isolated ESP_ERR_NOT_FINISHED
                 * (CST9220 no-usable-sample return), pausing after 3 in a row
                 * or on any other error until the next interrupt-signalled
                 * read clears the flag. */
                if (read_ret != ESP_ERR_NOT_FINISHED || ++touch_ctx->forced_not_finished >= 3) {
                    touch_ctx->forced_read_paused = true;
                }
                data->point.x = touch_ctx->last_point.x;
                data->point.y = touch_ctx->last_point.y;
                data->state = touch_ctx->last_state;
                return;
            }
            touch_ctx->forced_not_finished = 0;
]=])
    foreach(i 1 2 3)
        string(REPLACE "${old${i}}" "" _muse_tfix_rest "${code}")
        string(LENGTH "${code}" _muse_tfix_len)
        string(LENGTH "${_muse_tfix_rest}" _muse_tfix_rest_len)
        string(LENGTH "${old${i}}" _muse_tfix_old_len)
        math(EXPR _muse_tfix_n "(${_muse_tfix_len} - ${_muse_tfix_rest_len}) / ${_muse_tfix_old_len}")
        if(NOT _muse_tfix_n EQUAL expected)
            message(FATAL_ERROR
                "esp_lvgl_adapter touch fix: edit ${i} matches esp_lv_adapter_input_touch.c ${_muse_tfix_n} times, "
                "not ${expected}. The adapter isn't ${MUSE_LVGL_ADAPTER_FIX_VERSION} any more: re-check its "
                "interrupt-mode read and update or drop cmake/esp_lvgl_adapter_fix.cmake (esp32/AGENTS.md, "
                "Configuration gotchas).")
        endif()
        string(REPLACE "${old${i}}" "${new${i}}" code "${code}")
    endforeach()
    set(${out_var} "${code}" PARENT_SCOPE)
endfunction()

# In an ESP-IDF project build (after project()): compile the fixed copies in
# the adapter's library, when the build has the adapter at all. Plain-CMake
# host tests that include components/muse/CMakeLists.txt or this file with
# `cmake -P` skip it.
if(NOT CMAKE_SCRIPT_MODE_FILE AND COMMAND idf_build_get_property)
    idf_build_get_property(_muse_fix_components BUILD_COMPONENTS)
    set(_muse_fix_name "")
    foreach(_n espressif__esp_lvgl_adapter esp_lvgl_adapter)
        if(_n IN_LIST _muse_fix_components)
            set(_muse_fix_name ${_n})
            break()
        endif()
    endforeach()
    if(_muse_fix_name)
        idf_component_get_property(_muse_fix_lib ${_muse_fix_name} COMPONENT_LIB)
        idf_component_get_property(_muse_fix_dir ${_muse_fix_name} COMPONENT_DIR)
        set(_muse_fix_manifest "${_muse_fix_dir}/idf_component.yml")
        if(NOT EXISTS "${_muse_fix_manifest}")
            message(FATAL_ERROR
                "esp_lvgl_adapter fix: ${_muse_fix_manifest} is missing; cannot verify adapter version "
                "${MUSE_LVGL_ADAPTER_FIX_VERSION} (esp32/AGENTS.md, Configuration gotchas).")
        endif()
        file(STRINGS "${_muse_fix_manifest}" _muse_fix_ver REGEX "^version:")
        string(REPLACE "." "\\." _muse_fix_ver_re "${MUSE_LVGL_ADAPTER_FIX_VERSION}")
        if(NOT _muse_fix_ver MATCHES "^version: *[\"']?${_muse_fix_ver_re}[\"']? *$")
            message(FATAL_ERROR
                "esp_lvgl_adapter is '${_muse_fix_ver}', these fixes were made for "
                "${MUSE_LVGL_ADAPTER_FIX_VERSION}: re-check its pause handshake and interrupt-mode touch read "
                "and update cmake/esp_lvgl_adapter_fix.cmake (esp32/AGENTS.md, Configuration gotchas).")
        endif()
        set(_muse_fix_src "${_muse_fix_dir}/src/adapter/esp_lv_adapter.c")
        file(READ "${_muse_fix_src}" _muse_fix_code)
        muse_lvgl_adapter_fix_text("${_muse_fix_code}" _muse_fix_code)
        set(_muse_fix_out "${CMAKE_BINARY_DIR}/esp_lvgl_adapter_fix/esp_lv_adapter.c")
        set(_muse_fix_old "")
        if(EXISTS "${_muse_fix_out}")
            file(READ "${_muse_fix_out}" _muse_fix_old)
        endif()
        if(NOT _muse_fix_old STREQUAL _muse_fix_code)
            file(WRITE "${_muse_fix_out}" "${_muse_fix_code}")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_muse_fix_src}"
                     "${CMAKE_CURRENT_LIST_FILE}")
        get_target_property(_muse_fix_srcs ${_muse_fix_lib} SOURCES)
        set(_muse_fix_new_srcs "")
        set(_muse_fix_swapped 0)
        foreach(_s IN LISTS _muse_fix_srcs)
            if(_s MATCHES "(^|/)src/adapter/esp_lv_adapter\\.c$")
                list(APPEND _muse_fix_new_srcs "${_muse_fix_out}")
                math(EXPR _muse_fix_swapped "${_muse_fix_swapped} + 1")
            else()
                list(APPEND _muse_fix_new_srcs "${_s}")
            endif()
        endforeach()
        if(NOT _muse_fix_swapped EQUAL 1)
            message(FATAL_ERROR "esp_lvgl_adapter pause fix: esp_lv_adapter.c isn't in ${_muse_fix_lib}'s sources "
                                "once (${_muse_fix_swapped}): update cmake/esp_lvgl_adapter_fix.cmake.")
        endif()
        set(_muse_tfix_src "${_muse_fix_dir}/src/input/esp_lv_adapter_input_touch.c")
        file(READ "${_muse_tfix_src}" _muse_tfix_code)
        muse_lvgl_adapter_touch_fix_text("${_muse_tfix_code}" 2 _muse_tfix_code)
        set(_muse_tfix_out "${CMAKE_BINARY_DIR}/esp_lvgl_adapter_fix/esp_lv_adapter_input_touch.c")
        set(_muse_tfix_old "")
        if(EXISTS "${_muse_tfix_out}")
            file(READ "${_muse_tfix_out}" _muse_tfix_old)
        endif()
        if(NOT _muse_tfix_old STREQUAL _muse_tfix_code)
            file(WRITE "${_muse_tfix_out}" "${_muse_tfix_code}")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_muse_tfix_src}")
        set(_muse_tfix_srcs ${_muse_fix_new_srcs})
        set(_muse_fix_new_srcs "")
        set(_muse_fix_swapped 0)
        foreach(_s IN LISTS _muse_tfix_srcs)
            if(_s MATCHES "(^|/)src/input/esp_lv_adapter_input_touch\\.c$")
                list(APPEND _muse_fix_new_srcs "${_muse_tfix_out}")
                math(EXPR _muse_fix_swapped "${_muse_fix_swapped} + 1")
            else()
                list(APPEND _muse_fix_new_srcs "${_s}")
            endif()
        endforeach()
        if(NOT _muse_fix_swapped EQUAL 1)
            message(FATAL_ERROR "esp_lvgl_adapter touch fix: esp_lv_adapter_input_touch.c isn't in ${_muse_fix_lib}'s "
                                "sources once (${_muse_fix_swapped}): update cmake/esp_lvgl_adapter_fix.cmake.")
        endif()
        set_property(TARGET ${_muse_fix_lib} PROPERTY SOURCES ${_muse_fix_new_srcs})
        message(STATUS "esp_lvgl_adapter ${MUSE_LVGL_ADAPTER_FIX_VERSION}: pause handshake and touch read fixed (cmake/esp_lvgl_adapter_fix.cmake)")
    endif()
endif()
