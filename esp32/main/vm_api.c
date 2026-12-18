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

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <sys/time.h>

#include "esp_http_client.h"
#include "network_proxy_tls.h"
#include "muse_server_trust.h"
#include "esp_log.h"
#include "cJSON.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "link.vm_api";
static char s_api_base[256] = VM_API_DEFAULT_BASE_URL;
// When the API was last asked, and last answered (vm_api_last_answer_us()).
static _Atomic int64_t s_last_request_us;
static _Atomic int64_t s_last_answer_us;
static void (*s_answer_hook)(void);   // vm_api_on_answer()
#if CONFIG_HOMEHUB_DAILY_WAKE
static void (*s_date_hook)(int64_t);  // vm_api_on_date()
#endif
static char s_sdk_token[64];
#define FETCH_PATH "/fetch_vms"
#define MINT_TOKEN_PATH "/device_token/mint"
#define REFRESH_TOKEN_PATH "/device_token/refresh"
#define WAKE_PATH "/vm/wake"

#define MAX_RESPONSE_BYTES (32 * 1024)
// Retry transient network/DNS failures. The first DNS query after WiFi gets
// an IP often loses to a race (DHCP hands DNS via DNS option, but the lwIP
// resolver may not be ready yet — symptom: getaddrinfo returns EAI_FAIL).
// Backoff doubles between the four attempts: 500ms, 1s, 2s, each waited out
// for that long plus a random part of its half (vm_api_jittered_ms()).
#define MAX_FETCH_ATTEMPTS 4
#define INITIAL_BACKOFF_MS 500
// The most one call waits between its attempts, in all (it can hold the
// operation gate meanwhile). A wait that doesn't fit in what is left, a 429 or
// 503's Retry-After included, ends the call: the caller's own schedule comes
// back to it.
#define MAX_RETRY_WAIT_MS 10000
#define REQUEST_TIMEOUT_MS 15000
// Under a caller's budget (vm_api_budget_begin()), no request starts with less
// than this left, and no wait leaves less for the request after it. A request
// once started keeps its own timeout: cut short, a refresh could lose the
// tokens the server has just issued in its place.
#define MIN_REQUEST_MS 2000
#define MAX_REDIRECTS 5   // followed within the origin, per attempt

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int64_t date_s;   // the response's Date header, unix seconds (0: none)
    unsigned retry_after_s;   // its Retry-After in seconds (0: none or not delta-seconds)
    long retry_after_delta;   // a delta-seconds Retry-After, read whole as it came in (-1: none, or a date)
    char retry_after[40];     // an HTTP-date Retry-After as sent ("": none), read once the Date is known too
    int heard_status;         // this request's status as it came in, kept if its body is then cut short (0: none)
    bool unsent;      // it failed before the server had it whole (request_never_whole()): nothing used it
    bool redirected;  // this request's answer was a 3xx (ESP-IDF reported it)
    bool https;       // over HTTPS: its status is an answer from the API (vm_api_on_answer())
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

// The task whose vm_api calls are bounded by s_budget_end_us (NULL: none).
static TaskHandle_t s_budget_task;
static int64_t s_budget_end_us;

void vm_api_budget_begin(uint32_t ms) {
    s_budget_end_us = esp_timer_get_time() + (int64_t)ms * 1000;
    s_budget_task = xTaskGetCurrentTaskHandle();
}

void vm_api_budget_end(void) {
    s_budget_task = NULL;
}

int64_t vm_api_last_answer_us(void) {
    return atomic_load(&s_last_answer_us);
}

void vm_api_on_answer(void (*hook)(void)) {
    s_answer_hook = hook;
}

#if CONFIG_HOMEHUB_DAILY_WAKE
void vm_api_on_date(void (*hook)(int64_t date_s)) {
    s_date_hook = hook;
}
#endif

int64_t vm_api_last_request_us(void) {
    return atomic_load(&s_last_request_us);
}

// What is left of the calling task's budget, in ms; UINT32_MAX with none.
static uint32_t budget_left_ms(void) {
    if (!s_budget_task || s_budget_task != xTaskGetCurrentTaskHandle()) return UINT32_MAX;
    int64_t left_us = s_budget_end_us - esp_timer_get_time();
    return left_us > 0 ? (uint32_t)(left_us / 1000) : 0;
}

uint32_t vm_api_jittered_ms(uint32_t ms) {
    uint32_t half = ms / 2;
    return ms + (half ? esp_random() % (half + 1) : 0);
}

long vm_api_retry_after_s(const char *s, int64_t date_s, int64_t now_s) {
    if (!s || !*s) return -1;
    if (*s >= '0' && *s <= '9') {   // delta-seconds: digits only
        unsigned long v = 0;
        for (const char *p = s; *p; p++) {
            if (*p < '0' || *p > '9') return -1;
            if (v < 86400) v = v * 10 + (unsigned long)(*p - '0');
        }
        return v > 86400 ? 86400 : (long)v;
    }
    int64_t at = vm_api_parse_http_date(s);
    int64_t from = date_s ? date_s : now_s;
    if (!at || !from) return -1;
    int64_t d = at - from;
    return d <= 0 ? 0 : d > 86400 ? 86400 : (long)d;
}

unsigned vm_api_parse_retry_after(const char *s) {
    // Delta-seconds only (RFC 9110 10.2.3); an HTTP-date form is ignored.
    if (!s || !*s || strlen(s) > 9) return 0;
    unsigned v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10 + (unsigned)(*p - '0');
    }
    return v > 86400 ? 86400 : v;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    resp_buf_t *r = (resp_buf_t *)evt->user_data;
    // As the status comes in, over the connection that brought it (one that
    // drops before the body, or a link taking over, changes nothing of that).
    if (evt->event_id == HTTP_EVENT_ON_STATUS_CODE && r) {
        r->heard_status = esp_http_client_get_status_code(evt->client);
        void (*hook)(void) = r->https ? s_answer_hook : NULL;
        if (hook) hook();
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_REDIRECT && r) {
        r->redirected = true;
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_HEADER && r && evt->header_key
        && strcasecmp(evt->header_key, "Date") == 0) {
        int64_t t = vm_api_parse_http_date(evt->header_value);
        r->date_s = t >= HTTP_DATE_AFTER ? t : 0;
#if CONFIG_HOMEHUB_DAILY_WAKE
        void (*hook)(int64_t) = s_date_hook;
        if (hook && r->https && r->date_s) hook(r->date_s);
#endif
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_HEADER && r && evt->header_key
        && strcasecmp(evt->header_key, "Retry-After") == 0) {
        r->retry_after_s = vm_api_parse_retry_after(evt->header_value);
        const char *v = evt->header_value ? evt->header_value : "";
        bool delta = *v >= '0' && *v <= '9';
        r->retry_after_delta = delta ? vm_api_retry_after_s(v, 0, 0) : -1;
        snprintf(r->retry_after, sizeof(r->retry_after), "%s", delta ? "" : v);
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

// esp_http_client_perform()'s failures from before the server had the whole request: connecting (the TLS handshake
// and a proxy's tunnel included) and writing it. After those it may have been used: a read that timed out, a
// connection closed, an answer cut short.
static bool request_never_whole(esp_err_t err) {
    return err == ESP_ERR_HTTP_CONNECT || err == ESP_ERR_HTTP_WRITE_DATA || err == ESP_ERR_HTTP_INVALID_TRANSPORT
           || err == ESP_ERR_HTTP_CONNECTING;
}

// A redirect within the origin is followed only when it keeps the method and body: a GET follows any, every other
// request (mint, refresh, wake) only a 307 or 308, as the Linux client does. A 301, 302 or 303 there isn't followed.
static int http_json_redirects(const char *url, esp_http_client_method_t method,
                               const char *auth_header, const char *body,
                               resp_buf_t *resp, int *status_out) {
    if (!url || !resp || !status_out) return VM_API_ERR_FAILED;
    *resp = (resp_buf_t){.retry_after_delta = -1, .unsent = true};   // until a request goes
    *status_out = 0;
    resp->https = strncasecmp(url, "https://", 8) == 0;   // a redirect followed stays within the origin

    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .timeout_ms = REQUEST_TIMEOUT_MS,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .event_handler = http_event_handler,
        .user_data = resp,
        .crt_bundle_attach = muse_server_trust_for_url(url),   // pinned for Muse's servers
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
        resp->heard_status = 0;
        atomic_store(&s_last_request_us, esp_timer_get_time());
        err = esp_http_client_perform(client);
        *status_out = esp_http_client_get_status_code(client);
        resp->unsent = err != ESP_OK && !resp->heard_status && request_never_whole(err);
        // Any status over HTTPS came over a connection whose certificate
        // checked out: the network reaches the API (a captive portal's never
        // does), whatever the answer says.
        if (*status_out >= 100 && strncasecmp(url, "https://", 8) == 0) {
            atomic_store(&s_last_answer_us, esp_timer_get_time());
        }
        if (!resp->redirected) break;
        // A 3xx whose body didn't all arrive is still a redirect: not followed;
        // nor one there's no time left in the budget to follow.
        if (err != ESP_OK || hops == MAX_REDIRECTS || budget_left_ms() < MIN_REQUEST_MS
            || (method != HTTP_METHOD_GET && *status_out != 307 && *status_out != 308)
            || !redirect_within_origin(client)) {
            unfollowed = true;
            break;
        }
        resp->len = 0;   // the 3xx's own body
        resp->date_s = 0;
        resp->retry_after_s = 0;
        resp->retry_after_delta = -1;
        resp->retry_after[0] = '\0';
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
    return http_json_redirects(url, method, auth_header, body, resp, status_out);
}

static bool http_status_retryable(int status) {
    return status <= 0 || status == 408 || status == 429 ||
           (status >= 500 && status < 600);
}

// A failure of a request that rotates what it presents (a device-token refresh), as answered: whether the server
// never used it, so the same request can go again. Not sent whole, or a 408, a 429 or a 503 (the token service's
// "the refresh token was not used; retry with the same token"); a 3xx not followed and any other 4xx are answers
// that used nothing either, but aren't retried.
static bool request_unused(int status, const resp_buf_t *resp) {
    if (status <= 0) return resp->unsent;
    return status < 500 || status == 503;
}

// once: the request rotates what it presents (a device-token refresh). It goes again only after a failure that
// proves the server never used it (request_unused()); any other failure ends the call with VM_API_ERR_UNANSWERED.
static int http_json_with_retries(const char *url, esp_http_client_method_t method,
                                  const char *auth_header, const char *body,
                                  resp_buf_t *resp, int *status_out, bool once) {
    int backoff_ms = INITIAL_BACKOFF_MS;
    uint32_t waited_ms = 0;
    int status = 0;
    if (status_out) *status_out = 0;

    for (int attempt = 1; attempt <= MAX_FETCH_ATTEMPTS; attempt++) {
        free(resp->buf);
        resp->buf = NULL;
        resp->len = 0;
        resp->cap = 0;
        if (budget_left_ms() < MIN_REQUEST_MS) {
            ESP_LOGW(TAG, "no time left in the caller's budget for a request");
            return VM_API_ERR_FAILED;
        }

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
        if (once && !request_unused(status, resp)) {
            // The server may have used it: sent again, the token it rotated would be one behind once more.
            ESP_LOGW(TAG, "no answer to keep (status=%d); not sending it again", status);
            free(resp->buf);
            resp->buf = NULL;
            return VM_API_ERR_UNANSWERED;
        }
        if (!http_status_retryable(status)) {   // http_json logged why
            free(resp->buf);
            resp->buf = NULL;
            return VM_API_ERR_FAILED;
        }
        if (attempt < MAX_FETCH_ATTEMPTS) {
            uint32_t wait_ms = vm_api_jittered_ms((uint32_t)backoff_ms);
            unsigned retry_after_s = (status == 429 || status == 503) ? resp->retry_after_s : 0;
            uint32_t retry_after_ms = retry_after_s * 1000u;   // at most a day's
            if (retry_after_ms && retry_after_ms >= wait_ms) {
                // Devices told the same number come back spread over the
                // quarter after it (a second at least), not all on it.
                uint32_t spread_ms = retry_after_ms / 4 > 1000 ? retry_after_ms / 4 : 1000;
                wait_ms = retry_after_ms + esp_random() % (spread_ms + 1);
            }
            // A wait that doesn't fit ends the call rather than being cut
            // short: shortened, it would bunch devices at the limit, or retry
            // sooner than its backoff.
            uint32_t left_ms = MAX_RETRY_WAIT_MS - waited_ms;
            uint32_t budget_ms = budget_left_ms();
            if (budget_ms != UINT32_MAX) {
                budget_ms = budget_ms > MIN_REQUEST_MS ? budget_ms - MIN_REQUEST_MS : 0;
                if (budget_ms < left_ms) left_ms = budget_ms;
            }
            if (wait_ms > left_ms) {
                ESP_LOGW(TAG, "HTTP %d: the next wait (%u ms) doesn't fit in the %u ms left; not retrying now",
                         status, (unsigned)wait_ms, (unsigned)left_ms);
                free(resp->buf);
                resp->buf = NULL;
                return VM_API_ERR_FAILED;
            }
            waited_ms += wait_ms;
            ESP_LOGW(TAG, "attempt %d failed (status=%d), retry in %u ms",
                     attempt, status, (unsigned)wait_ms);
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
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

int vm_api_fetch_vms(const char *access_token, vm_info_t *out, int max) {
    if (!access_token || !out || max <= 0) return VM_API_ERR_FAILED;

    char *auth_header = make_bearer(access_token);
    if (!auth_header) return VM_API_ERR_FAILED;

    char url[320];
    make_api_url(url, sizeof(url), FETCH_PATH);

    resp_buf_t resp = {0};
    int rc = http_json_with_retries(url, HTTP_METHOD_GET, auth_header, NULL,
                                    &resp, NULL, false);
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

int vm_api_wake_vm(const char *access_token, const char *vm_id, long *retry_after_s) {
    if (retry_after_s) *retry_after_s = -1;
    if (!access_token || !*access_token || !vm_id || !*vm_id) return VM_API_ERR_FAILED;
    if (budget_left_ms() < MIN_REQUEST_MS) {   // as every other call: none starts past the caller's budget
        ESP_LOGW(TAG, "no time left in the caller's budget for a wake");
        return VM_API_ERR_FAILED;
    }

    char *auth_header = make_bearer(access_token);
    if (!auth_header) return VM_API_ERR_FAILED;
    // Only the id: the wake's optional attribution fields are the Muse app's.
    char *body = NULL;
    cJSON *root = cJSON_CreateObject();
    if (root && cJSON_AddStringToObject(root, "vm_id", vm_id)) body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        ESP_LOGE(TAG, "wake body allocation failed");
        free_auth_header(auth_header);
        return VM_API_ERR_FAILED;
    }
    char url[320];
    make_api_url(url, sizeof(url), WAKE_PATH);

    resp_buf_t resp = {0};
    int status = 0;
    int rc = http_json_redirects(url, HTTP_METHOD_POST, auth_header, body, &resp, &status);
    free(resp.buf);
    free_auth_header(auth_header);
    cJSON_free(body);
    // The answer counts even when its body was then cut short (http_json() reports that as no answer): the wake
    // reads no body.
    if (rc == VM_API_ERR_FAILED && !status) status = resp.heard_status;
    if (rc == VM_API_ERR_FAILED && status >= 200 && status < 300) rc = 0;
    if (rc == 0) ESP_LOGI(TAG, "VM wake: HTTP %d", status);
    // A limit (429), or an outage that says when to come back (503 with a Retry-After that reads): the next wake
    // waits for it.
    long after = -1;
    if (rc == VM_API_ERR_FAILED && (status == 429 || status == 503)) {
        struct timeval tv;
        int64_t now_s = gettimeofday(&tv, NULL) == 0 && tv.tv_sec >= HTTP_DATE_AFTER ? (int64_t)tv.tv_sec : 0;
        after = resp.retry_after_delta >= 0 ? resp.retry_after_delta
                                            : vm_api_retry_after_s(resp.retry_after, resp.date_s, now_s);
    }
    if (rc == VM_API_ERR_FAILED && (status == 429 || (status == 503 && after >= 0))) {
        if (retry_after_s) *retry_after_s = after;
        return VM_API_ERR_LIMITED;
    }
    if (rc == VM_API_ERR_FAILED && status == 404) return VM_API_ERR_NOT_FOUND;
    return rc;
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
                                    &resp, &status, false);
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
                                    &resp, status_out, true);
    cJSON_free(body);
    if (rc != 0) return rc;
    // A 2xx is a rotation done: one whose pair can't be read is a pair lost.
    return parse_token_pair(&resp, out) == 0 ? 0 : VM_API_ERR_UNANSWERED;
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
