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

// Opening an https:// URL and following its redirects on https only: the one
// loop Wi-Fi OTA (ota.c) and display.draw_url (image_fetch.c) share.
//
// A redirect's Location is resolved against the URL that answered it
// (RFC 3986 section 5, relative references included) and followed only if
// the result is https, with exactly that URL. ESP-IDF's own redirect
// (esp_http_client_set_redirection, v6.0.3) refuses every Location that
// isn't an absolute https:// URL, a relative one included, and logs the
// whole Location, query and all, when it does, so it is never called. A
// redirect's body, read with its headers, is dropped before the next request.

#include <stdbool.h>

#include "esp_http_client.h"

// The longest Location, and resolved URL, followed.
#define HTTPS_REDIRECT_MAX_URL 4096

typedef enum {
    HTTPS_OPEN_OK,           // headers read; *status is the answer's (a redirect past max_redirects included)
    HTTPS_OPEN_REFUSED,      // a redirect that doesn't resolve to one https URL; not followed
    HTTPS_OPEN_NO_LOCATION,  // a redirect without a Location
    HTTPS_OPEN_FAILED,       // a request couldn't be opened or its headers read (*err)
    HTTPS_OPEN_STOPPED,      // before_open said stop
} https_open_result_t;

typedef struct {
    esp_http_client_handle_t client;   // made with disable_auto_redirect
    const char *url;                   // the first request's, https://
    int max_redirects;
    bool (*before_open)(void *user);   // before each request; false stops (a deadline)
    void *user;
    // The response's Location, kept by https_open_on_header() until
    // https_open_on_headers_complete().
    bool reading_headers;
    char *location;
    bool location_refused;   // more than one (ESP-IDF joins them), or too long
} https_open_t;

// From the client's HTTP_EVENT_ON_HEADER and HTTP_EVENT_ON_HEADERS_COMPLETE.
void https_open_on_header(https_open_t *o, const char *key, const char *value);
void https_open_on_headers_complete(https_open_t *o);

// Opens o->url, following redirects; on OK the body is next to read. The
// caller cleans the client up either way.
https_open_result_t https_open(https_open_t *o, int *status, esp_err_t *err);

// `location` resolved against `base` (an https URL) without its fragment:
// a new string the caller frees, or NULL unless it is an https URL with a
// host that ESP-IDF's URL parser takes, at most HTTPS_REDIRECT_MAX_URL long.
char *https_redirect_resolve(const char *base, const char *location);

// `url` as such an https URL, without its fragment: its length, written to
// `out` (NUL included) when `cap` holds it, or 0 if it isn't one. A download
// opens this, never the URL it was given, so ESP-IDF's client never refuses
// one and logs it whole.
size_t https_url_canonical(const char *url, char *out, size_t cap);
