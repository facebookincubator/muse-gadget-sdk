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

#include "vm_api.h"
#include "muse_server_hosts.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>

#include "esp_http_client.h"
#include "network_proxy_tls.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "link.vm_api";
static char s_api_base[256] = VM_API_DEFAULT_BASE_URL;
static char s_sdk_token[64];
#define FETCH_PATH "/fetch_vms"
#define MINT_TOKEN_PATH "/device_token/mint"
#define REFRESH_TOKEN_PATH "/device_token/refresh"

#define MAX_RESPONSE_BYTES (32 * 1024)
// Retry transient network/DNS failures. The first DNS query after WiFi gets
// an IP often loses to a race (DHCP hands DNS via DNS option, but the lwIP
// resolver may not be ready yet — symptom: getaddrinfo returns EAI_FAIL).
// Backoff doubles between the four attempts: 500ms, 1s, 2s.
#define MAX_FETCH_ATTEMPTS 4
#define INITIAL_BACKOFF_MS 500
#define MAX_REDIRECTS 5   // followed within the origin, per attempt

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int64_t date_s;   // the response's Date header, unix seconds (0: none)
    bool redirected;  // this request's answer was a 3xx (ESP-IDF reported it)
} resp_buf_t;

// Days from 1970-01-01 to y-m-d (proleptic Gregorian; Howard Hinnant's
// days_from_civil).
static int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int two_digits(const char *s) {
    return s[0] >= '0' && s[0] <= '9' && s[1] >= '0' && s[1] <= '9' ? (s[0] - '0') * 10 + (s[1] - '0') : -1;
}

int64_t vm_api_parse_http_date(const char *s) {
    static const char days[7][4] = {"Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"};  // 1970-01-01 a Thursday
    static const char months[12][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    // "Sun, 06 Nov 1994 08:49:37 GMT": exactly 29 characters.
    if (!s || strlen(s) != 29 || s[3] != ',' || s[4] != ' ' || s[7] != ' ' || s[11] != ' '
        || s[16] != ' ' || s[19] != ':' || s[22] != ':' || s[25] != ' ' || strcmp(s + 26, "GMT") != 0) {
        return 0;
    }
    int day = two_digits(s + 5), hh = two_digits(s + 17), mm = two_digits(s + 20), ss = two_digits(s + 23);
    int y_hi = two_digits(s + 12), y_lo = two_digits(s + 14);
    int month = -1;
    for (int i = 0; i < 12; i++) {
        if (memcmp(s + 8, months[i], 3) == 0) month = i + 1;
    }
    if (day < 1 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60 || y_hi < 0 || y_lo < 0
        || month < 1) {
        return 0;
    }
    int year = y_hi * 100 + y_lo;
    static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (day > mdays[month - 1] + (month == 2 && leap)) return 0;
    int64_t d = days_from_civil(year, month, day);
    int64_t wd = ((d % 7) + 7) % 7;
    if (memcmp(s, days[wd], 3) != 0) return 0;   // the weekday must be the date's
    return d * 86400 + hh * 3600 + mm * 60 + (ss == 60 ? 59 : ss);
}

#define HTTP_DATE_AFTER 1704067200LL   // 2024-01-01: anything earlier isn't a server's clock

static bool http_origin(esp_http_client_handle_t client, char *out, size_t cap) {
    if (esp_http_client_get_url(client, out, (int)cap) != ESP_OK) return false;
    // get_url returns the resolved scheme, host and numeric port.
    char *scheme_end = strstr(out, "://");
    char *path = scheme_end ? strchr(scheme_end + 3, '/') : NULL;
    if (!path) return false;
    *path = '\0';
    return true;
}

// Points the client at the 3xx's target, sending nothing, and says whether the
// target is in the same origin. noinline keeps its buffers off the stack while
// a request (TLS handshake included) runs.
static __attribute__((noinline)) bool redirect_within_origin(esp_http_client_handle_t client) {
    char before[384], after[384];
    return http_origin(client, before, sizeof(before))
           && esp_http_client_set_redirection(client) == ESP_OK
           && http_origin(client, after, sizeof(after)) && strcasecmp(before, after) == 0;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    resp_buf_t *r = (resp_buf_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_REDIRECT && r) {
        r->redirected = true;
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_HEADER && r && evt->header_key
        && strcasecmp(evt->header_key, "Date") == 0) {
        int64_t t = vm_api_parse_http_date(evt->header_value);
        r->date_s = t >= HTTP_DATE_AFTER ? t : 0;
        return ESP_OK;
    }
    if (evt->event_id != HTTP_EVENT_ON_DATA || !r) return ESP_OK;
    if (r->len + evt->data_len > MAX_RESPONSE_BYTES) {
        ESP_LOGW(TAG, "response too large, dropping tail");
        return ESP_OK;
    }
    if (r->len + evt->data_len > r->cap) {
        size_t new_cap = r->cap ? r->cap * 2 : 1024;
        while (new_cap < r->len + evt->data_len) new_cap *= 2;
        if (new_cap > MAX_RESPONSE_BYTES) new_cap = MAX_RESPONSE_BYTES;
        char *nb = realloc(r->buf, new_cap);
        if (!nb) return ESP_FAIL;
        r->buf = nb;
        r->cap = new_cap;
    }
    memcpy(r->buf + r->len, evt->data, evt->data_len);
    r->len += evt->data_len;
    return ESP_OK;
}

void vm_api_set_base_url(const char *url) {
    bool allowed = muse_server_api_allowed(url);
    if (!allowed) ESP_LOGW(TAG, "API base not allowed in this build; using the default");
    snprintf(s_api_base, sizeof(s_api_base), "%s",
             allowed && url && *url ? url : VM_API_DEFAULT_BASE_URL);
}

void vm_api_set_sdk_token(const char *sdk_token) {
    if (sdk_token && strlen(sdk_token) >= sizeof(s_sdk_token)) {
        ESP_LOGE(TAG, "SDK token too long; sending none");
        sdk_token = NULL;
    }
    snprintf(s_sdk_token, sizeof(s_sdk_token), "%s", sdk_token ? sdk_token : "");
}

static void make_api_url(char *out, size_t out_cap, const char *path) {
    snprintf(out, out_cap, "%s%s", s_api_base, path);
}

static char *str_dup(const cJSON *item) {
    if (!cJSON_IsString(item) || !item->valuestring) return strdup("");
    return strdup(item->valuestring);
}

static int http_json_timed(const char *url, esp_http_client_method_t method,
                           const char *auth_header, const char *body,
                           resp_buf_t *resp, int *status_out, int timeout_ms) {
    if (!url || !resp || !status_out) return VM_API_ERR_FAILED;
    *resp = (resp_buf_t){0};
    *status_out = 0;

    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .event_handler = http_event_handler,
        .user_data = resp,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        // ESP-IDF counts the redirects followed below too, and past its own
        // limit fails the request before reporting the 3xx: one more than
        // ours, so the limit that ends a chain is always ours.
        .max_redirection_count = MAX_REDIRECTS + 1,
    };
    network_proxy_config_t proxy;
    network_proxy_get_active(&proxy);
    bool use_proxy = proxy.type != NETWORK_PROXY_OFF;
    network_proxy_wipe(&proxy, sizeof(proxy));
    esp_transport_handle_t transport = use_proxy ? network_proxy_http_transport(strncasecmp(url, "https://", 8) == 0) : NULL;
    if (use_proxy && !transport) return VM_API_ERR_FAILED;
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
    cfg.transport = transport;
#else
    if (transport) {
        esp_transport_destroy(transport);
        ESP_LOGE(TAG, "proxy requires CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT=y");
        return VM_API_ERR_FAILED;
    }
#endif
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) { if (transport) esp_transport_destroy(transport); return VM_API_ERR_FAILED; }

    // A request without the header gets a 401, which on mint or refresh unpairs.
    // (set_header reports a failed copy only when it adds the header.)
    if (auth_header && *auth_header
        && esp_http_client_set_header(client, "Authorization", auth_header) != ESP_OK) {
        ESP_LOGE(TAG, "couldn't set the Authorization header");
        esp_http_client_cleanup(client);
        if (transport) esp_transport_destroy(transport);
        return VM_API_ERR_FAILED;
    }
    esp_http_client_set_header(client, "X-API-Version", "1.0.0");
    if (body) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, body, (int)strlen(body));
    }

    // esp_http_client follows no redirect itself (disable_auto_redirect). One
    // within the origin is followed here once the 3xx has been read; one to
    // another origin is refused, so neither the token nor the body goes there.
    esp_err_t err;
    bool unfollowed = false;
    for (int hops = 0;; hops++) {
        // The status can be the last request's when this one fails early, so a
        // redirect is told by ESP-IDF's event for this request.
        resp->redirected = false;
        err = esp_http_client_perform(client);
        *status_out = esp_http_client_get_status_code(client);
        if (!resp->redirected) break;
        // A 3xx whose body didn't all arrive is still a redirect: not followed.
        if (err != ESP_OK || hops == MAX_REDIRECTS || !redirect_within_origin(client)) {
            unfollowed = true;
            break;
        }
        resp->len = 0;   // the 3xx's own body
        resp->date_s = 0;
    }
    esp_http_client_cleanup(client);
    if (transport) esp_transport_destroy(transport);

    if (unfollowed) {   // final: the 3xx status isn't retried
        ESP_LOGW(TAG, "HTTP %d: not following the redirect", *status_out);
        return VM_API_ERR_FAILED;
    }

    // Check HTTP status first — esp_http_client_perform returns
    // ESP_ERR_NOT_SUPPORTED on 401 responses (authentication challenge),
    // but we handle auth ourselves via bearer tokens.
    if (*status_out == 401 || *status_out == 403) {
        ESP_LOGW(TAG, "HTTP %d auth failure", *status_out);
        return VM_API_ERR_AUTH;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HTTP request failed: %s", esp_err_to_name(err));
        *status_out = 0;
        return VM_API_ERR_FAILED;
    }
    if (*status_out < 200 || *status_out >= 300) {
        ESP_LOGW(TAG, "HTTP %d", *status_out);
        return VM_API_ERR_FAILED;
    }
    return 0;
}

static int http_json(const char *url, esp_http_client_method_t method,
                     const char *auth_header, const char *body,
                     resp_buf_t *resp, int *status_out) {
    return http_json_timed(url, method, auth_header, body, resp, status_out, 15000);
}

static bool http_status_retryable(int status) {
    return status <= 0 || status == 408 || status == 429 ||
           (status >= 500 && status < 600);
}

static int http_json_with_retries(const char *url, esp_http_client_method_t method,
                                  const char *auth_header, const char *body,
                                  resp_buf_t *resp, int *status_out) {
    int backoff_ms = INITIAL_BACKOFF_MS;
    int status = 0;
    if (status_out) *status_out = 0;

    for (int attempt = 1; attempt <= MAX_FETCH_ATTEMPTS; attempt++) {
        free(resp->buf);
        resp->buf = NULL;
        resp->len = 0;
        resp->cap = 0;

        int rc = http_json(url, method, auth_header, body, resp, &status);
        if (status_out) *status_out = status;
        if (rc == 0) {
            ESP_LOGI(TAG, "HTTP %d, %d bytes (attempt %d)",
                     status, (int)resp->len, attempt);
            return 0;
        }
        if (rc == VM_API_ERR_AUTH) {
            free(resp->buf);
            resp->buf = NULL;
            return VM_API_ERR_AUTH;
        }
        if (!http_status_retryable(status)) {   // http_json logged why
            free(resp->buf);
            resp->buf = NULL;
            return VM_API_ERR_FAILED;
        }
        if (attempt < MAX_FETCH_ATTEMPTS) {
            ESP_LOGW(TAG, "attempt %d failed (status=%d), retry in %d ms",
                     attempt, status, backoff_ms);
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            backoff_ms *= 2;
        } else {
            ESP_LOGE(TAG, "all %d attempts failed (last status=%d)",
                     MAX_FETCH_ATTEMPTS, status);
            free(resp->buf);
            resp->buf = NULL;
            return VM_API_ERR_FAILED;
        }
    }
    return VM_API_ERR_FAILED;
}

static char *make_device_body(const char *device_id) {
    if (!device_id || !*device_id) return NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    if (!cJSON_AddStringToObject(root, "device_id", device_id)
        || (s_sdk_token[0] && !cJSON_AddStringToObject(root, "sdk_token", s_sdk_token))) {
        cJSON_Delete(root);
        return NULL;
    }
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return body;
}

// The longest Authorization header sent, terminator included.
#define AUTH_HEADER_MAX 2048

// "<prefix><token>" on the heap, or NULL. The header stays live through the
// whole request, TLS handshake and any proxy CONNECT included, so a 2 KB stack
// buffer for it overflowed main's 8 KB stack behind a proxy (muse_vm's had
// 320 bytes left).
static char *make_auth_header(const char *prefix, const char *token, const char *what) {
    size_t prefix_len = strlen(prefix), token_len = strlen(token);
    if (prefix_len + token_len + 1 > AUTH_HEADER_MAX) {
        ESP_LOGE(TAG, "%s too long", what);
        return NULL;
    }
    char *out = malloc(prefix_len + token_len + 1);
    if (!out) {
        ESP_LOGE(TAG, "auth header allocation failed");
        return NULL;
    }
    memcpy(out, prefix, prefix_len);
    memcpy(out + prefix_len, token, token_len + 1);
    return out;
}

static void free_auth_header(char *header) {
    if (!header) return;
    volatile char *p = header;
    while (*p) *p++ = 0;
    free(header);
}

static char *make_bearer(const char *token) {
    if (!token || !*token) return NULL;
    return make_auth_header("Bearer ", token, "auth token");
}

static char *make_refresh_bearer(const char *refresh_token) {
    if (!refresh_token || !*refresh_token) return NULL;
    const char *raw = strrchr(refresh_token, ':');
    raw = raw ? raw + 1 : refresh_token;
    if (!*raw) return NULL;
    return make_auth_header("Bearer hatch_refresh:", raw, "refresh token");
}

// The API base a probe tries: the one given if this build allows it, else
// the default (as vm_api_set_base_url()).
static const char *probe_base(const char *base_url) {
    return base_url && *base_url && muse_server_api_allowed(base_url) ? base_url : VM_API_DEFAULT_BASE_URL;
}

// Tries a probe up to three times: the first lookup right after a join can
// lose to the resolver's start (see MAX_FETCH_ATTEMPTS).
#define PROBE_ATTEMPTS 3
#define PROBE_TIMEOUT_MS 5000

bool vm_api_reachable(const char *base_url) {
    char url[320];
    snprintf(url, sizeof(url), "%s%s", probe_base(base_url), FETCH_PATH);
    int backoff_ms = INITIAL_BACKOFF_MS;
    for (int attempt = 1; attempt <= PROBE_ATTEMPTS; attempt++) {
        resp_buf_t resp = {0};
        int status = 0;
        // No credential: any answer (a 401 here) came from the API over a
        // connection its certificate checked out on.
        (void)http_json_timed(url, HTTP_METHOD_GET, NULL, NULL, &resp, &status, PROBE_TIMEOUT_MS);
        free(resp.buf);
        if (status > 0) return true;
        if (attempt < PROBE_ATTEMPTS) {
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            backoff_ms *= 2;
        }
    }
    ESP_LOGW(TAG, "the Muse API didn't answer");
    return false;
}

bool vm_api_host_reachable(const char *base_url) {
    // https://host[:port][/path]
    const char *base = probe_base(base_url);
    const char *start = strstr(base, "://");
    start = start ? start + 3 : base;
    size_t len = strcspn(start, ":/");
    char host[256];
    if (len == 0 || len >= sizeof(host)) return false;
    memcpy(host, start, len);
    host[len] = '\0';
    int port = start[len] == ':' ? atoi(start + len + 1) : 443;
    network_proxy_config_t proxy;
    network_proxy_get_active(&proxy);
    bool ok = false;
    int backoff_ms = INITIAL_BACKOFF_MS;
    for (int attempt = 1; attempt <= PROBE_ATTEMPTS && !ok; attempt++) {
        ok = network_proxy_reaches(&proxy, host, port, PROBE_TIMEOUT_MS);
        if (!ok && attempt < PROBE_ATTEMPTS) {
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            backoff_ms *= 2;
        }
    }
    network_proxy_wipe(&proxy, sizeof(proxy));
    if (!ok) ESP_LOGW(TAG, "the Muse API's host can't be reached");
    return ok;
}

int vm_api_fetch_vms(const char *access_token, vm_info_t *out, int max) {
    if (!access_token || !out || max <= 0) return VM_API_ERR_FAILED;

    char *auth_header = make_bearer(access_token);
    if (!auth_header) return VM_API_ERR_FAILED;

    char url[320];
    make_api_url(url, sizeof(url), FETCH_PATH);

    resp_buf_t resp = {0};
    int rc = http_json_with_retries(url, HTTP_METHOD_GET, auth_header, NULL,
                                    &resp, NULL);
    free_auth_header(auth_header);
    if (rc != 0) return rc;

    cJSON *root = cJSON_ParseWithLength(resp.buf, resp.len);
    free(resp.buf);
    if (!cJSON_IsObject(root)) {
        ESP_LOGE(TAG, "response not an object");
        cJSON_Delete(root);
        return VM_API_ERR_FAILED;
    }

    cJSON *err_title = cJSON_GetObjectItem(root, "error_title");
    if (cJSON_IsString(err_title)) {
        cJSON *err_summary = cJSON_GetObjectItem(root, "error_summary");
        ESP_LOGE(TAG, "fetch_vms error: %s — %s",
                 cJSON_IsString(err_title) ? err_title->valuestring : "?",
                 cJSON_IsString(err_summary) ? err_summary->valuestring : "?");
        cJSON_Delete(root);
        return VM_API_ERR_FAILED;
    }
    cJSON *backend_err = cJSON_GetObjectItem(root, "backend_error_code");
    if (cJSON_IsString(backend_err)) {
        ESP_LOGE(TAG, "fetch_vms backend error: %s",
                 cJSON_IsString(backend_err) ? backend_err->valuestring : "?");
        cJSON_Delete(root);
        return VM_API_ERR_FAILED;
    }

    cJSON *vm_list = cJSON_GetObjectItem(root, "vm_list");
    if (!cJSON_IsArray(vm_list)) {
        ESP_LOGE(TAG, "fetch_vms: missing or invalid vm_list");
        cJSON_Delete(root);
        return VM_API_ERR_FAILED;
    }

    int count = 0;
    cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, vm_list) {
        if (count >= max) break;
        cJSON *url_item = cJSON_GetObjectItem(entry, "vm_ws_url");
        if (!cJSON_IsString(url_item)) {
            url_item = cJSON_GetObjectItem(entry, "vm_url");
        }
        cJSON *tok_item = cJSON_GetObjectItem(entry, "vm_auth_token");
        if (!cJSON_IsString(url_item) || !cJSON_IsString(tok_item)
            || !url_item->valuestring || !tok_item->valuestring) {
            continue;
        }
        char *vm_url = strdup(url_item->valuestring);
        char *vm_auth_token = strdup(tok_item->valuestring);
        char *vm_name = str_dup(cJSON_GetObjectItem(entry, "vm_name"));
        cJSON *id_item = cJSON_GetObjectItem(entry, "vm_id");
        char *vm_id = (cJSON_IsString(id_item) && id_item->valuestring
                       && *id_item->valuestring)
                      ? strdup(id_item->valuestring) : NULL;
        if (!vm_url || !vm_auth_token || !vm_name) {
            free(vm_url);
            free(vm_auth_token);
            free(vm_name);
            free(vm_id);
            vm_list_free(out, count);
            cJSON_Delete(root);
            return VM_API_ERR_FAILED;
        }
        out[count].vm_url = vm_url;
        out[count].vm_auth_token = vm_auth_token;
        out[count].vm_name = vm_name;
        out[count].vm_id = vm_id;
        cJSON *def = cJSON_GetObjectItem(entry, "default");
        out[count].is_default = cJSON_IsTrue(def);
        count++;
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "%d VMs found", count);
    return count;
}

static int parse_token_pair(resp_buf_t *resp, vm_device_tokens_t *out) {
    if (!resp || !out) return VM_API_ERR_FAILED;
    cJSON *root = cJSON_ParseWithLength(resp->buf, resp->len);
    free(resp->buf);
    resp->buf = NULL;
    if (!cJSON_IsObject(root)) {
        ESP_LOGE(TAG, "token response not an object");
        cJSON_Delete(root);
        return VM_API_ERR_FAILED;
    }
    cJSON *access = cJSON_GetObjectItem(root, "access_token");
    cJSON *refresh = cJSON_GetObjectItem(root, "refresh_token");
    if (!cJSON_IsString(access) || !access->valuestring || !*access->valuestring
        || !cJSON_IsString(refresh) || !refresh->valuestring || !*refresh->valuestring) {
        ESP_LOGE(TAG, "token response missing token pair");
        cJSON_Delete(root);
        return VM_API_ERR_FAILED;
    }
    out->access_token = strdup(access->valuestring);
    out->refresh_token = strdup(refresh->valuestring);
    out->server_date_s = resp->date_s;
    // The access token's lifetime (what access_expires_at is
    // counted from). A whole number of seconds, up to ten years; else none.
    cJSON *expires = cJSON_GetObjectItem(root, "expires_in");
    out->expires_in_s = cJSON_IsNumber(expires) && expires->valuedouble >= 1
                                && expires->valuedouble <= 10.0 * 366 * 86400
                                && expires->valuedouble == (double)(int64_t)expires->valuedouble
                            ? (int64_t)expires->valuedouble
                            : 0;
    cJSON_Delete(root);
    if (!out->access_token || !out->refresh_token) {
        vm_device_tokens_free(out);
        return VM_API_ERR_FAILED;
    }
    return 0;
}

// Mint and refresh only: a 401 there is final, while a 403 is not proof of
// that. fetch_vms reports both as VM_API_ERR_AUTH, meaning "refresh first".
static int revoked_if_401(int rc, int status) {
    return rc == VM_API_ERR_AUTH && status == 401 ? VM_API_ERR_REVOKED : rc;
}

int vm_api_mint_device_token(const char *access_token, const char *device_id,
                             vm_device_tokens_t *out) {
    if (!access_token || !*access_token || !device_id || !*device_id || !out) {
        return VM_API_ERR_FAILED;
    }
    *out = (vm_device_tokens_t){0};

    char *auth_header = make_bearer(access_token);
    if (!auth_header) return VM_API_ERR_FAILED;
    char *body = make_device_body(device_id);
    if (!body) {
        ESP_LOGE(TAG, "device_id body allocation failed");
        free_auth_header(auth_header);
        return VM_API_ERR_FAILED;
    }
    char url[320];
    make_api_url(url, sizeof(url), MINT_TOKEN_PATH);

    resp_buf_t resp = {0};
    int status = 0;
    int rc = http_json_with_retries(url, HTTP_METHOD_POST, auth_header, body,
                                    &resp, &status);
    free_auth_header(auth_header);
    cJSON_free(body);
    if (rc != 0) return revoked_if_401(rc, status);
    rc = parse_token_pair(&resp, out);
    if (rc == 0) ESP_LOGI(TAG, "device token minted");
    return rc;
}

static int do_refresh(const char *auth_header, const char *device_id,
                      vm_device_tokens_t *out, int *status_out) {
    char *body = make_device_body(device_id);
    if (!body) {
        ESP_LOGE(TAG, "device_id body allocation failed");
        return VM_API_ERR_FAILED;
    }
    char url[320];
    make_api_url(url, sizeof(url), REFRESH_TOKEN_PATH);
    if (s_sdk_token[0]) ESP_LOGI(TAG, "refresh carries the SDK token");   // never any of it

    resp_buf_t resp = {0};
    int rc = http_json_with_retries(url, HTTP_METHOD_POST, auth_header, body,
                                    &resp, status_out);
    cJSON_free(body);
    if (rc != 0) return rc;
    return parse_token_pair(&resp, out);
}

int vm_api_refresh_device_token(const char *access_token,
                                const char *refresh_token,
                                const char *device_id,
                                vm_device_tokens_t *out,
                                vm_token_refresh_method_t *method) {
    if (!device_id || !*device_id || !out) return VM_API_ERR_FAILED;
    bool have_access = access_token && *access_token;
    bool have_refresh = refresh_token && *refresh_token;
    if (!have_access && !have_refresh) return VM_API_ERR_FAILED;
    *out = (vm_device_tokens_t){0};
    if (method) *method = VM_TOKEN_REFRESH_NONE;

    int status = 0;
    // Treated as "the access leg already failed" when the caller skips it, so
    // the fall-through to the refresh leg below is the same code path either
    // way.
    int rc = VM_API_ERR_AUTH;
    bool access_leg_401 = true;

    if (have_access) {
        char *auth_header = make_bearer(access_token);
        if (!auth_header) return VM_API_ERR_FAILED;
        rc = do_refresh(auth_header, device_id, out, &status);
        free_auth_header(auth_header);
        if (rc == 0) {
            if (method) *method = VM_TOKEN_REFRESH_ACCESS_TOKEN;
            ESP_LOGI(TAG, "device token refreshed via access token");
            return 0;
        }
        access_leg_401 = (rc == VM_API_ERR_AUTH && status == 401);
    } else {
        ESP_LOGI(TAG, "skipping access-token refresh leg (caller says it was "
                      "already rejected)");
    }

    if (!access_leg_401 || !have_refresh) {
        return revoked_if_401(rc, status);
    }

    ESP_LOGI(TAG, "access token rejected, trying refresh token");
    char *auth_header = make_refresh_bearer(refresh_token);
    if (!auth_header) return VM_API_ERR_FAILED;
    rc = do_refresh(auth_header, device_id, out, &status);
    free_auth_header(auth_header);
    if (rc == 0) {
        if (method) *method = VM_TOKEN_REFRESH_REFRESH_TOKEN;
        ESP_LOGI(TAG, "device token refreshed via refresh token");
    }
    return revoked_if_401(rc, status);
}

void vm_device_tokens_free(vm_device_tokens_t *tokens) {
    if (!tokens) return;
    free(tokens->access_token);
    free(tokens->refresh_token);
    tokens->access_token = NULL;
    tokens->refresh_token = NULL;
    tokens->expires_in_s = 0;
    tokens->server_date_s = 0;
}

void vm_list_free(vm_info_t *vms, int count) {
    if (!vms) return;
    for (int i = 0; i < count; i++) {
        free(vms[i].vm_url);
        free(vms[i].vm_auth_token);
        free(vms[i].vm_name);
        free(vms[i].vm_id);
        vms[i].vm_url = vms[i].vm_auth_token = vms[i].vm_name = NULL;
        vms[i].vm_id = NULL;
    }
}

const vm_info_t *vm_find_default(const vm_info_t *vms, int count) {
    for (int i = 0; i < count; i++) if (vms[i].is_default) return &vms[i];
    return count > 0 ? &vms[0] : NULL;
}

const vm_info_t *vm_find_by_url(const vm_info_t *vms, int count, const char *url) {
    if (!url) return NULL;
    for (int i = 0; i < count; i++) {
        if (vms[i].vm_url && strcmp(vms[i].vm_url, url) == 0) return &vms[i];
    }
    return NULL;
}
