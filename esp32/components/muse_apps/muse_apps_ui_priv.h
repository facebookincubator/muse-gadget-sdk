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

/* Where a live object's text charge is kept (muse_apps_text.c), or NULL for
 * an object the app didn't make. */
uint32_t *muse_apps_ui_text_held(lv_obj_t *obj);
/* Each live text area the app made, with its text charge. */
void muse_apps_ui_each_text_area(void (*fn)(lv_obj_t *textarea, uint32_t *held));
/* Whether a roller can lay out infinite pages: LVGL divides by an option's
 * height, the font's line plus the letter space. */
bool muse_apps_ui_roller_can_loop(lv_obj_t *roller);

/* ---- The app's screen, as both APIs keep it ---- */

/* While an app runs its screen (the root) stays opaque, square, unmoved and
 * untransformed, so the gadget's screen under it stays hidden and takes no
 * touches. Whether a style property at v on its main part, in any state,
 * keeps it so: one of its look only at what the gadget shows (opaque, normal
 * blending, no radius, translate or transform), and its size and place only
 * in the root's own style, where the gadget set them (own; an app's calls that
 * set them are refused before). */
static inline bool muse_apps_root_keeps(lv_style_prop_t p, lv_style_value_t v, bool own)
{
    switch (p) {
    case LV_STYLE_OPA:
    case LV_STYLE_OPA_LAYERED:
    case LV_STYLE_BG_OPA:
    case LV_STYLE_BG_MAIN_OPA:
    case LV_STYLE_BG_GRAD_OPA: return v.num == LV_OPA_COVER;
    case LV_STYLE_BLEND_MODE: return v.num == LV_BLEND_MODE_NORMAL;
    case LV_STYLE_TRANSFORM_SCALE_X:
    case LV_STYLE_TRANSFORM_SCALE_Y: return v.num == LV_SCALE_NONE;
    case LV_STYLE_RADIUS:
    case LV_STYLE_TRANSLATE_X:
    case LV_STYLE_TRANSLATE_Y:
    case LV_STYLE_TRANSLATE_RADIAL:
    case LV_STYLE_TRANSFORM_WIDTH:
    case LV_STYLE_TRANSFORM_HEIGHT:
    case LV_STYLE_TRANSFORM_ROTATION:
    case LV_STYLE_TRANSFORM_SKEW_X:
    case LV_STYLE_TRANSFORM_SKEW_Y: return v.num == 0;
    case LV_STYLE_X:
    case LV_STYLE_Y:
    case LV_STYLE_ALIGN:
    case LV_STYLE_WIDTH:
    case LV_STYLE_HEIGHT:
    case LV_STYLE_MIN_WIDTH:
    case LV_STYLE_MAX_WIDTH:
    case LV_STYLE_MIN_HEIGHT:
    case LV_STYLE_MAX_HEIGHT: return own;
    default: return true;
    }
}

/* Whether every property in a style keeps the app's screen so. */
static inline bool muse_apps_root_style_keeps(const lv_style_t *st, bool own)
{
    for (int p = 1; p < LV_STYLE_NUM_BUILT_IN_PROPS; p++) {
        lv_style_value_t v;
        if (lv_style_get_prop(st, (lv_style_prop_t)p, &v) == LV_STYLE_RES_FOUND &&
            !muse_apps_root_keeps((lv_style_prop_t)p, v, own)) {
            return false;
        }
    }
    return true;
}

/* ---- muse_apps_text.c gives the object table and LVGL's own API ---- */

/* Around a call that can change the text LVGL holds for an object (a label,
 * checkbox, text area, dropdown, roller, table or image symbol), held being
 * its text charge (muse_apps_ui_text_held; NULL: nothing to do). begin charges
 * the most the call can leave it holding; false past the budget (charging no
 * more than the object holds). end charges what it holds after. */
typedef struct {
    size_t n;                       /* bytes of text it brings, its NUL (or a new option's newline) included; 0: none */
    size_t chars;                   /* the characters in it (a password keeps a bullet for each) */
    size_t last;                    /* a text area's add one character at a time: the last one's bytes (0: whole) */
    const char *replaced;           /* the text it replaces (a setter's), as the object holds it; NULL: none */
    bool adds;                      /* it adds to the text (inserts) rather than setting a field */
    bool bullet;                    /* it replaces a text area's password bullet */
    uint8_t copies;                 /* how many times a roller keeps the options (0: as infinite mode does) */
    bool cell;                      /* it changes a table's cell (row, col), growing the table to hold it */
    bool sized;                     /* it gives a table rows x cols */
    bool converts;                  /* it makes a text area's text a password's: password mode on, its bullet */
    uint32_t row, col, rows, cols;
} muse_apps_text_call_t;
typedef struct {
    lv_obj_t *obj;
    uint32_t *held;
    bool cell;                      /* a table cell's call: its cell, and the charge, cell and arrays before */
    uint32_t row, col;
    size_t was, had, arrays;
    const char *options;            /* a dropdown's options before, their length and count */
    size_t options_len;
    uint32_t options_n;
} muse_apps_text_t;
bool muse_apps_text_begin(muse_apps_text_t *t, lv_obj_t *obj, uint32_t *held, const muse_apps_text_call_t *call);
void muse_apps_text_end(const muse_apps_text_t *t);
/* A label's (or a text area's label's) whole text, in an allocation its size:
 * LVGL cuts and dots a label's text in place. */
void muse_apps_text_fit(lv_obj_t *obj);
/* Text going into a text area (a person typing, a keyboard): false, and
 * nothing charged, if it would pass 4096 bytes or the budget (held as for
 * begin). */
bool muse_apps_text_insert(lv_obj_t *textarea, uint32_t *held, const char *add);
/* After a text area's text changed outside an app's call (typing, deleting),
 * its charge follows what it holds: what a delete frees, other text can take. */
void muse_apps_text_settle(lv_obj_t *textarea, uint32_t *held);
/* How much of add (bytes; *chars its characters) a text area takes, within
 * its max length and accepted characters (replaces: as its new text; *last,
 * if given: the bytes of the last character when LVGL adds them one at a
 * time, 0 when it inserts the text whole), and how many times an infinite
 * roller would keep options. */
size_t muse_apps_text_takes(lv_obj_t *textarea, const char *add, size_t *chars, size_t *last, bool replaces);
/* What lv_textarea_add_char takes of c (its up to four bytes, *chars the
 * characters in them): LVGL checks the first character (its max length,
 * accepted characters, a one-line text area's line break) and inserts all
 * of c's bytes, or none. */
size_t muse_apps_text_char_takes(lv_obj_t *textarea, const char *c, size_t *chars);
/* A text area's new text (lv_textarea_set_text, ui_set_text's P_TEXT) as a
 * call brings it: the characters LVGL shows, within its max length and
 * accepted characters, and the bytes it keeps (all of text too in password
 * mode). */
void muse_apps_text_area_set(lv_obj_t *textarea, const char *text, muse_apps_text_call_t *call);
uint32_t muse_apps_text_roller_pages(lv_obj_t *roller, const char *options);
/* Whole UTF-8 characters only; how many characters (a byte outside one counts as one). */
bool muse_apps_text_utf8_ok(const char *s);
size_t muse_apps_text_chars(const char *s);
/* text as whole UTF-8 characters: itself, or a copy in *copy (muse_apps_free
 * it) where each byte outside a whole character is '?'; NULL if out of memory. */
const char *muse_apps_text_whole(const char *text, char **copy);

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
