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

// https_redirect_resolve() against RFC 3986's own examples (section 5.4,
// with an https base; fragments dropped, as a request never sends one), and
// the Locations it must not follow.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "https_redirect.h"

// https_open() isn't run here: the client only has to link.
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int n) { (void)c, (void)n; abort(); }
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c) { (void)c; abort(); }
int esp_http_client_get_status_code(esp_http_client_handle_t c) { (void)c; abort(); }
esp_err_t esp_http_client_close(esp_http_client_handle_t c) { (void)c; abort(); }
esp_err_t esp_http_client_clear_response_buffer(esp_http_client_handle_t c) { (void)c; abort(); }
esp_err_t esp_http_client_set_url(esp_http_client_handle_t c, const char *u) { (void)c, (void)u; abort(); }
esp_err_t esp_http_client_get_url(esp_http_client_handle_t c, char *u, int n) { (void)c, (void)u, (void)n; abort(); }
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v) { (void)c, (void)k, (void)v; abort(); }

static int failures;

static void expect(const char *base, const char *location, const char *want) {
    char *got = https_redirect_resolve(base, location);
    if (want ? !got || strcmp(got, want) != 0 : got != NULL) {
        printf("FAIL %s + \"%s\": got %s, want %s\n", base, location, got ? got : "(refused)",
               want ? want : "(refused)");
        failures++;
    }
    free(got);
}

int main(void) {
    static const char *base = "https://a/b/c/d;p?q";
    static const char *const rfc[][2] = {
        // 5.4.1 Normal Examples
        {"g", "https://a/b/c/g"}, {"./g", "https://a/b/c/g"}, {"g/", "https://a/b/c/g/"},
        {"/g", "https://a/g"}, {"//g", "https://g"}, {"?y", "https://a/b/c/d;p?y"},
        {"g?y", "https://a/b/c/g?y"}, {"#s", "https://a/b/c/d;p?q"}, {"g#s", "https://a/b/c/g"},
        {"g?y#s", "https://a/b/c/g?y"}, {";x", "https://a/b/c/;x"}, {"g;x", "https://a/b/c/g;x"},
        {"g;x?y#s", "https://a/b/c/g;x?y"}, {"", "https://a/b/c/d;p?q"}, {".", "https://a/b/c/"},
        {"./", "https://a/b/c/"}, {"..", "https://a/b/"}, {"../", "https://a/b/"},
        {"../g", "https://a/b/g"}, {"../..", "https://a/"}, {"../../", "https://a/"},
        {"../../g", "https://a/g"},
        // 5.4.2 Abnormal Examples
        {"../../../g", "https://a/g"}, {"../../../../g", "https://a/g"}, {"/./g", "https://a/g"},
        {"/../g", "https://a/g"}, {"g.", "https://a/b/c/g."}, {".g", "https://a/b/c/.g"},
        {"g..", "https://a/b/c/g.."}, {"..g", "https://a/b/c/..g"}, {"./../g", "https://a/b/g"},
        {"./g/.", "https://a/b/c/g/"}, {"g/./h", "https://a/b/c/g/h"}, {"g/../h", "https://a/b/c/h"},
        {"g;x=1/./y", "https://a/b/c/g;x=1/y"}, {"g;x=1/../y", "https://a/b/c/y"},
        {"g?y/./x", "https://a/b/c/g?y/./x"}, {"g?y/../x", "https://a/b/c/g?y/../x"},
        {"g#s/./x", "https://a/b/c/g"}, {"g#s/../x", "https://a/b/c/g"},
        // An https Location stands on its own; the scheme's case doesn't matter.
        {"https://cdn.example:8443/x/../fw.bin?sig=1", "https://cdn.example:8443/fw.bin?sig=1"},
        {"HTTPS://user:pw@cdn.example/fw.bin", "https://user:pw@cdn.example/fw.bin"},
        {"https://[2001:db8::1]/fw.bin", "https://[2001:db8::1]/fw.bin"},
    };
    for (size_t i = 0; i < sizeof(rfc) / sizeof(rfc[0]); i++) expect(base, rfc[i][0], rfc[i][1]);
    // A base without a path.
    expect("https://example.com", "fw.bin", "https://example.com/fw.bin");
    expect("https://example.com?x=1", "?y=2", "https://example.com?y=2");
    // A reference with no path keeps the base's path as it is (5.2.2).
    expect("https://a/b/../c?q", "?y", "https://a/b/../c?y");
    expect("https://a/b/../c?q", "", "https://a/b/../c?q");

    // Never followed: another scheme (5.4.1's "g:h" and "http:g" among them),
    // no host, a host or port ESP-IDF can't parse, bytes that aren't
    // printable ASCII, or a URL too long.
    static const char *const refused[] = {
        "g:h", "http:g", "http://a/g", "HTTP://a/g", "ftp://a/g", "javascript:x", "https:g", "https:/g",
        "https:///g", "//", "https://a:0/g", "https://a:65536/g", "https://a:/g", "https://a:8x/g",
        "https://a b/g", "https://[::1/g", "https://a%2fb/g", "/a b", "/a\tb", "/caf\xc3\xa9",
        // Hosts ESP-IDF's strict parser refuses, logging the whole URL.
        "//cdn_1.example/g?sig=1", "https://cdn_1.example/g", "https://a~b/g", "https://a@b@c/g",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) expect(base, refused[i], NULL);
    expect("http://a/b", "/g", NULL);   // the base must be https
    expect("https://a b/c", "/g", NULL);   // and printable

    // A URL a download is given: the same grammar, opened without its fragment.
    static const struct {
        const char *url, *opened;
    } given[] = {
        {"https://example.com/fw.bin?sig=1#x", "https://example.com/fw.bin?sig=1"},
        {"https://user:pw@example.com#x", "https://user:pw@example.com"},
        {"HTTPS://example.com:8443/fw.bin", "https://example.com:8443/fw.bin"},
        {"https://user:pw@[2001:db8::1]/a/../fw.bin", "https://user:pw@[2001:db8::1]/a/../fw.bin"},
        {"http://example.com/fw.bin", NULL}, {"https:/example.com/fw.bin", NULL},
        {"https://ex_ample.com/fw.bin", NULL}, {"https://example.com:99999/fw.bin", NULL},
        {"https://example.com/a b", NULL}, {"example.com/fw.bin", NULL}, {"", NULL},
    };
    for (size_t i = 0; i < sizeof(given) / sizeof(given[0]); i++) {
        char out[128] = "untouched";
        size_t n = https_url_canonical(given[i].url, out, sizeof(out));
        bool ok = given[i].opened ? n == strlen(given[i].opened) && strcmp(out, given[i].opened) == 0
                                  : n == 0 && strcmp(out, "untouched") == 0;
        char small[8] = "untouch";   // too small: the length, nothing written
        ok = ok && https_url_canonical(given[i].url, small, sizeof(small)) == n && strcmp(small, "untouch") == 0;
        if (!ok) {
            printf("FAIL https_url_canonical(\"%s\") = %zu \"%s\"\n", given[i].url, n, out);
            failures++;
        }
    }
    char *huge = malloc(HTTPS_REDIRECT_MAX_URL + 2);
    memset(huge, 'x', HTTPS_REDIRECT_MAX_URL + 1);
    huge[0] = '/';
    huge[HTTPS_REDIRECT_MAX_URL + 1] = '\0';
    expect(base, huge, NULL);
    huge[HTTPS_REDIRECT_MAX_URL - 20] = '\0';   // fits, and so does what it resolves to
    char *want = malloc(HTTPS_REDIRECT_MAX_URL);
    snprintf(want, HTTPS_REDIRECT_MAX_URL, "https://a%s", huge);
    expect(base, huge, want);
    free(want);
    free(huge);

    if (failures) return 1;
    puts("https_redirect harness passed");
    return 0;
}
