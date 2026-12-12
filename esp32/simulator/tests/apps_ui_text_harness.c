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
 * ui_* text (components/muse_apps/muse_apps_ui.c, with muse_apps_text.c)
 * against the simulator's real LVGL. Text reaches LVGL as whole UTF-8
 * characters, so typing into a text area set to text that ends in a cut-off
 * character stays inside it; and what LVGL keeps for an object's text (an
 * infinite roller's pages, a password's copy and bullets, a table's cells) is
 * charged to the app's budget, refused past it and given back as it goes.
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../components/muse_apps/muse_apps_ui.c"

/* ---- The runtime, the app view and ESP-IDF, as far as the object table needs them ---- */

static lv_obj_t *s_root;
void muse_app_view_lock(void) {}
void muse_app_view_unlock(void) {}
lv_obj_t *muse_app_view_root(void) { return s_root; }
void muse_app_view_size(int *w, int *h, bool *round)
{
    *w = 320;
    *h = 240;
    *round = false;
}
unsigned muse_app_view_buttons_present(void) { return 0; }
void muse_app_view_set_nav(muse_app_view_nav_fn fn) { (void)fn; }
muse_link_state_t muse_link_state(void) { return (muse_link_state_t)0; }

void muse_apps_ui_lock(void) {}
void muse_apps_log(const char *fmt, ...) { (void)fmt; }
static int s_api_minor = 4;   /* the API the app's manifest asks for */
int muse_apps_api_minor(void) { return s_api_minor; }
/* What the module posted to the app last, and how many times. */
static int s_post_type, s_post_a, s_post_b, s_posts;
bool muse_apps_post(int type, int a, int b)
{
    s_post_type = type;
    s_post_a = a;
    s_post_b = b;
    s_posts++;
    return true;
}
int32_t muse_apps_vm_path(const char *path, char *out, size_t cap)
{
    (void)path;
    (void)out;
    (void)cap;
    return GADGET_ERR_ARG;
}
bool muse_apps_vm_file_read(const char *path, size_t max_bytes, int timeout_ms, uint8_t **out, size_t *len,
                            char *err, size_t err_len)
{
    (void)path;
    (void)max_bytes;
    (void)timeout_ms;
    (void)out;
    (void)len;
    snprintf(err, err_len, "no VM here");
    return false;
}
int32_t muse_apps_store_file_load(const char *name, size_t max, uint8_t **out, size_t *len)
{
    (void)name;
    (void)max;
    (void)out;
    (void)len;
    return GADGET_ERR_ARG;
}
int32_t muse_apps_gadget_path(const char *path, char *name, size_t cap)
{
    (void)path;
    (void)name;
    (void)cap;
    return GADGET_ERR_ARG;
}
void muse_apps_lvgl_release(lv_obj_t *root) { (void)root; }
void muse_apps_lvgl_object_gone(int32_t handle) { (void)handle; }
int32_t muse_apps_canvas_size(lv_obj_t *obj, void **ext, bool width, int32_t px)
{
    (void)obj;
    (void)ext;
    (void)width;
    (void)px;
    return GADGET_ERR_ARG;
}
int32_t muse_apps_canvas_resize(lv_obj_t *obj, void **ext, int32_t w, int32_t h)
{
    (void)obj;
    (void)ext;
    (void)w;
    (void)h;
    return GADGET_ERR_ARG;
}
int32_t muse_apps_canvas_get_size(void *ext, bool width)
{
    (void)ext;
    (void)width;
    return 0;
}
void muse_apps_canvas_free(void *ext) { (void)ext; }

esp_pthread_cfg_t esp_pthread_get_default_config(void) { return (esp_pthread_cfg_t){0}; }
esp_err_t esp_pthread_get_cfg(esp_pthread_cfg_t *cfg)
{
    (void)cfg;
    return ESP_FAIL;
}
esp_err_t esp_pthread_set_cfg(const esp_pthread_cfg_t *cfg)
{
    (void)cfg;
    return ESP_OK;
}
void *heap_caps_malloc(size_t size, uint32_t caps) { (void)caps; return malloc(size); }
void *heap_caps_calloc(size_t n, size_t size, uint32_t caps) { (void)caps; return calloc(n, size); }
void *heap_caps_aligned_alloc(size_t alignment, size_t size, uint32_t caps)
{
    (void)caps;
    return aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
}
void heap_caps_free(void *p) { free(p); }
void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
{
    (void)level;
    (void)tag;
    (void)format;
}

/* The app's budget: what's charged to it, and the budget (a test lowers it). */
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
/* As the firmware's (muse_apps.c): what the module allocates comes from the same budget. */
#define HDR sizeof(max_align_t)
void *muse_apps_alloc(size_t bytes)
{
    if (bytes > s_budget - s_charged || bytes > SIZE_MAX - HDR) {
        return NULL;
    }
    size_t *h = malloc(HDR + bytes);
    if (!h) {
        return NULL;
    }
    *h = bytes;
    s_charged += bytes;
    return (char *)h + HDR;
}
void *muse_apps_calloc(size_t n, size_t size)
{
    void *p = size && n > SIZE_MAX / size ? NULL : muse_apps_alloc(n * size);
    return p ? memset(p, 0, n * size) : NULL;
}
void muse_apps_free(void *p)
{
    if (p) {
        size_t *h = (size_t *)((char *)p - HDR);
        muse_apps_uncharge(*h);
        free(h);
    }
}

static void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    (void)area;
    (void)px;
    lv_display_flush_ready(disp);
}

#define ROOT GADGET_UI_ROOT

static void run_lvgl(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 5) {
        lv_tick_inc(5);
        lv_timer_handler();
    }
}

static int32_t make(int32_t type)
{
    int32_t h = gadget_ui_create(NULL, type, ROOT);
    assert(h > 0);
    return h;
}

static int s_drawn;
static void count_draw(lv_event_t *e)
{
    (void)e;
    s_drawn++;
}

int main(void)
{
    static uint8_t buf[320 * 24 * 2];
    lv_init();
    lv_display_t *disp = lv_display_create(320, 240);
    lv_display_set_buffers(disp, buf, NULL, sizeof(buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush);
    s_root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_root);   /* as muse_app_view.c makes it */
    lv_obj_set_size(s_root, 320, 240);
    lv_obj_set_style_bg_color(s_root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    muse_apps_ui_start();
    const size_t base = s_charged;

    /* A text area set to text that ends in a cut-off character: the byte that isn't a whole character
     * shows as '?', and typing after it, as the keyboard does, stays inside the text. */
    int32_t ta = make(GADGET_W_TEXTAREA);
    lv_obj_t *tao = muse_apps_ui_obj(ta);
    assert(gadget_ui_set_text(NULL, ta, GADGET_P_TEXT, "abc\xF0") == 0);
    lv_textarea_add_char(tao, 'x');
    lv_textarea_add_text(tao, "\xC3\xA9");
    lv_textarea_delete_char(tao);
    assert(!strcmp(lv_textarea_get_text(tao), "abc?x"));
    assert(gadget_ui_set_text(NULL, ta, GADGET_P_TEXT, "\xE2\x97\x8F ok") == 0);   /* whole ones as they are */
    assert(!strcmp(lv_textarea_get_text(tao), "\xE2\x97\x8F ok"));
    assert(gadget_ui_delete(NULL, ta) == 0 && s_charged == base);

    /* UTF-8's own encodings only: an overlong form or a surrogate isn't a character either. */
    int32_t ol = make(GADGET_W_LABEL);
    assert(gadget_ui_set_text(NULL, ol, GADGET_P_TEXT, "A\xC1\x81" "B\xED\xA0\x80") == 0);
    assert(!strcmp(lv_label_get_text(muse_apps_ui_obj(ol)), "A??B???"));
    assert(gadget_ui_delete(NULL, ol) == 0 && s_charged == base);

    /* A password shows a character just typed as itself until LVGL hides it: typed into an empty
     * one, it needs room for that too. */
    int32_t sh = make(GADGET_W_TEXTAREA);
    lv_obj_t *sho = muse_apps_ui_obj(sh);
    assert(gadget_ui_set(NULL, sh, GADGET_P_PASSWORD, 1) == 0);
    lv_textarea_set_password_bullet(sho, "*");
    lv_textarea_set_password_show_time(sho, 1000);
    assert(gadget_ui_set_text(NULL, sh, GADGET_P_PLACEHOLDER, "") == 0);   /* charged what it holds now */
    s_budget = s_charged + 3;
    lv_textarea_add_text(sho, "\xC3\xA9");   /* as the keyboard types */
    assert(!strcmp(lv_textarea_get_text(sho), ""));
    s_budget = s_charged + 4;
    lv_textarea_add_text(sho, "\xC3\xA9");
    assert(!strcmp(lv_textarea_get_text(sho), "\xC3\xA9") && s_charged <= s_budget);
    s_budget = SIZE_MAX;
    assert(gadget_ui_delete(NULL, sh) == 0 && s_charged == base);

    /* A password replaced within its field's limit at no room left keeps the new one, shown. */
    int32_t pm = make(GADGET_W_TEXTAREA);
    lv_obj_t *pmo = muse_apps_ui_obj(pm);
    assert(gadget_ui_set(NULL, pm, GADGET_P_MAX_LENGTH, 8) == 0 && gadget_ui_set_text(NULL, pm, GADGET_P_TEXT, "\xC3\xA9") == 0);
    assert(gadget_ui_set(NULL, pm, GADGET_P_PASSWORD, 1) == 0);
    lv_textarea_set_password_bullet(pmo, "*");
    assert(gadget_ui_set_text(NULL, pm, GADGET_P_PLACEHOLDER, "") == 0);   /* charged what it holds now */
    s_budget = s_charged;
    assert(gadget_ui_set_text(NULL, pm, GADGET_P_TEXT, "\xC3\xA0") == 0);
    assert(!strcmp(lv_textarea_get_text(pmo), "\xC3\xA0") && !strcmp(lv_label_get_text(lv_textarea_get_label(pmo)), "*"));
    assert(gadget_ui_set_text(NULL, pm, GADGET_P_ACCEPTED_CHARS, "") == 0);   /* none for none: no room */
    s_budget = SIZE_MAX;
    assert(gadget_ui_delete(NULL, pm) == 0 && s_charged == base);

    /* A dropdown's own options (LVGL's, static) hold nothing: replacing them frees no room, and its text
     * keeps its own. */
    int32_t sd = make(GADGET_W_DROPDOWN);
    lv_obj_t *sdo = muse_apps_ui_obj(sd);
    char lvgl_options[64];
    snprintf(lvgl_options, sizeof(lvgl_options), "%s", lv_dropdown_get_options(sdo));
    assert(gadget_ui_set_text(NULL, sd, GADGET_P_TEXT, "a caption longer than LVGL's options") == 0);
    size_t with_sd = s_charged;
    s_budget = s_charged;
    assert(gadget_ui_set_text(NULL, sd, GADGET_P_OPTIONS, "A") == GADGET_ERR_NO_MEMORY);
    assert(s_charged == with_sd && !strcmp(lv_dropdown_get_options(sdo), lvgl_options));
    assert(!strcmp(lv_dropdown_get_text(sdo), "a caption longer than LVGL's options"));
    s_budget = SIZE_MAX;
    assert(gadget_ui_set_text(NULL, sd, GADGET_P_OPTIONS, "A") == 0 && s_charged == with_sd + 2);
    assert(gadget_ui_delete(NULL, sd) == 0 && s_charged == base);

    /* An open dropdown whose options change closes, to open again sized for the new ones; one set to
     * the same options stays open. */
    int32_t od = make(GADGET_W_DROPDOWN);
    lv_obj_t *odo = muse_apps_ui_obj(od);
    assert(gadget_ui_set_text(NULL, od, GADGET_P_OPTIONS, "a\nb") == 0);
    lv_dropdown_open(odo);
    assert(gadget_ui_set(NULL, od, GADGET_P_SELECTED, 1) == 0 && lv_dropdown_is_open(odo));
    assert(gadget_ui_set_text(NULL, od, GADGET_P_OPTIONS, "a\nb\nc\nd") == 0 && !lv_dropdown_is_open(odo));
    assert(gadget_ui_delete(NULL, od) == 0 && s_charged == base);

    /* Text a text area won't take (past its max length, or not among its accepted characters) takes no
     * room; an empty text a widget keeps is given back as it's replaced. */
    int32_t ft = make(GADGET_W_TEXTAREA);
    lv_obj_t *fto = muse_apps_ui_obj(ft);
    assert(gadget_ui_set_text(NULL, ft, GADGET_P_ACCEPTED_CHARS, "A") == 0);
    s_budget = s_charged + 1;
    size_t before = s_charged;
    lv_textarea_add_text(fto, "B");   /* as the keyboard types */
    assert(!strcmp(lv_textarea_get_text(fto), "") && s_charged == before);
    s_budget = SIZE_MAX;
    int32_t ec = make(GADGET_W_CHECKBOX), ep = make(GADGET_W_TEXTAREA);
    assert(gadget_ui_set_text(NULL, ec, GADGET_P_TEXT, "") == 0);
    assert(gadget_ui_set(NULL, ep, GADGET_P_PASSWORD, 1) == 0 && gadget_ui_set(NULL, ep, GADGET_P_MAX_LENGTH, 1) == 0);
    assert(gadget_ui_set_text(NULL, ep, GADGET_P_TEXT, "AB") == 0);
    s_budget = s_charged;
    assert(gadget_ui_set_text(NULL, ec, GADGET_P_TEXT, "") == 0);
    assert(gadget_ui_set_text(NULL, ep, GADGET_P_TEXT, "AB") == 0);   /* LVGL keeps both, shows one */
    assert(gadget_ui_set_text(NULL, ep, GADGET_P_TEXT, "ABC") == GADGET_ERR_NO_MEMORY);   /* it keeps all three */
    assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(ep)), "AB"));
    s_budget = SIZE_MAX;
    assert(gadget_ui_delete(NULL, ft) == 0 && gadget_ui_delete(NULL, ec) == 0);
    assert(gadget_ui_delete(NULL, ep) == 0 && s_charged == base);

    /* What a person deletes from one text area, another can take; and text sent to a text area near its
     * max length needs room only for what fits. */
    int32_t dka = make(GADGET_W_TEXTAREA), dkb = make(GADGET_W_TEXTAREA);
    lv_obj_t *dka_o = muse_apps_ui_obj(dka), *dkb_o = muse_apps_ui_obj(dkb);
    assert(gadget_ui_set_text(NULL, dka, GADGET_P_TEXT, "abcdefgh") == 0 && gadget_ui_set_text(NULL, dkb, GADGET_P_TEXT, "") == 0);
    s_budget = s_charged;
    for (int i = 0; i < 4; i++) {
        lv_textarea_delete_char(dka_o);   /* a keyboard's backspace */
    }
    lv_textarea_add_text(dkb_o, "wxyz");   /* a keyboard typing */
    assert(!strcmp(lv_textarea_get_text(dka_o), "abcd") && !strcmp(lv_textarea_get_text(dkb_o), "wxyz"));
    s_budget = SIZE_MAX;
    assert(gadget_ui_set_text(NULL, dkb, GADGET_P_TEXT, "A") == 0);
    lv_textarea_set_max_length(dkb_o, 2);
    s_budget = s_charged + 1;
    lv_textarea_add_text(dkb_o, "BC");   /* LVGL takes the B */
    assert(!strcmp(lv_textarea_get_text(dkb_o), "AB"));
    s_budget = SIZE_MAX;
    assert(gadget_ui_delete(NULL, dka) == 0 && gadget_ui_delete(NULL, dkb) == 0 && s_charged == base);

    /* Event callbacks past the budget: refused, and the earlier choice stays, installed and charged. */
    int32_t eo = make(GADGET_W_OBJ);
    assert(gadget_ui_on(NULL, eo, GADGET_UI_CLICKED) == 0);
    size_t with_eo = s_charged;
    uint32_t eo_cbs = lv_obj_get_event_count(muse_apps_ui_obj(eo));
    s_budget = s_charged;
    assert(gadget_ui_on(NULL, eo, GADGET_UI_CLICKED | GADGET_UI_PRESSED) == GADGET_ERR_NO_MEMORY);
    assert(lv_obj_get_event_count(muse_apps_ui_obj(eo)) == eo_cbs && s_charged == with_eo);
    lv_obj_send_event(muse_apps_ui_obj(eo), LV_EVENT_PRESSED, NULL);
    lv_obj_send_event(muse_apps_ui_obj(eo), LV_EVENT_CLICKED, NULL);
    assert(s_post_type == GADGET_EV_UI && s_post_a == eo && s_post_b == GADGET_UI_CLICKED);   /* still clicks */
    assert(gadget_ui_on(NULL, eo, 0) == 0 && s_charged < with_eo);   /* fewer: given back */
    s_budget = SIZE_MAX;
    assert(gadget_ui_delete(NULL, eo) == 0 && s_charged == base);

    /* A chart with no content width isn't pressed: LVGL would divide by it (a press an app sends, with no
     * pointer, is at the screen's x 0). */
    int32_t flat = make(GADGET_W_CHART);
    lv_obj_t *fo = muse_apps_ui_obj(flat);
    lv_obj_set_size(fo, 0, 40);
    lv_obj_set_style_pad_all(fo, 0, 0);
    lv_obj_set_style_border_width(fo, 0, 0);
    lv_obj_update_layout(fo);
    lv_obj_send_event(fo, LV_EVENT_PRESSED, NULL);
    assert(gadget_ui_delete(NULL, flat) == 0 && s_charged == base);
    /* Nor one that has none once pressed (its pressed style's pads), pressed at its content's left. */
    flat = make(GADGET_W_CHART);
    fo = muse_apps_ui_obj(flat);
    lv_obj_set_size(fo, 4, 40);
    lv_obj_set_pos(fo, -4, 0);
    lv_obj_set_style_pad_all(fo, 0, 0);
    lv_obj_set_style_border_width(fo, 0, 0);
    lv_obj_set_style_pad_left(fo, 4, LV_STATE_PRESSED);
    lv_obj_update_layout(fo);
    lv_obj_send_event(fo, LV_EVENT_PRESSED, NULL);
    assert(gadget_ui_delete(NULL, flat) == 0 && s_charged == base);

    /* A crowded chart whose indicator a shared style makes LV_PCT wide (2^28 px) isn't drawn: its points'
     * buffer would wrap in 32 bits. */
    {
        int32_t wide = make(GADGET_W_CHART);
        lv_obj_t *wo = muse_apps_ui_obj(wide);
        static lv_style_t pct;
        lv_style_init(&pct);
        lv_style_set_width(&pct, LV_PCT(0));
        lv_obj_set_size(wo, 2, 40);
        lv_obj_set_style_pad_all(wo, 0, 0);
        lv_obj_set_style_border_width(wo, 0, 0);
        lv_chart_set_point_count(wo, 3);
        lv_chart_add_series(wo, lv_color_hex(0xFF0000), LV_CHART_AXIS_PRIMARY_Y);
        lv_obj_add_style(wo, &pct, LV_PART_INDICATOR);
        lv_obj_add_event_cb(wo, count_draw, LV_EVENT_DRAW_MAIN, NULL);
        s_drawn = 0;
        lv_refr_now(NULL);
        assert(s_drawn == 0);
        lv_obj_remove_style(wo, &pct, LV_PART_INDICATOR);   /* in pixels it's drawn */
        lv_obj_invalidate(wo);
        lv_refr_now(NULL);
        assert(s_drawn > 0);
        assert(gadget_ui_delete(NULL, wide) == 0 && s_charged == base);
        lv_style_reset(&pct);
    }

    /* Widths and pads aren't negative: LVGL sizes things and allocates from them. */
    int32_t wd = make(GADGET_W_OBJ);
    assert(gadget_ui_set(NULL, wd, GADGET_P_BORDER_WIDTH, -5) == 0 && gadget_ui_get(NULL, wd, GADGET_P_BORDER_WIDTH) == 0);
    assert(gadget_ui_set(NULL, wd, GADGET_P_PAD_ALL, -3) == 0 && gadget_ui_get(NULL, wd, GADGET_P_PAD_LEFT) == 0);
    assert(gadget_ui_set(NULL, wd, GADGET_P_LINE_WIDTH, -2) == 0 && gadget_ui_get(NULL, wd, GADGET_P_LINE_WIDTH) == 0);
    assert(gadget_ui_delete(NULL, wd) == 0 && s_charged == base);

    /* A table's cells, the same. */
    int32_t tb = make(GADGET_W_TABLE);
    assert(gadget_ui_table_cell(NULL, tb, 0, 0, "ok\xC3") == 0);
    assert(!strcmp(lv_table_get_cell_value(muse_apps_ui_obj(tb), 0, 0), "ok?"));
    assert(gadget_ui_delete(NULL, tb) == 0 && s_charged == base);

    /* A password keeps the text beside a bullet for each character: charged when it's turned on. */
    char text[1001];
    memset(text, 'p', 1000);
    text[1000] = '\0';
    int32_t pw = make(GADGET_W_TEXTAREA);
    assert(gadget_ui_set_text(NULL, pw, GADGET_P_TEXT, text) == 0);
    size_t plain = s_charged;
    assert(gadget_ui_set(NULL, pw, GADGET_P_PASSWORD, 1) == 0);
    assert(s_charged >= plain + 2 * 1000);
    assert(gadget_ui_set(NULL, pw, GADGET_P_PASSWORD, 0) == 0);
    assert(s_charged == plain);
    assert(gadget_ui_delete(NULL, pw) == 0 && s_charged == base);

    /* An infinite roller keeps its options three times or more. */
    int32_t ro = make(GADGET_W_ROLLER);
    char opts[400];
    opts[0] = '\0';
    for (int i = 0; i < 40; i++) {
        strcat(opts, i ? "\noption" : "option");
    }
    assert(gadget_ui_set_text(NULL, ro, GADGET_P_OPTIONS, opts) == 0);
    size_t once = s_charged;
    assert(gadget_ui_set(NULL, ro, GADGET_P_INFINITE, 1) == 0);
    assert(s_charged >= once + 2 * (strlen(opts) + 1));
    assert(gadget_ui_set(NULL, ro, GADGET_P_INFINITE, 0) == 0);
    assert(s_charged == once);
    assert(gadget_ui_delete(NULL, ro) == 0 && s_charged == base);

    /* Table cells past the budget are refused before LVGL makes them; its rows going give theirs back. */
    char cell[4097];
    memset(cell, 'c', 4096);
    cell[4096] = '\0';
    int32_t big = make(GADGET_W_TABLE);
    lv_obj_t *bigo = muse_apps_ui_obj(big);
    s_budget = s_charged + 64 * 1024;
    int32_t err = 0;
    int cells = 0;
    for (; cells < 256 && !err; cells++) {
        err = gadget_ui_table_cell(NULL, big, cells, 0, cell);
    }
    assert(err == GADGET_ERR_NO_MEMORY && s_charged <= s_budget);
    cells--;   /* the refused one */
    assert(cells > 10 && cells < 16 && lv_table_get_row_count(bigo) == (uint32_t)cells);
    s_budget = SIZE_MAX;
    size_t full = s_charged;
    assert(gadget_ui_set(NULL, big, GADGET_P_ROW_COUNT, 1) == 0);
    assert(s_charged <= full - (size_t)(cells - 1) * 4097);
    assert(gadget_ui_delete(NULL, big) == 0 && s_charged == base);

    /* A keyboard types into a text area (a person's tap, or the app sending it the event again)
     * within 4096 bytes, and within the budget, charged first. */
    char long_text[4097];
    memset(long_text, 'k', 4096);
    long_text[4096] = '\0';
    int32_t kt = make(GADGET_W_TEXTAREA), kb = make(GADGET_W_KEYBOARD);
    lv_obj_t *kto = muse_apps_ui_obj(kt), *kbo = muse_apps_ui_obj(kb);
    lv_keyboard_set_textarea(kbo, kto);
    uint32_t key = 0;
    while (strlen(lv_buttonmatrix_get_button_text(kbo, key)) != 1) {   /* a letter's key */
        key++;
    }
    lv_buttonmatrix_set_selected_button(kbo, key);
    assert(gadget_ui_set_text(NULL, kt, GADGET_P_TEXT, long_text + 2) == 0);
    for (int i = 0; i < 8; i++) {
        lv_obj_send_event(kbo, LV_EVENT_VALUE_CHANGED, NULL);
    }
    assert(strlen(lv_textarea_get_text(kto)) == 4096);
    lv_textarea_delete_char(kto);   /* backspace, as the keyboard's key does: always */
    assert(strlen(lv_textarea_get_text(kto)) == 4095);
    lv_obj_send_event(kbo, LV_EVENT_VALUE_CHANGED, NULL);
    assert(strlen(lv_textarea_get_text(kto)) == 4096);
    assert(gadget_ui_set_text(NULL, kt, GADGET_P_TEXT, "ab") == 0);
    s_budget = s_charged;
    lv_obj_send_event(kbo, LV_EVENT_VALUE_CHANGED, NULL);
    assert(!strcmp(lv_textarea_get_text(kto), "ab") && s_charged == s_budget);
    lv_textarea_delete_char(kto);
    assert(!strcmp(lv_textarea_get_text(kto), "a"));
    s_budget = SIZE_MAX;
    lv_obj_send_event(kbo, LV_EVENT_VALUE_CHANGED, NULL);
    assert(strlen(lv_textarea_get_text(kto)) == 2);
    assert(gadget_ui_delete(NULL, kb) == 0 && gadget_ui_delete(NULL, kt) == 0 && s_charged == base);

    /* A text area inside a full one takes typing by its own limits. */
    char outer_text[4097];
    memset(outer_text, 'o', 4096);
    outer_text[4096] = '\0';
    int32_t outer = make(GADGET_W_TEXTAREA);
    int32_t inner = gadget_ui_create(NULL, GADGET_W_TEXTAREA, outer);
    assert(inner > 0 && gadget_ui_set_text(NULL, outer, GADGET_P_TEXT, outer_text) == 0);
    lv_obj_add_flag(muse_apps_ui_obj(inner), LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_textarea_add_text(muse_apps_ui_obj(inner), "x");
    assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(inner)), "x"));
    assert(gadget_ui_delete(NULL, outer) == 0 && s_charged == base);

    /* Replacing text with less, turning a password off and a roller that isn't infinite need no more
     * room than they keep. */
    char sixty[61];
    memset(sixty, 'r', 60);
    sixty[60] = '\0';
    int32_t lb = make(GADGET_W_LABEL), pt = make(GADGET_W_TEXTAREA), rn = make(GADGET_W_ROLLER);
    assert(gadget_ui_set_text(NULL, lb, GADGET_P_TEXT, "a longer text") == 0);
    assert(gadget_ui_set_text(NULL, pt, GADGET_P_TEXT, "secret") == 0);
    assert(gadget_ui_set(NULL, pt, GADGET_P_PASSWORD, 1) == 0);
    s_budget = s_charged;
    assert(gadget_ui_set_text(NULL, lb, GADGET_P_TEXT, "") == 0);
    assert(gadget_ui_set(NULL, pt, GADGET_P_PASSWORD, 0) == 0);
    assert(gadget_ui_set(NULL, pt, GADGET_P_PASSWORD, 0) == 0);
    s_budget = s_charged + 2 * 64;
    assert(gadget_ui_set_text(NULL, rn, GADGET_P_OPTIONS, sixty) == 0);
    s_budget = SIZE_MAX;
    assert(gadget_ui_delete(NULL, lb) == 0 && gadget_ui_delete(NULL, pt) == 0 && gadget_ui_delete(NULL, rn) == 0);
    assert(s_charged == base);

    /* A text area keeps exactly what it's set to within its room: the same length again at none left,
     * a shorter password (whatever its bullet or characters), its first placeholder only with room for
     * it, a password's placeholder and accepted characters as plain text, an image's symbol for one
     * as long. */
    char long_pw[1001], short_pw[501];
    memset(long_pw, 'w', 1000);
    long_pw[1000] = '\0';
    memset(short_pw, 's', 500);
    short_pw[500] = '\0';
    int32_t fa = make(GADGET_W_TEXTAREA), pa = make(GADGET_W_TEXTAREA), sa = make(GADGET_W_TEXTAREA);
    assert(gadget_ui_set(NULL, fa, GADGET_P_MAX_LENGTH, 8) == 0 && gadget_ui_set_text(NULL, fa, GADGET_P_TEXT, "AB") == 0);
    assert(gadget_ui_set_text(NULL, pa, GADGET_P_TEXT, long_pw) == 0 && gadget_ui_set(NULL, pa, GADGET_P_PASSWORD, 1) == 0);
    assert(gadget_ui_set_text(NULL, sa, GADGET_P_TEXT, long_pw) == 0 && gadget_ui_set(NULL, sa, GADGET_P_PASSWORD, 1) == 0);
    lv_textarea_set_password_bullet(muse_apps_ui_obj(sa), "*");
    int32_t im = make(GADGET_W_IMAGE);
    assert(muse_apps_ui_image_symbol(im, LV_SYMBOL_OK) == 0);
    char e100[201], e99[199];   /* "é" 100 and 99 times */
    for (int i = 0; i < 100; i++) {
        memcpy(e100 + 2 * i, "\xc3\xa9", 2);
    }
    e100[200] = '\0';
    memcpy(e99, e100, 198);
    e99[198] = '\0';
    int32_t ea = make(GADGET_W_TEXTAREA);
    assert(gadget_ui_set_text(NULL, ea, GADGET_P_TEXT, e100) == 0 && gadget_ui_set(NULL, ea, GADGET_P_PASSWORD, 1) == 0);
    s_budget = s_charged;
    assert(gadget_ui_set_text(NULL, ea, GADGET_P_TEXT, e99) == 0);
    s_budget = s_charged + 2;
    assert(gadget_ui_set_text(NULL, ea, GADGET_P_ACCEPTED_CHARS, "A") == 0);
    s_budget = SIZE_MAX;
    assert(gadget_ui_delete(NULL, ea) == 0);
    s_budget = s_charged;
    assert(gadget_ui_set_text(NULL, sa, GADGET_P_TEXT, short_pw) == 0);
    assert(gadget_ui_set_text(NULL, fa, GADGET_P_TEXT, "CD") == 0);
    assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(fa)), "CD"));
    assert(gadget_ui_set_text(NULL, pa, GADGET_P_TEXT, short_pw) == 0);
    assert(!strcmp(lv_textarea_get_text(muse_apps_ui_obj(pa)), short_pw));
    s_budget = s_charged + 1;
    assert(gadget_ui_set_text(NULL, fa, GADGET_P_PLACEHOLDER, "p") == GADGET_ERR_NO_MEMORY);
    s_budget = s_charged + 2;
    assert(gadget_ui_set_text(NULL, fa, GADGET_P_PLACEHOLDER, "p") == 0 && s_charged == s_budget);
    s_budget = s_charged + 2;
    assert(gadget_ui_set_text(NULL, pa, GADGET_P_PLACEHOLDER, "q") == 0 && s_charged == s_budget);
    s_budget = s_charged;
    assert(muse_apps_ui_image_symbol(im, LV_SYMBOL_CLOSE) == 0);
    assert(!strcmp(lv_image_get_src(muse_apps_ui_obj(im)), LV_SYMBOL_CLOSE));
    s_budget = SIZE_MAX;
    assert(gadget_ui_delete(NULL, im) == 0);
    assert(gadget_ui_delete(NULL, fa) == 0 && gadget_ui_delete(NULL, pa) == 0 && gadget_ui_delete(NULL, sa) == 0);
    assert(s_charged == base);

    /* A dropdown opened before it had options shows them once they come. */
    int32_t de = make(GADGET_W_DROPDOWN);
    lv_dropdown_clear_options(muse_apps_ui_obj(de));
    lv_dropdown_open(muse_apps_ui_obj(de));
    assert(gadget_ui_set_text(NULL, de, GADGET_P_OPTIONS, "e\nf") == 0);
    lv_obj_t *elist = lv_dropdown_get_list(muse_apps_ui_obj(de));
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(elist, 0)), "e\nf"));
    assert(gadget_ui_delete(NULL, de) == 0 && s_charged == base);

    /* An animation's time is never negative: LVGL reads one as a speed, and divides by it. */
    int32_t at = make(GADGET_W_TEXTAREA);
    assert(gadget_ui_set(NULL, at, GADGET_P_ANIM_DURATION, -1024) == 0);
    assert(gadget_ui_get(NULL, at, GADGET_P_ANIM_DURATION) == 0);
    assert(gadget_ui_set(NULL, at, GADGET_P_ANIM_DURATION, 100000) == 0);
    assert(gadget_ui_get(NULL, at, GADGET_P_ANIM_DURATION) == 32767);
    assert(gadget_ui_delete(NULL, at) == 0 && s_charged == base);

    /* A dropdown's open list shows the options it has now. */
    int32_t dd = make(GADGET_W_DROPDOWN);
    assert(gadget_ui_set_text(NULL, dd, GADGET_P_OPTIONS, "a\nb") == 0);
    lv_dropdown_open(muse_apps_ui_obj(dd));
    assert(gadget_ui_set_text(NULL, dd, GADGET_P_OPTIONS, "c\nd") == 0);
    lv_obj_t *list = lv_dropdown_get_list(muse_apps_ui_obj(dd));
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(list, 0)), "c\nd"));
    lv_refr_now(NULL);
    assert(gadget_ui_delete(NULL, dd) == 0 && s_charged == base);

    /* A roller's options made shorter at a full budget: what the old ones held pays for the new. */
    int32_t rs = make(GADGET_W_ROLLER);
    char hundred[101];
    memset(hundred, 'o', 100);
    hundred[100] = '\0';
    assert(gadget_ui_set_text(NULL, rs, GADGET_P_OPTIONS, hundred) == 0);
    s_budget = s_charged;
    assert(gadget_ui_set_text(NULL, rs, GADGET_P_OPTIONS, "x") == 0);
    assert(!strcmp(lv_roller_get_options(muse_apps_ui_obj(rs)), "x") && s_charged <= s_budget);
    s_budget = s_charged;
    assert(gadget_ui_set_text(NULL, rs, GADGET_P_OPTIONS, hundred) == GADGET_ERR_NO_MEMORY);   /* longer: no room */
    assert(!strcmp(lv_roller_get_options(muse_apps_ui_obj(rs)), "x") && s_charged <= s_budget);
    s_budget = SIZE_MAX;
    assert(gadget_ui_set_text(NULL, rs, GADGET_P_OPTIONS, hundred) == 0);
    s_budget = s_charged;
    hundred[99] = '\0';   /* one byte shorter: it fits with nothing to spare */
    assert(gadget_ui_set_text(NULL, rs, GADGET_P_OPTIONS, hundred) == 0 && s_charged <= s_budget);
    assert(strlen(lv_roller_get_options(muse_apps_ui_obj(rs))) == 99);
    s_budget = SIZE_MAX;
    /* Its options are LVGL's, whichever API set them: an infinite roller's are its first page, and
     * changing the mode keeps them. */
    char got[64];
    lv_roller_set_options(muse_apps_ui_obj(rs), "x\ny\nz", LV_ROLLER_MODE_NORMAL);   /* as lv_roller_set_options */
    assert(gadget_ui_get_text(NULL, rs, GADGET_P_OPTIONS, got, sizeof(got)) == 5 && !strcmp(got, "x\ny\nz"));
    assert(gadget_ui_set(NULL, rs, GADGET_P_INFINITE, 1) == 0 && gadget_ui_get(NULL, rs, GADGET_P_INFINITE) == 1);
    assert(gadget_ui_get_text(NULL, rs, GADGET_P_OPTIONS, got, sizeof(got)) == 5 && !strcmp(got, "x\ny\nz"));
    assert(lv_roller_get_option_count(muse_apps_ui_obj(rs)) == 3);
    assert(gadget_ui_set(NULL, rs, GADGET_P_INFINITE, 0) == 0 && gadget_ui_get(NULL, rs, GADGET_P_INFINITE) == 0);
    assert(!strcmp(lv_roller_get_options(muse_apps_ui_obj(rs)), "x\ny\nz"));
    lv_roller_set_options(muse_apps_ui_obj(rs), "p\nq", LV_ROLLER_MODE_INFINITE);
    assert(gadget_ui_get(NULL, rs, GADGET_P_INFINITE) == 1);
    assert(gadget_ui_get_text(NULL, rs, GADGET_P_OPTIONS, got, sizeof(got)) == 3 && !strcmp(got, "p\nq"));
    assert(gadget_ui_set_text(NULL, rs, GADGET_P_OPTIONS, "m\nn\no") == 0 && gadget_ui_get(NULL, rs, GADGET_P_INFINITE) == 1);
    assert(gadget_ui_get_text(NULL, rs, GADGET_P_OPTIONS, got, sizeof(got)) == 5 && !strcmp(got, "m\nn\no"));
    assert(gadget_ui_delete(NULL, rs) == 0 && s_charged == base);

    /* Every readable, writable number reads back as ui_set takes it, so an animation can start from it:
     * on every widget as created, and on an image whose scale LVGL's own calls set past ui_set's range.
     * A canvas's size is its buffer's, none at first, and isn't animated. */
    for (int32_t w = GADGET_W_OBJ; w <= GADGET_W_CANVAS; w++) {
        int32_t h = make(w);
        for (int32_t prop = 1; prop < 400; prop++) {
            int info = prop_info(prop), type = info & 0xFF;
            if ((info & PA_rw) != PA_rw || type == PT_text ||
                (w == GADGET_W_CANVAS && (prop == GADGET_P_WIDTH || prop == GADGET_P_HEIGHT))) {
                continue;
            }
            int32_t v = gadget_ui_get(NULL, h, prop);
            if (v != GADGET_UI_INVALID && gadget_ui_set(NULL, h, prop, v) != 0) {
                printf("widget %d property %d reads %d, which ui_set refuses\n", (int)w, (int)prop, (int)v);
                assert(0);
            }
        }
        assert(gadget_ui_delete(NULL, h) == 0);
    }
    /* An emptied dropdown has nothing ui_set takes; animating its selection, an app written before 1.4
     * skips the steps it can't take and lands on its option once there are some again, as it always did. A
     * 1.4 app hears it stopped. */
    int32_t emptied = make(GADGET_W_DROPDOWN);
    assert(gadget_ui_on(NULL, emptied, GADGET_UI_ANIM_DONE) == 0);
    lv_dropdown_clear_options(muse_apps_ui_obj(emptied));
    s_api_minor = 3;
    assert(gadget_ui_animate(NULL, emptied, GADGET_P_SELECTED, 1, 100, GADGET_EASE_LINEAR) == 0);
    assert(gadget_ui_set_text(NULL, emptied, GADGET_P_OPTIONS, "a\nb") == 0);
    s_posts = 0;
    run_lvgl(300);
    assert(s_posts == 1 && s_post_b == GADGET_UI_ANIM_DONE && gadget_ui_get(NULL, emptied, GADGET_P_SELECTED) == 1);
    s_api_minor = 4;
    lv_dropdown_clear_options(muse_apps_ui_obj(emptied));
    s_posts = 0;
    assert(gadget_ui_animate(NULL, emptied, GADGET_P_SELECTED, 1, 100, GADGET_EASE_LINEAR) == 0);
    run_lvgl(300);
    assert(s_posts == 1 && s_post_b == GADGET_UI_ANIM_FAILED);
    assert(gadget_ui_delete(NULL, emptied) == 0);
    int32_t zoom = make(GADGET_W_IMAGE);
    assert(gadget_ui_on(NULL, zoom, GADGET_UI_ANIM_DONE) == 0);
    lv_image_set_scale(muse_apps_ui_obj(zoom), 1);   /* 1/256, as lv_image_set_scale */
    assert(gadget_ui_get(NULL, zoom, GADGET_P_IMAGE_SCALE) == 1);
    assert(gadget_ui_animate(NULL, zoom, GADGET_P_IMAGE_SCALE, 100, 100, GADGET_EASE_LINEAR) == 0);
    s_posts = 0;
    run_lvgl(300);
    assert(s_posts == 1 && s_post_b == GADGET_UI_ANIM_DONE && lv_image_get_scale(muse_apps_ui_obj(zoom)) == 256);
    /* An easing past an end the property stops at holds there: done, at the end asked for. */
    assert(gadget_ui_animate(NULL, zoom, GADGET_P_IMAGE_SCALE, 1, 200, GADGET_EASE_OVERSHOOT) == 0);
    s_posts = 0;
    run_lvgl(400);
    assert(s_posts == 1 && s_post_b == GADGET_UI_ANIM_DONE && gadget_ui_get(NULL, zoom, GADGET_P_IMAGE_SCALE) == 1);
    int32_t shrink = make(GADGET_W_OBJ);
    assert(gadget_ui_on(NULL, shrink, GADGET_UI_ANIM_DONE) == 0);
    assert(gadget_ui_animate(NULL, shrink, GADGET_P_TRANSFORM_SCALE, 0, 200, GADGET_EASE_OVERSHOOT) == 0);
    s_posts = 0;
    run_lvgl(400);
    assert(s_posts == 1 && s_post_b == GADGET_UI_ANIM_DONE && gadget_ui_get(NULL, shrink, GADGET_P_TRANSFORM_SCALE) == 0);
    assert(gadget_ui_delete(NULL, shrink) == 0);
    lv_image_set_scale(muse_apps_ui_obj(zoom), 60000);
    assert(gadget_ui_get(NULL, zoom, GADGET_P_IMAGE_SCALE) == 10000);
    assert(gadget_ui_delete(NULL, zoom) == 0);

    /* An animation whose step can't be set stops there and says so, rather than that it's done. */
    int32_t tbl = make(GADGET_W_TABLE);
    assert(gadget_ui_set(NULL, tbl, GADGET_P_ROW_COUNT, 1) == 0 && gadget_ui_on(NULL, tbl, GADGET_UI_ANIM_DONE) == 0);
    s_budget = s_charged;
    assert(gadget_ui_animate(NULL, tbl, GADGET_P_ROW_COUNT, 40, 100, GADGET_EASE_LINEAR) == 0);
    s_posts = 0;
    run_lvgl(300);
    assert(s_posts == 1 && s_post_type == GADGET_EV_UI && s_post_a == tbl && s_post_b == GADGET_UI_ANIM_FAILED);
    assert(gadget_ui_get(NULL, tbl, GADGET_P_ROW_COUNT) == 1 && s_charged <= s_budget);
    /* An app written before 1.4: a refused step is skipped and the animation goes on, as it always did, so
     * a repeating one grows the table once there's room. */
    s_api_minor = 3;
    assert(gadget_ui_animate(NULL, tbl, GADGET_P_ROW_COUNT, 3, 100, GADGET_EASE_LINEAR | GADGET_ANIM_REPEAT) == 0);
    s_posts = 0;
    run_lvgl(150);
    assert(s_posts == 0 && gadget_ui_get(NULL, tbl, GADGET_P_ROW_COUNT) == 1 && s_charged <= s_budget);
    s_budget = SIZE_MAX;
    run_lvgl(250);
    assert(s_posts == 0 && gadget_ui_get(NULL, tbl, GADGET_P_ROW_COUNT) > 1);
    assert(gadget_ui_animate_stop(NULL, tbl, GADGET_P_ROW_COUNT) == 0);
    s_api_minor = 4;
    assert(gadget_ui_animate(NULL, tbl, GADGET_P_ROW_COUNT, 3, 100, GADGET_EASE_LINEAR) == 0);
    s_posts = 0;
    run_lvgl(300);
    assert(s_posts == 1 && s_post_b == GADGET_UI_ANIM_DONE && gadget_ui_get(NULL, tbl, GADGET_P_ROW_COUNT) == 3);
    assert(gadget_ui_delete(NULL, tbl) == 0 && s_charged == base);

    /* An infinite roller needs an option's height, as LVGL's own calls are refused too. */
    int32_t r0 = make(GADGET_W_ROLLER);
    lv_obj_t *r0o = muse_apps_ui_obj(r0);
    lv_obj_set_style_text_letter_space(r0o, -lv_font_get_line_height(lv_obj_get_style_text_font(r0o, LV_PART_MAIN)),
                                       LV_PART_MAIN);
    assert(gadget_ui_set_text(NULL, r0, GADGET_P_OPTIONS, "one\ntwo") == 0);
    assert(gadget_ui_set(NULL, r0, GADGET_P_INFINITE, 1) == GADGET_ERR_ARG);
    assert(gadget_ui_delete(NULL, r0) == 0 && s_charged == base);

    /* While the app runs its screen stays opaque, square, unmoved and untransformed, taking its touches,
     * so the gadget's screen under it stays hidden: what would change that is refused, set on it (in any
     * state), in a shared style given to it or one it has, or animated, and it stays as it was. Setting it
     * as it is, or styling its parts, is fine. */
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_CLICKABLE, 0) == GADGET_ERR_UNSUPPORTED);
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_EVENT_BUBBLE, 1) == GADGET_ERR_UNSUPPORTED);
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_DISABLED, 1) == GADGET_ERR_UNSUPPORTED);   /* no presses */
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_DISABLED, 0) == 0 && !lv_obj_has_state(s_root, LV_STATE_DISABLED));
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_OPA, 0) == GADGET_ERR_UNSUPPORTED);
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_RADIUS, 10) == GADGET_ERR_UNSUPPORTED);
    assert(gadget_ui_style(NULL, ROOT, GADGET_STATE_PRESSED, GADGET_P_TRANSLATE_X, 10) == GADGET_ERR_UNSUPPORTED);
    assert(gadget_ui_animate(NULL, ROOT, GADGET_P_TRANSFORM_SCALE, 50, 100, 0) == GADGET_ERR_UNSUPPORTED);
    assert(gadget_ui_animate(NULL, ROOT, GADGET_P_X, 10, 100, 0) == GADGET_ERR_UNSUPPORTED);   /* as ui_set */
    int32_t clear = gadget_ui_style_create(NULL), outlined = gadget_ui_style_create(NULL);
    assert(clear > 0 && outlined > 0);
    assert(gadget_ui_style_set(NULL, clear, GADGET_P_BG_OPA, 0) == 0);   /* not the screen's: fine */
    assert(gadget_ui_style_add(NULL, ROOT, clear, 0) == GADGET_ERR_UNSUPPORTED);
    assert(gadget_ui_style_add(NULL, ROOT, clear, GADGET_PART_SCROLLBAR) == 0);
    assert(gadget_ui_style_set(NULL, outlined, GADGET_P_OUTLINE_WIDTH, 2) == 0);
    assert(gadget_ui_style_add(NULL, ROOT, outlined, 0) == 0);
    assert(gadget_ui_style_set(NULL, outlined, GADGET_P_OPA, 128) == GADGET_ERR_UNSUPPORTED);
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_BG_OPA, GADGET_OPA_COVER) == 0);
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_TRANSLATE_X, 0) == 0 && gadget_ui_set(NULL, ROOT, GADGET_P_RADIUS, 0) == 0);
    lv_obj_add_state(s_root, LV_STATE_PRESSED);
    assert(lv_obj_get_style_opa(s_root, 0) == LV_OPA_COVER && lv_obj_get_style_bg_opa(s_root, 0) == LV_OPA_COVER);
    assert(lv_obj_get_style_translate_x(s_root, 0) == 0 && lv_obj_get_style_radius(s_root, 0) == 0);
    assert(lv_obj_get_style_transform_scale_x(s_root, 0) == LV_SCALE_NONE);
    lv_obj_remove_state(s_root, LV_STATE_PRESSED);

    /* When an app stops, its screen goes back to how the gadget gave it before anything else shows:
     * whatever the app did to its look, flags and state, and its animations. */
    assert(gadget_ui_set(NULL, ROOT, GADGET_P_BG_COLOR, 0xFF0000) == 0);
    lv_obj_set_style_translate_x(s_root, 40, 0);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(0xFF0000), 0);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_state(s_root, LV_STATE_DISABLED);
    lv_obj_fade_in(s_root, 1000, 0);
    muse_apps_ui_stop();
    assert(lv_obj_get_style_opa(s_root, 0) == LV_OPA_COVER && lv_obj_get_style_translate_x(s_root, 0) == 0);
    assert(lv_color_eq(lv_obj_get_style_bg_color(s_root, 0), lv_color_black()));
    assert(lv_obj_get_style_bg_opa(s_root, 0) == LV_OPA_COVER);
    assert(lv_obj_has_flag(s_root, LV_OBJ_FLAG_CLICKABLE) && !lv_obj_has_flag(s_root, LV_OBJ_FLAG_EVENT_BUBBLE));
    assert(!lv_obj_has_state(s_root, LV_STATE_DISABLED) && !lv_anim_get(s_root, NULL));
    muse_apps_ui_start();
    assert(s_charged == base);

    /* Nothing left when the app stops. */
    muse_apps_ui_stop();
    assert(s_charged == 0);

    printf("apps ui text: all checks passed\n");
    return 0;
}
