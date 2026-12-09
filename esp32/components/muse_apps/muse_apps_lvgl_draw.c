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
 * The "lvgl" module's charts, grids, images, line points and canvas drawing:
 * the calls whose arguments LVGL would keep, index unchecked or read as
 * structures in app memory (muse_apps_lvgl.c makes the rest).
 *
 * - A chart's series and cursors are handles the app gets (a tag, a
 *   generation and a slot), checked against the chart's own lists on every
 *   use. Series are added and removed through the object table, which charges
 *   them and keeps ui_chart_*'s count.
 * - Grids, line points and images are copied and checked by the object
 *   table's rules (muse_apps_ui.c), as ui_grid, ui_line_points and
 *   ui_image_set's are.
 * - A canvas's buffer is the gadget's. A layer the app sets up is a shadow
 *   here (by the app's address), and each lv_draw_* call finishes its drawing
 *   before it returns, so nothing is left pending when the app stops or the
 *   canvas changes. Draw descriptors are read field by field
 *   (muse_lvgl_in_*, from wasm32's layout: muse_apps_lvgl_table.h); of their
 *   pointers only a label's text and font are followed, and their sizes are
 *   bounded as cv_rect_style's are.
 */

#include <string.h>

#include "lvgl.h"
#include "src/widgets/chart/lv_chart_private.h"   /* the cursors' list, to check a handle */
#define MUSE_LVGL_TABLE_STRUCTS
#include "muse_apps_lvgl_priv.h"
#include "muse_apps_priv.h"
#include "muse_apps_ui_priv.h"
#include "wasm_export.h"

#define fail muse_apps_lvgl_fail
#define app_bytes muse_apps_lvgl_app_bytes

#define MAX_SERIES_HANDLES 32   /* across the app's charts (each takes 4) */
#define MAX_CURSORS 8
#define MAX_LAYERS 4
#define MAX_TRACKS 8            /* as ui_grid's */
#define MAX_POLYLINE 1024       /* an lv_draw_line_dsc_t's points */
#define PX 4096
#define SHADOW_MAX 64           /* as cv_rect_style's shadows, borders and spread */

typedef struct {
    void *p;          /* the series or cursor; NULL: free */
    int32_t chart;    /* its chart's handle */
    uint16_t gen;
} handle_t;

typedef struct {
    uint32_t app;     /* the app's lv_layer_t; 0: free */
    int32_t canvas;
    lv_layer_t *layer;
    const void *data; /* the canvas's buffer when the layer was set up */
    uint32_t w, h;
} layer_t;

typedef struct {
    handle_t series[MAX_SERIES_HANDLES];
    handle_t cursors[MAX_CURSORS];
    layer_t layers[MAX_LAYERS];
    uint16_t gen;
} draw_t;

static draw_t *s_draw;

static draw_t *state(void)
{
    if (!s_draw) {
        s_draw = muse_apps_calloc(1, sizeof(draw_t));
    }
    return s_draw;
}

void muse_apps_lvgl_draw_release(void)
{
    for (int i = 0; s_draw && i < MAX_LAYERS; i++) {
        muse_apps_free(s_draw->layers[i].layer);   /* nothing pending: every draw finished */
    }
    muse_apps_free(s_draw);
    s_draw = NULL;
}

static int32_t clamp(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* ---- Series and cursors ---- */

static bool series_alive(lv_obj_t *chart, const void *ser)
{
    for (lv_chart_series_t *s = lv_chart_get_series_next(chart, NULL); s; s = lv_chart_get_series_next(chart, s)) {
        if (s == ser) {
            return true;
        }
    }
    return false;
}

static bool cursor_alive(lv_obj_t *chart, const void *cursor)
{
    lv_chart_cursor_t *c;
    LV_LL_READ(&((lv_chart_t *)chart)->cursor_ll, c) {
        if (c == cursor) {
            return true;
        }
    }
    return false;
}

static bool alive(const handle_t *h, bool series)
{
    lv_obj_t *chart = muse_apps_ui_obj(h->chart);
    return chart && lv_obj_has_class(chart, &lv_chart_class) &&
           (series ? series_alive(chart, h->p) : cursor_alive(chart, h->p));
}

/* The entry a handle names (by tag, generation and slot), or NULL. */
static handle_t *entry(uint32_t v, bool series)
{
    handle_t *tab = s_draw ? (series ? s_draw->series : s_draw->cursors) : NULL;
    int n = series ? MAX_SERIES_HANDLES : MAX_CURSORS;
    uint32_t i = v & 0xFF;
    if (!tab || (v & MUSE_LVGL_TAG_MASK) != (series ? MUSE_LVGL_TAG_SERIES : MUSE_LVGL_TAG_CURSOR) || i >= (uint32_t)n ||
        !tab[i].p || tab[i].gen != ((v >> 8) & 0xFFFF)) {
        return NULL;
    }
    return &tab[i];
}

/* A handle for p on chart: its own if it has one; 0 when the table is full
 * even of what's gone (a deleted chart's). */
static uint32_t handle_for(lv_obj_t *chart, void *p, bool series)
{
    if (!p || !state()) {
        return 0;
    }
    handle_t *tab = series ? s_draw->series : s_draw->cursors;
    int n = series ? MAX_SERIES_HANDLES : MAX_CURSORS;
    int32_t ch = muse_apps_ui_handle(chart);
    uint32_t tag = series ? MUSE_LVGL_TAG_SERIES : MUSE_LVGL_TAG_CURSOR;
    int free_at = -1;
    for (int pass = 0; pass < 2 && free_at < 0; pass++) {
        for (int i = 0; i < n; i++) {
            if (tab[i].p == p && tab[i].chart == ch) {
                return tag | (uint32_t)tab[i].gen << 8 | (uint32_t)i;
            }
            if (pass && tab[i].p && !alive(&tab[i], series)) {
                tab[i].p = NULL;   /* its chart, series or cursor went */
            }
            if (!tab[i].p && free_at < 0) {
                free_at = i;
            }
        }
    }
    if (free_at < 0) {
        return 0;
    }
    s_draw->gen = s_draw->gen == 0xFFFF ? 1 : s_draw->gen + 1;
    tab[free_at] = (handle_t){.p = p, .chart = ch, .gen = s_draw->gen};
    return tag | (uint32_t)s_draw->gen << 8 | (uint32_t)free_at;
}

lv_chart_series_t *muse_apps_lvgl_series(lv_obj_t *chart, uint32_t v)
{
    handle_t *h = entry(v, true);
    return h && chart && muse_apps_ui_obj(h->chart) == chart && alive(h, true) ? h->p : NULL;
}

uint32_t muse_apps_lvgl_series_handle(lv_obj_t *chart, lv_chart_series_t *ser)
{
    return chart ? handle_for(chart, ser, true) : 0;
}

lv_chart_cursor_t *muse_apps_lvgl_cursor(lv_obj_t *chart, uint32_t v)
{
    handle_t *h = entry(v, false);
    return h && chart && muse_apps_ui_obj(h->chart) == chart && alive(h, false) ? h->p : NULL;
}

/* LVGL keeps a cursor's series, unchecked: cursors on one about to be freed let go of it. */
static void cursors_forget(lv_obj_t *chart, const lv_chart_series_t *ser)
{
    lv_chart_cursor_t *c;
    LV_LL_READ(&((lv_chart_t *)chart)->cursor_ll, c) {
        if (c->ser == ser) {
            c->ser = NULL;
            c->point_id = LV_CHART_POINT_NONE;
        }
    }
}

/* An axis range LVGL can divide by: max - min not 0 and within int32. */
static void axis_fix(int32_t *min, int32_t *max)
{
    int64_t d = (int64_t)*max - *min;
    if (d == 0) {
        *max = *min == INT32_MAX ? INT32_MAX : *min + 1;
        *min = *max - 1;
    } else if (d > INT32_MAX || d < -INT32_MAX) {
        *max = (int32_t)(d > 0 ? (int64_t)*min + INT32_MAX : (int64_t)*min - INT32_MAX);
    }
}

void muse_apps_lvgl_ranges(lv_obj_t *o)
{
    if (lv_obj_has_class(o, &lv_chart_class)) {
        lv_chart_t *c = (lv_chart_t *)o;
        for (int i = 0; i < 2; i++) {
            axis_fix(&c->ymin[i], &c->ymax[i]);
            axis_fix(&c->xmin[i], &c->xmax[i]);
        }
    } else if (lv_obj_has_class(o, &lv_arc_class) || lv_obj_has_class(o, &lv_scale_class)) {
        bool arc = lv_obj_has_class(o, &lv_arc_class);
        int32_t lo = arc ? lv_arc_get_min_value(o) : lv_scale_get_range_min_value(o);
        int32_t hi = arc ? lv_arc_get_max_value(o) : lv_scale_get_range_max_value(o);
        int32_t lo2 = lo, hi2 = hi;
        axis_fix(&lo2, &hi2);
        if (lo2 != lo || hi2 != hi) {
            if (arc) {
                lv_arc_set_range(o, lo2, hi2);
            } else {
                lv_scale_set_range(o, lo2, hi2);
            }
        }
    }
}

/* ---- Layers ---- */

static layer_t *layer_at(uint32_t app)
{
    for (int i = 0; app && s_draw && i < MAX_LAYERS; i++) {
        if (s_draw->layers[i].app == app) {
            return &s_draw->layers[i];
        }
    }
    return NULL;
}

/* The canvas a layer draws on, if it's still the one lv_canvas_init_layer saw
 * (live, with the same buffer); NULL if not. */
static lv_obj_t *layer_canvas(const layer_t *l)
{
    lv_obj_t *o = muse_apps_ui_obj(l->canvas);
    const lv_draw_buf_t *buf = o && lv_obj_has_class(o, &lv_canvas_class) ? lv_canvas_get_draw_buf(o) : NULL;
    return buf && buf->data == l->data && buf->header.w == l->w && buf->header.h == l->h ? o : NULL;
}

static void layer_free(layer_t *l)
{
    muse_apps_free(l->layer);
    memset(l, 0, sizeof(*l));
}

/* ---- Drawing ---- */

static void clamp_base(lv_draw_dsc_base_t *b)
{
    b->drop_shadow_opa = 0;   /* not served: LVGL draws one through a layer the size of the whole shape */
    b->drop_shadow_blur_radius = clamp(b->drop_shadow_blur_radius, 0, SHADOW_MAX);
    b->drop_shadow_ofs_x = (int16_t)clamp(b->drop_shadow_ofs_x, -SHADOW_MAX, SHADOW_MAX);
    b->drop_shadow_ofs_y = (int16_t)clamp(b->drop_shadow_ofs_y, -SHADOW_MAX, SHADOW_MAX);
}

static void clamp_grad(lv_grad_dsc_t *g)
{
    if (g->stops_count > LV_GRADIENT_MAX_STOPS) {   /* LVGL indexes its stops with this */
        g->stops_count = LV_GRADIENT_MAX_STOPS;
    }
    /* What the gadget's LVGL draws (no complex gradients), from two stops: LVGL sizes its
     * gradient cache by the direction and reads stops[count - 1]. */
    if (g->dir > LV_GRAD_DIR_HOR || g->stops_count < 2) {
        g->dir = LV_GRAD_DIR_NONE;
    }
}

static int32_t clamp_px(int32_t v)
{
    return clamp(v, -PX, 2 * PX);
}

static void clamp_point(lv_point_precise_t *p)
{
    p->x = clamp_px((int32_t)p->x);
    p->y = clamp_px((int32_t)p->y);
}

static uint32_t ptr_at(const uint8_t *app, int off)
{
    return muse_lvgl_get(app + off, 4);
}

static void draw_init(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint32_t dsc)
{
    uint8_t *p = NULL;
    if (f->fn == (void *)lv_draw_rect_dsc_init && (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_rect_dsc_t))) {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        muse_lvgl_out_lv_draw_rect_dsc_t(&d, p);
    } else if (f->fn == (void *)lv_draw_label_dsc_init &&
               (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_label_dsc_t))) {
        lv_draw_label_dsc_t d;
        lv_draw_label_dsc_init(&d);
        muse_lvgl_out_lv_draw_label_dsc_t(&d, p);
        muse_lvgl_put(p + MUSE_LVGL_APP_PTR_lv_draw_label_dsc_t_font, 4, muse_apps_lvgl_font_app(d.font));
    } else if (f->fn == (void *)lv_draw_line_dsc_init &&
               (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_line_dsc_t))) {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);
        muse_lvgl_out_lv_draw_line_dsc_t(&d, p);
    } else if (f->fn == (void *)lv_draw_arc_dsc_init && (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_arc_dsc_t))) {
        lv_draw_arc_dsc_t d;
        lv_draw_arc_dsc_init(&d);
        muse_lvgl_out_lv_draw_arc_dsc_t(&d, p);
    } else if (f->fn == (void *)lv_draw_triangle_dsc_init &&
               (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_triangle_dsc_t))) {
        lv_draw_triangle_dsc_t d;
        lv_draw_triangle_dsc_init(&d);
        muse_lvgl_out_lv_draw_triangle_dsc_t(&d, p);
    }
    if (!p) {
        fail(inst, f, "0x%x isn't a descriptor in the app's memory", (unsigned)dsc);
    }
}

/* lv_draw_rect/label(layer, dsc, coords), lv_draw_line/arc/triangle(layer, dsc). */
static void draw(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, const uint64_t *raw)
{
    layer_t *l = layer_at((uint32_t)raw[0]);
    lv_obj_t *canvas = l ? layer_canvas(l) : NULL;
    if (!canvas) {
        fail(inst, f, "0x%x: %s", (unsigned)raw[0],
             l ? "its canvas was deleted or its buffer changed since lv_canvas_init_layer"
               : "not a layer lv_canvas_init_layer set up");
        return;
    }
    uint32_t dsc = (uint32_t)raw[1];
    lv_area_t coords = {0};
    bool area = f->fn == (void *)lv_draw_rect || f->fn == (void *)lv_draw_label;
    if (area) {
        const void *a = app_bytes(inst, (uint32_t)raw[2], sizeof(lv_area_t));
        if (!a) {
            fail(inst, f, "its area, at 0x%x, is outside the app's memory", (unsigned)raw[2]);
            return;
        }
        memcpy(&coords, a, sizeof(coords));
        coords.x1 = clamp_px(coords.x1);
        coords.y1 = clamp_px(coords.y1);
        coords.x2 = clamp_px(coords.x2);
        coords.y2 = clamp_px(coords.y2);
        if (coords.x2 < coords.x1 || coords.y2 < coords.y1) {
            return;   /* an empty area draws nothing (LVGL's shadow maths would go negative) */
        }
    }
    const uint8_t *p = NULL;
    lv_point_precise_t *points = NULL;   /* a polyline's, until its drawing has finished */
    if (f->fn == (void *)lv_draw_rect && (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_rect_dsc_t))) {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        muse_lvgl_in_lv_draw_rect_dsc_t(&d, p);
        clamp_base(&d.base);
        clamp_grad(&d.bg_grad);
        d.radius = d.radius == LV_RADIUS_CIRCLE ? d.radius : clamp(d.radius, 0, SHADOW_MAX);
        d.border_width = clamp(d.border_width, 0, SHADOW_MAX);
        d.outline_width = clamp(d.outline_width, 0, SHADOW_MAX);
        d.outline_pad = clamp(d.outline_pad, -SHADOW_MAX, SHADOW_MAX);
        d.shadow_width = clamp(d.shadow_width, 0, SHADOW_MAX);
        d.shadow_spread = clamp(d.shadow_spread, 0, SHADOW_MAX);   /* as cv_rect_style: LVGL's core would invert */
        d.shadow_offset_x = clamp(d.shadow_offset_x, -SHADOW_MAX, SHADOW_MAX);
        d.shadow_offset_y = clamp(d.shadow_offset_y, -SHADOW_MAX, SHADOW_MAX);
        lv_draw_rect(l->layer, &d, &coords);
    } else if (f->fn == (void *)lv_draw_label && (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_label_dsc_t))) {
        lv_draw_label_dsc_t d;
        lv_draw_label_dsc_init(&d);
        muse_lvgl_in_lv_draw_label_dsc_t(&d, p);
        clamp_base(&d.base);
        uint32_t text_at = ptr_at(p, MUSE_LVGL_APP_PTR_lv_draw_label_dsc_t_text);
        uint32_t font_at = ptr_at(p, MUSE_LVGL_APP_PTR_lv_draw_label_dsc_t_font);
        const char *text = muse_apps_lvgl_app_string(inst, text_at);
        if (!text) {
            fail(inst, f, "its text, at 0x%x, isn't ended within 4096 bytes", (unsigned)text_at);
            return;
        }
        if (font_at) {
            d.font = muse_apps_lvgl_font_of(inst, font_at);
            if (!d.font) {
                fail(inst, f, "its font, 0x%x, isn't one of the gadget's", (unsigned)font_at);
                return;
            }
        }
        size_t n = strlen(text);
        d.text = text;   /* read before this returns: the drawing finishes here */
        d.text_length = d.text_length < n ? d.text_length : (uint32_t)n;
        d.text_local = 0;
        lv_draw_label(l->layer, &d, &coords);
    } else if (f->fn == (void *)lv_draw_line && (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_line_dsc_t))) {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);
        muse_lvgl_in_lv_draw_line_dsc_t(&d, p);
        clamp_base(&d.base);
        clamp_point(&d.p1);
        clamp_point(&d.p2);
        d.width = clamp(d.width, 0, SHADOW_MAX);
        d.dash_width = clamp(d.dash_width, 0, SHADOW_MAX);
        d.dash_gap = clamp(d.dash_gap, 0, SHADOW_MAX);
        uint32_t pts = ptr_at(p, MUSE_LVGL_APP_PTR_lv_draw_line_dsc_t_points);
        d.points = NULL;
        if (pts) {   /* a polyline: its points copied and kept within PX, as p1 and p2 */
            uint32_t n = (uint32_t)d.point_cnt;
            const void *src = n <= MAX_POLYLINE && !(pts & 3) ? app_bytes(inst, pts, n * sizeof(lv_point_precise_t)) : NULL;
            if (!src) {
                fail(inst, f, "%ld points at 0x%x: up to %d, aligned, in the app's memory", (long)d.point_cnt,
                     (unsigned)pts, MAX_POLYLINE);
                return;
            }
            if (n && !(points = muse_apps_alloc(n * sizeof(lv_point_precise_t)))) {
                fail(inst, f, "out of memory");
                return;
            }
            for (uint32_t i = 0; i < n; i++) {
                memcpy(&points[i], (const uint8_t *)src + i * sizeof(lv_point_precise_t), sizeof(lv_point_precise_t));
                clamp_point(&points[i]);
            }
            d.points = points;
        }
        d.point_cnt = d.points ? d.point_cnt : 0;
        lv_draw_line(l->layer, &d);
    } else if (f->fn == (void *)lv_draw_arc && (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_arc_dsc_t))) {
        lv_draw_arc_dsc_t d;
        lv_draw_arc_dsc_init(&d);
        muse_lvgl_in_lv_draw_arc_dsc_t(&d, p);
        clamp_base(&d.base);
        d.center.x = clamp_px(d.center.x);
        d.center.y = clamp_px(d.center.y);
        d.radius = (uint16_t)clamp(d.radius, 0, PX);
        d.width = clamp(d.width, 0, PX);
        lv_draw_arc(l->layer, &d);
    } else if (f->fn == (void *)lv_draw_triangle &&
               (p = app_bytes(inst, dsc, MUSE_LVGL_APP_SIZE_lv_draw_triangle_dsc_t))) {
        lv_draw_triangle_dsc_t d;
        lv_draw_triangle_dsc_init(&d);
        muse_lvgl_in_lv_draw_triangle_dsc_t(&d, p);
        clamp_base(&d.base);
        clamp_grad(&d.grad);
        for (int i = 0; i < 3; i++) {
            clamp_point(&d.p[i]);
        }
        lv_draw_triangle(l->layer, &d);
    }
    if (!p) {
        fail(inst, f, "its descriptor, at 0x%x, is outside the app's memory", (unsigned)dsc);
        return;
    }
    lv_canvas_finish_layer(canvas, l->layer);   /* drawn now; the layer can take more */
    muse_apps_free(points);
}

static void layer_init(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint32_t canvas_h, uint32_t app)
{
    lv_obj_t *o = muse_apps_ui_obj((int32_t)canvas_h);
    const lv_draw_buf_t *buf = o && lv_obj_has_class(o, &lv_canvas_class) ? lv_canvas_get_draw_buf(o) : NULL;
    if (!buf) {
        fail(inst, f, "0x%x: %s", (unsigned)canvas_h,
             o ? "the canvas has no buffer yet (lv_canvas_set_buffer)" : "not a live lv_canvas");
        return;
    }
    if (!app_bytes(inst, app, MUSE_LVGL_APP_SIZE_lv_layer_t)) {
        fail(inst, f, "0x%x isn't a layer in the app's memory", (unsigned)app);
        return;
    }
    layer_t *l = layer_at(app);
    for (int i = 0; !l && state() && i < MAX_LAYERS; i++) {
        l = s_draw->layers[i].app ? NULL : &s_draw->layers[i];
    }
    if (!l) {
        if (s_draw) {
            fail(inst, f, "more than %d layers at once (lv_canvas_finish_layer ends one)", MAX_LAYERS);
        } else {
            fail(inst, f, "out of memory");
        }
        return;
    }
    if (!l->layer && !(l->layer = muse_apps_calloc(1, sizeof(lv_layer_t)))) {
        fail(inst, f, "out of memory");
        return;
    }
    lv_canvas_init_layer(o, l->layer);
    l->app = app;
    l->canvas = (int32_t)canvas_h;
    l->data = buf->data;
    l->w = buf->header.w;
    l->h = buf->header.h;
}

/* ---- Images ---- */

/* The formats the gadget's LVGL draws (its LV_DRAW_SW_SUPPORT_*). */
static bool image_format_ok(uint32_t cf)
{
    switch (cf) {
#if LV_DRAW_SW_SUPPORT_RGB565
    case LV_COLOR_FORMAT_RGB565:
#endif
#if LV_DRAW_SW_SUPPORT_RGB565A8
    case LV_COLOR_FORMAT_RGB565A8:
#endif
#if LV_DRAW_SW_SUPPORT_ARGB8888
    case LV_COLOR_FORMAT_ARGB8888:
#endif
#if LV_DRAW_SW_SUPPORT_XRGB8888
    case LV_COLOR_FORMAT_XRGB8888:
#endif
#if LV_DRAW_SW_SUPPORT_RGB888
    case LV_COLOR_FORMAT_RGB888:
#endif
#if LV_DRAW_SW_SUPPORT_A8
    case LV_COLOR_FORMAT_A8:
#endif
#if LV_DRAW_SW_SUPPORT_L8
    case LV_COLOR_FORMAT_L8:
#endif
        return true;
    default: return false;   /* indexed (a palette), compressed, YUV... */
    }
}

static void image_src(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, int32_t obj, uint32_t src)
{
    lv_obj_t *o = muse_apps_ui_obj(obj);
    if (!o || !lv_obj_has_class(o, &lv_image_class)) {
        fail(inst, f, "0x%x isn't a live lv_image", (unsigned)obj);
        return;
    }
    int32_t err = 0;
    const uint8_t *first = src ? app_bytes(inst, src, 1) : NULL;
    if (!src) {
        err = muse_apps_ui_image_symbol(obj, NULL);
    } else if (!first) {
        fail(inst, f, "its source, 0x%x, is outside the app's memory", (unsigned)src);
        return;
    } else if (*first >= 0x20) {   /* text, as lv_image_src_get_type tells: a file, or a symbol (0x80 and up) */
        const char *text = muse_apps_lvgl_app_string(inst, src);
        if (!text) {
            fail(inst, f, "its source's text isn't ended within 4096 bytes");
            return;
        }
        if (*first >= 0x80) {
            err = muse_apps_ui_image_symbol(obj, text);
        } else {
            /* LVGL's drive letter ("S:/name") names the gadget's files. */
            const char *path = text[0] && text[1] == ':' ? text + 2 : text;
            err = gadget_ui_image_load(NULL, obj, path);
            err = err == GADGET_ERR_HANDLE || err == GADGET_ERR_ARG ? err : 0;   /* it arrives later, or not */
        }
    } else {   /* an lv_image_dsc_t */
        const uint8_t *p = app_bytes(inst, src, MUSE_LVGL_APP_SIZE_lv_image_dsc_t);
        if (!p) {
            fail(inst, f, "its lv_image_dsc_t, at 0x%x, is outside the app's memory", (unsigned)src);
            return;
        }
        lv_image_dsc_t d = {0};
        muse_lvgl_in_lv_image_dsc_t(&d, p);
        lv_image_header_t *h = &d.header;
        if (h->magic != LV_IMAGE_HEADER_MAGIC || !image_format_ok(h->cf) || (h->flags & LV_IMAGE_FLAGS_COMPRESSED) ||
            !h->w || !h->h || h->w > PX || h->h > PX) {
            fail(inst, f, "an image the gadget can't draw (format %u, flags 0x%x, %ux%u)", (unsigned)h->cf,
                 (unsigned)h->flags, (unsigned)h->w, (unsigned)h->h);
            return;
        }
        uint32_t min = lv_draw_buf_width_to_stride(h->w, (lv_color_format_t)h->cf);
        uint32_t stride = h->stride ? h->stride : min;
        uint32_t need = stride * h->h + (h->cf == LV_COLOR_FORMAT_RGB565A8 ? stride / 2 * h->h : 0);
        uint32_t data_at = ptr_at(p, MUSE_LVGL_APP_PTR_lv_image_dsc_t_data);
        const void *data = app_bytes(inst, data_at, need);
        if (stride < min || d.data_size < need || !data || (h->cf == LV_COLOR_FORMAT_RGB565A8 && (stride & 1))) {
            fail(inst, f, "its pixels: %u bytes of %u at 0x%x, stride %u", (unsigned)d.data_size, (unsigned)need,
                 (unsigned)data_at, (unsigned)stride);
            return;
        }
        h->stride = stride;
        h->flags &= LV_IMAGE_FLAGS_PREMULTIPLIED;   /* not the app's allocation flags */
        err = muse_apps_ui_image_copy(obj, h, data, need);
    }
    if (err == GADGET_ERR_NO_MEMORY) {
        fail(inst, f, "past the app's memory or image pixels");
    } else if (err) {
        fail(inst, f, "not an image source the gadget can use (%ld)", (long)err);
    }
}

/* ---- The calls ---- */

/* An app's grid tracks, up to LV_GRID_TEMPLATE_LAST: their count, or -1. */
static int read_tracks(wasm_module_inst_t inst, uint32_t at, int32_t *out)
{
    const uint8_t *p = (at & 3) ? NULL : app_bytes(inst, at, 4);
    for (int n = 0; p && n <= MAX_TRACKS; n++) {
        const uint8_t *q = app_bytes(inst, at + 4 * (uint32_t)n, 4);
        if (!q) {
            return -1;
        }
        int32_t v = (int32_t)muse_lvgl_get(q, 4);
        if (v == LV_GRID_TEMPLATE_LAST) {
            return n;
        }
        if (n < MAX_TRACKS) {
            out[n] = v;
        }
    }
    return -1;
}

static lv_color_t color_arg(wasm_module_inst_t inst, uint32_t at, bool *ok)
{
    lv_color_t c = {0};
    const void *p = app_bytes(inst, at, sizeof(lv_color_t));
    *ok = p != NULL;
    if (p) {
        memcpy(&c, p, sizeof(c));
    }
    return c;
}

static lv_obj_t *chart_arg(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint32_t h)
{
    lv_obj_t *o = muse_apps_ui_obj((int32_t)h);
    if (!o || !lv_obj_has_class(o, &lv_chart_class)) {
        fail(inst, f, "0x%x isn't a live lv_chart", (unsigned)h);
        return NULL;
    }
    return o;
}

static void ret_u32(uint64_t *raw, uint32_t v)
{
    *(uint32_t *)raw = v;
}

bool muse_apps_lvgl_draw_special(wasm_module_inst_t inst, const muse_lvgl_fn_t *f, uint64_t *raw)
{
    uint32_t a0 = (uint32_t)raw[0], a1 = (uint32_t)raw[1], a2 = (uint32_t)raw[2];
    int32_t err = 0;
    switch (f->special) {
    case LS_GRID_DSC: {   /* (obj, col_dsc, row_dsc) */
        int32_t cols[MAX_TRACKS], rows[MAX_TRACKS];
        int nc = read_tracks(inst, a1, cols), nr = read_tracks(inst, a2, rows);
        if (nc < 1 || nr < 1) {
            fail(inst, f, "tracks: 1 to %d a side in the app's memory, each list ending in LV_GRID_TEMPLATE_LAST",
                 MAX_TRACKS);
            return true;
        }
        err = muse_apps_ui_grid_tracks((int32_t)a0, cols, nc, rows, nr);
        if (err) {
            fail(inst, f, "0x%x: %s", (unsigned)a0,
                 err == GADGET_ERR_HANDLE      ? "not a live object"
                 : err == GADGET_ERR_NO_MEMORY ? "out of memory"
                                               : "a track that isn't pixels, LV_GRID_FR(1..99) or LV_GRID_CONTENT");
        }
        return true;
    }
    case LS_GRID_CELL:   /* (obj, col_align, col, col_span, row_align, row, row_span) */
        err = muse_apps_ui_grid_cell((int32_t)a0, (int32_t)a1, (int32_t)a2, (int32_t)raw[3], (int32_t)raw[4],
                                     (int32_t)raw[5], (int32_t)raw[6]);
        if (err) {
            fail(inst, f, "0x%x: %s", (unsigned)a0,
                 err == GADGET_ERR_HANDLE ? "not a live object (or the app's screen)"
                                          : "a cell outside its parent's grid tracks");
        }
        return true;
    case LS_SET_LAYOUT: {
        lv_obj_t *o = muse_apps_ui_obj((int32_t)a0);
        if (!o) {
            fail(inst, f, "0x%x isn't a live object", (unsigned)a0);
        } else if (a1 != LV_LAYOUT_NONE && a1 != LV_LAYOUT_FLEX && a1 != LV_LAYOUT_GRID) {
            fail(inst, f, "layout %u isn't one of LVGL's", (unsigned)a1);
        } else if (a1 == LV_LAYOUT_GRID && !muse_apps_ui_has_grid((int32_t)a0)) {
            fail(inst, f, "a grid needs its tracks first (lv_obj_set_grid_dsc_array)");
        } else {
            lv_obj_set_layout(o, a1);
        }
        return true;
    }
    case LS_CHART_ADD_SERIES: {   /* (obj, color, axis): the series' handle */
        bool ok;
        lv_color_t c = color_arg(inst, a1, &ok);
        lv_obj_t *o = chart_arg(inst, f, a0);
        if (!o || !ok) {
            if (o) {
                fail(inst, f, "its colour, at 0x%x, is outside the app's memory", (unsigned)a1);
            }
            return true;
        }
        lv_chart_series_t *ser = muse_apps_ui_chart_add((int32_t)a0, c, (lv_chart_axis_t)a2, &err);
        uint32_t h = ser ? handle_for(o, ser, true) : 0;
        if (ser && !h) {
            muse_apps_ui_chart_remove((int32_t)a0, ser);
            err = GADGET_ERR_LIMIT;
        }
        if (err) {
            fail(inst, f, "%s", err == GADGET_ERR_LIMIT ? "a chart takes 4 series, and the app 32" : "out of memory");
        }
        ret_u32(raw, h);
        return true;
    }
    case LS_CHART_REMOVE_SERIES: {
        lv_obj_t *o = chart_arg(inst, f, a0);
        lv_chart_series_t *ser = o ? muse_apps_lvgl_series(o, a1) : NULL;
        if (o && !ser) {
            fail(inst, f, "0x%x isn't one of this chart's series", (unsigned)a1);
        } else if (ser) {
            cursors_forget(o, ser);
            muse_apps_ui_chart_remove((int32_t)a0, ser);
            entry(a1, true)->p = NULL;
        }
        return true;
    }
    case LS_CHART_ADD_CURSOR: {   /* (obj, color, dir): the cursor's handle */
        bool ok;
        lv_color_t c = color_arg(inst, a1, &ok);
        lv_obj_t *o = chart_arg(inst, f, a0);
        if (!o || !ok) {
            if (o) {
                fail(inst, f, "its colour, at 0x%x, is outside the app's memory", (unsigned)a1);
            }
            return true;
        }
        lv_chart_cursor_t *cur = lv_chart_add_cursor(o, c, (lv_dir_t)a2);
        uint32_t h = handle_for(o, cur, false);
        if (!h) {
            if (cur) {
                lv_chart_remove_cursor(o, cur);
            }
            fail(inst, f, "%s", cur ? "more than 8 cursors" : "out of memory");
        }
        ret_u32(raw, h);
        return true;
    }
    case LS_CHART_REMOVE_CURSOR: {
        lv_obj_t *o = chart_arg(inst, f, a0);
        lv_chart_cursor_t *cur = o ? muse_apps_lvgl_cursor(o, a1) : NULL;
        if (o && !cur) {
            fail(inst, f, "0x%x isn't one of this chart's cursors", (unsigned)a1);
        } else if (cur) {
            lv_chart_remove_cursor(o, cur);
            entry(a1, false)->p = NULL;
        }
        return true;
    }
    case LS_CHART_POINT_COUNT:
        if (chart_arg(inst, f, a0)) {
            err = gadget_ui_set(NULL, (int32_t)a0, GADGET_P_POINT_COUNT, (int32_t)a1);
            if (err) {
                fail(inst, f, "%u points: %s", (unsigned)a1, err == GADGET_ERR_ARG ? "1 to 1024" : "out of memory");
            }
        }
        return true;
    case LS_CHART_TYPE: {
        lv_obj_t *o = chart_arg(inst, f, a0);
        if (o && a1 != LV_CHART_TYPE_NONE && a1 != LV_CHART_TYPE_LINE && a1 != LV_CHART_TYPE_BAR &&
            a1 != LV_CHART_TYPE_STACKED) {
            fail(inst, f, "type %u: lines, bars and stacked bars (scatter and curve charts aren't served)",
                 (unsigned)a1);
        } else if (o) {
            lv_chart_set_type(o, (lv_chart_type_t)a1);
        }
        return true;
    }
    case LS_LINE_POINTS: {   /* (obj, points, count): copied, as ui_line_points */
        const void *pts = a2 ? app_bytes(inst, a1, a2 * (uint32_t)sizeof(lv_point_precise_t)) : NULL;
        if (a2 && (!pts || a2 > 0xFFFFFF)) {
            fail(inst, f, "%u points at 0x%x, outside the app's memory", (unsigned)a2, (unsigned)a1);
            return true;
        }
        _Static_assert(sizeof(lv_point_precise_t) == 8, "ui_line_points takes x, y int32 pairs");
        err = gadget_ui_line_points(NULL, (int32_t)a0, pts, a2 * (uint32_t)sizeof(lv_point_precise_t));
        if (err) {
            fail(inst, f, "0x%x: %s", (unsigned)a0,
                 err == GADGET_ERR_HANDLE      ? "not a live lv_line"
                 : err == GADGET_ERR_TOO_LARGE ? "more points than a line takes"
                                               : "out of memory");
        }
        return true;
    }
    case LS_IMAGE_SRC: image_src(inst, f, (int32_t)a0, a1); return true;
    case LS_CANVAS_BUFFER: {   /* (obj, buf, w, h, cf): the gadget's buffer, not buf */
        uint32_t cf = (uint32_t)raw[4];
        if (cf != LV_COLOR_FORMAT_RGB565) {
            fail(inst, f, "canvases are LV_COLOR_FORMAT_RGB565 on the gadget, not %u", (unsigned)cf);
            return true;
        }
        err = muse_apps_ui_canvas_buffer((int32_t)a0, (int32_t)a2, (int32_t)raw[3]);
        if (err) {
            fail(inst, f, "0x%x: %s", (unsigned)a0,
                 err == GADGET_ERR_HANDLE ? "not a live lv_canvas"
                 : err == GADGET_ERR_ARG  ? "sides are 1 to 4096 px"
                                          : "past the app's memory or image pixels");
        }
        for (int i = 0; !err && s_draw && i < MAX_LAYERS; i++) {   /* their buffer went */
            if (s_draw->layers[i].app && s_draw->layers[i].canvas == (int32_t)a0 &&
                !layer_canvas(&s_draw->layers[i])) {
                layer_free(&s_draw->layers[i]);
            }
        }
        return true;
    }
    case LS_LAYER_INIT: layer_init(inst, f, a0, a1); return true;
    case LS_LAYER_FINISH: {   /* (canvas, layer) */
        layer_t *l = layer_at(a1);
        if (!l || l->canvas != (int32_t)a0) {
            fail(inst, f, "0x%x isn't a layer lv_canvas_init_layer set up on this canvas", (unsigned)a1);
            return true;
        }
        lv_obj_t *o = layer_canvas(l);
        if (o) {
            lv_canvas_finish_layer(o, l->layer);
        }
        layer_free(l);
        return true;
    }
    case LS_DRAW_INIT: draw_init(inst, f, a0); return true;
    case LS_DRAW: draw(inst, f, raw); return true;
    default: return false;
    }
}
