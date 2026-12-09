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
 * Between muse_apps_ui.c (the object table), muse_apps_canvas.c (cv_*) and
 * muse_apps_lvgl.c (LVGL's own functions). Everything here runs under LVGL's
 * lock.
 */

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

/* ---- muse_apps_ui.c gives the canvas ---- */

/* A live W_CANVAS object, with the canvas's own data in *ext (NULL until its
 * size is set); NULL for anything else. */
lv_obj_t *muse_apps_ui_canvas(int32_t handle, void **ext);
/* Pixels of images and canvases together: false, and nothing taken, past the
 * screen's own count (limits.image_pixels). */
bool muse_apps_ui_pixels_take(uint32_t n);
void muse_apps_ui_pixels_give(uint32_t n);
/* A FONT_ id's font, or NULL. */
const lv_font_t *muse_apps_ui_font(int32_t id);
/* A shared style owned by this app, or NULL for an invalid handle. */
const lv_style_t *muse_apps_ui_style(int32_t handle);

/* ---- muse_apps_ui.c gives LVGL's own API (muse_apps_lvgl.c) ---- */

/* A handle's live object (the root's for GADGET_UI_ROOT), or NULL. */
lv_obj_t *muse_apps_ui_obj(int32_t handle);
/* An object's handle, or 0 for one the app didn't make (LVGL's own parts,
 * the gadget's screen). */
int32_t muse_apps_ui_handle(const lv_obj_t *obj);
/* The app's root, or NULL. */
lv_obj_t *muse_apps_ui_root(void);
/* Where a live object keeps the app's user data (lv_obj_set_user_data), or NULL. */
uint32_t *muse_apps_ui_app_data(int32_t handle);
/* Room on obj for another of the app's styles: a shared one, or (local) a
 * selector it doesn't have yet. */
bool muse_apps_ui_style_room(lv_obj_t *obj, bool local, lv_style_selector_t sel);
/* The screen the app draws on, in pixels. */
void muse_apps_ui_screen(int *w, int *h);
/* A grid from the app's tracks (pixels, LV_GRID_FR(1..99), LV_GRID_CONTENT;
 * 1..8 a side), and a cell within its parent's: as ui_grid and ui_grid_cell. */
int32_t muse_apps_ui_grid_tracks(int32_t obj, const int32_t *cols, int n_cols, const int32_t *rows, int n_rows);
int32_t muse_apps_ui_grid_cell(int32_t obj, int32_t col_align, int32_t col, int32_t col_span, int32_t row_align,
                               int32_t row, int32_t row_span);
/* Whether the object has a grid's tracks. */
bool muse_apps_ui_has_grid(int32_t obj);
/* A series on a W_CHART, charged and counted as ui_chart_series's; NULL and
 * *err if not. Removing one gives its charge back. */
lv_chart_series_t *muse_apps_ui_chart_add(int32_t chart, lv_color_t color, lv_chart_axis_t axis, int32_t *err);
void muse_apps_ui_chart_remove(int32_t chart, lv_chart_series_t *ser);
/* A W_CANVAS's RGB565 buffer, w x h: as P_WIDTH and P_HEIGHT size it. */
int32_t muse_apps_ui_canvas_buffer(int32_t canvas, int32_t w, int32_t h);
/* A W_IMAGE's source: a copy of an image (header and data, within the pixel
 * limit), or a symbol (NULL: none), dropping what it had. */
int32_t muse_apps_ui_image_copy(int32_t obj, const lv_image_header_t *header, const void *data, uint32_t size);
int32_t muse_apps_ui_image_symbol(int32_t obj, const char *symbol);

/* ---- muse_apps_lvgl.c gives the object table ---- */

/* The app stopped and its objects are gone: frees its shared styles,
 * taking them off the root first (root may be NULL). */
void muse_apps_lvgl_release(lv_obj_t *root);
/* One of the app's objects is going: the app's animations of it go too (muse_apps_lvgl_cb.c). */
void muse_apps_lvgl_object_gone(int32_t handle);

/* ---- muse_apps_canvas.c gives the object table ---- */

/* P_WIDTH or P_HEIGHT set on a canvas: (re)allocates its RGB565 buffer once
 * both are known. 0, GADGET_ERR_ARG or GADGET_ERR_NO_MEMORY. */
int32_t muse_apps_canvas_size(lv_obj_t *obj, void **ext, bool width, int32_t px);
/* Both sides at once (lv_canvas_set_buffer): 1..4096 each, within the pixel limit. */
int32_t muse_apps_canvas_resize(lv_obj_t *obj, void **ext, int32_t w, int32_t h);
/* The canvas's size as set so far (0 until set). */
int32_t muse_apps_canvas_get_size(void *ext, bool width);
/* The canvas object is being deleted: frees its buffer. */
void muse_apps_canvas_free(void *ext);
