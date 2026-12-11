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

#include "https_redirect.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// Nothing here logs: a URL's query can carry a signed token.

static bool is_alpha(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static bool is_hex(char c) {
    return is_digit(c) || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

// A URI reference's parts (RFC 3986 section 3), as spans of the string.
typedef struct {
    const char *scheme, *auth, *path, *query;
    size_t scheme_len, auth_len, path_len, query_len;
    bool has_scheme, has_auth, has_query;
} uri_t;

static void split(const char *s, uri_t *u) {
    memset(u, 0, sizeof(*u));
    if (is_alpha(s[0])) {
        size_t i = 1;
        while (is_alpha(s[i]) || is_digit(s[i]) || s[i] == '+' || s[i] == '-' || s[i] == '.') i++;
        if (s[i] == ':') {
            u->has_scheme = true;
            u->scheme = s;
            u->scheme_len = i;
            s += i + 1;
        }
    }
    if (s[0] == '/' && s[1] == '/') {
        s += 2;
        u->has_auth = true;
        u->auth = s;
        u->auth_len = strcspn(s, "/?#");
        s += u->auth_len;
    }
    u->path = s;
    u->path_len = strcspn(s, "?#");
    s += u->path_len;
    if (*s == '?') {
        u->has_query = true;
        u->query = ++s;
        u->query_len = strcspn(s, "#");
    }
}

// Drops the output's last segment and the '/' before it.
static size_t drop_last_segment(const char *out, size_t o) {
    while (o > 0 && out[--o] != '/') {
    }
    return o;
}

// RFC 3986 section 5.2.4 on [in, in + len), which it may change, into out
// (len bytes are enough). Returns out's length.
static size_t remove_dot_segments(char *in, size_t len, char *out) {
    size_t o = 0;
    while (len) {
        if (len >= 3 && memcmp(in, "../", 3) == 0) {
            in += 3, len -= 3;
        } else if (len >= 2 && memcmp(in, "./", 2) == 0) {
            in += 2, len -= 2;
        } else if (len >= 3 && memcmp(in, "/./", 3) == 0) {
            in += 2, len -= 2;
        } else if (len == 2 && memcmp(in, "/.", 2) == 0) {
            in += 1, len -= 1;
            in[0] = '/';
        } else if (len >= 4 && memcmp(in, "/../", 4) == 0) {
            in += 3, len -= 3;
            o = drop_last_segment(out, o);
        } else if (len == 3 && memcmp(in, "/..", 3) == 0) {
            in += 2, len -= 2;
            in[0] = '/';
            o = drop_last_segment(out, o);
        } else if ((len == 1 && in[0] == '.') || (len == 2 && memcmp(in, "..", 2) == 0)) {
            len = 0;
        } else {
            size_t n = 1;   // the first segment, with its leading '/'
            while (n < len && in[n] != '/') n++;
            memcpy(out + o, in, n);
            o += n, in += n, len -= n;
        }
    }
    return o;
}

// An authority ESP-IDF's URL parser (its strict http_parser) takes, so
// esp_http_client_set_url() never refuses one, which logs the whole URL:
// [userinfo@]host[:port], the host a name of letters, digits, '.' and '-' or
// a bracketed IPv6 address, the port 1 to 65535.
static bool authority_ok(const char *a, size_t n) {
    size_t at = n;
    for (size_t i = 0; i < n; i++) {
        if (a[i] == '@') at = i;
    }
    if (at < n) {
        for (size_t i = 0; i < at; i++) {
            char c = a[i];
            if (!is_alpha(c) && !is_digit(c) && !strchr("-_.!~*'()%;:&=+$,", c)) return false;
        }
        a += at + 1;
        n -= at + 1;
    }
    size_t host = 0;
    if (n && a[0] == '[') {
        while (++host < n && (is_hex(a[host]) || a[host] == ':' || a[host] == '.')) {
        }
        if (host == 1 || host >= n || a[host] != ']') return false;
        host++;
    } else {
        while (host < n && (is_alpha(a[host]) || is_digit(a[host]) || a[host] == '-' || a[host] == '.')) host++;
        if (host == 0) return false;
    }
    if (host == n) return true;
    if (a[host] != ':' || n - host < 2 || n - host > 6) return false;
    uint32_t port = 0;
    for (size_t i = host + 1; i < n; i++) {
        if (!is_digit(a[i])) return false;
        port = port * 10 + (uint32_t)(a[i] - '0');
    }
    return port >= 1 && port <= 65535;
}

static char *append(char *p, const char *s, size_t n) {
    memcpy(p, s, n);
    return p + n;
}

// Printable ASCII only, at most HTTPS_REDIRECT_MAX_URL: no spaces, controls
// or bytes ESP-IDF's parser refuses.
static bool printable(const char *s) {
    size_t n = 0;
    for (; s[n]; n++) {
        if (n == HTTPS_REDIRECT_MAX_URL || s[n] < 0x21 || s[n] > 0x7e) return false;
    }
    return true;
}

char *https_redirect_resolve(const char *base, const char *location) {
    if (!base || !location || !printable(base) || !printable(location)) return NULL;
    uri_t b, r;
    split(base, &b);
    split(location, &r);
    if (!b.has_scheme || b.scheme_len != 5 || strncasecmp(b.scheme, "https", 5) != 0 || !b.has_auth) return NULL;
    if (r.has_scheme && (r.scheme_len != 5 || strncasecmp(r.scheme, "https", 5) != 0)) return NULL;

    // The target's parts (section 5.2.2); its path is built in `path`.
    const char *auth = b.auth, *query = b.query;
    size_t auth_len = b.auth_len, query_len = b.query_len;
    bool has_query = b.has_query;
    size_t merged_cap = b.path_len + r.path_len + 2;
    char *merged = malloc(merged_cap), *path = malloc(merged_cap);
    char *resolved = NULL;
    if (!merged || !path) goto done;
    size_t path_len;
    if (!r.has_scheme && !r.has_auth && r.path_len == 0) {
        // The base's path as it is (section 5.2.2: no dot segments removed),
        // and its query unless the reference has one.
        memcpy(path, b.path, b.path_len);
        path_len = b.path_len;
        if (r.has_query) query = r.query, query_len = r.query_len, has_query = true;
    } else {
        size_t merged_len = 0;
        if (r.has_scheme || r.has_auth) {
            if (!r.has_auth) goto done;   // "https:path" names no host
            auth = r.auth, auth_len = r.auth_len;
        } else if (r.path[0] != '/') {
            // Merge (section 5.2.3): the base's path up to its last '/', or "/".
            if (b.path_len == 0) {
                merged[merged_len++] = '/';
            } else {
                size_t dir = b.path_len;
                while (dir > 0 && b.path[dir - 1] != '/') dir--;
                memcpy(merged, b.path, dir);
                merged_len = dir;
            }
        }
        memcpy(merged + merged_len, r.path, r.path_len);
        merged_len += r.path_len;
        query = r.query, query_len = r.query_len, has_query = r.has_query;
        path_len = remove_dot_segments(merged, merged_len, path);
    }
    if (!authority_ok(auth, auth_len)) goto done;
    size_t len = 8 + auth_len + path_len + (has_query ? 1 + query_len : 0);
    if (len > HTTPS_REDIRECT_MAX_URL) goto done;
    resolved = malloc(len + 1);
    if (!resolved) goto done;
    char *p = append(resolved, "https://", 8);
    p = append(p, auth, auth_len);
    p = append(p, path, path_len);
    if (has_query) {
        *p++ = '?';
        p = append(p, query, query_len);
    }
    *p = '\0';

done:
    free(merged);
    free(path);
    return resolved;
}

size_t https_url_canonical(const char *url, char *out, size_t cap) {
    char *canonical = https_redirect_resolve(url, "");
    size_t n = canonical ? strlen(canonical) : 0;
    if (n && out && cap > n) memcpy(out, canonical, n + 1);
    free(canonical);
    return n;
}

void https_open_on_headers_complete(https_open_t *o) {
    if (o) o->reading_headers = false;
}

void https_open_on_header(https_open_t *o, const char *key, const char *value) {
    // Only a response's own headers: not a trailer after its body, which
    // ESP-IDF raises the same way, read with the headers or later.
    if (!o || !o->reading_headers || !key || strcasecmp(key, "Location") != 0) return;
    if (o->location || o->location_refused) {
        free(o->location);
        o->location = NULL;
        o->location_refused = true;
        return;
    }
    size_t n = value ? strlen(value) : 0;
    while (n && (value[n - 1] == ' ' || value[n - 1] == '\t')) n--;   // trailing whitespace isn't the field's
    o->location = value && n <= HTTPS_REDIRECT_MAX_URL ? strndup(value, n) : NULL;
    o->location_refused = !o->location;
}

// The client's URL is https: a second check on what set_url made of ours.
// get_url truncates; the scheme is all that's needed.
static bool request_is_https(esp_http_client_handle_t client) {
    char url[16];
    return esp_http_client_get_url(client, url, sizeof(url)) == ESP_OK && strncasecmp(url, "https://", 8) == 0;
}

// ESP-IDF's set_url() rewrites Host only when the host changes, and then
// without the port: name the URL's host, and its port unless https's 443.
static esp_err_t set_host_header(esp_http_client_handle_t client, const char *url) {
    const char *auth = url + 8;   // after "https://", which the resolver wrote
    const char *end = auth + strcspn(auth, "/?#"), *host = auth;
    for (const char *c = auth; c < end; c++) {
        if (*c == '@') host = c + 1;   // userinfo isn't the host's
    }
    const char *v6 = memchr(host, ']', (size_t)(end - host));   // past an IPv6 address's own colons
    const char *colon = memchr(v6 ? v6 : host, ':', (size_t)(end - (v6 ? v6 : host)));
    long port = colon ? strtol(colon + 1, NULL, 10) : 443;
    char *name = strndup(host, (size_t)((colon && port == 443 ? colon : end) - host));
    if (!name) return ESP_ERR_NO_MEM;
    esp_err_t err = esp_http_client_set_header(client, "Host", name);
    free(name);
    return err;
}

static void forget_location(https_open_t *o) {
    free(o->location);
    o->location = NULL;
    o->location_refused = false;
}

https_open_result_t https_open(https_open_t *o, int *status, esp_err_t *err) {
    *err = ESP_OK;
    *status = 0;
    char *current = strdup(o->url);
    if (!current) {
        *err = ESP_ERR_NO_MEM;
        return HTTPS_OPEN_FAILED;
    }
    https_open_result_t result;
    for (int hops = 0;; hops++) {
        forget_location(o);   // each response's own
        o->reading_headers = true;   // until its headers are complete
        if (o->before_open && !o->before_open(o->user)) {
            result = HTTPS_OPEN_STOPPED;
            break;
        }
        *err = esp_http_client_open(o->client, 0);
        if (*err != ESP_OK) {
            result = HTTPS_OPEN_FAILED;
            break;
        }
        if (esp_http_client_fetch_headers(o->client) < 0) {
            *err = ESP_FAIL;
            result = HTTPS_OPEN_FAILED;
            break;
        }
        *status = esp_http_client_get_status_code(o->client);
        bool redirect = *status == 301 || *status == 302 || *status == 303 || *status == 307 || *status == 308;
        if (!redirect || hops == o->max_redirects) {
            result = HTTPS_OPEN_OK;
            break;
        }
        esp_http_client_close(o->client);
        // The 3xx's body, read with its headers, isn't the next response's
        // (ESP-IDF keeps it across a close).
        esp_http_client_clear_response_buffer(o->client);
        if (!o->location && !o->location_refused) {
            result = HTTPS_OPEN_NO_LOCATION;
            break;
        }
        char *next = o->location ? https_redirect_resolve(current, o->location) : NULL;
        if (!next) {
            result = HTTPS_OPEN_REFUSED;
            break;
        }
        free(current);
        current = next;
        *err = esp_http_client_set_url(o->client, current);
        if (*err == ESP_OK) *err = set_host_header(o->client, current);
        if (*err != ESP_OK) {
            result = HTTPS_OPEN_FAILED;
            break;
        }
        if (!request_is_https(o->client)) {
            result = HTTPS_OPEN_REFUSED;
            break;
        }
    }
    o->reading_headers = false;
    forget_location(o);
    free(current);
    return result;
}
