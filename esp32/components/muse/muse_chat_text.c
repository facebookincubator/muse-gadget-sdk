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

/* Shared by both chat backends: the voice note's encoding, and reply and
 * transcript text cut to fit the caption. Also the serial console's "@chat"
 * lines for typed turns. */
#include "muse_chat_priv.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "muse_state.h"
#include "muse_text.h"

#define CAPTION_CHARS 32   /* what fits across the round screen */
#define CONSOLE_LINE 400   /* one "@chat" line */
#define CONSOLE_TEXT 240   /* escaped text per line */

static void put_le(uint8_t *p, uint32_t v, int n)
{
    for (int i = 0; i < n; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

void muse_hatch_wav_header(uint8_t h[MUSE_HATCH_WAV_HEADER], uint32_t rate)
{
    memcpy(h, "RIFF", 4);
    put_le(h + 4, UINT32_MAX, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16, 4);
    put_le(h + 20, 1, 2);             /* PCM */
    put_le(h + 22, 1, 2);             /* mono */
    put_le(h + 24, rate, 4);
    put_le(h + 28, rate * 2, 4);
    put_le(h + 32, 2, 2);
    put_le(h + 34, 16, 2);
    memcpy(h + 36, "data", 4);
    put_le(h + 40, UINT32_MAX, 4);
}

size_t muse_hatch_base64(const uint8_t *in, size_t n, char *out)
{
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *o = out;
    size_t i = 0;
    for (; i + 2 < n; i += 3) {
        uint32_t v = in[i] << 16 | in[i + 1] << 8 | in[i + 2];
        *o++ = A[v >> 18];
        *o++ = A[v >> 12 & 63];
        *o++ = A[v >> 6 & 63];
        *o++ = A[v & 63];
    }
    if (i < n) {
        uint32_t v = in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0);
        *o++ = A[v >> 18];
        *o++ = A[v >> 12 & 63];
        *o++ = i + 1 < n ? A[v >> 6 & 63] : '=';
        *o++ = '=';
    }
    return o - out;
}

/* Last CAPTION_CHARS characters of `src`, starting on a word boundary when possible. */
void muse_hatch_tail_words(const char *src, char *out, size_t cap)
{
    size_t len = strlen(src);
    const char *p = src;
    if (len > CAPTION_CHARS) {
        p = src + len - CAPTION_CHARS;
        const char *sp = strchr(p, ' ');
        if (sp && sp[1] && sp - p < 12) {
            p = sp + 1;
        }
        while ((*p & 0xC0) == 0x80) {
            p++;
        }
    }
    while (*p == ' ') {
        p++;
    }
    strlcpy(out, p, cap);
}

static int s_caption_px;
static int (*s_glyph_px)(uint32_t letter, uint32_t next);

void muse_chat_set_caption_px(int width_px, int (*glyph_px)(uint32_t letter, uint32_t next))
{
    s_caption_px = glyph_px ? width_px : 0;
    s_glyph_px = glyph_px;
}

/* The code point of the UTF-8 character s, len bytes long. */
static uint32_t code_point(const char *s, size_t len)
{
    const unsigned char *u = (const unsigned char *)s;
    if (len < 2) {
        return u[0];
    }
    uint32_t c = u[0] & (0x7F >> len);
    for (size_t i = 1; i < len; i++) {
        c = c << 6 | (u[i] & 0x3F);
    }
    return c;
}

/* What a line is in pixels so far: every glyph but the last with the kerning
 * to the one after it, and the last. */
typedef struct {
    int px;          /* the glyphs before `last` */
    uint32_t last;   /* 0 before the first glyph */
} line_px_t;

/* Adds the glyphs the character at s shows as (`shown`, w of them, or the
 * character itself when w < 0) and returns the line's width with them. */
static int add_glyphs(line_px_t *l, const char *s, size_t bytes, const char *shown, int w)
{
    int n = w < 0 ? 1 : w;
    for (int i = 0; i < n; i++) {
        uint32_t g = w < 0 ? code_point(s, bytes) : (unsigned char)shown[i];
        if (l->last) {
            l->px += s_glyph_px(l->last, g);
        }
        l->last = g;
    }
    return l->px + (l->last ? s_glyph_px(l->last, 0) : 0);
}

/*
 * The next line of `text` wrapped to `cols` characters as the caption shows
 * them (an ellipsis as three dots, muse_text.h, an emoji as two), splitting
 * only words longer than a line. CJK has no spaces: it breaks between characters, but never
 * before closing punctuation. With `px`, a line also stays within px pixels
 * of the caption's font (muse_chat_set_caption_px).
 */
static bool next_line(const char **text, int cols, int px, const char **start, size_t *len)
{
    const char *p = *text;
    while (*p == ' ' || *p == '\n') {
        p++;
    }
    const char *end = p, *brk = NULL, *movable = NULL;
    int n = 0;
    line_px_t width = {0, 0};
    muse_text_cjk_t prev = MUSE_TEXT_NOT_CJK;
    while (*end && *end != '\n') {
        size_t bytes;
        char shown[4];
#if CONFIG_MUSE_EMOJI
        /* An emoji the caption keeps is itself, two of the caption font's cells wide. */
        bool emoji = muse_text_emoji(end, &bytes);
        int shows = emoji ? -1 : muse_text_ascii(end, &bytes, shown);
        int w = emoji ? 2 : shows < 0 ? 1 : shows;
#else
        int shows = muse_text_ascii(end, &bytes, shown);
        int w = shows < 0 ? 1 : shows;
#endif
        muse_text_cjk_t cjk = muse_text_cjk(end);
        bool cjk_break = n && cjk != MUSE_TEXT_CJK_CLOSE && (cjk || prev);
        line_px_t wider = width;
        bool too_wide = px && add_glyphs(&wider, end, bytes, shown, shows) > px;
        if ((n + w > cols || too_wide) && n) {
            if (cjk_break) {
                brk = end;
            } else if (cjk == MUSE_TEXT_CJK_CLOSE && !brk) {
                brk = movable;   /* a full word: its last character goes with the punctuation */
            }
            break;
        }
        if (n && cjk != MUSE_TEXT_CJK_CLOSE) {
            movable = end;
        }
        if (*end == ' ' || cjk_break) {
            brk = end;
        }
        n += w;
        end += bytes;
        prev = cjk;
        width = wider;
    }
    if (*end && *end != ' ' && *end != '\n' && brk) {
        end = brk;   /* don't split a word */
    }
    *start = p;
    *len = end - p;
    *text = end;
    return end != p;
}

/* Whether the wrapped line at `start` begins a line of `text`, rather than
 * carrying on the one before (muse_text_strip_markdown's `wrapped`). */
static bool starts_line(const char *text, const char *start)
{
    while (start > text && start[-1] == ' ') {
        start--;
    }
    return start == text || start[-1] == '\n';
}

/*
 * Wraps `text` to the screen's page (muse_state_page) and puts the page holding
 * byte `at` in `out`. Pages overlap by a line: a page's last line starts the
 * next one, so the page turns as that line is reached and nothing is skipped.
 * A page also ends at the last whole line that fits in `cap`, and the next
 * one starts at that line, so lines of multibyte characters aren't skipped
 * either.
 */
static bool caption_at(const char *text, size_t at, char *out, size_t cap, uint64_t *wrapped)
{
    int cols, lines;
    muse_state_page(text, &cols, &lines);
    lines = lines > 1 ? lines : 1;
    int px = s_caption_px;
    const char *page = text;
    for (;;) {
        const char *p = page, *start, *last = NULL;
        size_t len, o = 0;
        int n = 0;
        out[0] = '\0';
        *wrapped = 0;
        const char *line = p;
        while (n < lines && next_line(&p, cols, px, &start, &len)) {
            if (o + 1 + len >= cap) {
                p = line;   /* whole lines only: this one starts the next page */
                break;
            }
            line = p;
            o += snprintf(out + o, cap - o, "%s%.*s", o ? "\n" : "", (int)len, start);
            if (n < 64 && !starts_line(text, start)) {
                *wrapped |= 1ull << n;
            }
            last = start;
            n++;
        }
        if (!n) {
            return next_line(&p, cols, px, &start, &len);   /* no text, or a line longer than cap */
        }
        const char *next = n > 1 ? last : p;   /* the next page's first line */
        if ((size_t)(next - text) > at || !next_line(&p, cols, px, &start, &len)) {
            return true;   /* `at` is before it, or this is the last page */
        }
        page = next;
    }
}

/* The page is wrapped from the reply as Muse sent it, so `at` and the page
 * turns stay in step with the speech; only the page shown loses its Markdown. */
bool muse_hatch_caption_at(const char *text, size_t at, char *out, size_t cap)
{
    uint64_t wrapped = 0;
    bool found = caption_at(text, at, out, cap, &wrapped);
    if (cap) {
        muse_text_strip_markdown(out, wrapped);
    }
    return found;
}

#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY || CONFIG_MUSE_BOARD_WXM_WG1200
/*
 * Pages of up to `lines` whole lines, each also fitting `cap` bytes (a page of
 * CJK, three bytes a character, can hold fewer lines than the layout). As in
 * muse_hatch_caption_at, a page's last line starts the next one, so paging
 * through shows every line.
 */
int muse_chat_caption_page(const char *text, int page, char *out, size_t cap)
{
    if (!cap) return 0;
    out[0] = '\0';
    int cols, lines;
    muse_state_page(text, &cols, &lines);
    if (cols < 1 || lines < 1) return 0;
    if (page < 0) page = 0;
    const char *first = text, *start;
    size_t len;
    int pages = 0;
    uint64_t wrapped = 0;
    for (;;) {
        const char *p = first, *last = first;
        size_t o = 0;
        int n = 0;
        bool copy = pages <= page;   /* out ends up with the page asked for, or the last */
        while (n < lines) {
            const char *q = p;
            if (!next_line(&q, cols, s_caption_px, &start, &len)) break;
            if (n && o + 1 + len >= cap) break;   /* whole lines only */
            if (copy) {
                if (!n) {
                    o = 0;
                    wrapped = 0;
                }
                o += snprintf(out + o, cap - o, "%s%.*s", n ? "\n" : "", (int)len, start);
                if (n < 64 && !starts_line(text, start)) {
                    wrapped |= 1ull << n;
                }
            } else {
                o += (n ? 1 : 0) + len;
            }
            last = p;
            p = q;
            n++;
        }
        if (!n) break;
        pages++;
        const char *rest = p;
        if (!next_line(&rest, cols, s_caption_px, &start, &len)) break;
        first = n > 1 ? last : p;
    }
    muse_text_strip_markdown(out, wrapped);
    return pages;
}
#endif

/* ---- Typed turns on the serial console ---- */

/* JSON-escapes whole characters of *src into out, up to cap - 1 bytes; moves *src past them. */
static size_t escape_some(const char **src, char *out, size_t cap)
{
    const unsigned char *p = (const unsigned char *)*src;
    size_t o = 0;
    while (*p) {
        char esc[8];
        const char *put = esc;
        size_t n = 1, put_len = 2;
        esc[0] = '\\';
        if (*p == '"' || *p == '\\') {
            esc[1] = (char)*p;
        } else if (*p == '\n') {
            esc[1] = 'n';
        } else if (*p == '\r') {
            esc[1] = 'r';
        } else if (*p == '\t') {
            esc[1] = 't';
        } else if (*p < 0x20) {
            put_len = snprintf(esc, sizeof(esc), "\\u%04x", *p);
        } else {
            while (n < 4 && (p[n] & 0xC0) == 0x80) {
                n++;   /* the rest of a UTF-8 character */
            }
            put = (const char *)p;
            put_len = n;
        }
        if (o + put_len >= cap) {
            break;
        }
        memcpy(out + o, put, put_len);
        o += put_len;
        p += n;
    }
    out[o] = '\0';
    *src = (const char *)p;
    return o;
}

/* Each line goes out in one write, so other tasks' log lines land between lines, not inside them. */
void muse_hatch_console(const char *type, const char *text, const char *fields, ...)
{
    static unsigned seq;
    char line[CONSOLE_LINE];
    do {
        size_t n = snprintf(line, sizeof(line), "@chat {\"seq\":%u,\"type\":\"%s\"",
                            __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED), type);
        if (fields) {
            va_list ap;
            va_start(ap, fields);
            line[n++] = ',';
            n += vsnprintf(line + n, sizeof(line) - n, fields, ap);
            va_end(ap);
        }
        if (n > sizeof(line) - CONSOLE_TEXT - 16) {
            n = sizeof(line) - CONSOLE_TEXT - 16;   /* never: fields are short */
        }
        if (text) {
            const char *was = text;
            n += snprintf(line + n, sizeof(line) - n, ",\"text\":\"");
            n += escape_some(&text, line + n, CONSOLE_TEXT);
            line[n++] = '"';
            if (text == was) {
                text = NULL;
            }
        }
        line[n++] = '}';
        line[n++] = '\n';
        fwrite(line, 1, n, stdout);
        fflush(stdout);
    } while (text && *text);
}

size_t muse_hatch_unescape(char *s)
{
    char *o = s;
    for (const char *p = s; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            *o++ = *p == 'n' ? '\n' : *p == 'r' ? '\r' : *p == 't' ? '\t' : *p;
        } else {
            *o++ = *p;
        }
    }
    *o = '\0';
    return o - s;
}
