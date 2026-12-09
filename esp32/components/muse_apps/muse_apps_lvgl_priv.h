/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

/*
 * Between muse_apps_lvgl.c (LVGL's functions for apps, the "lvgl" import
 * module) and muse_apps_lvgl_cb.c (its callbacks: events, timers,
 * animations). Everything here runs under LVGL's lock.
 */

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "muse_apps_lvgl_table.h"   /* its types; the data is muse_apps_lvgl.c's */
#include "wasm_export.h"

/* Callback handles an app sees: a tag in the top byte (objects' handles
 * never set its top bit), a generation and a slot. */
#define MUSE_LVGL_TAG_MASK 0xFF000000u
#define MUSE_LVGL_TAG_TIMER 0x81000000u
#define MUSE_LVGL_TAG_DSC 0x82000000u
#define MUSE_LVGL_TAG_ANIM 0x83000000u
#define MUSE_LVGL_TAG_EVENT 0x84000000u
#define MUSE_LVGL_TAG_INDEV 0x85000000u
#define MUSE_LVGL_TAG_SERIES 0x86000000u
#define MUSE_LVGL_TAG_CURSOR 0x87000000u

/* ---- muse_apps_lvgl.c gives the callbacks ---- */

/* Stops the app with what was wrong, naming the call. In a soft call (one
 * LVGL's task makes for an animation) it only marks the call failed. */
void muse_apps_lvgl_fail(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
/* n bytes at an app address, or NULL if they aren't all in its memory. */
void *muse_apps_lvgl_app_bytes(wasm_module_inst_t inst, uint32_t addr, uint32_t n);
/* A NUL-terminated string at an app address, within 4096 bytes; NULL if not. */
const char *muse_apps_lvgl_app_string(wasm_module_inst_t inst, uint32_t addr);
/* The gadget's font for an app's stand-in, or NULL; and back (0: none seen). */
const lv_font_t *muse_apps_lvgl_font_of(wasm_module_inst_t inst, uint32_t app);
uint32_t muse_apps_lvgl_font_app(const lv_font_t *font);
/* The LVGL function the app's function table holds at slot (an exec_cb or
 * path_cb it took the address of), or NULL for one of its own. */
const muse_lvgl_fn_t *muse_apps_lvgl_slot_fn(uint32_t slot);
/* Whether an animation can run f on LVGL's task as its exec_cb. */
bool muse_apps_lvgl_exec_ok(const muse_lvgl_fn_t *f);
/* Calls f as the import does, from LVGL's task: a bad argument fails the
 * call, not the app. False if it failed. */
bool muse_apps_lvgl_soft_call(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint64_t *raw);

/* ---- muse_apps_lvgl_cb.c gives the calls ---- */

/* The LS_ calls for events, input devices, timers and animations. */
void muse_apps_lvgl_cb_special(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint64_t *raw);
/* An app's lv_timer_t * as the gadget's, or NULL. */
lv_timer_t *muse_apps_lvgl_timer(uint32_t handle);
/* An app's lv_anim_t *: one it set up (by its address, after lv_anim_init) or
 * one that ran (a handle); NULL for neither. */
lv_anim_t *muse_apps_lvgl_anim(uint32_t value);
/* The app instantiated: finds gadget_lvgl_support.c's trampolines. */
void muse_apps_lvgl_cb_start(wasm_module_inst_t inst);
/* The app stopped (its objects already gone, but for root): deletes its
 * timers and animations, takes its callbacks off root, frees the rest. */
void muse_apps_lvgl_cb_release(lv_obj_t *root);

/* ---- muse_apps_lvgl_draw.c gives charts, grids, images and canvases ---- */

/* Its LS_ calls: false for one that isn't. */
bool muse_apps_lvgl_draw_special(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint64_t *raw);
/* A chart's series or cursor by the app's handle, or NULL; a series' handle (0: none). */
lv_chart_series_t *muse_apps_lvgl_series(lv_obj_t *chart, uint32_t handle);
uint32_t muse_apps_lvgl_series_handle(lv_obj_t *chart, lv_chart_series_t *ser);
lv_chart_cursor_t *muse_apps_lvgl_cursor(lv_obj_t *chart, uint32_t handle);
/* A chart's axes after a call: LVGL divides by each one's max - min when it draws. */
void muse_apps_lvgl_chart_ranges(lv_obj_t *chart);
/* The app stopped: frees its handles and layers. */
void muse_apps_lvgl_draw_release(void);
