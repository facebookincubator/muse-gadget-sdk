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
 * The text LVGL holds for an app's objects, charged to the app's budget as
 * its objects, styles and images are.
 *
 * LVGL copies the text it's given: a label's, a checkbox's, an image's
 * symbol, a text area's (with its placeholder, its accepted characters and,
 * in password mode, a copy of the text beside a bullet for each character),
 * a dropdown's button text and options (the list it opens shows them without
 * a copy), a roller's options (an infinite roller repeats them, up to 15
 * times) and a table's cells (each with a small header, in arrays as large as
 * its rows and columns). ui_* and LVGL's own calls go through here: before a
 * call that can change what an object holds, muse_apps_text_begin charges the
 * most the call can leave it holding and refuses past the budget, before LVGL
 * allocates anything; muse_apps_text_end charges what it holds after. Text a
 * person types (or a keyboard types for the app) is charged before it goes
 * in. The object's slot keeps the charge and gives it back when the object
 * goes.
 *
 * Text reaches LVGL as whole UTF-8 characters: LVGL steps a lead byte's
 * length, so inserting into text that ends in a cut-off character (typing
 * into a text area) writes past its end.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "lvgl.h"
#include "muse_apps_priv.h"
#include "muse_apps_ui_priv.h"
#include "src/widgets/checkbox/lv_checkbox_private.h"
#include "src/widgets/dropdown/lv_dropdown_private.h"
#include "src/widgets/image/lv_image_private.h"
#include "src/widgets/label/lv_label_private.h"
#include "src/widgets/table/lv_table_private.h"
#include "src/widgets/textarea/lv_textarea_private.h"

/* The widget structures and allocations measured here are LVGL 9.6.0's. */
_Static_assert(LVGL_VERSION_MAJOR == 9 && LVGL_VERSION_MINOR == 6 && LVGL_VERSION_PATCH == 0,
               "check muse_apps_text.c against this LVGL's widgets");

#define TEXT_MAX 4096     /* limits.text_bytes, as muse_apps_ui.c and muse_apps_lvgl.c bound text */
#define ROLLER_PAGES 15     /* an infinite roller's most copies of its options (lv_roller.c) */
#define ROLLER_HEIGHT 1000  /* and the height in pixels it repeats them to (lv_roller.c's EXTRA_INF_SIZE) */
#define TABLE_ROWS 256    /* a table's most rows and columns, as ui_table_cell and lvgl.allow.txt bound them */
#define TABLE_COLS 16
#define DOTS_NONE 0xFFFFFFFFu   /* a label's dot_begin without dots (lv_label.c's LV_LABEL_DOT_BEGIN_INV) */

/* ---- Whole UTF-8 characters ---- */

/* Bytes in the whole character at p, or 0 if it isn't one: UTF-8's own
 * encoding of a character (not an overlong form, a surrogate or past
 * U+10FFFF, which the second byte's range rules out). */
static int char_len(const unsigned char *p)
{
    int n = *p < 0x80 ? 1 : *p >= 0xC2 && *p <= 0xDF ? 2 : (*p & 0xF0) == 0xE0 ? 3 : *p >= 0xF0 && *p <= 0xF4 ? 4 : 0;
    unsigned lo = *p == 0xE0 ? 0xA0 : *p == 0xF0 ? 0x90 : 0x80, hi = *p == 0xED ? 0x9F : *p == 0xF4 ? 0x8F : 0xBF;
    for (int i = 1; i < n; i++, lo = 0x80, hi = 0xBF) {
        if (p[i] < lo || p[i] > hi) {   /* the NUL too: never read past it */
            return 0;
        }
    }
    return n;
}

bool muse_apps_text_utf8_ok(const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        int n = char_len(p);
        if (!n) {
            return false;
        }
        p += n;
    }
    return true;
}

size_t muse_apps_text_chars(const char *s)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; n++) {
        int len = char_len(p);
        p += len ? len : 1;
    }
    return n;
}

const char *muse_apps_text_whole(const char *text, char **copy)
{
    *copy = NULL;
    if (muse_apps_text_utf8_ok(text)) {
        return text;
    }
    size_t len = strlen(text);
    char *out = muse_apps_alloc(len + 1);
    if (!out) {
        return NULL;
    }
    const unsigned char *p = (const unsigned char *)text;
    size_t at = 0;
    while (*p) {
        int n = char_len(p);
        if (n) {
            memcpy(out + at, p, (size_t)n);
            at += (size_t)n;
            p += n;
        } else {
            out[at++] = '?';
            p++;
        }
    }
    out[at] = '\0';
    *copy = out;
    return out;
}

/* ---- What an object holds ---- */

static size_t str_held(const char *s)
{
    return s ? strlen(s) + 1 : 0;
}

static size_t table_arrays(uint32_t rows, uint32_t cols)
{
    return (size_t)rows * cols * sizeof(lv_table_cell_t *) + rows * sizeof(int32_t) + cols * sizeof(int32_t);
}

static size_t cell_held(const lv_table_t *t, uint32_t row, uint32_t col)
{
    if (row >= t->row_cnt || col >= t->col_cnt) {
        return 0;
    }
    const lv_table_cell_t *c = t->cell_data[row * t->col_cnt + col];
    return c ? sizeof(lv_table_cell_t) + strlen(c->txt) + 1 : 0;   /* as lv_table.c allocates a cell */
}

/* A text area's text, which its label shows unless it's in password mode. */
static const char *textarea_text(lv_obj_t *o)
{
    const lv_textarea_t *ta = (const lv_textarea_t *)o;
    return ta->pwd_mode ? ta->pwd_tmp : lv_label_get_text(ta->label);
}

static size_t text_held(lv_obj_t *o);

/* The label that shows an object's text: its own, or a text area's. */
static lv_obj_t *label_of(lv_obj_t *o)
{
    return lv_obj_has_class(o, &lv_label_class)      ? o
           : lv_obj_has_class(o, &lv_textarea_class) ? ((lv_textarea_t *)o)->label
                                                     : NULL;
}

/* LVGL cuts a label's text and puts its dots in where the text is, keeping
 * the allocation: it then holds more than the text it shows, and once the
 * text changes it puts the characters under the dots back where they were,
 * past the end of text a cut or an insert has shortened. A label with dots,
 * or one that may have been cut (it holds less than the charge, which a
 * person deleting in a text area does too), gets its whole text back in an
 * allocation its size; LVGL puts the dots in again when it next lays the
 * label out. */
static void fit(lv_obj_t *o, size_t charged)
{
    lv_obj_t *label = label_of(o);
    const lv_label_t *l = (const lv_label_t *)label;
    if (label && l->text && !l->static_txt && (l->dot_begin != DOTS_NONE || text_held(o) < charged)) {
        lv_label_set_text(label, NULL);   /* LVGL's own: the dots' characters back, sized to the text */
    }
}

/* A password text area's label: a bullet for each character, or the last
 * one typed while LVGL still shows it. */
static size_t bullets_held(lv_obj_t *o)
{
    const lv_textarea_t *ta = (const lv_textarea_t *)o;
    const char *shown = lv_label_get_text(ta->label);   /* a character each, as bullets or not yet */
    size_t bullets = muse_apps_text_chars(shown ? shown : "") * strlen(lv_textarea_get_password_bullet(o)) + 1;
    return LV_MAX(bullets, str_held(shown));
}

/* Whether s is text o has statically: the text LVGL's widgets start with
 * (apps can't set static text), which holds nothing. */
static bool is_static(lv_obj_t *o, const char *s)
{
    if (lv_obj_has_class(o, &lv_checkbox_class)) {
        const lv_checkbox_t *c = (const lv_checkbox_t *)o;
        return s == c->txt && c->static_txt;
    }
    if (lv_obj_has_class(o, &lv_dropdown_class)) {
        const lv_dropdown_t *d = (const lv_dropdown_t *)o;
        return (s == d->options && d->static_options) || (s == d->text && d->static_text);
    }
    if (lv_obj_has_class(o, &lv_textarea_class)) {
        const lv_textarea_t *ta = (const lv_textarea_t *)o;
        return s == ta->accepted_chars && ta->static_accepted_chars;
    }
    if (lv_obj_has_class(o, &lv_roller_class)) {
        const lv_label_t *l = (const lv_label_t *)lv_obj_get_child(o, 0);
        return l && s == l->text && l->static_txt;
    }
    return false;
}

/* What o holds for its text s. */
static size_t held_for(lv_obj_t *o, const char *s)
{
    return s && !is_static(o, s) ? strlen(s) + 1 : 0;
}

/* Whether s is text LVGL keeps for o (an empty one too): not a getter's
 * stand-in for none, nor static. */
static bool keeps(lv_obj_t *o, const char *s)
{
    if (is_static(o, s)) {
        return false;
    }
    if (lv_obj_has_class(o, &lv_checkbox_class)) {
        return s == ((const lv_checkbox_t *)o)->txt;
    }
    if (lv_obj_has_class(o, &lv_dropdown_class)) {
        const lv_dropdown_t *d = (const lv_dropdown_t *)o;
        return s == d->options || s == d->text;
    }
    if (lv_obj_has_class(o, &lv_textarea_class)) {
        const lv_textarea_t *ta = (const lv_textarea_t *)o;
        return s == ta->placeholder_txt || s == ta->pwd_tmp || s == ta->accepted_chars;
    }
    if (lv_obj_has_class(o, &lv_roller_class)) {
        const lv_label_t *l = (const lv_label_t *)lv_obj_get_child(o, 0);
        return l && s == l->text;
    }
    return false;
}

uint32_t muse_apps_text_roller_pages(lv_obj_t *o, const char *options)
{
    int32_t n = 1;
    for (const char *p = options; *p; p++) {
        n += *p == '\n';
    }
    int32_t h = n * (lv_font_get_line_height(lv_obj_get_style_text_font(o, LV_PART_MAIN)) +
                     lv_obj_get_style_text_letter_space(o, LV_PART_MAIN));
    uint32_t pages = h > 0 ? LV_CLAMP(3, ROLLER_HEIGHT / h, ROLLER_PAGES) : ROLLER_PAGES;
    return pages | 1;   /* odd, as LVGL makes it */
}

/* Whether a text area's accepted characters (if any) take the character at p, n bytes. */
static bool accepted(const lv_textarea_t *ta, const char *p, size_t n)
{
    if (!ta->accepted_chars || !*ta->accepted_chars) {   /* an empty list, as none */
        return true;
    }
    for (const char *q = ta->accepted_chars; *q;) {
        int len = char_len((const unsigned char *)q);
        if ((size_t)len == n && !memcmp(q, p, n)) {
            return true;
        }
        q += len ? len : 1;
    }
    return false;
}

/* How much of the text a text area is sent LVGL takes at most, in bytes
 * (*chars its characters): with a max length or accepted characters it adds
 * it a character at a time (lv_textarea_add_text), skipping line breaks in a
 * one-line text area and taking each other only while there's room and if
 * accepted (lv_textarea.c's add_char and char_is_accepted, which LVGL checks
 * after it asks); otherwise all of it. */
size_t muse_apps_text_takes(lv_obj_t *o, const char *add, size_t *chars, size_t *last, bool replaces)
{
    const lv_textarea_t *ta = (const lv_textarea_t *)o;
    size_t len = strlen(add), took = 0;
    *chars = 0;
    if (last) {
        *last = 0;   /* none: LVGL inserts the text whole */
    }
    if (!ta->max_length && !ta->accepted_chars) {
        *chars = muse_apps_text_chars(add);
        return len;
    }
    const char *text = replaces ? "" : textarea_text(o);   /* a setter: LVGL clears the text first */
    size_t have = muse_apps_text_chars(text ? text : "");
    for (size_t k = 0; k < len && (!ta->max_length || have < ta->max_length);) {
        int n = char_len((const unsigned char *)add + k);
        size_t step = n ? (size_t)n : 1;
        bool line_break = step == 1 && (add[k] == '\n' || add[k] == '\r');
        if (!(ta->one_line && line_break) && accepted(ta, add + k, step)) {
            took += step;
            (*chars)++;
            have++;
            if (last) {
                *last = step;
            }
        }
        k += step;
    }
    return took;
}

size_t muse_apps_text_char_takes(lv_obj_t *o, const char *c, size_t *chars)
{
    const lv_textarea_t *ta = (const lv_textarea_t *)o;
    const char *text = textarea_text(o);
    size_t len = strlen(c);
    int first = char_len((const unsigned char *)c);
    *chars = 0;
    if (!len || (ta->one_line && len == 1 && (c[0] == '\n' || c[0] == '\r')) ||
        (ta->max_length && muse_apps_text_chars(text ? text : "") >= ta->max_length) ||
        !accepted(ta, c, first ? (size_t)first : 1)) {
        return 0;
    }
    *chars = muse_apps_text_chars(c);
    return len;
}

void muse_apps_text_area_set(lv_obj_t *o, const char *text, muse_apps_text_call_t *c)
{
    size_t n = muse_apps_text_takes(o, text, &c->chars, NULL, true);
    /* In password mode LVGL keeps a copy of all of it as well (lv_textarea_set_text's pwd_tmp). */
    c->n = (((const lv_textarea_t *)o)->pwd_mode ? strlen(text) : n) + 1;
}

/* What LVGL holds for the object's text now, the way it will hold it: a
 * password's bullets before LVGL hides the last character typed. Text LVGL's
 * widgets start with is static (apps can't set static text): it holds
 * nothing, until LVGL copies a dropdown's to add an option. */
static size_t text_held(lv_obj_t *o)
{
    if (lv_obj_has_class(o, &lv_label_class)) {
        return str_held(((const lv_label_t *)o)->text);
    }
    if (lv_obj_has_class(o, &lv_checkbox_class)) {
        return held_for(o, ((const lv_checkbox_t *)o)->txt);
    }
    if (lv_obj_has_class(o, &lv_textarea_class)) {
        const lv_textarea_t *ta = (const lv_textarea_t *)o;
        size_t n = str_held(ta->placeholder_txt) + str_held(ta->pwd_bullet) + held_for(o, ta->accepted_chars);
        if (!ta->pwd_mode) {
            return n + str_held(lv_label_get_text(ta->label));
        }
        return n + str_held(ta->pwd_tmp) + bullets_held(o);
    }
    if (lv_obj_has_class(o, &lv_dropdown_class)) {
        const lv_dropdown_t *d = (const lv_dropdown_t *)o;
        return held_for(o, d->options) + held_for(o, d->text);
    }
    if (lv_obj_has_class(o, &lv_roller_class)) {
        lv_obj_t *label = lv_obj_get_child(o, 0);   /* its options, repeated when infinite */
        return label ? text_held(label) : 0;
    }
    if (lv_obj_has_class(o, &lv_table_class)) {
        const lv_table_t *t = (const lv_table_t *)o;
        size_t n = table_arrays(t->row_cnt, t->col_cnt);
        for (uint32_t r = 0; r < t->row_cnt; r++) {
            for (uint32_t c = 0; c < t->col_cnt; c++) {
                n += cell_held(t, r, c);
            }
        }
        return n;
    }
    if (lv_obj_has_class(o, &lv_image_class)) {
        const lv_image_t *img = (const lv_image_t *)o;
        bool copied = img->src_type == LV_IMAGE_SRC_SYMBOL || img->src_type == LV_IMAGE_SRC_FILE;
        return copied ? str_held((const char *)img->src) : 0;
    }
    return 0;
}

/* The most an object holding held bytes (less the text a setter replaces)
 * can hold after the call. */
static size_t text_most(lv_obj_t *o, size_t held, const muse_apps_text_call_t *c, bool password_text)
{
    if (lv_obj_has_class(o, &lv_textarea_class)) {
        /* In password mode each character of the text (not the placeholder or
         * the accepted characters) is kept beside a bullet; one just added
         * shows as itself until LVGL hides it. */
        const lv_textarea_t *ta = (const lv_textarea_t *)o;
        const char *label = lv_label_get_text(ta->label);
        size_t bullet = strlen(lv_textarea_get_password_bullet(o));
        if (c->converts && !ta->pwd_mode) {   /* on: the text kept, its bullets shown */
            return held + muse_apps_text_chars(label ? label : "") * bullet + 1;
        }
        if (c->converts) {   /* a new bullet (n, with its NUL) for each character shown */
            size_t gone = str_held(ta->pwd_bullet) + bullets_held(o);
            return held - LV_MIN(gone, held) + c->n + muse_apps_text_chars(label ? label : "") * (LV_MAX(c->n, 1) - 1) + 1;
        }
        if (ta->pwd_mode && password_text) {   /* LVGL keeps all it's given, and shows what fits */
            size_t chars = c->chars;   /* as the call takes them (a max length counted already) */
            if (!c->adds) {
                return held + c->n + chars * bullet + 1;
            }
            /* What's added shows as itself until LVGL hides it: all of it when
             * LVGL inserts it whole (lv_textarea_add_char's bytes too); when it
             * adds a character at a time, each masks those before it, so a
             * bullet each and the last one as it is. */
            size_t shown = c->last && chars ? (chars - 1) * bullet + c->last : c->n;
            return held + c->n + LV_MAX(shown, chars * bullet);
        }
        return held + c->n;
    }
    if (lv_obj_has_class(o, &lv_roller_class)) {
        return held + (c->copies ? c->copies : ROLLER_PAGES) * c->n;
    }
    if (c->adds && lv_obj_has_class(o, &lv_dropdown_class)) {
        /* LVGL copies its own options to add one to them; with none (cleared:
         * NULL) it sets the new one alone. */
        const lv_dropdown_t *d = (const lv_dropdown_t *)o;
        return held + c->n + (d->static_options && d->option_cnt ? str_held(d->options) : 0);
    }
    return held + c->n;
}

/* The object an app's call is changing, between begin and end: what LVGL
 * inserts into it meanwhile is the call's, and charged with it. */
static lv_obj_t *s_calling;
static uint32_t *s_charging;   /* the charge charge_to is raising */

/* A text area that holds less than its charge gives the rest back: a
 * password's characters LVGL masked after their show time, outside any call
 * or event (LVGL's own animation). */
static void refund(lv_obj_t *ta, uint32_t *held)
{
    size_t now = text_held(ta);
    if (held != s_charging && ta != s_calling && now < *held) {
        muse_apps_uncharge(*held - now);
        *held = (uint32_t)now;
    }
}

static bool charge_to(uint32_t *held, size_t to)
{
    if (to > *held) {
        /* Past the budget: first what text areas have stopped holding since. */
        if (!muse_apps_charge(to - *held)) {
            s_charging = held;
            muse_apps_ui_each_text_area(refund);
            s_charging = NULL;
            if (!muse_apps_charge(to - *held)) {
                return false;
            }
        }
    } else {
        muse_apps_uncharge(*held - to);
    }
    *held = (uint32_t)to;
    return true;
}

/* LVGL's list shows the dropdown's options as they were when it opened,
 * without a copy, sized for them: it shows the options there are now, never
 * ones LVGL freed, and an open list whose options changed closes (LVGL's own
 * close), to open again for the new ones. */
static void dropdown_list(lv_obj_t *o, const muse_apps_text_t *t)
{
    const lv_dropdown_t *d = (const lv_dropdown_t *)o;
    lv_obj_t *label = d->list ? lv_obj_get_child(d->list, 0) : NULL;
    const lv_label_t *l = (const lv_label_t *)label;
    if (!label) {
        return;
    }
    const char *options = lv_dropdown_get_options(o);
    if (lv_dropdown_is_open(o) && (options != t->options || strlen(options) != t->options_len ||
                                   lv_dropdown_get_option_count(o) != t->options_n)) {
        lv_label_set_text_static(label, options);
        lv_dropdown_close(o);
    } else if ((l->static_txt || lv_dropdown_is_open(o)) && l->text != options) {
        lv_label_set_text_static(label, options);
    }
}

/* ---- Around a call ---- */

void muse_apps_text_fit(lv_obj_t *o)
{
    fit(o, 0);
}

static bool begin(muse_apps_text_t *t, lv_obj_t *o, uint32_t *held, const muse_apps_text_call_t *c);

bool muse_apps_text_begin(muse_apps_text_t *t, lv_obj_t *o, uint32_t *held, const muse_apps_text_call_t *c)
{
    *t = (muse_apps_text_t){.obj = o, .held = held};
    if (!held) {
        return true;
    }
    if (lv_obj_has_class(o, &lv_dropdown_class)) {
        t->options = lv_dropdown_get_options(o);
        t->options_len = strlen(t->options);
        t->options_n = lv_dropdown_get_option_count(o);
    }
    if (!begin(t, o, held, c)) {
        return false;
    }
    s_calling = o;
    return true;
}

static bool begin(muse_apps_text_t *t, lv_obj_t *o, uint32_t *held, const muse_apps_text_call_t *c)
{
    if (lv_obj_has_class(o, &lv_table_class)) {
        /* Only the app's calls change a table: what it holds is its charge,
         * the arrays it starts with charged at the first. A call naming a
         * cell changes that cell and the arrays. */
        const lv_table_t *tb = (const lv_table_t *)o;
        if (!*held && !charge_to(held, text_held(o))) {
            return false;
        }
        t->was = *held;
        t->arrays = table_arrays(tb->row_cnt, tb->col_cnt);
        if (c->cell) {
            t->cell = true;
            t->row = c->row;
            t->col = c->col;
            t->had = cell_held(tb, c->row, c->col);
            size_t cell = sizeof(lv_table_cell_t) + LV_MAX(c->n, 1),
                   grown = table_arrays(LV_MAX(tb->row_cnt, c->row + 1), LV_MAX(tb->col_cnt, c->col + 1));
            return charge_to(held, *held + (cell > t->had ? cell - t->had : 0) + grown - t->arrays);
        }
        size_t most = c->sized ? table_arrays(c->rows, c->cols) : table_arrays(TABLE_ROWS, TABLE_COLS);
        return charge_to(held, *held + (most > t->arrays ? most - t->arrays : 0));
    }
    /* What it holds now (a person may have typed into a text area since, or
     * deleted), less what the setter replaces: a label's own text as it is
     * once fitted, a password with its bullets, nothing for static text. An
     * empty text may be a getter's stand-in for none, so it frees nothing. */
    t->was = *held;
    const char *r = c->replaced;
    lv_obj_t *label = label_of(o);
    bool own = r && label && r == ((const lv_label_t *)label)->text;
    bool password = r && lv_obj_has_class(o, &lv_textarea_class) && r == ((const lv_textarea_t *)o)->pwd_tmp;
    size_t gone = r && (*r || keeps(o, r)) && !own ? held_for(o, r) : 0;
    fit(o, *held);
    gone += own ? str_held(((const lv_label_t *)label)->text) : password ? bullets_held(o) : 0;
    if (c->bullet && !c->converts) {
        gone += str_held(((const lv_textarea_t *)o)->pwd_bullet);   /* the one it holds, if not LVGL's own */
    }
    size_t now = text_held(o);
    return charge_to(held, text_most(o, now - LV_MIN(gone, now), c, c->adds || own || password));
}

void muse_apps_text_end(const muse_apps_text_t *t)
{
    if (!t->held) {
        return;
    }
    s_calling = NULL;
    size_t now;
    if (t->cell) {
        const lv_table_t *tb = (const lv_table_t *)t->obj;
        size_t gone = t->had + t->arrays,
               come = cell_held(tb, t->row, t->col) + table_arrays(tb->row_cnt, tb->col_cnt);
        now = t->was + come > gone ? t->was + come - gone : 0;
    } else {
        fit(t->obj, t->was);
        now = text_held(t->obj);
        if (lv_obj_has_class(t->obj, &lv_dropdown_class)) {
            dropdown_list(t->obj, t);
        }
    }
    charge_to(t->held, now);   /* within what begin charged, but for LVGL's own passing copies */
}

bool muse_apps_text_insert(lv_obj_t *ta, uint32_t *held, const char *add)
{
    if (add[0] == LV_KEY_DEL && !add[1]) {   /* LVGL asks this way before it deletes a character */
        return true;
    }
    const char *text = textarea_text(ta);
    size_t n = strlen(add);
    if ((text ? strlen(text) : 0) + n > TEXT_MAX) {
        return false;
    }
    if (!held || ta == s_calling) {   /* an app's call inserting: begin charged for it */
        return true;
    }
    /* The text grows by what LVGL takes of it (sizing it to the text as it inserts). */
    muse_apps_text_call_t c = {.adds = true};
    c.n = muse_apps_text_takes(ta, add, &c.chars, &c.last, false);
    size_t to = text_most(ta, text_held(ta), &c, true);
    return !c.n || to <= *held || charge_to(held, to);   /* only ever more: muse_apps_text_settle follows after */
}

void muse_apps_text_settle(lv_obj_t *ta, uint32_t *held)
{
    if (held && ta != s_calling) {   /* inside an app's call its end settles */
        charge_to(held, text_held(ta));
    }
}
