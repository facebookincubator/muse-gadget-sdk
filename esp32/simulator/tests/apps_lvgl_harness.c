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

/*
 * The apps' "lvgl" import module (components/muse_apps/muse_apps_lvgl.c and
 * its generated table) against the simulator's real LVGL: each call goes in as
 * WAMR gives it (raw 64-bit argument slots, pointers as offsets into a fake
 * linear memory) and must reach LVGL with the right types, or trap with the
 * reason. The object table is a small stand-in for muse_apps_ui.c's.
 *
 * Covered: widgets made and found again; text, colours (by value and as a
 * returned structure), areas copied in and out, shared styles in app memory,
 * font stand-ins both ways, clamps; and the traps: a stale or NULL object, the
 * wrong widget, a style never initialised, a pointer outside the app's memory,
 * the root moved, a checkable slider, a table past its bounds, text grown past
 * 4096 bytes, a font the gadget hasn't. Every table entry names a function and
 * a valid shape.
 *
 * Callbacks (muse_apps_lvgl_cb.c) with LVGL's real timers and animations: an
 * event, a timer and an animation step each wait for the app's turn, then run
 * through a stand-in for the app's trampolines, whose callbacks make calls of
 * their own. An animation whose exec_cb is one of LVGL's functions runs on
 * LVGL's side, found through the module's function table.
 *
 * Charts, grids, images, line points and canvases (muse_apps_lvgl_draw.c):
 * series and cursor handles checked against the chart, arrays and tracks
 * copied and checked, images by symbol, file and descriptor, a canvas's
 * buffer and pixels, and each lv_draw_* call drawn into it at once from
 * descriptors in app memory.
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "src/core/lv_obj_private.h"
#include "src/core/lv_obj_style_private.h"
#include "src/widgets/chart/lv_chart_private.h"   /* a cursor's series */
#include "src/image/lv_image_decoder_private.h"   /* an image as LVGL decodes it */
#include "src/misc/cache/instance/lv_image_cache.h"
#include "src/misc/cache/instance/lv_image_header_cache.h"

#define MUSE_LVGL_TABLE_STRUCTS   /* the draw descriptors' converters, to write app memory as an app would */
#include "../../components/muse_apps/muse_apps_lvgl.c"

/* ---- A linear memory, and WAMR's calls into it ---- */

#define MEM_SIZE 65536
static uint8_t s_mem[MEM_SIZE];
static const muse_lvgl_fn_t *s_fn;
static char s_trap[160];

void *wasm_runtime_get_function_attachment(wasm_exec_env_t env)
{
    (void)env;
    return (void *)s_fn;
}

wasm_module_inst_t wasm_runtime_get_module_inst(wasm_exec_env_t env)
{
    (void)env;
    return (wasm_module_inst_t)s_mem;
}

void wasm_runtime_set_exception(wasm_module_inst_t inst, const char *msg)
{
    (void)inst;
    snprintf(s_trap, sizeof(s_trap), "%s", msg);
}

bool wasm_runtime_get_app_addr_range(wasm_module_inst_t inst, uint64_t off, uint64_t *start, uint64_t *end)
{
    (void)inst;
    if (off >= MEM_SIZE) {
        return false;
    }
    if (start) {
        *start = 0;
    }
    if (end) {
        *end = MEM_SIZE;
    }
    return true;
}

void *wasm_runtime_addr_app_to_native(wasm_module_inst_t inst, uint64_t off)
{
    (void)inst;
    return s_mem + off;
}

bool wasm_runtime_register_natives_raw(const char *module, NativeSymbol *syms, uint32_t n)
{
    (void)module;
    (void)syms;
    (void)n;
    return true;
}

/* ---- The runtime's budget and lock, ESP-IDF's heap ---- */

void *heap_caps_malloc(size_t size, uint32_t caps) { (void)caps; return malloc(size); }
void heap_caps_free(void *p) { free(p); }
void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
{
    (void)level;
    (void)tag;
    (void)format;
}

/* LVGL's lock as the app's task holds it: taken by a call, given back as the app's code returns. */
static bool s_ui_locked, s_cb_locked;
void muse_apps_ui_lock(void) { s_ui_locked = true; }
void muse_apps_ui_unlock(void) { s_ui_locked = false; }
static int s_wakes;
void muse_apps_wake(void) { s_wakes++; }

/* The app's trampolines: gadget_lvgl_cb1/cb2 call the function at a table slot. */
#define CB1 ((wasm_function_inst_t)1)
#define CB2 ((wasm_function_inst_t)2)
wasm_function_inst_t wasm_runtime_lookup_function(const wasm_module_inst_t inst, const char *name)
{
    (void)inst;
    return !strcmp(name, "gadget_lvgl_cb1") ? CB1 : !strcmp(name, "gadget_lvgl_cb2") ? CB2 : NULL;
}
uint32_t wasm_func_get_param_count(const wasm_function_inst_t fn, const wasm_module_inst_t inst)
{
    (void)inst;
    return fn == CB1 ? 2 : 3;
}
uint32_t wasm_func_get_result_count(const wasm_function_inst_t fn, const wasm_module_inst_t inst)
{
    (void)fn;
    (void)inst;
    return 0;
}
typedef void (*slot_fn_t)(uint32_t a, uint32_t b);
static slot_fn_t s_slots[64];   /* the app's function table */
static uint32_t s_cb_calls;
bool muse_apps_call_cb(void *fn, uint32_t argc, uint32_t *argv, const char *where)
{
    (void)where;
    assert((fn == CB1 && argc == 2) || (fn == CB2 && argc == 3));
    assert(argv[0] < 64 && s_slots[argv[0]]);
    s_cb_calls++;
    s_cb_locked |= s_ui_locked;
    s_slots[argv[0]](argv[1], argc > 2 ? argv[2] : 0);
    s_ui_locked = false;   /* as muse_apps.c's call_app gives it back */
    return true;
}
void *muse_apps_alloc(size_t bytes) { return malloc(bytes); }
void *muse_apps_calloc(size_t n, size_t size) { return calloc(n, size); }
void muse_apps_free(void *p) { free(p); }
/* What's charged to the app's budget, and the budget (a test lowers it). */
static size_t s_charged, s_budget = SIZE_MAX;
bool muse_apps_charge(size_t bytes)
{
    if (bytes > s_budget - s_charged) {
        return false;
    }
    s_charged += bytes;
    return true;
}
void muse_apps_uncharge(size_t bytes) { s_charged = bytes > s_charged ? 0 : s_charged - bytes; }

/* ---- A stand-in for muse_apps_ui.c's object table ---- */

#define MAX_OBJ 64
static lv_obj_t *s_objs[MAX_OBJ];   /* 0: the root */
static uint32_t s_data[MAX_OBJ];
static uint32_t s_text[MAX_OBJ];    /* each object's text charge (muse_apps_text.c) */

static int32_t handle_at(int i) { return i == 0 ? GADGET_UI_ROOT : 0x100 + i; }

static int index_of_handle(int32_t h)
{
    int i = h == GADGET_UI_ROOT ? 0 : h - 0x100;
    return i >= 0 && i < MAX_OBJ && s_objs[i] ? i : -1;
}

lv_obj_t *muse_apps_ui_obj(int32_t h)
{
    int i = index_of_handle(h);
    return i < 0 ? NULL : s_objs[i];
}

int32_t muse_apps_ui_handle(const lv_obj_t *o)
{
    for (int i = 0; o && i < MAX_OBJ; i++) {
        if (s_objs[i] == o) {
            return handle_at(i);
        }
    }
    return 0;
}

lv_obj_t *muse_apps_ui_root(void) { return s_objs[0]; }

uint32_t *muse_apps_ui_text_held(lv_obj_t *o)
{
    int i = index_of_handle(muse_apps_ui_handle(o));
    return i > 0 ? &s_text[i] : NULL;
}

void muse_apps_ui_each_text_area(void (*fn)(lv_obj_t *textarea, uint32_t *held))
{
    for (int i = 1; i < MAX_OBJ; i++) {
        if (s_objs[i] && lv_obj_has_class(s_objs[i], &lv_textarea_class)) {
            fn(s_objs[i], &s_text[i]);
        }
    }
}

bool muse_apps_ui_roller_can_loop(lv_obj_t *roller)
{
    return lv_font_get_line_height(lv_obj_get_style_text_font(roller, LV_PART_MAIN)) +
               lv_obj_get_style_text_letter_space(roller, LV_PART_MAIN) > 0;
}

uint32_t *muse_apps_ui_app_data(int32_t h)
{
    int i = index_of_handle(h);
    return i < 0 ? NULL : &s_data[i];
}

bool muse_apps_ui_style_room(lv_obj_t *o, bool local, lv_style_selector_t sel)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < o->style_cnt; i++) {
        const lv_obj_style_t *st = &o->styles[i];
        if (local && st->is_local && st->selector == sel) {
            return true;
        }
        n += !st->is_theme && !st->is_trans;
    }
    return n < 32;
}

void muse_apps_ui_screen(int *w, int *h)
{
    *w = 320;
    *h = 240;
}

const lv_font_t *muse_apps_ui_font(int32_t id)
{
    switch (id) {
    case GADGET_FONT_14: return &lv_font_montserrat_14;
    case GADGET_FONT_28: return &lv_font_montserrat_28;
    default: return NULL;   /* as a board without that font */
    }
}

static bool s_has_grid[MAX_OBJ];
static int32_t s_grid[MAX_OBJ][2][9];
static void *s_bufs[MAX_OBJ];          /* canvases' */
static lv_image_dsc_t *s_imgs[MAX_OBJ];
static lv_point_precise_t s_points[MAX_OBJ][64];
static char s_loaded[64];

static void drop_image(int i)
{
    if (s_imgs[i]) {
        lv_image_cache_drop(s_imgs[i]);
        lv_image_header_cache_drop(s_imgs[i]);
        free(s_imgs[i]);
        s_imgs[i] = NULL;
    }
}

static void forget(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_target_obj(e);
    for (int i = 1; i < MAX_OBJ; i++) {
        if (s_objs[i] == o) {
            muse_apps_lvgl_object_gone(handle_at(i));   /* as muse_apps_ui.c's on_delete */
            muse_apps_uncharge(s_text[i]);
            s_objs[i] = NULL;
            s_data[i] = 0;
            s_text[i] = 0;
            s_has_grid[i] = false;
            free(s_bufs[i]);
            s_bufs[i] = NULL;
            drop_image(i);
        }
    }
}

int32_t gadget_ui_create(wasm_exec_env_t env, int32_t type, int32_t parent)
{
    (void)env;
    lv_obj_t *p = muse_apps_ui_obj(parent);
    if (!p) {
        return GADGET_ERR_HANDLE;
    }
    lv_obj_t *o = NULL;
    switch (type) {
    case GADGET_W_OBJ: o = lv_obj_create(p); break;
    case GADGET_W_LABEL: o = lv_label_create(p); break;
    case GADGET_W_BUTTON: o = lv_button_create(p); break;
    case GADGET_W_ARC: o = lv_arc_create(p); break;
    case GADGET_W_SLIDER: o = lv_slider_create(p); break;
    case GADGET_W_TEXTAREA: o = lv_textarea_create(p); break;
    case GADGET_W_CHECKBOX: o = lv_checkbox_create(p); break;
    case GADGET_W_DROPDOWN: o = lv_dropdown_create(p); break;
    case GADGET_W_TABLE: o = lv_table_create(p); break;
    case GADGET_W_ROLLER: o = lv_roller_create(p); break;
    case GADGET_W_CHART: o = lv_chart_create(p); break;
    case GADGET_W_CANVAS: o = lv_canvas_create(p); break;
    case GADGET_W_IMAGE: o = lv_image_create(p); break;
    case GADGET_W_LINE: o = lv_line_create(p); break;
    case GADGET_W_KEYBOARD: o = lv_keyboard_create(p); break;
    case GADGET_W_SCALE: o = lv_scale_create(p); break;
    case GADGET_W_SPINNER: o = lv_spinner_create(p); break;
    default: return GADGET_ERR_ARG;
    }
    for (int i = 1; i < MAX_OBJ; i++) {
        if (!s_objs[i]) {
            s_objs[i] = o;
            lv_obj_add_event_cb(o, forget, LV_EVENT_DELETE, NULL);
            return handle_at(i);
        }
    }
    lv_obj_delete(o);
    return GADGET_ERR_LIMIT;
}

int32_t gadget_ui_delete(wasm_exec_env_t env, int32_t h)
{
    (void)env;
    int i = index_of_handle(h);
    if (i <= 0) {
        return GADGET_ERR_HANDLE;
    }
    lv_obj_delete(s_objs[i]);
    return 0;
}

int32_t gadget_ui_clean(wasm_exec_env_t env, int32_t h)
{
    (void)env;
    lv_obj_t *o = muse_apps_ui_obj(h);
    if (!o) {
        return GADGET_ERR_HANDLE;
    }
    lv_obj_clean(o);
    return 0;
}

int32_t gadget_ui_set_parent(wasm_exec_env_t env, int32_t h, int32_t parent)
{
    (void)env;
    int i = index_of_handle(h);
    lv_obj_t *p = muse_apps_ui_obj(parent);
    if (i <= 0 || !p) {
        return GADGET_ERR_HANDLE;
    }
    lv_obj_set_parent(s_objs[i], p);
    return 0;
}

/* Charts, grids, canvases, images, lines: as the table's helpers do them. */
static bool track_ok(int32_t v)
{
    return (v >= 0 && v <= 10000) || v == LV_GRID_CONTENT || (v >= LV_GRID_FR(1) && v <= LV_GRID_FR(99));
}

int32_t muse_apps_ui_grid_tracks(int32_t obj, const int32_t *cols, int nc, const int32_t *rows, int nr)
{
    int i = index_of_handle(obj);
    if (i < 0) {
        return GADGET_ERR_HANDLE;
    }
    if (nc < 1 || nc > 8 || nr < 1 || nr > 8) {
        return GADGET_ERR_ARG;
    }
    for (int k = 0; k < nc; k++) {
        if (!track_ok(cols[k])) {
            return GADGET_ERR_ARG;
        }
        s_grid[i][0][k] = cols[k];
    }
    for (int k = 0; k < nr; k++) {
        if (!track_ok(rows[k])) {
            return GADGET_ERR_ARG;
        }
        s_grid[i][1][k] = rows[k];
    }
    s_grid[i][0][nc] = s_grid[i][1][nr] = LV_GRID_TEMPLATE_LAST;
    lv_obj_set_grid_dsc_array(s_objs[i], s_grid[i][0], s_grid[i][1]);
    s_has_grid[i] = true;
    return 0;
}

static int tracks_of(int i, int side)
{
    int n = 0;
    while (n < 8 && s_grid[i][side][n] != LV_GRID_TEMPLATE_LAST) {
        n++;
    }
    return n;
}

int32_t muse_apps_ui_grid_cell(int32_t obj, int32_t ca, int32_t col, int32_t cs, int32_t ra, int32_t row, int32_t rs)
{
    int i = index_of_handle(obj);
    if (i <= 0) {
        return GADGET_ERR_HANDLE;
    }
    int p = index_of_handle(muse_apps_ui_handle(lv_obj_get_parent(s_objs[i])));
    int nc = p >= 0 && s_has_grid[p] ? tracks_of(p, 0) : 8, nr = p >= 0 && s_has_grid[p] ? tracks_of(p, 1) : 8;
    if (col < 0 || cs < 1 || col + cs > nc || row < 0 || rs < 1 || row + rs > nr) {
        return GADGET_ERR_ARG;
    }
    lv_obj_set_grid_cell(s_objs[i], (lv_grid_align_t)ca, col, cs, (lv_grid_align_t)ra, row, rs);
    return 0;
}

bool muse_apps_ui_has_grid(int32_t obj)
{
    int i = index_of_handle(obj);
    return i >= 0 && s_has_grid[i];
}

lv_chart_series_t *muse_apps_ui_chart_add(int32_t chart, lv_color_t color, lv_chart_axis_t axis, int32_t *err)
{
    lv_obj_t *o = muse_apps_ui_obj(chart);
    if (!o || !lv_obj_has_class(o, &lv_chart_class)) {
        *err = GADGET_ERR_HANDLE;
        return NULL;
    }
    int n = 0;
    for (lv_chart_series_t *s = lv_chart_get_series_next(o, NULL); s; s = lv_chart_get_series_next(o, s)) {
        n++;
    }
    *err = n >= 4 ? GADGET_ERR_LIMIT : 0;
    return n >= 4 ? NULL : lv_chart_add_series(o, color, axis);
}

void muse_apps_ui_chart_remove(int32_t chart, lv_chart_series_t *ser)
{
    lv_chart_remove_series(muse_apps_ui_obj(chart), ser);
}

int32_t muse_apps_ui_canvas_buffer(int32_t canvas, int32_t w, int32_t h)
{
    int i = index_of_handle(canvas);
    if (i < 0 || !lv_obj_has_class(s_objs[i], &lv_canvas_class)) {
        return GADGET_ERR_HANDLE;
    }
    if (w < 1 || h < 1 || w > 4096 || h > 4096) {
        return GADGET_ERR_ARG;
    }
    uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)w, LV_COLOR_FORMAT_RGB565);
    void *buf = calloc(1, (size_t)stride * (size_t)h);
    lv_canvas_set_buffer(s_objs[i], buf, w, h, LV_COLOR_FORMAT_RGB565);
    free(s_bufs[i]);
    s_bufs[i] = buf;
    return 0;
}

int32_t muse_apps_ui_image_copy(int32_t obj, const lv_image_header_t *header, const void *data, uint32_t size)
{
    int i = index_of_handle(obj);
    if (i < 0 || !lv_obj_has_class(s_objs[i], &lv_image_class)) {
        return GADGET_ERR_HANDLE;
    }
    lv_image_dsc_t *d = calloc(1, sizeof(*d) + size);
    d->header = *header;
    d->data_size = size;
    d->data = (const uint8_t *)(d + 1);
    memcpy(d + 1, data, size);
    lv_image_set_src(s_objs[i], d);
    drop_image(i);
    s_imgs[i] = d;
    return 0;
}

int32_t muse_apps_ui_image_symbol(int32_t obj, const char *symbol)
{
    int i = index_of_handle(obj);
    if (i < 0 || !lv_obj_has_class(s_objs[i], &lv_image_class)) {
        return GADGET_ERR_HANDLE;
    }
    lv_image_set_src(s_objs[i], symbol);
    drop_image(i);
    return 0;
}

int32_t gadget_ui_set(wasm_exec_env_t env, int32_t obj, int32_t prop, int32_t v)
{
    (void)env;
    assert(prop == GADGET_P_POINT_COUNT);
    if (v < 1 || v > 1024) {
        return GADGET_ERR_ARG;
    }
    lv_chart_set_point_count(muse_apps_ui_obj(obj), (uint32_t)v);
    return 0;
}

int32_t gadget_ui_line_points(wasm_exec_env_t env, int32_t obj, const void *xy, uint32_t len)
{
    (void)env;
    int i = index_of_handle(obj);
    if (i < 0 || !lv_obj_has_class(s_objs[i], &lv_line_class)) {
        return GADGET_ERR_HANDLE;
    }
    if (len / 8 > 64) {
        return GADGET_ERR_TOO_LARGE;
    }
    if (len) {
        memcpy(s_points[i], xy, len);
    }
    lv_line_set_points(s_objs[i], s_points[i], len / 8);
    return 0;
}

int32_t gadget_ui_image_load(wasm_exec_env_t env, int32_t obj, const char *path)
{
    (void)env;
    (void)obj;
    snprintf(s_loaded, sizeof(s_loaded), "%s", path);
    return 0;
}

/* ---- Calls as an app makes them ---- */

static const muse_lvgl_fn_t *fn_named(const char *name)
{
    for (int i = 0; i < MUSE_LVGL_COUNT; i++) {
        if (!strcmp(s_lvgl_fns[i].name, name)) {
            return &s_lvgl_fns[i];
        }
    }
    fprintf(stderr, "%s isn't served\n", name);
    abort();
}

/* Calls name with up to 6 i32 arguments (sret first, where there is one);
 * returns its i32 result. s_trap holds the trap, if any. */
static uint32_t call(const char *name, int n, ...)
{
    uint64_t raw[8] = {0};
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) {
        raw[i] = (uint32_t)va_arg(ap, int);
    }
    va_end(ap);
    s_fn = fn_named(name);
    s_trap[0] = '\0';
    lvgl_native((wasm_exec_env_t)1, raw);
    return (uint32_t)raw[0];
}

static void expect_trap(const char *contains)
{
    if (!strstr(s_trap, contains)) {
        fprintf(stderr, "expected a trap with \"%s\", got \"%s\"\n", contains, s_trap);
        abort();
    }
}

static void expect_ok(void)
{
    if (s_trap[0]) {
        fprintf(stderr, "unexpected trap: %s\n", s_trap);
        abort();
    }
}

/* App memory: a string, or bytes, at a fixed offset. */
static uint32_t put(uint32_t off, const void *p, size_t n)
{
    memcpy(s_mem + off, p, n);
    return off;
}

static uint32_t put_str(uint32_t off, const char *s)
{
    return put(off, s, strlen(s) + 1);
}

/* An app's stand-in for montserrat at px, as gadget_lvgl.c defines one (wasm32's lv_font_t). */
static uint32_t put_font(uint32_t off, int px)
{
    uint32_t mark = FONT_MARK, size = (uint32_t)px;
    memset(s_mem + off, 0, MUSE_LVGL_APP_FONT_SIZE);
    put(off + MUSE_LVGL_APP_FONT_DSC, &mark, sizeof(mark));
    put(off + MUSE_LVGL_APP_FONT_USER_DATA, &size, sizeof(size));
    return off;
}

/* ---- Callbacks: what the app's would do ---- */

static uint32_t s_ev_code, s_ev_target, s_ev_ud, s_ev_indev, s_ev_count;
static void on_click(uint32_t e, uint32_t unused)
{
    (void)unused;
    s_ev_count++;
    s_ev_code = call("lv_event_get_code", 1, e);
    expect_ok();
    s_ev_target = call("lv_event_get_target_obj", 1, e);
    s_ev_ud = call("lv_event_get_user_data", 1, e);
    s_ev_indev = call("lv_indev_active", 0);
    assert(call("lv_event_get_current_target", 1, e) == s_ev_target || s_ev_code == LV_EVENT_DELETE);
}

static uint32_t s_timer_seen, s_timer_ud, s_timer_runs;
static void run_lvgl(uint32_t ms);

/* Callbacks during which LVGL runs, as it does on its own task while the app's code runs. */
static void on_tick_lvgl(uint32_t t, uint32_t unused)
{
    (void)t;
    (void)unused;
    s_timer_runs++;
    run_lvgl(12);
}

/* A timer's callback that fills the app's queue, so its next tick is dropped while it runs, then
 * reads its own handle. */
static int32_t s_busy;
static char s_tick_trap[160];
static uint32_t s_tick_ud;
static void on_tick_full(uint32_t t, uint32_t unused)
{
    (void)unused;
    s_timer_runs++;
    for (int i = 0; i < 64; i++) {
        call("lv_obj_send_event", 3, s_busy, LV_EVENT_CLICKED, 0);
    }
    run_lvgl(12);
    s_tick_ud = call("lv_timer_get_user_data", 1, t);
    snprintf(s_tick_trap, sizeof(s_tick_trap), "%s", s_trap);
}

static uint32_t s_started_ud;
static void on_start_lvgl(uint32_t a, uint32_t unused)
{
    (void)unused;
    run_lvgl(300);   /* long enough to finish it */
    s_started_ud = call("lv_anim_get_user_data", 1, a);
}

static void on_tick(uint32_t t, uint32_t unused)
{
    (void)unused;
    s_timer_runs++;
    s_timer_seen = t;
    s_timer_ud = call("lv_timer_get_user_data", 1, t);
    expect_ok();
}

static uint32_t s_done_anim, s_done_ud, s_done_runs;
static void on_done(uint32_t a, uint32_t unused)
{
    (void)unused;
    s_done_runs++;
    s_done_anim = a;
    s_done_ud = call("lv_anim_get_user_data", 1, a);
    expect_ok();
}

static uint32_t s_exec_var, s_exec_runs;
static int32_t s_exec_value;
static void on_exec(uint32_t var, uint32_t value)
{
    s_exec_runs++;
    s_exec_var = var;
    s_exec_value = (int32_t)value;
}

/* The app's table slot holding lvgl.lv_obj_delete_anim_completed_cb: calling it reaches the import. */
static void delete_done(uint32_t a, uint32_t unused)
{
    (void)unused;
    call("lv_obj_delete_anim_completed_cb", 1, a);
}

/* A module's import and element sections, as wasm-ld writes them: the
 * function imports in order, then table slots from offset. */
static size_t module_bytes(uint8_t *out, const char *const *imports, int n, uint32_t offset)
{
    uint8_t body[512];
    size_t b = 0, o = 0;
    memcpy(out, "\0asm\1\0\0\0", 8);
    o = 8;
    body[b++] = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        body[b++] = 4;
        memcpy(body + b, "lvgl", 4);
        b += 4;
        body[b++] = (uint8_t)strlen(imports[i]);
        memcpy(body + b, imports[i], strlen(imports[i]));
        b += strlen(imports[i]);
        body[b++] = 0;   /* a function */
        body[b++] = 0;   /* type 0 */
    }
    out[o++] = 2;
    out[o++] = (uint8_t)b;
    memcpy(out + o, body, b);
    o += b;
    b = 0;
    body[b++] = 1;   /* one segment */
    body[b++] = 0;   /* flags 0: table 0, an i32.const offset */
    body[b++] = 0x41;
    body[b++] = (uint8_t)offset;
    body[b++] = 0x0B;
    body[b++] = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        body[b++] = (uint8_t)i;
    }
    out[o++] = 9;
    out[o++] = (uint8_t)b;
    memcpy(out + o, body, b);
    return o + b;
}

/* Time passes for LVGL: its timers and animations run. */
static void run_lvgl(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 5) {
        lv_tick_inc(5);
        lv_timer_handler();
    }
}

static void flush(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    (void)a;
    (void)px;
    lv_display_flush_ready(d);
}

int main(void)
{
    static uint8_t buf[320 * 24 * 2];
    lv_init();
    lv_display_t *disp = lv_display_create(320, 240);
    lv_display_set_buffers(disp, buf, NULL, sizeof(buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush);
    s_objs[0] = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_objs[0]);   /* as muse_app_view.c makes it */
    lv_obj_set_size(s_objs[0], 320, 240);
    lv_obj_set_style_bg_color(s_objs[0], lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_objs[0], LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_objs[0], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(s_objs[0], LV_OBJ_FLAG_CLICKABLE);
    const int32_t ROOT = GADGET_UI_ROOT;

    /* Every entry names a function, its signature and a shape it can be called with. */
    for (int i = 0; i < MUSE_LVGL_COUNT; i++) {
        const muse_lvgl_fn_t *f = &s_lvgl_fns[i];
        assert(f->name && f->sig && f->sig[0] == '(' && (f->fn || f->special));
        assert(f->special || f->shape < sizeof(s_lvgl_shapes) / sizeof(s_lvgl_shapes[0]));
    }

    /* The screen, its size, and widgets made on it. */
    assert(call("lv_screen_active", 0) == GADGET_UI_ROOT);
    assert(call("lv_display_get_horizontal_resolution", 1, 0) == 320);
    assert(call("lv_display_get_vertical_resolution", 1, 0) == 240);
    int32_t label = (int32_t)call("lv_label_create", 1, ROOT);
    expect_ok();
    lv_obj_t *lo = muse_apps_ui_obj(label);
    assert(lo && lv_obj_check_type(lo, &lv_label_class) && lv_obj_get_parent(lo) == s_objs[0]);
    assert(call("lv_obj_get_parent", 1, label) == (uint32_t)ROOT);
    assert(call("lv_obj_get_parent", 1, ROOT) == 0);   /* the gadget's screen has no handle */
    assert(call("lv_obj_get_child_count", 1, ROOT) == 1);
    assert(call("lv_obj_get_child", 2, ROOT, 0) == (uint32_t)label);

    /* Text, and text that doesn't end in the app's memory or is too long. */
    call("lv_label_set_text", 2, label, put_str(1000, "hello"));
    expect_ok();
    assert(!strcmp(lv_label_get_text(lo), "hello"));
    memset(s_mem + MEM_SIZE - 8, 'x', 8);
    call("lv_label_set_text", 2, label, MEM_SIZE - 8);
    expect_trap("text not ended");
    memset(s_mem + 2000, 'y', 5000);
    s_mem[7000] = '\0';
    call("lv_label_set_text", 2, label, 2000);
    expect_trap("text not ended within 4096");
    call("lv_label_set_text", 2, label, 0);
    expect_trap("text can't be NULL");

    /* A colour passed by value (a pointer to a copy), and one returned (into the sret address). */
    lv_color_t teal = lv_color_hex(0x00897B);
    call("lv_obj_set_style_bg_color", 3, label, put(3000, &teal, sizeof(teal)), 0);
    expect_ok();
    assert(lv_color_eq(lv_obj_get_style_bg_color(lo, LV_PART_MAIN), teal));
    call("lv_color_hex", 2, 3100, 0x123456);
    expect_ok();
    lv_color_t got;
    memcpy(&got, s_mem + 3100, sizeof(got));
    assert(lv_color_eq(got, lv_color_hex(0x123456)));
    call("lv_obj_get_style_bg_color", 3, 3200, label, LV_PART_MAIN);
    memcpy(&got, s_mem + 3200, sizeof(got));
    assert(lv_color_eq(got, teal));
    call("lv_color_hex", 2, MEM_SIZE - 1, 0x123456);
    expect_trap("outside the app's memory");

    /* Positions and sizes clamped to 4096 px, LV_PCT passing; style sizes bounded. */
    call("lv_obj_set_pos", 3, label, 100000, -100000);
    call("lv_obj_set_width", 2, label, LV_PCT(50));
    lv_obj_update_layout(lo);
    assert(lv_obj_get_style_x(lo, 0) == 4096 && lv_obj_get_style_y(lo, 0) == -4096);
    assert(lv_obj_get_style_width(lo, 0) == LV_PCT(50));
    call("lv_obj_set_style_shadow_width", 3, label, 1000, 0);
    assert(lv_obj_get_style_shadow_width(lo, 0) == 64);
    call("lv_obj_set_style_radius", 3, label, LV_RADIUS_CIRCLE, 0);
    assert(lv_obj_get_style_radius(lo, 0) == LV_RADIUS_CIRCLE);

    /* An area copied out. */
    call("lv_obj_get_coords", 2, label, 4000);
    expect_ok();
    lv_area_t area, real;
    memcpy(&area, s_mem + 4000, sizeof(area));
    lv_obj_get_coords(lo, &real);
    assert(!memcmp(&area, &real, sizeof(area)));

    /* A shared style in app memory: initialised, set, added; one never initialised traps. */
    call("lv_style_init", 1, 5000);
    expect_ok();
    lv_color_t red = lv_color_hex(0xFF0000);
    call("lv_style_set_text_color", 2, 5000, put(5100, &red, sizeof(red)));
    call("lv_obj_add_style", 3, label, 5000, 0);
    expect_ok();
    assert(lv_color_eq(lv_obj_get_style_text_color(lo, 0), red));
    call("lv_obj_add_style", 3, label, 5200, 0);
    expect_trap("isn't a style lv_style_init set up");
    call("lv_obj_remove_style", 3, label, 0, LV_PART_ANY | LV_STATE_ANY);   /* NULL: all of them */
    expect_ok();

    /* Fonts: a stand-in maps to the gadget's font and back; one the gadget hasn't traps. */
    call("lv_obj_set_style_text_font", 3, label, put_font(6000, 28), 0);
    expect_ok();
    assert(lv_obj_get_style_text_font(lo, 0) == &lv_font_montserrat_28);
    assert(call("lv_obj_get_style_text_font", 2, label, 0) == 6000);
    call("lv_obj_set_style_text_font", 3, label, put_font(6100, 48), 0);
    expect_trap("isn't one of the gadget's fonts");
    call("lv_obj_set_style_text_font", 3, label, 5000, 0);   /* a style, not a font */
    expect_trap("isn't one of the gadget's fonts");

    /* The wrong widget, a stale object, NULL. */
    call("lv_arc_set_value", 2, label, 5);
    expect_trap("isn't an lv_arc");
    int32_t gone = (int32_t)call("lv_label_create", 1, ROOT);
    call("lv_obj_delete", 1, gone);
    expect_ok();
    call("lv_label_set_text", 2, gone, 1000);
    expect_trap("isn't a live object");
    call("lv_obj_set_width", 2, 0, 10);
    expect_trap("can't be NULL");
    call("lv_obj_delete", 1, ROOT);
    expect_trap("not a live object, or the app's screen");

    /* The root stays put; user data is the app's own. */
    call("lv_obj_set_pos", 3, ROOT, 10, 10);
    expect_trap("stays where the gadget put it");
    call("lv_obj_add_flag", 2, ROOT, LV_OBJ_FLAG_HIDDEN);
    expect_trap("stays where the gadget put it");
    /* It keeps the look the gadget gave it (the launcher shows on it after the app), takes the
     * touches on it and keeps its events from the gadget's screen. */
    call("lv_obj_remove_style", 3, ROOT, 0, 0);
    expect_trap("keeps the look the gadget gave it");
    call("lv_obj_remove_style", 3, ROOT, 0, LV_PART_ANY | LV_STATE_ANY);
    expect_trap("keeps the look the gadget gave it");
    call("lv_obj_remove_style", 3, ROOT, 0, LV_PART_SCROLLBAR);   /* its scrollbar's styles, or a state's: fine */
    call("lv_obj_remove_style", 3, ROOT, 0, LV_STATE_PRESSED);
    expect_ok();
    assert(lv_obj_get_style_bg_opa(muse_apps_ui_root(), 0) == LV_OPA_COVER);
    call("lv_obj_fade_in", 3, ROOT, 100, 0);
    expect_trap("stays where the gadget put it");
    call("lv_obj_set_style_opa", 3, ROOT, 0, 0);
    expect_trap("stays where the gadget put it");
    call("lv_obj_set_style_translate_x", 3, ROOT, 10, 0);
    expect_trap("stays where the gadget put it");
    call("lv_obj_set_style_bg_opa", 3, ROOT, 0, 0);
    expect_trap("stays where the gadget put it");
    call("lv_obj_set_style_bg_opa", 3, ROOT, LV_OPA_COVER, 0);   /* as it is: opaque, unmoved, untransformed */
    call("lv_obj_set_style_opa", 3, ROOT, LV_OPA_COVER, 0);
    call("lv_obj_set_style_translate_x", 3, ROOT, 0, 0);
    call("lv_obj_set_style_transform_scale", 3, ROOT, LV_SCALE_NONE, 0);
    call("lv_obj_set_style_bg_opa", 3, ROOT, LV_OPA_50, LV_PART_SCROLLBAR);   /* its scrollbar, not itself */
    expect_ok();
    call("lv_obj_set_ext_click_area", 2, ROOT, -20);
    expect_trap("stays where the gadget put it");
    call("lv_obj_remove_local_style_prop", 3, ROOT, LV_STYLE_WIDTH, 0);
    expect_trap("stays where the gadget put it");
    call("lv_obj_remove_flag", 2, ROOT, LV_OBJ_FLAG_CLICKABLE);
    expect_trap("takes its touches");
    call("lv_obj_add_flag", 2, ROOT, LV_OBJ_FLAG_EVENT_BUBBLE);
    expect_trap("takes its touches");
    call("lv_obj_set_event_bubble", 2, ROOT, 1);
    expect_trap("takes its touches");
    call("lv_obj_set_hidden", 2, ROOT, 1);
    expect_trap("stays where the gadget put it");
    call("lv_obj_set_disabled", 2, ROOT, 1);   /* LVGL sends a disabled object no presses */
    expect_trap("takes its touches");
    call("lv_obj_add_state", 2, ROOT, LV_STATE_DISABLED);
    expect_trap("takes its touches");
    call("lv_obj_set_state", 3, ROOT, LV_STATE_CHECKED | LV_STATE_DISABLED, 1);
    expect_trap("takes its touches");
    assert(!lv_obj_has_state(muse_apps_ui_root(), LV_STATE_DISABLED));
    call("lv_obj_set_disabled", 2, ROOT, 0);
    call("lv_obj_set_state", 3, ROOT, LV_STATE_DISABLED, 0);
    expect_ok();
    call("lv_obj_set_hidden", 2, ROOT, 0);   /* the safe way, by any of them */
    call("lv_obj_set_clickable", 2, ROOT, 1);
    call("lv_obj_set_event_bubble", 2, ROOT, 0);
    expect_ok();
    int32_t arc0 = (int32_t)call("lv_arc_create", 1, ROOT);
    call("lv_arc_align_obj_to_angle", 3, arc0, ROOT, 0);
    expect_trap("stays where the gadget put it");
    call("lv_arc_rotate_obj_to_angle", 3, arc0, ROOT, 0);
    expect_trap("stays where the gadget put it");
    call("lv_obj_delete", 1, arc0);
    call("lv_obj_remove_flag", 2, ROOT, LV_OBJ_FLAG_SCROLLABLE);
    expect_ok();
    call("lv_obj_set_style_border_width", 3, ROOT, 2, 0);   /* its look otherwise is the app's */
    expect_ok();
    /* Nor through a shared style, or a property not refused before: what would make it see-through, round,
     * move or transform it comes off it again before it's drawn, whether the style is given to it (for
     * any state) or set once it has it; a style that keeps it, or styles its parts, stays. */
    lv_obj_t *root_o = muse_apps_ui_root();
    call("lv_style_init", 1, 30000);
    call("lv_style_set_opa", 2, 30000, LV_OPA_50);
    call("lv_obj_add_style", 3, ROOT, 30000, 0);
    expect_trap("stays where the gadget put it");
    assert(lv_obj_get_style_opa(root_o, 0) == LV_OPA_COVER);
    call("lv_obj_add_style", 3, ROOT, 30000, LV_PART_SCROLLBAR);   /* its scrollbar */
    expect_ok();
    call("lv_style_init", 1, 30100);
    call("lv_style_set_outline_width", 2, 30100, 3);
    call("lv_obj_add_style", 3, ROOT, 30100, 0);
    expect_ok();
    assert(lv_obj_get_style_outline_width(root_o, 0) == 3);
    call("lv_style_set_translate_x", 2, 30100, 40);   /* once it has it */
    expect_trap("stays where the gadget put it");
    lv_obj_update_layout(root_o);
    assert(lv_obj_get_style_translate_x(root_o, 0) == 0 && lv_obj_get_x(root_o) == 0);
    call("lv_style_init", 1, 30200);
    call("lv_style_set_bg_opa", 2, 30200, LV_OPA_TRANSP);
    call("lv_obj_add_style", 3, ROOT, 30200, LV_STATE_PRESSED);   /* when it's pressed */
    expect_trap("stays where the gadget put it");
    lv_obj_add_state(root_o, LV_STATE_PRESSED);
    assert(lv_obj_get_style_bg_opa(root_o, 0) != LV_OPA_TRANSP);
    lv_obj_remove_state(root_o, LV_STATE_PRESSED);
    call("lv_obj_set_style_blend_mode", 3, ROOT, LV_BLEND_MODE_ADDITIVE, 0);
    expect_trap("stays where the gadget put it");
    assert(lv_obj_get_style_blend_mode(root_o, 0) == LV_BLEND_MODE_NORMAL);
    call("lv_obj_set_style_bg_main_opa", 3, ROOT, LV_OPA_50, 0);
    expect_trap("stays where the gadget put it");
    assert(lv_obj_get_style_bg_main_opa(root_o, 0) == LV_OPA_COVER);
    call("lv_obj_set_style_radius", 3, ROOT, 0, 0);   /* square, as it is */
    expect_ok();
    call("lv_obj_remove_style", 3, ROOT, 30100, 0);
    expect_ok();
    /* LVGL takes off every entry a removal's selector matches (LV_STATE_ANY all of a style's states, or a
     * style it has twice): what's left of the list is looked at, never past its end. */
    call("lv_style_init", 1, 30300);
    call("lv_obj_add_style", 3, ROOT, 30300, LV_STATE_ANY);
    call("lv_obj_add_style", 3, ROOT, 30300, LV_STATE_CHECKED);
    call("lv_obj_add_style", 3, ROOT, 30300, LV_STATE_FOCUSED);
    call("lv_obj_add_style", 3, ROOT, 30300, LV_STATE_PRESSED);
    expect_ok();
    call("lv_style_set_opa", 2, 30300, LV_OPA_50);
    expect_trap("stays where the gadget put it");
    lv_obj_add_state(root_o, LV_STATE_PRESSED);
    assert(lv_obj_get_style_opa(root_o, 0) == LV_OPA_COVER);
    lv_obj_remove_state(root_o, LV_STATE_PRESSED);
    call("lv_obj_remove_style", 3, ROOT, 30000, LV_PART_SCROLLBAR);   /* nothing after them */
    call("lv_style_init", 1, 30400);
    call("lv_style_init", 1, 30500);
    call("lv_obj_add_style", 3, ROOT, 30400, 0);
    call("lv_obj_add_style", 3, ROOT, 30500, 0);
    call("lv_obj_replace_style", 4, ROOT, 30400, 30500, 0);   /* 30500 twice */
    expect_ok();
    call("lv_style_set_bg_opa", 2, 30500, LV_OPA_TRANSP);
    expect_trap("stays where the gadget put it");
    assert(lv_obj_get_style_bg_opa(root_o, 0) != LV_OPA_TRANSP);
    /* Its own property comes off it when LVGL's default leaves it so: a part's, not its background's. */
    call("lv_obj_remove_local_style_prop", 3, ROOT, LV_STYLE_BG_OPA, LV_PART_SCROLLBAR);
    expect_ok();
    call("lv_obj_set_style_bg_opa", 3, ROOT, LV_OPA_COVER, LV_STATE_PRESSED);   /* opaque when pressed too */
    call("lv_obj_remove_local_style_prop", 3, ROOT, LV_STYLE_BG_OPA, LV_STATE_PRESSED);   /* back to its own */
    expect_ok();
    lv_obj_add_state(root_o, LV_STATE_PRESSED);
    assert(lv_obj_get_style_bg_opa(root_o, 0) == LV_OPA_COVER);
    lv_obj_remove_state(root_o, LV_STATE_PRESSED);
    call("lv_obj_remove_local_style_prop", 3, ROOT, LV_STYLE_BG_OPA, 0);   /* clear by default */
    expect_trap("stays where the gadget put it");
    /* A part's size is pixels and widths aren't negative: a chart 2 px wide with more points than
     * pixels sizes the buffer for its points from its indicator's width and its line's. */
    {
        int32_t ch = (int32_t)call("lv_chart_create", 1, ROOT);
        lv_color_t red = lv_color_hex(0xFF0000);
        call("lv_obj_set_size", 3, ch, 2, 40);
        call("lv_obj_set_style_pad_all", 3, ch, 0, 0);
        call("lv_obj_set_style_border_width", 3, ch, 0, 0);
        call("lv_chart_set_point_count", 2, ch, 3);
        call("lv_chart_add_series", 3, ch, put(3000, &red, sizeof(red)), LV_CHART_AXIS_PRIMARY_Y);
        call("lv_obj_set_style_line_width", 3, ch, -32767, LV_PART_ITEMS);   /* a size of minus ~196000 points */
        lv_refr_now(NULL);   /* draws it */
        assert(lv_obj_get_style_line_width(muse_apps_ui_obj(ch), LV_PART_ITEMS) == 0);
        call("lv_obj_set_style_width", 3, ch, LV_PCT(0), LV_PART_INDICATOR);   /* 2^28 px: it wraps on the gadget */
        expect_trap("is pixels");
        call("lv_obj_set_style_size", 4, ch, LV_PCT(0), LV_SIZE_CONTENT, LV_PART_INDICATOR);
        expect_trap("is pixels");
        int32_t st = 3400;   /* a shared style sizes objects too (a chart's guard bounds its points) */
        call("lv_style_init", 1, st);
        call("lv_style_set_size", 3, st, LV_PCT(100), LV_SIZE_CONTENT);
        expect_ok();
        call("lv_obj_set_style_width", 3, ch, LV_PCT(50), 0);   /* its own size may be */
        expect_ok();
        call("lv_obj_delete", 1, ch);
    }

    /* UTF-8's own encodings only: an overlong form is no character. */
    call("lv_label_set_text", 2, label, put_str(5700, "\xc1\x81"));
    expect_trap("UTF-8");
    call("lv_obj_set_user_data", 2, label, 0xBEEF);
    assert(call("lv_obj_get_user_data", 1, label) == 0xBEEF);

    /* A slider can't be checkable, either way. */
    int32_t slider = (int32_t)call("lv_slider_create", 1, ROOT);
    call("lv_obj_add_flag", 2, slider, LV_OBJ_FLAG_CHECKABLE | LV_OBJ_FLAG_CLICKABLE);
    expect_trap("a slider can't be checkable");
    call("lv_obj_set_checkable", 2, slider, 1);
    expect_trap("a slider can't be checkable");
    call("lv_obj_set_checkable", 2, label, 1);
    expect_ok();

    /* A table within its bounds. */
    int32_t table = (int32_t)call("lv_table_create", 1, ROOT);
    call("lv_table_set_cell_value", 4, table, 2, 3, put_str(1100, "c"));
    expect_ok();
    call("lv_table_set_row_count", 2, table, 1000);
    expect_trap("not 0 to 256");
    call("lv_table_set_cell_value", 4, table, 0, 16, 1100);
    expect_trap("not 0 to 15");

    /* Text added past 4096 bytes. */
    int32_t ta = (int32_t)call("lv_textarea_create", 1, ROOT);
    memset(s_mem + 8000, 'z', 3000);
    s_mem[11000] = '\0';
    call("lv_textarea_add_text", 2, ta, 8000);
    expect_ok();
    call("lv_textarea_add_text", 2, ta, 8000);
    expect_trap("past 4096 bytes of text");

    /* Moved and cleaned through the table. */
    int32_t box = (int32_t)call("lv_obj_create", 1, ROOT);
    call("lv_obj_set_parent", 2, label, box);
    expect_ok();
    assert(lv_obj_get_parent(lo) == muse_apps_ui_obj(box));
    call("lv_obj_clean", 1, box);
    expect_ok();
    assert(!muse_apps_ui_obj(label));
    label = (int32_t)call("lv_label_create", 1, ROOT);   /* a live one for what follows */

    /* ---- Text LVGL returns: copied into the app's buffer ---- */
    int32_t named = (int32_t)call("lv_label_create", 1, ROOT);
    call("lv_label_set_text", 2, named, put_str(1200, "kept"));
    assert(call("gadget_lvgl_text", 6, 0, named, 0, 0, 1300, 64) == 4);
    expect_ok();
    assert(!strcmp((char *)s_mem + 1300, "kept"));
    assert(call("gadget_lvgl_text", 6, 0, named, 0, 0, 1300, 3) == 4);   /* cut, ended */
    assert(!strcmp((char *)s_mem + 1300, "ke"));
    call("gadget_lvgl_text", 6, 1, named, 0, 0, 1300, 64);   /* a textarea's getter on a label */
    expect_trap("of the getter's widget");
    int32_t roller = (int32_t)call("lv_roller_create", 1, ROOT);
    call("lv_roller_set_options", 3, roller, put_str(1400, "one\ntwo"), LV_ROLLER_MODE_NORMAL);
    call("lv_roller_set_selected", 3, roller, 1, 0);
    call("lv_roller_get_selected_str", 3, roller, 1500, 16);
    expect_ok();
    assert(!strcmp((char *)s_mem + 1500, "two"));
    call("lv_roller_get_selected_str", 3, roller, MEM_SIZE - 4, 16);
    expect_trap("outside the app's memory");

    /* The root can be what an object aligns to, but it doesn't move. */
    call("lv_obj_align_to", 5, label, ROOT, LV_ALIGN_TOP_MID, 0, 4);
    expect_ok();
    call("lv_obj_align_to", 5, ROOT, label, LV_ALIGN_TOP_MID, 0, 4);
    expect_trap("stays where the gadget put it");
    call("lv_obj_swap", 2, label, ROOT);
    expect_trap("stays where the gadget put it");
    /* Swapped with its own child or parent, an object would become its own parent. */
    int32_t outer = (int32_t)call("lv_obj_create", 1, ROOT);
    int32_t inner = (int32_t)call("lv_obj_create", 1, outer);
    call("lv_obj_swap", 2, outer, inner);
    expect_trap("swap with itself or a");
    call("lv_obj_swap", 2, inner, outer);
    expect_trap("swap with itself or a");
    int32_t beside = (int32_t)call("lv_obj_create", 1, ROOT);
    call("lv_obj_swap", 2, outer, beside);
    expect_ok();
    /* A keyboard types into a textarea, nothing else; its modes are LVGL's eight. */
    int32_t kb = (int32_t)call("lv_keyboard_create", 1, ROOT);
    call("lv_keyboard_set_textarea", 2, kb, label);
    expect_trap("must be an lv_textarea");
    int32_t typed = (int32_t)call("lv_textarea_create", 1, ROOT);
    call("lv_keyboard_set_textarea", 2, kb, typed);
    expect_ok();
    call("lv_keyboard_set_mode", 2, kb, 9);
    expect_trap("not 0 to 7");
    call("lv_keyboard_set_mode", 2, kb, LV_KEYBOARD_MODE_NUMBER);
    expect_ok();
    call("lv_obj_delete", 1, kb);
    call("lv_obj_delete", 1, typed);
    call("lv_obj_delete", 1, outer);
    call("lv_obj_delete", 1, beside);
    expect_ok();

    /* ---- Events: they run on the app's turn, with what they were ---- */
    muse_apps_lvgl_start((wasm_module_inst_t)s_mem);
    s_slots[10] = on_click;
    int32_t button = (int32_t)call("lv_button_create", 1, ROOT);
    uint32_t dsc = call("lv_obj_add_event_cb", 4, button, 10, LV_EVENT_CLICKED, 0x5150);
    expect_ok();
    assert(dsc);
    assert(call("lv_obj_send_event", 3, button, LV_EVENT_CLICKED, 0) == LV_RESULT_OK);
    assert(s_wakes > 0 && s_ev_count == 0);   /* not yet: it waits for the app's turn */
    assert(muse_apps_lvgl_turn());
    assert(s_ev_count == 1 && s_ev_code == LV_EVENT_CLICKED && s_ev_target == (uint32_t)button);
    assert(s_ev_ud == 0x5150 && s_ev_indev == 0);
    call("lv_event_get_code", 1, 0x84000001);   /* after its callback */
    expect_trap("isn't the event whose callback is running");
    call("lv_obj_send_event", 3, button, LV_EVENT_VALUE_CHANGED, 0);   /* not its filter */
    assert(muse_apps_lvgl_turn() && s_ev_count == 1);
    call("lv_obj_send_event", 3, button, LV_EVENT_CLICKED, 1234);
    expect_trap("without a parameter");
    call("lv_obj_send_event", 3, button, LV_EVENT_DELETE, 0);
    expect_trap("only input, value");
    call("lv_obj_add_event_cb", 4, button, 10, LV_EVENT_DRAW_MAIN, 0);
    expect_trap("needs an answer while LVGL asks");
    /* Removed, it doesn't run, even if it was waiting. */
    call("lv_obj_send_event", 3, button, LV_EVENT_CLICKED, 0);
    assert(call("lv_obj_remove_event_cb", 2, button, 10) == 1);
    assert(muse_apps_lvgl_turn() && s_ev_count == 1);
    /* Its object deleted before the turn: LVGL wouldn't have called it. */
    call("lv_obj_add_event_cb", 4, button, 10, LV_EVENT_CLICKED, 0);
    call("lv_obj_send_event", 3, button, LV_EVENT_CLICKED, 0);
    call("lv_obj_delete", 1, button);
    assert(muse_apps_lvgl_turn() && s_ev_count == 1);
    /* But its deletion is told, naming it. */
    int32_t doomed = (int32_t)call("lv_obj_create", 1, ROOT);
    call("lv_obj_add_event_cb", 4, doomed, 10, LV_EVENT_DELETE, 7);
    call("lv_obj_delete", 1, doomed);
    assert(muse_apps_lvgl_turn() && s_ev_count == 2);
    assert(s_ev_code == LV_EVENT_DELETE && s_ev_target == (uint32_t)doomed && s_ev_ud == 7);
    /* A dsc handle removes just its own. */
    int32_t box2 = (int32_t)call("lv_obj_create", 1, ROOT);
    uint32_t d1 = call("lv_obj_add_event_cb", 4, box2, 10, LV_EVENT_ALL, 1);
    assert(call("lv_obj_remove_event_dsc", 2, box2, d1) == 1);
    assert(call("lv_obj_remove_event_dsc", 2, box2, d1) == 0);

    /* ---- Timers ---- */
    s_slots[11] = on_tick;
    uint32_t timer = call("lv_timer_create", 3, 11, 10, 0xAB);
    expect_ok();
    run_lvgl(12);
    assert(s_timer_runs == 0 && muse_apps_lvgl_turn());
    assert(s_timer_runs == 1 && s_timer_seen == timer && s_timer_ud == 0xAB);
    run_lvgl(40);   /* several periods: one callback waits, not one per period */
    assert(muse_apps_lvgl_turn() && s_timer_runs == 2);
    call("lv_timer_set_repeat_count", 2, timer, 1);
    run_lvgl(12);
    assert(muse_apps_lvgl_turn() && s_timer_runs == 3);
    call("lv_timer_pause", 1, timer);   /* its last run deleted it, as LVGL would */
    expect_trap("isn't one of the app's timers");
    uint32_t kept = call("lv_timer_create", 3, 11, 10, 0);
    call("lv_timer_set_auto_delete", 2, kept, 0);
    call("lv_timer_set_repeat_count", 2, kept, 1);
    run_lvgl(12);
    assert(muse_apps_lvgl_turn());
    assert(call("lv_timer_get_paused", 1, kept) == 1);   /* not deleted: paused */
    expect_ok();
    /* A tick dropped while the app is 64 callbacks behind doesn't silence the timer. */
    int32_t busy = (int32_t)call("lv_button_create", 1, ROOT);
    call("lv_obj_add_event_cb", 4, busy, 10, LV_EVENT_CLICKED, 0);
    uint32_t steady = call("lv_timer_create", 3, 11, 10, 0);
    for (int i = 0; i < 64; i++) {
        call("lv_obj_send_event", 3, busy, LV_EVENT_CLICKED, 0);
    }
    run_lvgl(12);   /* its tick finds the queue full */
    assert(muse_apps_lvgl_turn());
    uint32_t runs = s_timer_runs;
    run_lvgl(12);
    assert(muse_apps_lvgl_turn() && s_timer_runs == runs + 1);
    /* A one-shot whose only tick finds the queue full goes, as LVGL would delete it. */
    uint32_t once = call("lv_timer_create", 3, 11, 10, 0);
    call("lv_timer_set_repeat_count", 2, once, 1);
    for (int i = 0; i < 64; i++) {
        call("lv_obj_send_event", 3, busy, LV_EVENT_CLICKED, 0);
    }
    run_lvgl(12);
    assert(muse_apps_lvgl_turn());
    call("lv_timer_pause", 1, once);
    expect_trap("isn't one of the app's timers");
    /* One whose last tick is dropped while its callback runs is the app's until that callback returns. */
    s_busy = busy;
    s_slots[13] = on_tick_full;
    uint32_t full = call("lv_timer_create", 3, 13, 10, 0x5A);
    call("lv_timer_set_repeat_count", 2, full, 2);
    run_lvgl(12);
    assert(muse_apps_lvgl_turn() && s_tick_ud == 0x5A && !s_tick_trap[0]);
    call("lv_timer_pause", 1, full);
    expect_trap("isn't one of the app's timers");
    /* So does one whose callback was cleared before its tick. */
    uint32_t mute = call("lv_timer_create", 3, 11, 10, 0);
    call("lv_timer_set_repeat_count", 2, mute, 1);
    call("lv_timer_set_cb", 2, mute, 0);
    run_lvgl(12);
    assert(muse_apps_lvgl_turn());
    call("lv_timer_pause", 1, mute);
    expect_trap("isn't one of the app's timers");
    call("lv_timer_delete", 1, steady);
    call("lv_obj_delete", 1, busy);
    expect_ok();
    call("lv_timer_delete", 1, kept);
    /* A callback cleared while its tick waits isn't called. */
    uint32_t cleared = call("lv_timer_create", 3, 11, 10, 0);
    run_lvgl(12);
    call("lv_timer_set_cb", 2, cleared, 0);
    expect_ok();
    runs = s_timer_runs;
    assert(muse_apps_lvgl_turn() && s_timer_runs == runs);
    call("lv_timer_delete", 1, cleared);
    call("lv_timer_resume", 1, kept);
    expect_trap("isn't one of the app's timers");
    /* A timer's last tick that comes while its callback runs still reaches the app, and the timer
     * goes after that one. */
    s_slots[12] = on_tick_lvgl;
    uint32_t twice = call("lv_timer_create", 3, 12, 10, 0);
    call("lv_timer_set_repeat_count", 2, twice, 2);
    run_lvgl(12);
    runs = s_timer_runs;
    assert(muse_apps_lvgl_turn() && s_timer_runs == runs + 2);
    call("lv_timer_pause", 1, twice);
    expect_trap("isn't one of the app's timers");

    /* ---- Animations ---- */
    static const char *const fns[] = {"lv_obj_set_x", "lv_anim_path_ease_out", "lv_label_create"};
    uint8_t wasm[256];
    muse_apps_lvgl_scan(wasm, module_bytes(wasm, fns, 3, 5));   /* slots 5, 6 and 7 */
    assert(muse_apps_lvgl_slot_fn(5) == fn_named("lv_obj_set_x"));
    assert(muse_apps_lvgl_slot_fn(6) == fn_named("lv_anim_path_ease_out"));
    assert(!muse_apps_lvgl_slot_fn(20));
    int32_t mover = (int32_t)call("lv_obj_create", 1, ROOT);
    lv_obj_t *mo = muse_apps_ui_obj(mover);
    s_slots[20] = on_done;
    const uint32_t A = 9000;   /* the app's lv_anim_t */
    call("lv_anim_init", 1, A);
    call("lv_anim_set_var", 2, A, mover);
    call("lv_anim_set_exec_cb", 2, A, 5);   /* (lv_anim_exec_xcb_t)lv_obj_set_x */
    call("lv_anim_set_values", 3, A, 0, 100);
    call("lv_anim_set_duration", 2, A, 100);
    call("lv_anim_set_path_cb", 2, A, 6);
    call("lv_anim_set_completed_cb", 2, A, 20);
    call("lv_anim_set_user_data", 2, A, 0xD0);
    expect_ok();
    uint32_t anim = call("lv_anim_start", 1, A);
    expect_ok();
    assert((anim & 0xFF000000u) == 0x83000000u);
    run_lvgl(50);
    int32_t x = lv_obj_get_style_x(mo, 0);
    assert(x > 0 && x < 100);   /* moved on LVGL's side, no callback */
    assert(s_cb_calls == s_ev_count + s_timer_runs);
    assert(call("lv_anim_get_user_data", 1, anim) == 0xD0);
    run_lvgl(80);
    assert(lv_obj_get_style_x(mo, 0) == 100);
    assert(muse_apps_lvgl_turn() && s_done_runs == 1 && s_done_anim == anim && s_done_ud == 0xD0);
    call("lv_anim_get_delay", 1, anim);   /* gone now */
    expect_trap("isn't an animation");
    /* One that finishes while its start callback runs is the app's until that callback returns. */
    s_slots[22] = on_start_lvgl;
    call("lv_anim_init", 1, A);
    call("lv_anim_set_var", 2, A, mover);
    call("lv_anim_set_exec_cb", 2, A, 5);
    call("lv_anim_set_values", 3, A, 0, 10);
    call("lv_anim_set_duration", 2, A, 200);
    call("lv_anim_set_start_cb", 2, A, 22);
    call("lv_anim_set_user_data", 2, A, 0xE1);
    uint32_t brief = call("lv_anim_start", 1, A);
    expect_ok();
    run_lvgl(40);   /* started, not finished */
    assert(muse_apps_lvgl_turn() && s_started_ud == 0xE1);
    expect_ok();
    call("lv_anim_get_delay", 1, brief);
    expect_trap("isn't an animation");
    /* The app's own exec_cb: on its turn, with the latest value. */
    s_slots[21] = on_exec;
    call("lv_anim_init", 1, A);
    call("lv_anim_set_var", 2, A, 0x77);
    call("lv_anim_set_exec_cb", 2, A, 21);
    call("lv_anim_set_values", 3, A, 0, 1000);
    call("lv_anim_set_duration", 2, A, 100);
    anim = call("lv_anim_start", 1, A);
    run_lvgl(60);
    assert(muse_apps_lvgl_turn() && s_exec_runs == 1 && s_exec_var == 0x77);
    assert(s_exec_value > 0 && s_exec_value < 1000);
    assert(call("lv_anim_get", 2, 0x77, 21) == anim);
    assert(call("lv_anim_delete", 2, 0x77, 0) == 1);
    assert(!call("lv_anim_get", 2, 0x77, 21));
    /* An animation that ends before the app's turn still gives the app its last value. */
    s_exec_runs = 0;
    call("lv_anim_set_var", 2, A, 0x79);
    call("lv_anim_set_values", 3, A, 0, 1000);
    call("lv_anim_set_duration", 2, A, 50);
    call("lv_anim_start", 1, A);
    run_lvgl(100);
    assert(muse_apps_lvgl_turn() && s_exec_runs == 1 && s_exec_var == 0x79 && s_exec_value == 1000);
    /* An object deleted mid-animation: the app's exec_cb isn't called for it again. */
    int32_t moving = (int32_t)call("lv_obj_create", 1, ROOT);
    call("lv_anim_set_var", 2, A, moving);
    call("lv_anim_set_duration", 2, A, 100);
    call("lv_anim_start", 1, A);
    run_lvgl(30);
    call("lv_obj_delete", 1, moving);
    s_exec_runs = 0;
    run_lvgl(30);
    assert(muse_apps_lvgl_turn() && s_exec_runs == 0);
    /* An exec that fails on its first, early step (no such object): no animation, nothing half made. */
    call("lv_anim_set_var", 2, A, 0x7777);
    call("lv_anim_set_exec_cb", 2, A, 5);
    assert(call("lv_anim_start", 1, A) == 0);
    expect_ok();
    run_lvgl(20);
    /* Only (object, value) setters run on LVGL's side; anything else runs on the app's turn. */
    assert(muse_apps_lvgl_exec_ok(fn_named("lv_obj_set_x")) && muse_apps_lvgl_exec_ok(fn_named("lv_obj_set_style_opa")));
    assert(!muse_apps_lvgl_exec_ok(fn_named("lv_anim_set_duration")) && !muse_apps_lvgl_exec_ok(fn_named("lv_label_set_text")));
    call("lv_anim_set_exec_cb", 2, A, 21);
    /* Paths are LVGL's; get_value callbacks aren't served. */
    call("lv_anim_set_path_cb", 2, A, 21);
    expect_trap("one of LVGL's lv_anim_path_*");
    call("lv_anim_set_get_value_cb", 2, A, 21);
    expect_trap("aren't served");
    call("lv_anim_set_duration", 2, 9999, 10);   /* never lv_anim_init'd */
    expect_trap("isn't an animation lv_anim_init set up");
    /* An object deleted mid-animation: the animation goes with it. */
    call("lv_anim_init", 1, A);
    call("lv_anim_set_var", 2, A, mover);
    call("lv_anim_set_exec_cb", 2, A, 5);
    call("lv_anim_set_values", 3, A, 0, 50);
    anim = call("lv_anim_start", 1, A);
    call("lv_obj_delete", 1, mover);
    run_lvgl(30);
    assert(!call("lv_anim_get", 2, mover, 0));
    /* lv_obj_delete_anim_completed_cb as a completed_cb, as LVGL's docs use it: its object goes. */
    s_slots[30] = delete_done;
    int32_t fading = (int32_t)call("lv_obj_create", 1, ROOT);
    call("lv_anim_init", 1, A);
    call("lv_anim_set_var", 2, A, fading);
    call("lv_anim_set_exec_cb", 2, A, 5);
    call("lv_anim_set_values", 3, A, 0, 50);
    call("lv_anim_set_duration", 2, A, 50);
    call("lv_anim_set_completed_cb", 2, A, 30);
    call("lv_anim_start", 1, A);
    expect_ok();
    run_lvgl(80);
    assert(muse_apps_lvgl_turn() && !muse_apps_ui_obj(fading));
    expect_ok();
    /* Called directly on a running one, it deletes that object too; never the app's screen. */
    fading = (int32_t)call("lv_obj_create", 1, ROOT);
    call("lv_anim_set_var", 2, A, fading);
    call("lv_anim_set_completed_cb", 2, A, 0);
    call("lv_anim_set_duration", 2, A, 500);
    anim = call("lv_anim_start", 1, A);
    run_lvgl(20);
    call("lv_obj_delete_anim_completed_cb", 1, anim);
    expect_ok();
    assert(!muse_apps_ui_obj(fading));
    run_lvgl(20);
    call("lv_anim_set_var", 2, A, ROOT);
    call("lv_obj_delete_anim_completed_cb", 1, A);
    expect_trap("the app's screen");
    assert(muse_apps_ui_root());

    /* ---- Grids: the app's tracks copied and checked ---- */
    int32_t grid = (int32_t)call("lv_obj_create", 1, ROOT);
    const int32_t cols[] = {60, LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    const int32_t rows[] = {40, LV_GRID_CONTENT, LV_GRID_TEMPLATE_LAST};
    call("lv_obj_set_layout", 2, grid, LV_LAYOUT_GRID);
    expect_trap("needs its tracks first");
    call("lv_obj_set_grid_dsc_array", 3, grid, put(20000, cols, sizeof(cols)), put(20100, rows, sizeof(rows)));
    expect_ok();
    memset(s_mem + 20000, 0xEE, sizeof(cols));   /* LVGL keeps the gadget's copy, not the app's */
    int32_t cell = (int32_t)call("lv_obj_create", 1, grid);
    call("lv_obj_set_grid_cell", 7, cell, LV_GRID_ALIGN_STRETCH, 1, 1, LV_GRID_ALIGN_START, 0, 2);
    expect_ok();
    lv_obj_update_layout(muse_apps_ui_obj(grid));
    assert(lv_obj_get_x(muse_apps_ui_obj(cell)) >= 60);
    call("lv_obj_set_grid_cell", 7, cell, LV_GRID_ALIGN_STRETCH, 1, 2, LV_GRID_ALIGN_START, 0, 1);
    expect_trap("outside its parent's grid tracks");
    const int32_t nine[] = {1, 1, 1, 1, 1, 1, 1, 1, 1, LV_GRID_TEMPLATE_LAST};
    call("lv_obj_set_grid_dsc_array", 3, grid, put(20200, nine, sizeof(nine)), 20100);
    expect_trap("1 to 8 a side");
    const int32_t bad_track[] = {-5, LV_GRID_TEMPLATE_LAST};
    call("lv_obj_set_grid_dsc_array", 3, grid, put(20300, bad_track, sizeof(bad_track)), 20100);
    expect_trap("isn't pixels");
    call("lv_obj_set_grid_dsc_array", 3, grid, 20102, 20100);   /* misaligned */
    expect_trap("1 to 8 a side");
    call("lv_obj_set_grid_align", 3, grid, LV_GRID_ALIGN_CENTER, LV_GRID_ALIGN_END);
    call("lv_obj_set_layout", 2, grid, LV_LAYOUT_FLEX);
    expect_ok();
    call("lv_obj_set_layout", 2, grid, 77);
    expect_trap("isn't one of LVGL's");

    /* ---- Charts: series and cursors are handles, checked against the chart ---- */
    int32_t chart = (int32_t)call("lv_chart_create", 1, ROOT);
    int32_t chart2 = (int32_t)call("lv_chart_create", 1, ROOT);
    lv_obj_t *co = muse_apps_ui_obj(chart);
    uint32_t ser = call("lv_chart_add_series", 3, chart, put(21000, &red, sizeof(red)), LV_CHART_AXIS_PRIMARY_Y);
    expect_ok();
    assert((ser & 0xFF000000u) == 0x86000000u);
    call("lv_chart_set_point_count", 2, chart, 5);
    expect_ok();
    const int32_t vals[] = {1, 2, 3, 4, 5};
    call("lv_chart_set_series_values", 4, chart, ser, put(21100, vals, sizeof(vals)), 5);
    expect_ok();
    const int32_t *ys = lv_chart_get_series_y_array(co, lv_chart_get_series_next(co, NULL));
    assert(ys[0] == 1 && ys[4] == 5);
    call("lv_chart_set_series_values", 4, chart, ser, 21102, 5);
    expect_trap("aligned");
    call("lv_chart_set_series_values", 4, chart, ser, 21100, 5000);
    expect_trap("up to 4096");
    call("lv_chart_set_next_value", 3, chart2, ser, 9);   /* another chart's */
    expect_trap("isn't one of this chart's series");
    assert(call("lv_chart_get_series_next", 2, chart, 0) == ser);
    assert(call("lv_chart_get_series_next", 2, chart, ser) == 0);
    call("lv_chart_set_point_count", 2, chart, 2000);
    expect_trap("1 to 1024");
    call("lv_chart_set_type", 2, chart, LV_CHART_TYPE_SCATTER);
    expect_trap("aren't served");
    call("lv_chart_set_type", 2, chart, LV_CHART_TYPE_BAR);
    expect_ok();
    /* A flat axis range (every value the same) still draws: LVGL divides by max - min. */
    lv_obj_set_size(co, 120, 80);
    call("lv_chart_set_axis_range", 4, chart, LV_CHART_AXIS_PRIMARY_Y, 3, 3);
    expect_ok();
    lv_refr_now(NULL);
    call("lv_chart_set_axis_range", 4, chart, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
    call("lv_chart_set_div_line_count", 3, chart, 500, 3);
    expect_trap("not 0 to 100");
    uint32_t cur = call("lv_chart_add_cursor", 3, chart, 21000, LV_DIR_ALL);
    expect_ok();
    assert((cur & 0xFF000000u) == 0x87000000u);
    call("lv_chart_set_cursor_point", 4, chart, cur, 0, 2);   /* no series: the first */
    expect_ok();
    call("lv_chart_remove_cursor", 2, chart, cur);
    expect_ok();
    call("lv_chart_set_cursor_point", 4, chart, cur, ser, 1);
    expect_trap("isn't one of this chart's cursors");
    for (int i = 0; i < 3; i++) {
        call("lv_chart_add_series", 3, chart, 21000, 0);
        expect_ok();
    }
    call("lv_chart_add_series", 3, chart, 21000, 0);
    expect_trap("a chart takes 4 series");
    uint32_t cur2 = call("lv_chart_add_cursor", 3, chart, 21000, LV_DIR_ALL);
    call("lv_chart_set_cursor_point", 4, chart, cur2, ser, 1);
    expect_ok();
    call("lv_chart_remove_series", 2, chart, ser);
    expect_ok();
    /* A cursor on the removed series lets go of it (LVGL would draw from the freed series). */
    assert(!muse_apps_lvgl_cursor(muse_apps_ui_obj(chart), cur2)->ser);
    lv_refr_now(NULL);
    call("lv_chart_set_next_value", 3, chart, ser, 9);
    expect_trap("isn't one of this chart's series");
    uint32_t ser2 = call("lv_chart_add_series", 3, chart2, 21000, 0);
    call("lv_obj_delete", 1, chart2);
    call("lv_chart_hide_series", 3, chart2, ser2, 1);
    expect_trap("isn't a live object");

    /* ---- Line points: copied ---- */
    int32_t line = (int32_t)call("lv_line_create", 1, ROOT);
    const lv_point_precise_t pts[] = {{0, 0}, {10, 20}, {30, 5}};
    call("lv_line_set_points", 3, line, put(22000, pts, sizeof(pts)), 3);
    expect_ok();
    assert(lv_line_get_point_count(muse_apps_ui_obj(line)) == 3);
    call("lv_line_set_points", 3, line, 22000, 100);
    expect_trap("more points");
    call("lv_line_set_points", 3, line, MEM_SIZE - 8, 3);
    expect_trap("outside the app's memory");

    /* ---- Images: a symbol, a file, a descriptor in app memory ---- */
    int32_t img = (int32_t)call("lv_image_create", 1, ROOT);
    lv_obj_t *io = muse_apps_ui_obj(img);
    call("lv_image_set_src", 2, img, put_str(23000, LV_SYMBOL_OK));
    expect_ok();
    assert(lv_image_src_get_type(lv_image_get_src(io)) == LV_IMAGE_SRC_SYMBOL);
    call("lv_image_set_src", 2, img, put_str(23100, "S:/pic.png"));
    expect_ok();
    assert(!strcmp(s_loaded, "/pic.png"));
    uint16_t px[8];
    for (int i = 0; i < 8; i++) {
        px[i] = 0xF800;
    }
    uint32_t pixels = put(23200, px, sizeof(px));
    uint8_t idsc[MUSE_LVGL_APP_SIZE_lv_image_dsc_t] = {0};   /* wasm32's lv_image_dsc_t: 4x2 RGB565 */
    idsc[0] = LV_IMAGE_HEADER_MAGIC;
    idsc[1] = LV_COLOR_FORMAT_RGB565;
    idsc[4] = 4;
    idsc[6] = 2;
    idsc[8] = 8;
    muse_lvgl_put(idsc + 12, 4, sizeof(px));
    muse_lvgl_put(idsc + MUSE_LVGL_APP_PTR_lv_image_dsc_t_data, 4, pixels);
    call("lv_image_set_src", 2, img, put(23300, idsc, sizeof(idsc)));
    expect_ok();
    const lv_image_dsc_t *shown = lv_image_get_src(io);
    assert(shown->header.w == 4 && shown->header.h == 2 && ((const uint16_t *)shown->data)[7] == 0xF800);
    assert(shown->data != s_mem + pixels);   /* a copy */
    muse_lvgl_put(s_mem + 23300 + 12, 4, 8);   /* fewer bytes than its pixels */
    call("lv_image_set_src", 2, img, 23300);
    expect_trap("its pixels");
    s_mem[23300] = 0x01;   /* not LVGL's magic */
    call("lv_image_set_src", 2, img, 23300);
    expect_trap("can't draw");
    call("lv_image_set_src", 2, img, 0);
    expect_ok();

    /* ---- Canvases: the gadget's buffer, pixels within it, drawing at once ---- */
    int32_t canvas = (int32_t)call("lv_canvas_create", 1, ROOT);
    lv_obj_t *cv = muse_apps_ui_obj(canvas);
    lv_color_t blue = lv_color_hex(0x0000FF);
    call("lv_canvas_set_px", 5, canvas, 1, 1, put(24000, &blue, sizeof(blue)), LV_OPA_COVER);
    expect_trap("no buffer yet");
    call("lv_canvas_set_buffer", 5, canvas, 0, 40, 30, LV_COLOR_FORMAT_ARGB8888);
    expect_trap("RGB565");
    call("lv_canvas_set_buffer", 5, canvas, 0, 40, 30, LV_COLOR_FORMAT_RGB565);
    expect_ok();
    call("lv_canvas_set_px", 5, canvas, 3, 4, 24000, LV_OPA_COVER);
    expect_ok();
    call("lv_canvas_get_px", 4, 24100, canvas, 3, 4);
    expect_ok();
    lv_color32_t c32;
    memcpy(&c32, s_mem + 24100, sizeof(c32));
    assert(c32.blue > 200 && c32.red < 50);
    call("lv_canvas_set_px", 5, canvas, 40, 4, 24000, LV_OPA_COVER);
    expect_trap("outside the canvas");
    call("lv_canvas_get_px", 4, 24100, canvas, -1, 4);
    expect_trap("outside the canvas");

    const uint32_t LAYER = 25000, RECT = 25200, AREA = 25400, LABEL = 25500, LINE = 25700, ARC = 25900, TRI = 26100;
    call("lv_draw_rect", 3, LAYER, RECT, AREA);
    expect_trap("not a layer");
    call("lv_canvas_init_layer", 2, canvas, LAYER);
    expect_ok();
    call("lv_draw_rect_dsc_init", 1, RECT);
    expect_ok();
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.bg_opa = 0;
    muse_lvgl_in_lv_draw_rect_dsc_t(&rd, s_mem + RECT);
    assert(rd.bg_opa == LV_OPA_COVER);   /* LVGL's defaults, in the app's layout */
    rd.bg_color = lv_color_hex(0x00FF00);
    rd.radius = 1000;
    rd.bg_grad.stops_count = 200;   /* bounded to LVGL's two */
    muse_lvgl_out_lv_draw_rect_dsc_t(&rd, s_mem + RECT);
    lv_area_t rbox = {10, 10, 30, 20};
    call("lv_draw_rect", 3, LAYER, RECT, put(AREA, &rbox, sizeof(rbox)));
    expect_ok();
    lv_color32_t at = lv_canvas_get_px(cv, 20, 15);
    assert(at.green > 200 && at.red < 50 && at.blue < 50);   /* drawn before the call returned */
    /* A negative spread, or an empty area, gives LVGL no shadow sized below zero. */
    rd.bg_opa = 0;
    rd.shadow_opa = LV_OPA_COVER;
    rd.shadow_width = 64;
    rd.shadow_spread = -32;
    muse_lvgl_out_lv_draw_rect_dsc_t(&rd, s_mem + RECT);
    lv_area_t tiny = {20, 15, 21, 16};
    call("lv_draw_rect", 3, LAYER, RECT, put(AREA, &tiny, sizeof(tiny)));
    expect_ok();
    rd.shadow_spread = 0;
    muse_lvgl_out_lv_draw_rect_dsc_t(&rd, s_mem + RECT);
    lv_area_t inverted = {30, 25, 1, 1};
    call("lv_draw_rect", 3, LAYER, RECT, put(AREA, &inverted, sizeof(inverted)));
    expect_ok();
    rd.bg_opa = LV_OPA_COVER;
    rd.shadow_opa = 0;
    rd.shadow_width = 0;
    muse_lvgl_out_lv_draw_rect_dsc_t(&rd, s_mem + RECT);
    put(AREA, &rbox, sizeof(rbox));

    call("lv_draw_label_dsc_init", 1, LABEL);
    expect_ok();
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    muse_lvgl_in_lv_draw_label_dsc_t(&ld, s_mem + LABEL);
    ld.color = lv_color_hex(0xFFFFFF);
    muse_lvgl_out_lv_draw_label_dsc_t(&ld, s_mem + LABEL);
    muse_lvgl_put(s_mem + LABEL + MUSE_LVGL_APP_PTR_lv_draw_label_dsc_t_text, 4, put_str(25650, "Hi"));
    muse_lvgl_put(s_mem + LABEL + MUSE_LVGL_APP_PTR_lv_draw_label_dsc_t_font, 4, 6000);   /* montserrat 28 */
    lv_area_t whole = {0, 0, 39, 29};
    call("lv_canvas_fill_bg", 3, canvas, put(24300, &(lv_color_t){0}, sizeof(lv_color_t)), LV_OPA_COVER);
    call("lv_draw_label", 3, LAYER, LABEL, put(AREA, &whole, sizeof(whole)));
    expect_ok();
    int bright = 0;
    for (int y = 0; y < 30; y++) {
        for (int x = 0; x < 40; x++) {
            bright += lv_canvas_get_px(cv, x, y).red > 200;
        }
    }
    assert(bright > 10);
    muse_lvgl_put(s_mem + LABEL + MUSE_LVGL_APP_PTR_lv_draw_label_dsc_t_text, 4, MEM_SIZE - 8);
    call("lv_draw_label", 3, LAYER, LABEL, AREA);
    expect_trap("isn't ended");
    muse_lvgl_put(s_mem + LABEL + MUSE_LVGL_APP_PTR_lv_draw_label_dsc_t_text, 4, 25650);
    muse_lvgl_put(s_mem + LABEL + MUSE_LVGL_APP_PTR_lv_draw_label_dsc_t_font, 4, 5000);   /* a style */
    call("lv_draw_label", 3, LAYER, LABEL, AREA);
    expect_trap("isn't one of the gadget's");

    call("lv_draw_line_dsc_init", 1, LINE);
    lv_draw_line_dsc_t lnd;
    lv_draw_line_dsc_init(&lnd);
    muse_lvgl_in_lv_draw_line_dsc_t(&lnd, s_mem + LINE);
    lnd.p1.x = 0;
    lnd.p1.y = 28;
    lnd.p2.x = 39;
    lnd.p2.y = 28;
    lnd.width = 2;
    lnd.color = lv_color_hex(0xFF0000);
    muse_lvgl_out_lv_draw_line_dsc_t(&lnd, s_mem + LINE);
    call("lv_draw_line", 2, LAYER, LINE);
    expect_ok();
    at = lv_canvas_get_px(cv, 20, 28);
    assert(at.red > 200 && at.green < 50);
    muse_lvgl_put(s_mem + LINE + MUSE_LVGL_APP_PTR_lv_draw_line_dsc_t_points, 4, 22000);   /* a polyline */
    lnd.point_cnt = 3;
    muse_lvgl_out_lv_draw_line_dsc_t(&lnd, s_mem + LINE);
    muse_lvgl_put(s_mem + LINE + MUSE_LVGL_APP_PTR_lv_draw_line_dsc_t_points, 4, 22000);
    call("lv_draw_line", 2, LAYER, LINE);
    expect_ok();
    lnd.point_cnt = 5000;
    muse_lvgl_out_lv_draw_line_dsc_t(&lnd, s_mem + LINE);
    muse_lvgl_put(s_mem + LINE + MUSE_LVGL_APP_PTR_lv_draw_line_dsc_t_points, 4, 22000);
    call("lv_draw_line", 2, LAYER, LINE);
    expect_trap("up to 1024");
    /* No drop shadows: a polyline's would be a layer as large as its points' bounds. */
    const lv_point_precise_t far[] = {{0, 0}, {65525, 65528}};
    put(22600, far, sizeof(far));
    lnd.point_cnt = 2;
    lnd.base.drop_shadow_opa = LV_OPA_COVER;
    lnd.base.drop_shadow_blur_radius = 1;
    muse_lvgl_out_lv_draw_line_dsc_t(&lnd, s_mem + LINE);
    muse_lvgl_put(s_mem + LINE + MUSE_LVGL_APP_PTR_lv_draw_line_dsc_t_points, 4, 22600);
    call("lv_draw_line", 2, LAYER, LINE);
    expect_ok();
    lnd.base.drop_shadow_opa = 0;

    call("lv_draw_arc_dsc_init", 1, ARC);
    lv_draw_arc_dsc_t ad;
    lv_draw_arc_dsc_init(&ad);
    muse_lvgl_in_lv_draw_arc_dsc_t(&ad, s_mem + ARC);
    ad.center.x = 20;
    ad.center.y = 15;
    ad.radius = 10;
    ad.width = 3;
    ad.start_angle = 0;
    ad.end_angle = 360;
    ad.color = lv_color_hex(0x0000FF);
    muse_lvgl_out_lv_draw_arc_dsc_t(&ad, s_mem + ARC);
    call("lv_draw_arc", 2, LAYER, ARC);
    expect_ok();
    at = lv_canvas_get_px(cv, 29, 15);
    assert(at.blue > 200);

    call("lv_draw_triangle_dsc_init", 1, TRI);
    lv_draw_triangle_dsc_t td;
    lv_draw_triangle_dsc_init(&td);
    muse_lvgl_in_lv_draw_triangle_dsc_t(&td, s_mem + TRI);
    td.p[0] = (lv_point_precise_t){0, 0};
    td.p[1] = (lv_point_precise_t){39, 0};
    td.p[2] = (lv_point_precise_t){0, 29};
    td.color = lv_color_hex(0x00FF00);
    muse_lvgl_out_lv_draw_triangle_dsc_t(&td, s_mem + TRI);
    call("lv_draw_triangle", 2, LAYER, TRI);
    expect_ok();
    at = lv_canvas_get_px(cv, 3, 3);
    assert(at.green > 200 && at.red < 50);

    /* A layer ends with lv_canvas_finish_layer, or when its canvas's buffer changes; four at once. */
    call("lv_canvas_finish_layer", 2, canvas, LAYER);
    expect_ok();
    call("lv_draw_rect", 3, LAYER, RECT, AREA);
    expect_trap("not a layer");
    call("lv_canvas_init_layer", 2, canvas, LAYER);
    call("lv_canvas_set_buffer", 5, canvas, 0, 20, 20, LV_COLOR_FORMAT_RGB565);
    expect_ok();
    call("lv_draw_rect", 3, LAYER, RECT, AREA);
    expect_trap("not a layer");
    for (uint32_t i = 0; i < 4; i++) {
        call("lv_canvas_init_layer", 2, canvas, 27000 + 100 * i);
        expect_ok();
    }
    call("lv_canvas_init_layer", 2, canvas, 27400);
    expect_trap("more than 4 layers");
    call("lv_canvas_finish_layer", 2, canvas, 27000);
    expect_ok();

    /* ---- Values LVGL would divide by, index with or overrun: refused or bounded ---- */
    {
        int32_t arc = (int32_t)call("lv_arc_create", 1, ROOT);
        call("lv_arc_set_range", 3, arc, 5, 5);   /* a flat range is one unit wide */
        expect_ok();
        assert(lv_arc_get_min_value(muse_apps_ui_obj(arc)) == 5 && lv_arc_get_max_value(muse_apps_ui_obj(arc)) == 6);
        int32_t scale = (int32_t)call("lv_scale_create", 1, ROOT);
        call("lv_scale_set_range", 3, scale, 7, 7);
        expect_ok();
        assert(lv_scale_get_range_max_value(muse_apps_ui_obj(scale)) == 8);
        call("lv_obj_set_style_bg_grad_dir", 3, arc, 6, 0);   /* not a gradient the gadget's LVGL draws */
        expect_trap("not 0 to 2");
        call("lv_style_init", 1, 5600);
        call("lv_style_set_size", 3, 5600, 100000, 100000);   /* sizes within 4096 px, as lv_obj_set_size */
        call("lv_obj_add_style", 3, scale, 5600, 0);
        expect_ok();
        assert(lv_obj_get_style_width(muse_apps_ui_obj(scale), 0) == 4096);
        call("lv_obj_set_style_size", 4, ROOT, 10, 10, 0);
        expect_trap("stays where the gadget put it");
        call("lv_anim_init", 1, 9100);
        call("lv_anim_set_duration", 2, 9100, (int)0x80000000u);   /* lv_anim_speed of 0 */
        expect_trap("a speed of 0");
        call("lv_obj_fade_in", 3, arc, (int)0x80000000u, 0);
        expect_trap("a speed of 0");
        call("lv_anim_set_repeat_delay", 2, 9100, (int)0x80000000u);
        expect_trap("a speed of 0");
        int32_t spin = (int32_t)call("lv_spinner_create", 1, ROOT);
        call("lv_spinner_set_anim_params", 3, spin, (int)0x80000000u, 60);
        expect_trap("a speed of 0");
        call("lv_obj_delete", 1, spin);
        int32_t shown = (int32_t)call("lv_textarea_create", 1, ROOT);   /* a password character's time shown */
        call("lv_textarea_set_password_show_time", 2, shown, (int)0x80000000u);
        expect_trap("a speed of 0");
        call("lv_obj_delete", 1, shown);
        /* LVGL's math helpers at their edges: atan2 of (0, 0) and the whole 32-bit range. */
        assert(call("lv_atan2", 2, 0, 0) == 0);
        call("lv_rand", 2, 0, (int)0xFFFFFFFFu);
        expect_ok();
        /* An import name holding a NUL isn't LVGL's (nor read past the name it matches). */
        assert(fn_index((const uint8_t *)"lv_obj_create\0zzzz", 18) == -1);
        assert(fn_index((const uint8_t *)"lv_obj_create", 13) >= 0);
        call("lv_scale_set_total_tick_count", 2, scale, 100000);   /* each tick drawn on every refresh */
        expect_trap("not 0 to 1000");
        call("lv_obj_remove_style_all", 1, ROOT);
        expect_trap("stays where the gadget put it");
        /* Text is whole UTF-8 characters: LVGL steps a cut-off one past the end. */
        call("lv_label_set_text", 2, label, put_str(5700, "ab\xf0"));
        expect_trap("UTF-8");
        call("lv_label_set_text", 2, label, put_str(5700, "ab\xe2\x82\xac"));
        expect_ok();
        call("lv_label_ins_text", 3, label, LV_LABEL_POS_LAST, put_str(5720, "c\xc3"));
        expect_trap("UTF-8");
        lv_label_set_text(muse_apps_ui_obj(label), "ab\xf0");   /* as LVGL's own setter would leave it */
        call("lv_label_ins_text", 3, label, LV_LABEL_POS_LAST, put_str(5720, "c"));
        expect_trap("isn't whole UTF-8");
        lv_label_set_text(muse_apps_ui_obj(label), "ab");
        int32_t tx = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_add_char", 2, tx, 0xF0);   /* a lone lead byte */
        expect_trap("whole UTF-8 one");
        call("lv_textarea_add_char", 2, tx, 0xA9C3);   /* U+00E9, as LVGL packs it */
        expect_ok();
        assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(tx)), "\xc3\xa9"));
        call("lv_obj_delete", 1, tx);
        /* An RGB565A8 image's stride is even: its alpha plane is read at stride / 2. */
        int32_t img = (int32_t)call("lv_image_create", 1, ROOT);
        lv_image_dsc_t odd = {.header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565A8, .w = 1, .h = 4,
                                         .stride = 3}, .data_size = 3 * 4 + 1 * 4};
        uint8_t app_dsc[MUSE_LVGL_APP_SIZE_lv_image_dsc_t];
        muse_lvgl_out_lv_image_dsc_t(&odd, app_dsc);
        put(5800, app_dsc, sizeof(app_dsc));
        muse_lvgl_put(s_mem + 5800 + MUSE_LVGL_APP_PTR_lv_image_dsc_t_data, 4, 5900);
        call("lv_image_set_src", 2, img, 5800);
        expect_trap("its pixels");
        /* The gadget's copy of an app's RGB565A8 image declares both planes, so LVGL, which refuses
         * one whose data_size leaves out its alpha plane (cmake/lvgl_draw_buf_fix.cmake), decodes it. */
        lv_image_dsc_t even = {.header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565A8, .w = 1, .h = 4,
                                          .stride = 2}, .data_size = 2 * 4 + 1 * 4};
        muse_lvgl_out_lv_image_dsc_t(&even, app_dsc);
        put(5800, app_dsc, sizeof(app_dsc));
        muse_lvgl_put(s_mem + 5800 + MUSE_LVGL_APP_PTR_lv_image_dsc_t_data, 4, 5900);
        call("lv_image_set_src", 2, img, 5800);
        expect_ok();
        lv_image_decoder_dsc_t decoded;
        assert(lv_image_decoder_open(&decoded, lv_image_get_src(muse_apps_ui_obj(img)), NULL) == LV_RESULT_OK);
        assert(decoded.decoded && decoded.decoded->header.cf == LV_COLOR_FORMAT_RGB565A8);
        lv_image_decoder_close(&decoded);
        /* A canvas rectangle with a gradient LVGL can't draw gets none; a polyline's points are bounded. */
        int32_t cv2 = (int32_t)call("lv_canvas_create", 1, ROOT);
        call("lv_canvas_set_buffer", 5, cv2, 0, 32, 16, LV_COLOR_FORMAT_RGB565);
        call("lv_canvas_init_layer", 2, cv2, 27500);
        call("lv_draw_rect_dsc_init", 1, 27700);
        lv_draw_rect_dsc_t g;
        lv_draw_rect_dsc_init(&g);
        g.bg_grad.dir = (lv_grad_dir_t)6;
        g.bg_grad.stops_count = 0;
        muse_lvgl_out_lv_draw_rect_dsc_t(&g, s_mem + 27700);
        lv_area_t gbox = {0, 0, 31, 15};
        call("lv_draw_rect", 3, 27500, 27700, put(27900, &gbox, sizeof(gbox)));
        expect_ok();
        call("lv_draw_line_dsc_init", 1, 28000);
        lv_draw_line_dsc_t pl;
        lv_draw_line_dsc_init(&pl);
        pl.point_cnt = 2;
        pl.width = 2;
        pl.color = lv_color_hex(0xFF0000);
        muse_lvgl_out_lv_draw_line_dsc_t(&pl, s_mem + 28000);
        const lv_point_precise_t huge[] = {{0, 0}, {0x04000000, 0x04000000}};
        muse_lvgl_put(s_mem + 28000 + MUSE_LVGL_APP_PTR_lv_draw_line_dsc_t_points, 4, put(28200, huge, sizeof(huge)));
        call("lv_draw_line", 2, 27500, 28000);
        expect_ok();
        lv_color32_t diag = lv_canvas_get_px(muse_apps_ui_obj(cv2), 8, 8);
        assert(diag.red > 200 && diag.green < 50);   /* drawn as the diagonal it is */
        call("lv_canvas_finish_layer", 2, cv2, 27500);
        call("lv_obj_delete", 1, cv2);
        call("lv_obj_delete", 1, img);
        call("lv_obj_delete", 1, arc);
        call("lv_obj_delete", 1, scale);
        expect_ok();
    }

    /* ---- The text LVGL keeps for the app's objects, charged to its budget ---- */
    {
        const size_t base = s_charged;
        memset(s_mem + 46000, 'p', 1000);   /* 1000 bytes of text */
        s_mem[47000] = '\0';
        memset(s_mem + 52300, 'q', 4096);   /* 4096 */
        s_mem[56396] = '\0';
        /* Every call that gives a widget text, but those that look text up or select by it: past the
         * budget, trapped before LVGL keeps any of it. */
        int refused = 0;
        for (int i = 0; i < MUSE_LVGL_COUNT; i++) {
            const muse_lvgl_fn_t *f = &s_lvgl_fns[i];
            const muse_lvgl_shape_t *sh = &s_lvgl_shapes[f->shape];
            bool gives = false;
            for (unsigned k = 1; !f->special && f->cls && k < sh->n; k++) {
                gives |= sh->kind[k] == LK_STR;
            }
            if (!gives || strstr(f->name, "_get_") || strstr(f->name, "_set_selected")) {
                continue;
            }
            char make[48];
            snprintf(make, sizeof(make), "lv_%s_create", s_lvgl_class_names[f->cls]);
            int32_t w = (int32_t)call(make, 1, ROOT);
            expect_ok();
            uint64_t raw[8] = {(uint32_t)w};
            for (unsigned k = 1; k < sh->n; k++) {
                /* More text than a widget starts with (a bullet is one character); row, column,
                 * position, mode: 0. */
                raw[k] = sh->kind[k] != LK_STR ? 0 : strstr(f->name, "bullet") ? put_str(40000, "x") : 46000;
            }
            size_t before = s_charged;
            s_budget = s_charged;
            s_fn = f;
            s_trap[0] = '\0';
            lvgl_native((wasm_exec_env_t)1, raw);
            expect_trap("past the app's memory budget");
            assert(s_charged == before);
            s_budget = SIZE_MAX;
            call("lv_obj_delete", 1, w);
            assert(s_charged == base);
            refused++;
        }
        assert(refused == 11);

        /* A table of 4 KB cells, which 256 rows of 16 would make 16 MB: refused at the budget (256 KB
         * here, so 128 cells are past it), the refused cell never made, and everything given back with
         * the table. */
        int32_t big = (int32_t)call("lv_table_create", 1, ROOT);
        for (int i = 0; i < 4096; i += 2) {   /* short lines: LVGL measures each cell's height */
            memcpy(s_mem + 40000 + i, "q\n", 2);
        }
        s_mem[44096] = '\0';
        s_budget = s_charged + 256 * 1024;
        int cells = 0;
        for (; cells < 128 && !s_trap[0]; cells++) {
            call("lv_table_set_cell_value", 4, big, cells / 16, cells % 16, 40000);
        }
        expect_trap("past the app's memory budget");
        cells--;   /* the refused one */
        assert(cells > 56 && cells < 64 && s_charged <= s_budget);
        assert(lv_table_get_row_count(muse_apps_ui_obj(big)) == (uint32_t)(cells - 1) / 16 + 1);
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, big);
        assert(s_charged == base);

        /* What each widget keeps follows its text, given back as it shrinks and when it goes. */
        int32_t lb = (int32_t)call("lv_label_create", 1, ROOT);
        call("lv_label_set_text", 2, lb, 52300);
        assert(s_charged - base == 4097);
        s_budget = s_charged;   /* less text needs no room */
        call("lv_label_set_text", 2, lb, put_str(45000, "short"));
        expect_ok();
        assert(s_charged - base == 6);
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, lb);
        assert(s_charged == base);

        /* Editing a label LVGL has cut short with dots edits its whole text: LVGL put the characters
         * under the dots back at their old place, past the end of text a cut and an insert had moved. */
        int32_t dl = (int32_t)call("lv_label_create", 1, ROOT);
        lv_obj_t *dlo = muse_apps_ui_obj(dl);
        call("lv_obj_set_size", 3, dl, 100, 16);
        call("lv_label_set_long_mode", 2, dl, LV_LABEL_LONG_MODE_DOTS);
        call("lv_label_set_text", 2, dl, 46000);
        call("lv_obj_update_layout", 1, dl);
        assert(strstr(lv_label_get_text(dlo), "...") && strlen(lv_label_get_text(dlo)) < 1000);
        call("lv_label_cut_text", 3, dl, 0, 2);
        call("lv_label_ins_text", 3, dl, 0, put_str(47500, "X"));
        expect_ok();
        const char *edited = lv_label_get_text(dlo);
        assert(edited[0] == 'X' && strlen(edited) == 999 && strspn(edited + 1, "p") == 998);
        call("lv_obj_delete", 1, dl);
        assert(s_charged == base);

        /* Such a label is charged its whole text, as LVGL holds it. */
        int32_t dl2 = (int32_t)call("lv_label_create", 1, ROOT);
        lv_obj_t *dl2o = muse_apps_ui_obj(dl2);
        call("lv_obj_set_size", 3, dl2, 100, 16);
        call("lv_label_set_long_mode", 2, dl2, LV_LABEL_LONG_MODE_DOTS);
        call("lv_label_set_text", 2, dl2, 46000);
        call("lv_obj_update_layout", 1, dl2);
        assert(strstr(lv_label_get_text(dl2o), "..."));
        call("lv_label_set_long_mode", 2, dl2, LV_LABEL_LONG_MODE_DOTS);
        assert(s_charged - base == 1001);
        call("lv_label_cut_text", 3, dl2, 0, 1000);
        assert(s_charged - base == 1);
        call("lv_obj_delete", 1, dl2);
        assert(s_charged == base);

        /* A password keeps the text beside a bullet for each character. */
        int32_t pw = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_text", 2, pw, 46000);
        size_t plain = s_charged - base;
        assert(plain >= 1001);
        call("lv_textarea_set_password_mode", 2, pw, 1);
        assert(s_charged - base >= 2 * 1001);
        call("lv_textarea_set_password_bullet", 2, pw, put_str(47100, "\xE2\x97\x8F"));
        expect_ok();
        assert(s_charged - base >= 1001 + 3 * 1000 + 1);
        s_budget = s_charged;   /* turning it off needs no room */
        call("lv_textarea_set_password_mode", 2, pw, 0);
        expect_ok();
        s_budget = SIZE_MAX;
        assert(s_charged - base == plain + 4);   /* the bullet LVGL keeps */
        call("lv_obj_delete", 1, pw);
        assert(s_charged == base);

        /* A call that brings no text needs no room, and a character the room for its own bytes. */
        int32_t ta3 = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_text", 2, ta3, 46000);
        s_budget = s_charged;
        call("lv_textarea_set_cursor_pos", 2, ta3, 0);
        expect_ok();
        call("lv_textarea_add_char", 2, ta3, 'x');
        expect_trap("past the app's memory budget");
        s_budget = s_charged + 1;
        call("lv_textarea_add_char", 2, ta3, 'y');
        expect_ok();
        s_budget = s_charged + 1;
        call("lv_textarea_add_text", 2, ta3, put_str(47200, "z"));
        expect_ok();
        call("lv_textarea_set_max_length", 2, ta3, 1);   /* full: text LVGL won't take needs nothing */
        s_budget = s_charged;
        call("lv_textarea_add_char", 2, ta3, 'w');
        call("lv_textarea_add_text", 2, ta3, put_str(47200, "xyz"));
        expect_ok();
        s_budget = SIZE_MAX;
        call("lv_textarea_set_text", 2, ta3, put_str(47200, "A"));
        call("lv_textarea_set_max_length", 2, ta3, 2);   /* room for one more: only what fits needs room */
        s_budget = s_charged + 1;
        call("lv_textarea_add_text", 2, ta3, put_str(47200, "BC"));
        expect_ok();
        assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(ta3)), "AB"));
        s_budget = SIZE_MAX;
        call("lv_textarea_set_max_length", 2, ta3, 1);
        call("lv_textarea_set_text", 2, ta3, put_str(47200, "A"));
        s_budget = s_charged;
        call("lv_textarea_set_text", 2, ta3, put_str(47200, "BC"));   /* LVGL keeps the B, in the A's room */
        expect_ok();
        assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(ta3)), "B"));
        call("lv_textarea_set_max_length", 2, ta3, 0);
        s_budget = SIZE_MAX;
        /* The text LVGL's widgets start with is static: dropping it needs nothing, replacing it only the new
         * text's room, and LVGL's copy to add an option is charged. */
        int32_t dd5 = (int32_t)call("lv_dropdown_create", 1, ROOT), cb5 = (int32_t)call("lv_checkbox_create", 1, ROOT);
        s_budget = s_charged;
        call("lv_dropdown_clear_options", 1, dd5);
        expect_ok();
        s_budget = s_charged + 2;
        call("lv_checkbox_set_text", 2, cb5, put_str(47200, "x"));
        expect_ok();
        s_budget = SIZE_MAX;
        int32_t dd6 = (int32_t)call("lv_dropdown_create", 1, ROOT);
        size_t before6 = s_charged;
        call("lv_dropdown_add_option", 3, dd6, put_str(47200, "X"), LV_DROPDOWN_POS_LAST);
        expect_ok();
        assert(s_charged - before6 == strlen(lv_dropdown_get_options(muse_apps_ui_obj(dd6))) + 1);
        call("lv_obj_delete", 1, dd5);
        call("lv_obj_delete", 1, cb5);
        call("lv_obj_delete", 1, dd6);
        int32_t la3 = (int32_t)call("lv_label_create", 1, ROOT);
        call("lv_label_set_text", 2, la3, put_str(47200, "a"));
        s_budget = s_charged + 1;
        call("lv_label_ins_text", 3, la3, LV_LABEL_POS_LAST, put_str(47200, "b"));
        expect_ok();
        assert(!strcmp(lv_label_get_text(muse_apps_ui_obj(la3)), "ab"));
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, la3);
        call("lv_obj_delete", 1, ta3);
        assert(s_charged == base);

        /* The bullet is one character: a longer one would be kept for each character of the text. A
         * shorter one needs no room. */
        int32_t pw2 = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_password_mode", 2, pw2, 1);
        call("lv_textarea_set_text", 2, pw2, 46000);
        call("lv_textarea_set_password_bullet", 2, pw2, put_str(47200, "ab"));
        expect_trap("the bullet is one character");
        s_budget = s_charged;
        call("lv_textarea_set_password_bullet", 2, pw2, put_str(47200, "*"));
        expect_ok();
        call("lv_textarea_set_password_mode", 2, pw2, 0);
        call("lv_textarea_set_password_bullet", 2, pw2, put_str(47200, "#"));   /* off: one for another */
        expect_ok();
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, pw2);
        assert(s_charged == base);

        /* A one-line text area skips line breaks in what it's sent: the character after one takes the room. */
        int32_t ol = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_one_line", 2, ol, 1);
        call("lv_textarea_set_max_length", 2, ol, 1);
        call("lv_textarea_set_text", 2, ol, put_str(47200, "A"));
        s_budget = s_charged;
        call("lv_textarea_set_text", 2, ol, put_str(47200, "\n\xC3\xA9"));
        expect_trap("past the app's memory budget");
        assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(ol)), "A"));
        s_budget = SIZE_MAX;
        call("lv_textarea_set_text", 2, ol, put_str(47200, "\n\xC3\xA9"));
        expect_ok();
        assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(ol)), "\xC3\xA9"));
        call("lv_obj_delete", 1, ol);
        assert(s_charged == base);

        /* A password LVGL adds to a character at a time (its max length) masks those before each one: the
         * last shows as itself, beside a bullet for each before it. */
        int32_t pa = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_password_mode", 2, pa, 1);
        call("lv_textarea_set_password_bullet", 2, pa, put_str(47200, "\xE2\x80\xA2"));
        call("lv_textarea_set_password_show_time", 2, pa, 1000);
        call("lv_textarea_set_max_length", 2, pa, 2);
        call("lv_textarea_set_placeholder_text", 2, pa, put_str(47200, ""));   /* charged what it holds now */
        s_budget = s_charged + 11;   /* "a" and the emoji kept (5), shown as a bullet and the emoji (7) */
        call("lv_textarea_add_text", 2, pa, put_str(47200, "a\xF0\x9F\x98\x80"));
        expect_trap("past the app's memory budget");
        s_budget = s_charged + 12;
        call("lv_textarea_add_text", 2, pa, put_str(47200, "a\xF0\x9F\x98\x80"));
        expect_ok();
        assert(s_charged <= s_budget && !strcmp(lv_textarea_get_text(muse_apps_ui_obj(pa)), "a\xF0\x9F\x98\x80"));
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, pa);
        assert(s_charged == base);

        /* What LVGL frees when it masks a password's characters after their show time (its own animation,
         * no call or event) is room again for other text. */
        int32_t pm2 = (int32_t)call("lv_textarea_create", 1, ROOT), pl2 = (int32_t)call("lv_label_create", 1, ROOT);
        call("lv_textarea_set_password_mode", 2, pm2, 1);
        call("lv_textarea_set_password_bullet", 2, pm2, put_str(47200, "*"));
        call("lv_textarea_set_password_show_time", 2, pm2, 100);
        char accents[201];
        for (int i = 0; i < 100; i++) {
            memcpy(accents + 2 * i, "\xC3\xA9", 2);
        }
        accents[200] = '\0';
        call("lv_textarea_add_text", 2, pm2, put_str(47200, accents));
        expect_ok();
        run_lvgl(200);   /* masked: 100 bytes of bullets where 200 showed */
        assert(strspn(lv_label_get_text(lv_textarea_get_label(muse_apps_ui_obj(pm2))), "*") == 100);
        s_budget = s_charged;
        char fifty[51];
        memset(fifty, 'x', 50);
        fifty[50] = '\0';
        call("lv_label_set_text", 2, pl2, put_str(47200, fifty));
        expect_ok();
        assert(s_charged <= s_budget);
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, pm2);
        call("lv_obj_delete", 1, pl2);
        assert(s_charged == base);

        /* lv_textarea_add_char inserts all of its bytes when their first character is accepted: two
         * characters packed into one call need room for both, past a max length of 1 too, as LVGL keeps them. */
        int32_t pk = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_max_length", 2, pk, 1);
        call("lv_textarea_set_text", 2, pk, put_str(47200, ""));   /* charged what it holds now */
        s_budget = s_charged + 1;
        call("lv_textarea_add_char", 2, pk, 'a' | ('b' << 8));
        expect_trap("past the app's memory budget");
        s_budget = s_charged + 2;
        call("lv_textarea_add_char", 2, pk, 'a' | ('b' << 8));
        expect_ok();
        assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(pk)), "ab") && s_charged <= s_budget);
        call("lv_textarea_add_char", 2, pk, 'c');   /* full: nothing taken, nothing needed */
        expect_ok();
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, pk);
        assert(s_charged == base);

        /* A cleared dropdown's first option is set alone: it needs room for itself. */
        int32_t dc = (int32_t)call("lv_dropdown_create", 1, ROOT);
        call("lv_dropdown_clear_options", 1, dc);
        s_budget = s_charged + 2;   /* "x" and its end */
        call("lv_dropdown_add_option", 3, dc, put_str(47200, "x"), LV_DROPDOWN_POS_LAST);
        expect_ok();
        assert(!strcmp(lv_dropdown_get_options(muse_apps_ui_obj(dc)), "x") && s_charged <= s_budget);
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, dc);
        assert(s_charged == base);

        /* A password's new text needs room for all of it, however little shows: LVGL keeps a copy of all it's
         * given. */
        int32_t pw3 = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_password_mode", 2, pw3, 1);
        call("lv_textarea_set_max_length", 2, pw3, 1);
        call("lv_textarea_set_text", 2, pw3, put_str(47200, "A"));
        s_budget = s_charged;
        call("lv_textarea_set_text", 2, pw3, put_str(47200, "AB"));
        expect_trap("past the app's memory budget");
        assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(pw3)), "A"));
        call("lv_textarea_set_text", 2, pw3, put_str(47200, "B"));   /* as long: in the A's room */
        expect_ok();
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, pw3);
        assert(s_charged == base);

        /* A dropdown keeps its options once: the list it opens shows them as they are, never options
         * LVGL freed. */
        int32_t dd = (int32_t)call("lv_dropdown_create", 1, ROOT);
        call("lv_dropdown_set_options", 2, dd, 46000);
        call("lv_dropdown_open", 1, dd);
        call("lv_dropdown_set_options", 2, dd, put_str(47600, "c\nd"));
        lv_obj_t *list = lv_dropdown_get_list(muse_apps_ui_obj(dd));
        assert(!strcmp(lv_label_get_text(lv_obj_get_child(list, 0)), "c\nd"));
        lv_refr_now(NULL);
        assert(s_charged - base == 4);
        call("lv_dropdown_set_options", 2, dd, 46000);
        assert(s_charged - base == 1001);
        call("lv_dropdown_clear_options", 1, dd);   /* none left: the list closes */
        assert(!lv_dropdown_is_open(muse_apps_ui_obj(dd)));
        call("lv_obj_delete", 1, dd);
        assert(s_charged == base);

        /* Its options grow to 4096 bytes with the newline each new one brings. */
        int32_t dd2 = (int32_t)call("lv_dropdown_create", 1, ROOT);
        memset(s_mem + 57000, 'o', 4094);
        s_mem[61094] = '\0';
        call("lv_dropdown_set_options", 2, dd2, 57000);
        call("lv_dropdown_add_option", 3, dd2, put_str(47700, "z"), -1);
        expect_ok();
        assert(strlen(lv_dropdown_get_options(muse_apps_ui_obj(dd2))) == 4096);
        call("lv_dropdown_add_option", 3, dd2, 47700, -1);
        expect_trap("past 4096 bytes of text");
        call("lv_dropdown_clear_options", 1, dd2);   /* the first option comes without one */
        call("lv_dropdown_add_option", 3, dd2, 52300, -1);
        expect_ok();
        assert(strlen(lv_dropdown_get_options(muse_apps_ui_obj(dd2))) == 4096);
        call("lv_obj_delete", 1, dd2);
        assert(s_charged == base);

        /* An infinite roller keeps its options three times or more, as many as LVGL makes: the same
         * again needs no room. */
        int32_t ro = (int32_t)call("lv_roller_create", 1, ROOT);
        put_str(47300, "one\ntwo\nthree");
        call("lv_roller_set_options", 3, ro, 47300, LV_ROLLER_MODE_INFINITE);
        expect_ok();
        assert(s_charged - base >= 3 * 14);
        s_budget = s_charged;
        call("lv_roller_set_options", 3, ro, 47300, LV_ROLLER_MODE_INFINITE);
        expect_ok();
        s_budget = SIZE_MAX;
        call("lv_obj_delete", 1, ro);
        assert(s_charged == base);

        /* It lays them out by an option's height, which a letter space of minus the line makes 0. */
        int32_t ro2 = (int32_t)call("lv_roller_create", 1, ROOT);
        int32_t line = lv_font_get_line_height(lv_obj_get_style_text_font(muse_apps_ui_obj(ro2), LV_PART_MAIN));
        call("lv_obj_set_style_text_letter_space", 3, ro2, -line, 0);
        call("lv_roller_set_options", 3, ro2, put_str(47300, "one\ntwo\nthree"), LV_ROLLER_MODE_INFINITE);
        expect_trap("an infinite roller's options need a height");
        call("lv_roller_set_options", 3, ro2, 47300, 2);   /* LVGL takes any mode but NORMAL as INFINITE */
        expect_trap("argument 3 is 2, not 0 to 1");
        call("lv_obj_delete", 1, ro2);
        assert(s_charged == base);

        /* A table's cells, given back when its rows go. */
        int32_t tb = (int32_t)call("lv_table_create", 1, ROOT);
        for (int r = 0; r < 4; r++) {
            call("lv_table_set_cell_value", 4, tb, r, 0, 46000);
        }
        size_t four = s_charged - base;
        assert(four >= 4 * 1001);
        s_budget = s_charged;   /* no room left: fewer rows still go, more don't come */
        call("lv_table_set_row_count", 2, tb, 1);
        expect_ok();
        assert(s_charged - base <= four - 3 * 1001);
        s_budget = s_charged;
        call("lv_table_set_row_count", 2, tb, 2);
        expect_trap("past the app's memory budget");
        s_budget = SIZE_MAX;
        call("lv_table_set_cell_value", 4, tb, 0, 0, put_str(47400, "x"));
        assert(s_charged - base < 64);
        call("lv_obj_delete", 1, tb);
        assert(s_charged == base);

        /* Text grows to 4096 bytes, not past. */
        int32_t ta2 = (int32_t)call("lv_textarea_create", 1, ROOT);
        memset(s_mem + 48000, 'g', 3000);
        s_mem[51000] = '\0';
        memset(s_mem + 51100, 'h', 1095);
        s_mem[52195] = '\0';
        call("lv_textarea_add_text", 2, ta2, 48000);
        call("lv_textarea_add_text", 2, ta2, 51100);
        call("lv_textarea_add_char", 2, ta2, 'x');
        expect_ok();
        assert(strlen(lv_textarea_get_text(muse_apps_ui_obj(ta2))) == 4096);
        call("lv_textarea_add_char", 2, ta2, 'x');
        expect_trap("past 4096 bytes of text");
        call("lv_obj_delete", 1, ta2);
        assert(s_charged == base);

        /* Counted as LVGL takes it: a max length of 4096 lets in a "B" of "BC" at 4095, then nothing. */
        int32_t tmax = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_max_length", 2, tmax, 4096);
        memset(s_mem + 48000, 'g', 4095);
        s_mem[52095] = '\0';
        call("lv_textarea_set_text", 2, tmax, 48000);
        call("lv_textarea_add_text", 2, tmax, put_str(47700, "BC"));
        expect_ok();
        const char *tm = lv_textarea_get_text(muse_apps_ui_obj(tmax));
        assert(strlen(tm) == 4096 && tm[4095] == 'B');
        call("lv_textarea_add_text", 2, tmax, 47700);
        call("lv_textarea_add_char", 2, tmax, 'x');
        expect_ok();
        assert(strlen(lv_textarea_get_text(muse_apps_ui_obj(tmax))) == 4096);
        call("lv_obj_delete", 1, tmax);
        assert(s_charged == base);

        /* A line break with bytes after its NUL is still one: a one-line field at 4096 bytes, with room for
         * more characters, takes none. */
        int32_t tline = (int32_t)call("lv_textarea_create", 1, ROOT);
        call("lv_textarea_set_one_line", 2, tline, 1);
        call("lv_textarea_set_max_length", 2, tline, 4096);
        for (int i = 0; i < 2048; i++) {
            memcpy(s_mem + 48000 + 2 * i, "\xc3\xa9", 2);   /* é: 4096 bytes, 2048 characters */
        }
        s_mem[52096] = '\0';
        call("lv_textarea_set_text", 2, tline, 48000);
        expect_ok();
        call("lv_textarea_add_char", 2, tline, '\n' | (0x41u << 16));
        expect_ok();
        assert(strlen(lv_textarea_get_text(muse_apps_ui_obj(tline))) == 4096);
        call("lv_obj_delete", 1, tline);
        assert(s_charged == base);
    }

    /* ---- lvgl.capabilities.json, as app.api serves it ---- */
    const muse_apps_lvgl_file_t kit[] = {{"lv_conf.h", "#define \"X\"\n\t"}};
    size_t need = muse_apps_lvgl_doc(NULL, 0, kit, 1);
    char *doc = malloc(need + 1);
    assert(muse_apps_lvgl_doc(doc, need + 1, kit, 1) == need && strlen(doc) == need);
    static const char start[] = "{\"lvgl\":\"9.6.0\",\"module\":\"lvgl\",\"functions\":{";
    assert(!strncmp(doc, start, sizeof(start) - 1));
    assert(strstr(doc, "\"lv_obj_create\":\"(i)i\"") && strstr(doc, "\"gadget_lvgl_text\":\"(iiiiii)i\""));
    assert(strstr(doc, "},\"headers\":{\"include/lvgl/"));
    assert(strstr(doc, "\"files\":{\"lv_conf.h\":\"#define \\\"X\\\"\\n\\u0009\"}}"));
    char small[8];
    assert(muse_apps_lvgl_doc(small, sizeof(small), kit, 1) == need);   /* cut, its length still said */
    free(doc);

    /* ---- The app stops: timers, animations and the root's callbacks go ---- */
    call("lv_obj_add_event_cb", 4, ROOT, 10, LV_EVENT_CLICKED, 0);
    call("lv_timer_create", 3, 11, 10, 0);
    call("lv_anim_init", 1, A);
    call("lv_anim_set_var", 2, A, 0x78);
    call("lv_anim_set_exec_cb", 2, A, 21);
    call("lv_anim_set_duration", 2, A, 1000);
    call("lv_anim_start", 1, A);
    expect_ok();

    /* Styles go when the app stops. */
    muse_apps_lvgl_release(s_objs[0]);
    uint32_t calls = s_cb_calls;
    lv_obj_send_event(s_objs[0], LV_EVENT_CLICKED, NULL);
    run_lvgl(50);
    assert(muse_apps_lvgl_turn() && s_cb_calls == calls);
    call("lv_style_set_text_color", 2, 5000, 5100);
    expect_trap("isn't a style lv_style_init set up");

    /* The app's LVGL callbacks run without LVGL's lock: LVGL draws and takes input meanwhile. */
    assert(s_cb_calls > 0 && !s_cb_locked);
    printf("apps lvgl: %d functions, all checks passed\n", MUSE_LVGL_COUNT);
    return 0;
}
