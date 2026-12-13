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
 * The part of LVGL an app that includes lvgl.h runs itself; build.py builds
 * it in beside gadget_lvgl.c.
 *
 * - gadget_lvgl_cb1/cb2: how the gadget runs the app's LVGL callbacks (events,
 *   timers, animations). They call the function pointer the app gave LVGL.
 * - LVGL's formatting: lv_snprintf, lv_vsnprintf, lv_label_set_text_fmt,
 *   lv_table_set_cell_value_fmt. libc's printf family reaches WASI, which
 *   gadgets don't offer; this one doesn't.
 * - LVGL's C library calls (lv_malloc, lv_strlen...), as libc's.
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"

/* ---- Callbacks ---- */

__attribute__((export_name("gadget_lvgl_cb1"))) void gadget_lvgl_cb1(void (*fn)(void *), void *a)
{
    fn(a);
}

__attribute__((export_name("gadget_lvgl_cb2"))) void gadget_lvgl_cb2(void (*fn)(void *, int32_t), void *a, int32_t b)
{
    fn(a, b);
}

/* ---- Formatting ---- */

typedef struct {
    char *buf;
    size_t cap, n;
} out_t;

static void put(out_t *o, char c)
{
    if (o->n + 1 < o->cap) {
        o->buf[o->n] = c;
    }
    o->n++;
}

static void pad(out_t *o, char c, int n)
{
    while (n-- > 0) {
        put(o, c);
    }
}

/* digits (in reverse), with sign/prefix, padded to width as the flags say. */
static void field(out_t *o, const char *prefix, const char *digits, int n, int width, int prec, int flags)
{
    enum { LEFT = 1, ZERO = 2 };
    int plen = (int)strlen(prefix);
    int zeros = prec > n ? prec - n : 0;
    int len = plen + zeros + n;
    if (!(flags & LEFT) && !(flags & ZERO)) {
        pad(o, ' ', width - len);
    }
    for (int i = 0; i < plen; i++) {
        put(o, prefix[i]);
    }
    if (!(flags & LEFT) && (flags & ZERO)) {
        pad(o, '0', width - len);
    }
    pad(o, '0', zeros);
    while (n) {
        put(o, digits[--n]);
    }
    if (flags & LEFT) {
        pad(o, ' ', width - len);
    }
}

/* A double as digits: f (fixed, prec after the point) or e (one before, prec after, exponent). */
static int fmt_double(char *tmp, int cap, double v, int prec, char conv, bool hash)
{
    int n = 0, exp10 = 0;
    bool e = conv == 'e' || conv == 'E', g = conv == 'g' || conv == 'G';
    if (prec > 9) {
        prec = 9;
    }
    if (g) {
        double a = v;
        if (prec == 0) {
            prec = 1;
        }
        while (a >= 10.0) {
            a /= 10.0;
            exp10++;
        }
        while (a > 0 && a < 1.0) {
            a *= 10.0;
            exp10--;
        }
        e = exp10 < -4 || exp10 >= prec;
        prec = e ? prec - 1 : prec - 1 - exp10;
        if (prec < 0) {
            prec = 0;
        }
        exp10 = 0;
    }
    if (e || v >= 1e18) {
        e = true;
        while (v >= 10.0) {
            v /= 10.0;
            exp10++;
        }
        while (v > 0 && v < 1.0) {
            v *= 10.0;
            exp10--;
        }
    }
    uint64_t scale = 1;
    for (int i = 0; i < prec; i++) {
        scale *= 10;
    }
    uint64_t whole = (uint64_t)v;
    uint64_t frac = (uint64_t)((v - (double)whole) * (double)scale + 0.5);
    if (frac >= scale) {
        frac -= scale;
        whole++;
        if (e && whole >= 10) {
            whole = 1;
            exp10++;
        }
    }
    /* Built in reverse: the exponent, the fraction, the point, the whole. */
    if (e) {
        int x = exp10 < 0 ? -exp10 : exp10;
        int k = 0;
        do {
            tmp[n++] = (char)('0' + x % 10);
            x /= 10;
            k++;
        } while (x && n < cap);
        if (k < 2) {
            tmp[n++] = '0';
        }
        tmp[n++] = exp10 < 0 ? '-' : '+';
        tmp[n++] = conv == 'E' || conv == 'G' ? 'E' : 'e';
    }
    int fstart = n;
    for (int i = 0; i < prec && n < cap; i++) {
        tmp[n++] = (char)('0' + frac % 10);
        frac /= 10;
    }
    if (g && !hash) {   /* %g drops trailing zeros, and a bare point */
        int k = fstart;
        while (k < n && tmp[k] == '0') {
            k++;
        }
        memmove(tmp + fstart, tmp + k, (size_t)(n - k));
        n -= k - fstart;
        prec = n - fstart;
    }
    if (prec || hash) {
        tmp[n++] = '.';
    }
    do {
        tmp[n++] = (char)('0' + whole % 10);
        whole /= 10;
    } while (whole && n < cap);
    return n;
}

int lv_vsnprintf(char *buffer, size_t count, const char *format, va_list va)
{
    enum { LEFT = 1, ZERO = 2, PLUS = 4, SPACE = 8, HASH = 16 };
    out_t o = {buffer, count, 0};
    for (const char *p = format; *p; p++) {
        if (*p != '%') {
            put(&o, *p);
            continue;
        }
        int flags = 0, width = 0, prec = -1, len = 0;
        for (p++;; p++) {
            if (*p == '-') {
                flags |= LEFT;
            } else if (*p == '0') {
                flags |= ZERO;
            } else if (*p == '+') {
                flags |= PLUS;
            } else if (*p == ' ') {
                flags |= SPACE;
            } else if (*p == '#') {
                flags |= HASH;
            } else {
                break;
            }
        }
        if (*p == '*') {
            width = va_arg(va, int);
            if (width < 0) {
                flags |= LEFT;
                width = -width;
            }
            p++;
        }
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p++ - '0');
        }
        if (*p == '.') {
            prec = 0;
            p++;
            if (*p == '*') {
                prec = va_arg(va, int);
                p++;
            }
            while (*p >= '0' && *p <= '9') {
                prec = prec * 10 + (*p++ - '0');
            }
        }
        while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' || *p == 't') {
            len += *p == 'l' || *p == 'j' ? 1 : *p == 'z' || *p == 't' ? 0 : -1;
            p++;
        }
        char tmp[48];
        int n = 0;
        char conv = *p;
        switch (conv) {
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'p': {
            bool sign = conv == 'd' || conv == 'i';
            unsigned long long u;
            bool neg = false;
            if (conv == 'p') {
                u = (uintptr_t)va_arg(va, void *);
                flags |= HASH;
            } else if (sign) {
                long long s = len >= 2 ? va_arg(va, long long) : len == 1 ? va_arg(va, long) : va_arg(va, int);
                if (len == -1) {
                    s = (short)s;
                } else if (len <= -2) {
                    s = (signed char)s;
                }
                neg = s < 0;
                u = neg ? 0ULL - (unsigned long long)s : (unsigned long long)s;
            } else {
                u = len >= 2 ? va_arg(va, unsigned long long) : len == 1 ? va_arg(va, unsigned long)
                                                                         : va_arg(va, unsigned int);
                if (len == -1) {
                    u = (unsigned short)u;
                } else if (len <= -2) {
                    u = (unsigned char)u;
                }
            }
            unsigned base = conv == 'o' ? 8 : conv == 'x' || conv == 'X' || conv == 'p' ? 16 : 10;
            const char *digits = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            while (u && n < (int)sizeof(tmp)) {
                tmp[n++] = digits[u % base];
                u /= base;
            }
            if (!n && prec != 0) {
                tmp[n++] = '0';
            }
            const char *prefix = neg ? "-" : sign && (flags & PLUS) ? "+" : sign && (flags & SPACE) ? " " : "";
            if ((flags & HASH) && base == 16) {
                prefix = conv == 'X' ? "0X" : "0x";
            } else if ((flags & HASH) && base == 8) {
                prefix = "0";
            }
            field(&o, prefix, tmp, n, width, prec, prec >= 0 ? flags & ~ZERO : flags);
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
            double v = va_arg(va, double);
            const char *prefix = "";
            if (v != v) {
                field(&o, "", "nan", 3, width, -1, flags & ~ZERO);
                break;
            }
            if (v < 0) {
                prefix = "-";
                v = -v;
            } else if (flags & PLUS) {
                prefix = "+";
            } else if (flags & SPACE) {
                prefix = " ";
            }
            if (v > 1.7e308) {
                field(&o, prefix, "fni", 3, width, -1, flags & ~ZERO);
                break;
            }
            n = fmt_double(tmp, (int)sizeof(tmp), v, prec < 0 ? 6 : prec, conv, flags & HASH);
            field(&o, prefix, tmp, n, width, -1, flags);
            break;
        }
        case 'c':
            tmp[0] = (char)va_arg(va, int);
            field(&o, "", tmp, 1, width, -1, flags & ~ZERO);
            break;
        case 's': {
            const char *s = va_arg(va, const char *);
            s = s ? s : "(null)";
            size_t sl = strlen(s);
            if (prec >= 0 && (size_t)prec < sl) {
                sl = (size_t)prec;
            }
            if (!(flags & LEFT)) {
                pad(&o, ' ', width - (int)sl);
            }
            for (size_t i = 0; i < sl; i++) {
                put(&o, s[i]);
            }
            if (flags & LEFT) {
                pad(&o, ' ', width - (int)sl);
            }
            break;
        }
        case '%': put(&o, '%'); break;
        case '\0': p--; break;
        default: put(&o, '%'); put(&o, conv); break;
        }
    }
    if (count) {
        buffer[o.n < count ? o.n : count - 1] = '\0';
    }
    return (int)o.n;
}

int lv_snprintf(char *buffer, size_t count, const char *format, ...)
{
    va_list va;
    va_start(va, format);
    int n = lv_vsnprintf(buffer, count, format, va);
    va_end(va);
    return n;
}

static char s_fmt[4097];   /* limits.text_bytes, and its end */

void lv_label_set_text_fmt(lv_obj_t *obj, const char *fmt, ...)
{
    va_list va;
    va_start(va, fmt);
    lv_vsnprintf(s_fmt, sizeof(s_fmt), fmt, va);
    va_end(va);
    lv_label_set_text(obj, s_fmt);
}

void lv_table_set_cell_value_fmt(lv_obj_t *obj, uint32_t row, uint32_t col, const char *fmt, ...)
{
    va_list va;
    va_start(va, fmt);
    lv_vsnprintf(s_fmt, sizeof(s_fmt), fmt, va);
    va_end(va);
    lv_table_set_cell_value(obj, row, col, s_fmt);
}

/* ---- LVGL's C library calls, as libc's ---- */

void *lv_malloc(size_t size)
{
    return malloc(size);
}

void *lv_calloc(size_t num, size_t size)
{
    return calloc(num, size);
}

void *lv_zalloc(size_t size)
{
    return calloc(1, size);
}

void *lv_malloc_zeroed(size_t size)
{
    return calloc(1, size);
}

void lv_free(void *data)
{
    free(data);
}

void *lv_realloc(void *data_p, size_t new_size)
{
    return realloc(data_p, new_size);
}

void *lv_memcpy(void *dst, const void *src, size_t len)
{
    return memcpy(dst, src, len);
}

void lv_memset(void *dst, uint8_t v, size_t len)
{
    memset(dst, v, len);
}

void *lv_memmove(void *dst, const void *src, size_t len)
{
    return memmove(dst, src, len);
}

int lv_memcmp(const void *p1, const void *p2, size_t len)
{
    return memcmp(p1, p2, len);
}

size_t lv_strlen(const char *str)
{
    return strlen(str);
}

size_t lv_strnlen(const char *str, size_t max_len)
{
    return strnlen(str, max_len);
}

size_t lv_strlcpy(char *dst, const char *src, size_t dst_size)
{
    size_t n = strlen(src);
    if (dst_size) {
        size_t k = n < dst_size - 1 ? n : dst_size - 1;
        memcpy(dst, src, k);
        dst[k] = '\0';
    }
    return n;
}

char *lv_strncpy(char *dst, const char *src, size_t dest_size)
{
    return strncpy(dst, src, dest_size);
}

char *lv_strcpy(char *dst, const char *src)
{
    return strcpy(dst, src);
}

int lv_strcmp(const char *s1, const char *s2)
{
    return strcmp(s1, s2);
}

int lv_strncmp(const char *s1, const char *s2, size_t len)
{
    return strncmp(s1, s2, len);
}

char *lv_strdup(const char *src)
{
    size_t n = strlen(src) + 1;
    char *p = malloc(n);
    return p ? memcpy(p, src, n) : NULL;
}

char *lv_strndup(const char *src, size_t max_len)
{
    size_t n = strnlen(src, max_len);
    char *p = malloc(n + 1);
    if (p) {
        memcpy(p, src, n);
        p[n] = '\0';
    }
    return p;
}

char *lv_strcat(char *dst, const char *src)
{
    return strcat(dst, src);
}

char *lv_strncat(char *dst, const char *src, size_t src_len)
{
    return strncat(dst, src, src_len);
}

char *lv_strchr(const char *str, int c)
{
    return strchr(str, c);
}
