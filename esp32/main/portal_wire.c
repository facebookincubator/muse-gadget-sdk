// SPDX-License-Identifier: Apache-2.0
#include "portal_wire.h"
#include <string.h>
#include <strings.h>
#include <ctype.h>

// One ordinary, uncompressed IN question. Reply from scratch after the
// question, dropping EDNS options. AAAA and other types get NODATA.
size_t portal_dns(uint8_t *b, size_t n, size_t cap) {
    if (n < 17 || n > cap || (b[2] & 0xf8) || b[4] || b[5] != 1) return 0;
    size_t i = 12;
    while (i < n && b[i]) {
        if (b[i] > 63) return 0;
        i += 1 + b[i];
    }
    if (i > 266 || i + 5 > n || b[i+3] || b[i+4] != 1) return 0;
    bool a = !b[i+1] && b[i+2] == 1;
    i += 5;
    b[2] = 0x84 | (b[2] & 1);
    b[3] = 0x80;
    memset(b + 6, 0, 6);
    if (!a) return i;
    static const uint8_t answer[] = {0xc0,12,0,1,0,1,0,0,0,0,0,4,192,168,4,1};
    if (cap - i < sizeof(answer)) return 0;
    b[7] = 1;
    memcpy(b + i, answer, sizeof(answer));
    return i + sizeof(answer);
}

// Accept printable UTF-8 without NULs or line breaks. Do not trim SSIDs or keys.
bool portal_utf8(const uint8_t *s, size_t len) {
    for (size_t i = 0; i < len; ) {
        unsigned x = s[i++];
        if (x < 32 || x == 127) return false;
        if (x < 128) continue;
        if (x < 0xc2 || x > 0xf4) return false;
        unsigned count = x < 0xe0 ? 1 : x < 0xf0 ? 2 : 3;
        if (count > len - i || (x == 0xe0 && s[i] < 0xa0) || (x == 0xed && s[i] >= 0xa0) ||
            (x == 0xf0 && s[i] < 0x90) || (x == 0xf4 && s[i] >= 0x90)) return false;
        while (count--) if ((s[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

static bool same(const char *p, size_t n, const char *v) {
    return n == strlen(v) && !memcmp(p, v, n);
}

// A single request per connection. Only the AP origin may submit, with a
// per-session header from the page. No cookies, CORS, query credentials or logs.
portal_action_t portal_parse(const char *b, size_t n, const char *ticket, portal_join_t *join) {
    if (n > PORTAL_REQUEST_MAX) return WIRE_DENY;
    size_t end = 0;
    for (size_t i = 0; i + 4 <= n; ++i) {
        if (!memcmp(b+i, "\r\n\r\n", 4)) { end = i + 4; break; }
    }
    if (!end) return n >= PORTAL_HEADER_MAX ? WIRE_DENY : WIRE_MORE;
    if (end > PORTAL_HEADER_MAX || memchr(b, 0, end)) return WIRE_DENY;
    const char *line = memchr(b, '\r', end);
    size_t first = line - b;
    if (first < 10 || (memcmp(line-9," HTTP/1.1",9) && memcmp(line-9," HTTP/1.0",9))) return WIRE_DENY;
    bool get = !memcmp(b, "GET ", 4);
    bool post = same(b, first-9, "POST /join");
    if (!get && !post) return WIRE_DENY;
    bool host = false, canonical = false, token = false, origin = false, length = false;
    size_t size = 0;
    for (const char *p = line + 2; p < b + end - 2; ) {
        const char *e = memchr(p, '\r', b + end - p);
        if (!e || e >= b + end - 2 || e[1] != '\n') return WIRE_DENY;
        const char *colon = memchr(p, ':', e - p);
        if (!colon || colon == p) return WIRE_DENY;
        const char *v = colon + 1;
        while (v < e && (*v == ' ' || *v == '\t')) ++v;
#define IS(k) ((size_t)(colon-p)==sizeof(k)-1 && !strncasecmp(p,k,sizeof(k)-1))
        if (IS("Host")) {
            if (host) return WIRE_DENY;
            host = true;
            canonical = same(v,e-v,PORTAL_IP) || same(v,e-v,PORTAL_IP ":80");
        } else if (IS("X-Muse-Setup")) {
            if (token || !*ticket || !same(v,e-v,ticket)) return WIRE_DENY;
            token = true;
        } else if (IS("Origin")) {
            if (origin || !same(v,e-v,PORTAL_ORIGIN)) return WIRE_DENY;
            origin = true;
        } else if (IS("Content-Length")) {
            if (length || v == e || e-v > 3) return WIRE_DENY;
            length = true;
            while (v < e) {
                if (!isdigit((unsigned char)*v)) return WIRE_DENY;
                size = size * 10 + (*v++ - '0');
            }
        } else if (IS("Transfer-Encoding")) return WIRE_DENY;
#undef IS
        p = e + 2;
    }
    if (get) {
        if (!canonical) return WIRE_REDIRECT;
        if (same(b,first-9,"GET /")) return WIRE_PAGE;
        if (same(b,first-9,"GET /networks")) return WIRE_NETWORKS;
        return WIRE_REDIRECT;
    }
    if (!canonical || !token || !length || size < 2 || size > 97 || n - end > size) return WIRE_DENY;
    if (n - end < size) return WIRE_MORE;
    const uint8_t *body = (const uint8_t *)b + end;
    size_t ss = body[0];
    if (!ss || ss > 32 || ss >= size) return WIRE_DENY;
    size_t pw = size - ss - 1;
    if (!portal_utf8(body+1, ss) || !portal_utf8(body+1+ss, pw)) return WIRE_DENY;
    if (pw && (pw < 8 || pw > 64)) return WIRE_DENY;
    if (pw == 64) for (size_t i = 0; i < pw; i++) if (!isxdigit(body[1+ss+i])) return WIRE_DENY;
    memcpy(join->ssid, body+1, ss);
    join->ssid[ss] = 0;
    memcpy(join->password, body+1+ss, pw);
    join->password[pw] = 0;
    return WIRE_JOIN;
}
