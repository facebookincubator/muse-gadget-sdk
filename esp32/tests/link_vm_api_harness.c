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

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_client.h"
#include "esp_random.h"
#include "freertos/task.h"
#include "muse_account_api.h"
#include "vm_api.h"
#include "vm_connect.h"

#define MAX_FAKE_RESPONSES 16
#define MAX_FAKE_REQUESTS 16

void *esp_crt_bundle_attach = NULL;

typedef struct {
    esp_err_t err;
    int status;
    const char *body;
    size_t split_at;
    const char *date;   // a Date header, or NULL
    const char *retry_after;   // a Retry-After header, or NULL
    const char *location;   // a 3xx's Location, or NULL
    bool before_headers;    // err comes before any answer: the status stays the last one
    int stall_ms;           // the server answers this late: past the client's timeout, it times out
} fake_response_t;

typedef struct {
    char url[256];
    esp_http_client_method_t method;
    char authorization[2300];
    char api_version[64];
    char content_type[64];
    char body[1024];
} recorded_request_t;

struct fake_esp_http_client {
    esp_http_client_config_t config;
    int status;
    const char *location;
    bool process_again;   // set_redirection was called
    int redirect_counter; // ESP-IDF's: the redirects set on this client
    recorded_request_t request;
};

// ESP-IDF's ESP_ERR_HTTP_MAX_REDIRECT, and its limit when the config sets none.
#define FAKE_ERR_HTTP_MAX_REDIRECT 0x7001
#define FAKE_DEFAULT_MAX_REDIRECT 10

static fake_response_t g_responses[MAX_FAKE_RESPONSES];
static int g_response_count;
static int g_response_index;
static recorded_request_t g_requests[MAX_FAKE_REQUESTS];
static int g_request_count;
static unsigned g_auth_fail_mask;   // bit n: the nth Authorization set fails
static unsigned g_auth_sets;
static int g_live_clients;
static int g_max_redirection_count;   // the last client's config
static int g_delays_ms[MAX_FAKE_REQUESTS];   // each vTaskDelay, in ms (pdMS_TO_TICKS is 1:1 here)
static int g_delay_count;
static uint32_t g_random;   // what esp_random() returns
static int64_t g_now_us;    // the clock: waits and stalls move it
static int g_timeouts_ms[MAX_FAKE_REQUESTS];   // each request's client timeout

int64_t esp_timer_get_time(void) {
    return g_now_us;
}

void vTaskDelay(int ticks) {
    if (g_delay_count < MAX_FAKE_REQUESTS) g_delays_ms[g_delay_count] = ticks;
    g_delay_count++;
    g_now_us += (int64_t)ticks * 1000;
}

uint32_t esp_random(void) {
    return g_random;
}

static void fail_at(const char *file, int line, const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "%s:%d: ", file, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

#define CHECK(cond, ...) \
    do { \
        if (!(cond)) fail_at(__FILE__, __LINE__, __VA_ARGS__); \
    } while (0)

static void copy_cstr(char *dst, size_t cap, const char *src) {
    int n = snprintf(dst, cap, "%s", src ? src : "");
    CHECK(n >= 0 && (size_t)n < cap, "string too long for fake buffer");
}

static void copy_bytes(char *dst, size_t cap, const char *src, int len) {
    CHECK(len >= 0, "negative body length");
    CHECK((size_t)len < cap, "body too long for fake buffer");
    if (len > 0) {
        memcpy(dst, src, (size_t)len);
    }
    dst[len] = '\0';
}

static void fake_reset(void) {
    memset(g_responses, 0, sizeof(g_responses));
    memset(g_requests, 0, sizeof(g_requests));
    g_response_count = 0;
    g_response_index = 0;
    g_request_count = 0;
    g_auth_fail_mask = 0;
    g_auth_sets = 0;
    g_live_clients = 0;
    memset(g_delays_ms, 0, sizeof(g_delays_ms));
    g_delay_count = 0;
    g_random = 0;
    memset(g_timeouts_ms, 0, sizeof(g_timeouts_ms));
    vm_api_budget_end();
}

esp_err_t esp_http_client_get_url(esp_http_client_handle_t client, char *url, int len) {
    snprintf(url, len, "%s", client->request.url);
    return ESP_OK;
}

// Points the client at the last response's Location, as ESP-IDF does. From an
// https URL it takes only an https:// one.
esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t client) {
    const char *to = client->location;
    if (!to) return ESP_FAIL;
    if (!strncmp(client->request.url, "https://", 8) && strncmp(to, "https://", 8)) return ESP_FAIL;
    copy_cstr(client->request.url, sizeof(client->request.url), to);
    client->process_again = true;
    client->redirect_counter++;
    return ESP_OK;
}

static void fake_queue_response_split(int status, const char *body, size_t split_at) {
    CHECK(g_response_count < MAX_FAKE_RESPONSES, "too many fake responses");
    g_responses[g_response_count++] = (fake_response_t){
        .err = ESP_OK,
        .status = status,
        .body = body,
        .split_at = split_at,
    };
}

static void fake_queue_response(int status, const char *body) {
    fake_queue_response_split(status, body, 3);
}

static void fake_queue_redirect(int status, const char *location) {
    fake_queue_response(status, "<html>Moved</html>");
    g_responses[g_response_count - 1].location = location;
}

static void fake_queue_error(esp_err_t err, int status) {
    CHECK(g_response_count < MAX_FAKE_RESPONSES, "too many fake responses");
    g_responses[g_response_count++] = (fake_response_t){
        .err = err,
        .status = status,
        .body = NULL,
        .split_at = 0,
    };
}

static void fake_queue_connect_failure(void) {
    fake_queue_error(ESP_ERR_HTTP_CONNECT, 0);   // as ESP-IDF fails a connect, TLS handshake or proxy tunnel
    g_responses[g_response_count - 1].before_headers = true;
}

// The request went whole, and no answer came: a read timed out (ESP-IDF's EAGAIN) or the server closed.
static void fake_queue_no_answer(esp_err_t err) {
    fake_queue_error(err, 0);
    g_responses[g_response_count - 1].before_headers = true;
}

static void emit_body(struct fake_esp_http_client *client, const char *body,
                      size_t offset, size_t len) {
    if (len == 0 || !client->config.event_handler) return;
    esp_http_client_event_t event = {
        .event_id = HTTP_EVENT_ON_DATA,
        .user_data = client->config.user_data,
        .data = (void *)(body + offset),
        .data_len = (int)len,
    };
    CHECK(client->config.event_handler(&event) == ESP_OK, "event handler failed");
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config) {
    CHECK(config != NULL, "config is required");
    struct fake_esp_http_client *client = calloc(1, sizeof(*client));
    CHECK(client != NULL, "calloc client failed");
    client->config = *config;
    g_max_redirection_count = config->max_redirection_count;
    copy_cstr(client->request.url, sizeof(client->request.url), config->url);
    client->request.method = config->method;
    g_live_clients++;
    return client;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t client,
                                     const char *key, const char *value) {
    CHECK(client != NULL, "client is required");
    if (strcmp(key, "Authorization") == 0) {
        // ESP-IDF copies the value; that allocation can fail.
        unsigned n = g_auth_sets++;
        if (n < 32 && (g_auth_fail_mask >> n) & 1u) return ESP_FAIL;
        copy_cstr(client->request.authorization, sizeof(client->request.authorization), value);
    } else if (strcmp(key, "X-API-Version") == 0) {
        copy_cstr(client->request.api_version, sizeof(client->request.api_version), value);
    } else if (strcmp(key, "Content-Type") == 0) {
        copy_cstr(client->request.content_type, sizeof(client->request.content_type), value);
    }
    return ESP_OK;
}

esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t client,
                                         const char *data, int len) {
    CHECK(client != NULL, "client is required");
    copy_bytes(client->request.body, sizeof(client->request.body), data, len);
    return ESP_OK;
}

// One request, then another for each redirect set while it runs (from the
// REDIRECT event), as ESP-IDF's perform loop does.
esp_err_t esp_http_client_perform(esp_http_client_handle_t client) {
    CHECK(client != NULL, "client is required");
    do {
        CHECK(g_response_index < g_response_count, "unexpected HTTP request");
        CHECK(g_request_count < MAX_FAKE_REQUESTS, "too many fake requests");
        client->process_again = false;
        fake_response_t response = g_responses[g_response_index++];
        g_timeouts_ms[g_request_count] = client->config.timeout_ms;
        g_requests[g_request_count++] = client->request;
        client->location = response.location;
        if (response.stall_ms > client->config.timeout_ms) {
            g_now_us += (int64_t)client->config.timeout_ms * 1000;
            return ESP_FAIL;   // timed out before any answer
        }
        g_now_us += (int64_t)response.stall_ms * 1000;
        if (response.before_headers) {
            return response.err;   // ESP-IDF keeps the previous status
        }
        client->status = response.status;
        if (client->config.event_handler) {   // as ESP-IDF does once the status line is parsed
            esp_http_client_event_t event = {
                .event_id = HTTP_EVENT_ON_STATUS_CODE, .user_data = client->config.user_data, .client = client,
            };
            CHECK(client->config.event_handler(&event) == ESP_OK, "status handler failed");
        }

        if (response.date && client->config.event_handler) {
            esp_http_client_event_t event = {
                .event_id = HTTP_EVENT_ON_HEADER, .user_data = client->config.user_data,
                .header_key = "Date", .header_value = response.date, .client = client,
            };
            CHECK(client->config.event_handler(&event) == ESP_OK, "header handler failed");
        }
        if (response.retry_after && client->config.event_handler) {
            esp_http_client_event_t event = {
                .event_id = HTTP_EVENT_ON_HEADER, .user_data = client->config.user_data,
                .header_key = "Retry-After", .header_value = response.retry_after, .client = client,
            };
            CHECK(client->config.event_handler(&event) == ESP_OK, "header handler failed");
        }
        if (response.location) {
            // Past its own limit (counting the redirects set on this client)
            // ESP-IDF fails the request instead of reporting the 3xx.
            int limit = client->config.max_redirection_count ? client->config.max_redirection_count
                                                             : FAKE_DEFAULT_MAX_REDIRECT;
            if (client->redirect_counter >= limit) return FAKE_ERR_HTTP_MAX_REDIRECT;
            // With disable_auto_redirect ESP-IDF only reports the 3xx, ignoring
            // the handler's return value, then reads its body.
            CHECK(client->config.disable_auto_redirect, "automatic redirects aren't modelled");
            esp_http_client_event_t event = {
                .event_id = HTTP_EVENT_REDIRECT, .client = client,
                .user_data = client->config.user_data,
            };
            client->config.event_handler(&event);
        }
        if (response.err != ESP_OK) {   // after the headers, as a cut-short body
            return response.err;
        }
        if (response.body) {
            size_t len = strlen(response.body);
            if (response.split_at > 0 && response.split_at < len) {
                emit_body(client, response.body, 0, response.split_at);
                emit_body(client, response.body, response.split_at, len - response.split_at);
            } else {
                emit_body(client, response.body, 0, len);
            }
        }
    } while (client->process_again);
    return ESP_OK;
}

int esp_http_client_get_status_code(esp_http_client_handle_t client) {
    CHECK(client != NULL, "client is required");
    return client->status;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t client) {
    g_live_clients--;
    free(client);
    return ESP_OK;
}

const char *esp_err_to_name(esp_err_t err) {
    return err == ESP_OK ? "ESP_OK" : "ESP_FAIL";
}

static void expect_token_pair(const vm_device_tokens_t *tokens,
                              const char *access, const char *refresh) {
    CHECK(tokens->access_token != NULL, "missing access token");
    CHECK(tokens->refresh_token != NULL, "missing refresh token");
    CHECK(strcmp(tokens->access_token, access) == 0, "access token mismatch");
    CHECK(strcmp(tokens->refresh_token, refresh) == 0, "refresh token mismatch");
}

static void expect_empty_tokens(const vm_device_tokens_t *tokens) {
    CHECK(tokens->access_token == NULL, "access token should be NULL");
    CHECK(tokens->refresh_token == NULL, "refresh token should be NULL");
}

static void expect_url(const recorded_request_t *request, const char *suffix) {
    const char *base = "https://api.muse.ai";
    char expected[256];
    snprintf(expected, sizeof(expected), "%s%s", base, suffix);
    CHECK(strcmp(request->url, expected) == 0, "unexpected url: %s", request->url);
}

static void test_mint_success_uses_headers_and_escaped_body(void) {
    vm_device_tokens_t tokens = {0};
    fake_queue_response(200, "{\"access_token\":\"new-a\",\"refresh_token\":\"new-r\"}");

    int rc = vm_api_mint_device_token("old-token", "link\"id\\one", &tokens);

    CHECK(rc == 0, "mint rc=%d", rc);
    expect_token_pair(&tokens, "new-a", "new-r");
    CHECK(g_request_count == 1, "request count=%d", g_request_count);
    expect_url(&g_requests[0], "/device_token/mint");
    CHECK(g_requests[0].method == HTTP_METHOD_POST, "mint should POST");
    CHECK(strcmp(g_requests[0].authorization, "Bearer old-token") == 0,
          "unexpected Authorization: %s", g_requests[0].authorization);
    CHECK(strcmp(g_requests[0].api_version, "1.0.0") == 0, "missing API version");
    CHECK(strcmp(g_requests[0].content_type, "application/json") == 0,
          "missing JSON content type");
    CHECK(strcmp(g_requests[0].body, "{\"device_id\":\"link\\\"id\\\\one\"}") == 0,
          "device body was not JSON escaped: %s", g_requests[0].body);

    vm_device_tokens_free(&tokens);
    expect_empty_tokens(&tokens);
    vm_device_tokens_free(&tokens);
}

static void test_mint_bad_inputs_do_not_send_http(void) {
    vm_device_tokens_t tokens = {0};

    CHECK(vm_api_mint_device_token(NULL, "id", &tokens) == VM_API_ERR_FAILED,
          "NULL access token should fail");
    CHECK(vm_api_mint_device_token("", "id", &tokens) == VM_API_ERR_FAILED,
          "empty access token should fail");
    CHECK(vm_api_mint_device_token("token", NULL, &tokens) == VM_API_ERR_FAILED,
          "NULL device id should fail");
    CHECK(vm_api_mint_device_token("token", "", &tokens) == VM_API_ERR_FAILED,
          "empty device id should fail");
    CHECK(vm_api_mint_device_token("token", "id", NULL) == VM_API_ERR_FAILED,
          "NULL out should fail");
    CHECK(g_request_count == 0, "bad inputs should not send HTTP");
}

static void test_oversized_authorization_does_not_send_http(void) {
    char long_token[2100];
    memset(long_token, 'a', sizeof(long_token) - 1);
    long_token[sizeof(long_token) - 1] = '\0';
    vm_device_tokens_t tokens = {0};

    CHECK(vm_api_mint_device_token(long_token, "id", &tokens) == VM_API_ERR_FAILED,
          "oversized token should fail");
    CHECK(g_request_count == 0, "oversized token should not send HTTP");
    expect_empty_tokens(&tokens);
}

// The header is built on the heap now; the limit is still the old 2 KB buffer:
// "Bearer " plus the token, terminator included.
static void test_authorization_limit_is_unchanged(void) {
    static const size_t prefix = sizeof("Bearer ") - 1;
    char token[2048];
    size_t longest = 2048 - 1 - prefix;
    memset(token, 'a', longest);
    token[longest] = '\0';
    vm_device_tokens_t tokens = {0};

    fake_queue_response(200, "{\"access_token\":\"a\",\"refresh_token\":\"r\"}");
    CHECK(vm_api_mint_device_token(token, "id", &tokens) == 0, "the longest token should be sent");
    CHECK(g_request_count == 1, "request count=%d", g_request_count);
    CHECK(strlen(g_requests[0].authorization) == 2047
          && !strncmp(g_requests[0].authorization, "Bearer aaa", 10),
          "unexpected Authorization length %zu", strlen(g_requests[0].authorization));
    vm_device_tokens_free(&tokens);

    fake_reset();
    token[longest] = 'a';
    token[longest + 1] = '\0';
    CHECK(vm_api_mint_device_token(token, "id", &tokens) == VM_API_ERR_FAILED,
          "one byte over the limit should fail");
    CHECK(g_request_count == 0, "an over-long token should not send HTTP");
    expect_empty_tokens(&tokens);
}

static void expect_mint_response_failure(const char *body) {
    fake_reset();
    fake_queue_response(200, body);
    vm_device_tokens_t tokens = {0};
    int rc = vm_api_mint_device_token("token", "id", &tokens);
    CHECK(rc == VM_API_ERR_FAILED, "mint should fail for body: %s", body);
    CHECK(g_request_count == 1, "mint failure should send one request");
    expect_empty_tokens(&tokens);
    vm_device_tokens_free(&tokens);
}

static void test_mint_rejects_malformed_or_partial_token_responses(void) {
    expect_mint_response_failure("{\"access_token\":\"a\"}");
    expect_mint_response_failure("{\"access_token\":\"a\",\"refresh_token\":\"\"}");
    expect_mint_response_failure("{\"access_token\":\"\",\"refresh_token\":\"r\"}");
    expect_mint_response_failure("[]");
    expect_mint_response_failure("not json");
}

static void test_mint_auth_failure_is_not_retried(void) {
    vm_device_tokens_t tokens = {0};
    fake_queue_response(401, "");

    int rc = vm_api_mint_device_token("token", "id", &tokens);

    CHECK(rc == VM_API_ERR_REVOKED, "mint 401 rc=%d", rc);
    CHECK(g_request_count == 1, "auth failure should not retry");
    expect_empty_tokens(&tokens);

    fake_reset();
    fake_queue_response(403, "");
    rc = vm_api_mint_device_token("token", "id", &tokens);
    CHECK(rc == VM_API_ERR_AUTH, "mint 403 rc=%d", rc);
    CHECK(g_request_count == 1, "auth failure should not retry");
    expect_empty_tokens(&tokens);
}

// A request that goes out without its Authorization header gets a 401, which on
// mint or refresh reads as a revoked token and unpairs the device. When the
// header can't be set, nothing is sent and the failure is transient.
static void test_authorization_header_failure_sends_nothing(void) {
    vm_device_tokens_t tokens = {0};
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    muse_account_vm_t vm = {0};
    g_auth_fail_mask = ~0u;
    for (int i = 0; i < MAX_FAKE_RESPONSES; i++) fake_queue_response(401, "");

    CHECK(vm_api_mint_device_token("token", "id", &tokens) == VM_API_ERR_FAILED, "mint");
    CHECK(vm_api_refresh_device_token("a", "r", "id", &tokens, NULL) == VM_API_ERR_FAILED, "refresh");
    CHECK(vm_api_refresh_device_token(NULL, "r", "id", &tokens, NULL) == VM_API_ERR_FAILED,
          "refresh token leg");
    CHECK(vm_api_fetch_vms("access", vms, VM_API_MAX_VMS) == VM_API_ERR_FAILED, "fetch_vms");
    CHECK(muse_account_api_find_vm("access", "", &vm) == MUSE_ACCOUNT_API_FAILED, "Muse account lookup");
    CHECK(g_request_count == 0, "%d requests sent without Authorization", g_request_count);
    CHECK(g_live_clients == 0, "%d clients not cleaned up", g_live_clients);
    expect_empty_tokens(&tokens);

    fake_reset();
    g_auth_fail_mask = 1u;
    fake_queue_response(200, "{\"access_token\":\"a\",\"refresh_token\":\"r\"}");
    CHECK(vm_api_mint_device_token("token", "id", &tokens) == 0, "the retry should mint");
    CHECK(g_request_count == 1 && !strcmp(g_requests[0].authorization, "Bearer token"),
          "the retry should carry the header");
    expect_token_pair(&tokens, "a", "r");
    vm_device_tokens_free(&tokens);
}

// A redirect within the origin is followed with the header and the body, and
// the 3xx's own body doesn't end up in front of the answer.
static void test_redirect_within_the_origin_is_followed(void) {
    vm_device_tokens_t tokens = {0};
    fake_queue_redirect(307, "https://api.muse.ai/device_token/mint/v2");
    fake_queue_response(200, "{\"access_token\":\"a\",\"refresh_token\":\"r\"}");
    CHECK(vm_api_mint_device_token("token", "id", &tokens) == 0, "the redirect should be followed");
    CHECK(g_request_count == 2, "request count=%d", g_request_count);
    expect_url(&g_requests[1], "/device_token/mint/v2");
    CHECK(!strcmp(g_requests[1].authorization, "Bearer token") && !strcmp(g_requests[1].body, g_requests[0].body),
          "the redirect should carry the header and the body");
    expect_token_pair(&tokens, "a", "r");
    vm_device_tokens_free(&tokens);

    fake_reset();
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_redirect(308, "https://api.muse.ai/v2/fetch_vms");
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1 && g_request_count == 2, "count=%d requests=%d", count, g_request_count);
    expect_url(&g_requests[1], "/v2/fetch_vms");
    CHECK(!strcmp(g_requests[1].authorization, "Bearer access"), "the redirect should carry the header");
    vm_list_free(vms, count);

    // Five hops at most, and the sixth 3xx isn't retried (nor ended by
    // ESP-IDF's own limit, which would be retried as a failed request).
    fake_reset();
    for (int i = 0; i < 6; i++) fake_queue_redirect(307, "https://api.muse.ai/device_token/mint");
    CHECK(vm_api_mint_device_token("token", "id", &tokens) == VM_API_ERR_FAILED, "a redirect loop should fail");
    CHECK(g_request_count == 6, "request count=%d", g_request_count);
    CHECK(g_max_redirection_count == 6, "ESP-IDF's limit should be one past ours, not %d", g_max_redirection_count);

    // A 3xx whose body is cut short isn't followed or retried.
    fake_reset();
    fake_queue_redirect(303, "https://api.muse.ai/device_token/refresh/v2");
    g_responses[0].err = ESP_FAIL;
    CHECK(vm_api_refresh_device_token(NULL, "r", "id", &tokens, NULL) == VM_API_ERR_FAILED, "cut-short 303");
    CHECK(g_request_count == 1, "cut-short 303: %d requests", g_request_count);

    // The redirected request failing before any answer is a transport failure,
    // whatever status the 3xx left behind: retried from the start.
    fake_reset();
    fake_queue_redirect(307, "https://api.muse.ai/device_token/mint/v2");
    fake_queue_connect_failure();
    fake_queue_response(200, "{\"access_token\":\"a\",\"refresh_token\":\"r\"}");
    CHECK(vm_api_mint_device_token("token", "id", &tokens) == 0, "a failed redirect hop should be retried");
    CHECK(g_request_count == 3, "request count=%d", g_request_count);
    expect_url(&g_requests[2], "/device_token/mint");
    expect_token_pair(&tokens, "a", "r");
    vm_device_tokens_free(&tokens);
}

// A redirect to another origin is refused before anything goes there: not the
// token, the device id or the SDK token. Nothing reads as revoked and nothing
// is retried.
static void test_redirect_to_another_origin_is_refused(void) {
    static const char *targets[] = {
        "https://elsewhere.example/device_token/mint",
        "https://api.muse.ai:8443/device_token/mint",
        "http://api.muse.ai/device_token/mint",
    };
    vm_device_tokens_t tokens = {0};
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    muse_account_vm_t vm = {0};
    vm_api_set_sdk_token("mgst_token");
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
        fake_reset();
        for (int j = 0; j < 5; j++) fake_queue_redirect(307, targets[i]);
        CHECK(vm_api_mint_device_token("token", "id", &tokens) == VM_API_ERR_FAILED, "mint: %s", targets[i]);
        CHECK(vm_api_refresh_device_token("a", "r", "id", &tokens, NULL) == VM_API_ERR_FAILED,
              "refresh: %s", targets[i]);
        CHECK(vm_api_refresh_device_token(NULL, "r", "id", &tokens, NULL) == VM_API_ERR_FAILED,
              "refresh token leg: %s", targets[i]);
        CHECK(vm_api_fetch_vms("access", vms, VM_API_MAX_VMS) == VM_API_ERR_FAILED, "fetch_vms: %s", targets[i]);
        CHECK(muse_account_api_find_vm("access", "", &vm) == MUSE_ACCOUNT_API_FAILED,
              "Muse account lookup: %s", targets[i]);
        CHECK(g_request_count == 5, "%s: %d requests", targets[i], g_request_count);
        for (int j = 0; j < g_request_count; j++) {
            CHECK(!strncmp(g_requests[j].url, "https://api.muse.ai/", 20), "sent to %s", g_requests[j].url);
        }
        CHECK(g_live_clients == 0, "%d clients not cleaned up", g_live_clients);
        expect_empty_tokens(&tokens);
    }
    vm_api_set_sdk_token(NULL);
}

static void test_refresh_success_via_access_token(void) {
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_queue_response(200, "{\"access_token\":\"new-a\",\"refresh_token\":\"new-r\"}");

    int rc = vm_api_refresh_device_token("old-a", "old-r", "link-123", &tokens, &method);

    CHECK(rc == 0, "refresh rc=%d", rc);
    CHECK(method == VM_TOKEN_REFRESH_ACCESS_TOKEN, "method=%d", method);
    expect_token_pair(&tokens, "new-a", "new-r");
    CHECK(g_request_count == 1, "request count=%d", g_request_count);
    expect_url(&g_requests[0], "/device_token/refresh");
    CHECK(strcmp(g_requests[0].authorization, "Bearer old-a") == 0,
          "unexpected access refresh auth: %s", g_requests[0].authorization);
    CHECK(strcmp(g_requests[0].body, "{\"device_id\":\"link-123\"}") == 0,
          "unexpected refresh body: %s", g_requests[0].body);

    vm_device_tokens_free(&tokens);
}

// The server's clock: a strict IMF-fixdate Date header, at 2024 or later.
// The token service takes a refresh token as its request arrives and takes it once more, never twice, so a
// refresh that may have reached it is never sent again within a call: each one it takes is a rotation, and a
// second answer lost would leave the device two behind (unpaired). Only a failure that proves it unused goes
// again: connecting or writing the request failed, or a 408, 429 or 503.
static void test_a_refresh_that_may_have_been_used_is_never_sent_again(void) {
    static const char pair[] = "{\"access_token\":\"new-a\",\"refresh_token\":\"new-r\"}";
    static const char *const used[] = {
        "a read that timed out", "a closed connection", "no answer in time", "a 500", "a 502", "a 504",
        "a 200 cut short", "a 200 without a pair",
    };
    for (size_t i = 0; i < sizeof(used) / sizeof(used[0]); i++) {
        fake_reset();
        switch (i) {
        case 0: fake_queue_no_answer(ESP_ERR_HTTP_EAGAIN); break;
        case 1: fake_queue_no_answer(ESP_ERR_HTTP_CONNECTION_CLOSED); break;
        case 2: fake_queue_response(200, pair); g_responses[g_response_count - 1].stall_ms = 60000; break;
        case 3: fake_queue_response(500, ""); break;
        case 4: fake_queue_response(502, ""); break;
        case 5: fake_queue_response(504, ""); break;
        case 6: fake_queue_error(ESP_ERR_HTTP_INCOMPLETE_DATA, 200);
                g_responses[g_response_count - 1].body = "{\"access_token\":\"new-a\",\"refr"; break;
        default: fake_queue_response(200, "{\"ok\":true}"); break;
        }
        fake_queue_response(200, pair);   // what a second request would get: it must never go
        vm_device_tokens_t tokens = {0};
        vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
        int rc = vm_api_refresh_device_token(NULL, "refresh", "gadget-000001", &tokens, &method);
        CHECK(rc == VM_API_ERR_UNANSWERED, "%s: rc=%d", used[i], rc);
        CHECK(g_request_count == 1, "%s: sent again (%d requests)", used[i], g_request_count);
        CHECK(g_delay_count == 0, "%s: waited to send again", used[i]);
        expect_empty_tokens(&tokens);
    }

    // Never reached it whole, or answered unused: sent again, as before.
    for (int i = 0; i < 5; i++) {
        fake_reset();
        if (i == 0) fake_queue_connect_failure();
        if (i == 1) fake_queue_no_answer(ESP_ERR_HTTP_WRITE_DATA);
        if (i == 2) fake_queue_response(408, "");
        if (i == 3) fake_queue_response(429, "");
        if (i == 4) fake_queue_response(503, "{\"type\":\"deviceSessionUnavailable\"}");
        fake_queue_response(200, pair);
        vm_device_tokens_t tokens = {0};
        vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
        int rc = vm_api_refresh_device_token(NULL, "refresh", "gadget-000001", &tokens, &method);
        CHECK(rc == 0 && g_request_count == 2, "unused %d: rc=%d requests=%d", i, rc, g_request_count);
        expect_token_pair(&tokens, "new-a", "new-r");
        vm_device_tokens_free(&tokens);
    }

    // A refusal stays a refusal, and a 4xx is final, as before.
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_reset();
    fake_queue_response(401, "");
    CHECK(vm_api_refresh_device_token(NULL, "refresh", "gadget-000001", &tokens, &method) == VM_API_ERR_REVOKED,
          "401");
    fake_reset();
    fake_queue_response(400, "");
    CHECK(vm_api_refresh_device_token(NULL, "refresh", "gadget-000001", &tokens, &method) == VM_API_ERR_FAILED
          && g_request_count == 1, "400");
    expect_empty_tokens(&tokens);

    // The VM list is a read: it still goes again after any transport failure.
    fake_reset();
    fake_queue_no_answer(ESP_ERR_HTTP_EAGAIN);
    fake_queue_response(502, "");
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1 && g_request_count == 3, "fetch: count=%d requests=%d", count, g_request_count);
    vm_list_free(vms, count);
}

static void test_http_date(void) {
    CHECK(vm_api_parse_http_date("Thu, 05 Nov 2026 09:40:00 GMT") == 1793871600, "a date");
    CHECK(vm_api_parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT") == 784111777, "RFC 7231's example");
    CHECK(vm_api_parse_http_date("Thu, 29 Feb 2024 00:00:00 GMT") == 1709164800, "a leap day");
    static const char *bad[] = {
        "Fri, 05 Nov 2026 09:40:00 GMT",    // the wrong weekday
        "Thu, 5 Nov 2026 09:40:00 GMT",     // one digit
        "Thursday, 05-Nov-26 09:40:00 GMT", // RFC 850
        "Thu Nov  5 09:40:00 2026",         // asctime
        "Thu, 05 Nov 2026 09:40:00 UTC",
        "Thu, 05 nov 2026 09:40:00 GMT",
        "Thu, 31 Nov 2026 09:40:00 GMT",
        "Wed, 29 Feb 2023 00:00:00 GMT",
        "Thu, 05 Nov 2026 24:00:00 GMT",
        "Thu, 05 Nov 2026 09:40:00 GMT ",
        "",
        NULL,
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(vm_api_parse_http_date(bad[i]) == 0, "bad %zu taken", i);
    }
    // A refresh carries it in server_date_s; before 2024 or malformed: none.
    static const struct { const char *date; int64_t want; } cases[] = {
        {"Thu, 05 Nov 2026 09:40:00 GMT", 1793871600},
        {"Sun, 06 Nov 1994 08:49:37 GMT", 0},
        {"Thu, 05 Nov 2026 09:40:00 UTC", 0},
        {NULL, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        vm_device_tokens_t tokens = {0};
        fake_reset();
        fake_queue_response(200, "{\"access_token\":\"a\",\"refresh_token\":\"r\",\"expires_in\":14400}");
        g_responses[g_response_count - 1].date = cases[i].date;
        int rc = vm_api_refresh_device_token("old-a", "old-r", "link-123", &tokens, NULL);
        CHECK(rc == 0 && tokens.server_date_s == cases[i].want && tokens.expires_in_s == 14400,
              "date case %zu: rc=%d server_date_s=%lld", i, rc, (long long)tokens.server_date_s);
        vm_device_tokens_free(&tokens);
        CHECK(tokens.server_date_s == 0, "freed");
    }
}

// The access token's lifetime: a refresh's expires_in, else none.
static void test_refresh_reads_expires_in(void) {
    static const struct { const char *body; int64_t want; } cases[] = {
        {"{\"access_token\":\"a\",\"refresh_token\":\"r\",\"expires_in\":14400}", 14400},
        {"{\"access_token\":\"a\",\"refresh_token\":\"r\"}", 0},
        {"{\"access_token\":\"a\",\"refresh_token\":\"r\",\"expires_in\":\"14400\"}", 0},
        {"{\"access_token\":\"a\",\"refresh_token\":\"r\",\"expires_in\":-5}", 0},
        {"{\"access_token\":\"a\",\"refresh_token\":\"r\",\"expires_in\":1.5}", 0},
        {"{\"access_token\":\"a\",\"refresh_token\":\"r\",\"expires_in\":1e12}", 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        vm_device_tokens_t tokens = {0};
        fake_reset();
        fake_queue_response(200, cases[i].body);
        int rc = vm_api_refresh_device_token("old-a", "old-r", "link-123", &tokens, NULL);
        CHECK(rc == 0 && tokens.expires_in_s == cases[i].want, "case %zu: rc=%d expires_in_s=%lld", i, rc,
              (long long)tokens.expires_in_s);
        vm_device_tokens_free(&tokens);
        CHECK(tokens.expires_in_s == 0, "freed");
    }
}

static void test_refresh_and_mint_carry_sdk_token(void) {
    vm_device_tokens_t tokens = {0};
    vm_api_set_sdk_token("mgst_token");
    fake_queue_response(200, "{\"access_token\":\"new-a\",\"refresh_token\":\"new-r\"}");
    int rc = vm_api_refresh_device_token("old-a", "old-r", "link-123", &tokens, NULL);
    CHECK(rc == 0, "refresh rc=%d", rc);
    CHECK(strcmp(g_requests[0].body,
                 "{\"device_id\":\"link-123\",\"sdk_token\":\"mgst_token\"}") == 0,
          "unexpected refresh body: %s", g_requests[0].body);
    vm_device_tokens_free(&tokens);

    fake_reset();
    fake_queue_response(200, "{\"access_token\":\"new-a\",\"refresh_token\":\"new-r\"}");
    rc = vm_api_mint_device_token("token", "link-123", &tokens);
    CHECK(rc == 0, "mint rc=%d", rc);
    CHECK(strcmp(g_requests[0].body,
                 "{\"device_id\":\"link-123\",\"sdk_token\":\"mgst_token\"}") == 0,
          "unexpected mint body: %s", g_requests[0].body);
    vm_device_tokens_free(&tokens);
    vm_api_set_sdk_token(NULL);
}

static void test_refresh_falls_back_to_refresh_token_on_401(void) {
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_queue_response(401, "");
    fake_queue_response(200, "{\"access_token\":\"fallback-a\",\"refresh_token\":\"fallback-r\"}");

    int rc = vm_api_refresh_device_token("expired-a", "valid-r", "link-123",
                                         &tokens, &method);

    CHECK(rc == 0, "refresh fallback rc=%d", rc);
    CHECK(method == VM_TOKEN_REFRESH_REFRESH_TOKEN, "method=%d", method);
    expect_token_pair(&tokens, "fallback-a", "fallback-r");
    CHECK(g_request_count == 2, "fallback request count=%d", g_request_count);
    CHECK(strcmp(g_requests[0].authorization, "Bearer expired-a") == 0,
          "first auth mismatch");
    CHECK(strcmp(g_requests[1].authorization, "Bearer hatch_refresh:valid-r") == 0,
          "fallback auth mismatch: %s", g_requests[1].authorization);

    vm_device_tokens_free(&tokens);
}

static void test_refresh_does_not_fallback_on_403(void) {
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_queue_response(403, "");

    int rc = vm_api_refresh_device_token("rejected-a", "valid-r", "link-123",
                                         &tokens, &method);

    CHECK(rc == VM_API_ERR_AUTH, "403 refresh rc=%d", rc);
    CHECK(method == VM_TOKEN_REFRESH_NONE, "method should remain none");
    CHECK(g_request_count == 1, "403 should not use refresh fallback");
    expect_empty_tokens(&tokens);
}

static void test_refresh_no_fallback_without_refresh_token(void) {
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_queue_response(401, "");

    int rc = vm_api_refresh_device_token("expired-a", "", "link-123", &tokens, &method);

    CHECK(rc == VM_API_ERR_REVOKED, "refresh rc=%d", rc);
    CHECK(method == VM_TOKEN_REFRESH_NONE, "method should remain none");
    CHECK(g_request_count == 1, "missing refresh token should not fallback");
    expect_empty_tokens(&tokens);
}

static void test_refresh_fallback_auth_failure_leaves_output_empty(void) {
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_queue_response(401, "");
    fake_queue_response(401, "");

    int rc = vm_api_refresh_device_token("expired-a", "expired-r", "link-123",
                                         &tokens, &method);

    CHECK(rc == VM_API_ERR_REVOKED, "refresh rc=%d", rc);
    CHECK(method == VM_TOKEN_REFRESH_NONE, "method should remain none");
    CHECK(g_request_count == 2, "expected access + fallback attempts");
    expect_empty_tokens(&tokens);
}

// Only the leg that answered last decides: a 403 on the refresh token is
// VM_API_ERR_AUTH even after a 401 on the access token, and a 401 on the
// refresh token alone (access leg skipped) is VM_API_ERR_REVOKED.
static void test_refresh_401_and_403_on_the_refresh_leg(void) {
    vm_device_tokens_t tokens = {0};
    fake_queue_response(401, "");
    fake_queue_response(403, "");
    int rc = vm_api_refresh_device_token("expired-a", "refused-r", "link-123",
                                         &tokens, NULL);
    CHECK(rc == VM_API_ERR_AUTH, "refresh-leg 403 rc=%d", rc);
    CHECK(g_request_count == 2, "expected access + fallback attempts");
    expect_empty_tokens(&tokens);

    fake_reset();
    fake_queue_response(401, "");
    rc = vm_api_refresh_device_token(NULL, "revoked-r", "link-123", &tokens, NULL);
    CHECK(rc == VM_API_ERR_REVOKED, "refresh-leg 401 rc=%d", rc);
    CHECK(g_request_count == 1, "expected the refresh leg only");
    expect_empty_tokens(&tokens);
}

static void test_refresh_fallback_400_is_not_retried(void) {
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_queue_response(401, "");
    fake_queue_response(400, "{\"error\":\"invalid refresh token\"}");

    int rc = vm_api_refresh_device_token("expired-a", "rejected-r", "link-123",
                                         &tokens, &method);

    CHECK(rc == VM_API_ERR_FAILED, "refresh rc=%d", rc);
    CHECK(method == VM_TOKEN_REFRESH_NONE, "method should remain none");
    CHECK(g_request_count == 2, "HTTP 400 should not retry, requests=%d",
          g_request_count);
    expect_empty_tokens(&tokens);
}

static void test_refresh_bad_inputs_do_not_send_http(void) {
    vm_device_tokens_t tokens = {0};

    // NULL/empty access_token is not a bad input: vm_api.h documents it as
    // "skip the access-token leg", for callers whose access token was just
    // refused. Those cases go straight to the refresh leg and are covered by
    // test_refresh_skips_access_leg_when_asked below.
    CHECK(vm_api_refresh_device_token("a", "r", NULL, &tokens, NULL) == VM_API_ERR_FAILED,
          "NULL device id should fail");
    CHECK(vm_api_refresh_device_token("a", "r", "", &tokens, NULL) == VM_API_ERR_FAILED,
          "empty device id should fail");
    CHECK(vm_api_refresh_device_token("a", "r", "id", NULL, NULL) == VM_API_ERR_FAILED,
          "NULL out should fail");
    CHECK(g_request_count == 0, "bad refresh inputs should not send HTTP");
}

static void test_refresh_skips_access_leg_when_asked(void) {
    // Passing NULL (or "") for access_token means the caller already had it
    // refused; re-presenting it can mint a token that is dead on arrival, so
    // vm_api goes straight to the refresh leg.
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_queue_response(200, "{\"access_token\":\"new-a\",\"refresh_token\":\"new-r\"}");

    int rc = vm_api_refresh_device_token(NULL, "hatch_refresh:r", "link-123",
                                         &tokens, &method);

    CHECK(rc == 0, "skip-access refresh rc=%d", rc);
    CHECK(method == VM_TOKEN_REFRESH_REFRESH_TOKEN, "method=%d", (int)method);
    CHECK(g_request_count == 1, "should send exactly the refresh leg, sent %d",
          g_request_count);
    CHECK(strcmp(g_requests[0].authorization, "Bearer hatch_refresh:r") == 0,
          "refresh leg auth: %s", g_requests[0].authorization);
    vm_device_tokens_free(&tokens);
}

static void test_refresh_with_neither_credential_sends_no_http(void) {
    vm_device_tokens_t tokens = {0};
    CHECK(vm_api_refresh_device_token(NULL, NULL, "id", &tokens, NULL)
          == VM_API_ERR_FAILED, "no credential should fail");
    CHECK(vm_api_refresh_device_token("", "", "id", &tokens, NULL)
          == VM_API_ERR_FAILED, "empty credentials should fail");
    CHECK(g_request_count == 0, "no credential should not send HTTP");
}

static void test_refresh_without_access_uses_refresh_token_directly(void) {
    const char *access_values[] = {NULL, ""};
    for (unsigned i = 0; i < sizeof(access_values) / sizeof(*access_values); i++) {
        fake_reset();
        vm_device_tokens_t tokens = {0};
        vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
        fake_queue_response(200, "{\"access_token\":\"new-a\",\"refresh_token\":\"new-r\"}");
        CHECK(vm_api_refresh_device_token(access_values[i], "r", "id", &tokens, &method) == 0,
              "refresh-only request should succeed");
        CHECK(g_request_count == 1, "refresh-only request must skip the access leg");
        CHECK(strcmp(g_requests[0].authorization, "Bearer hatch_refresh:r") == 0,
              "refresh-only authorization mismatch");
        CHECK(method == VM_TOKEN_REFRESH_REFRESH_TOKEN, "refresh-only method mismatch");
        expect_token_pair(&tokens, "new-a", "new-r");
        vm_device_tokens_free(&tokens);
    }
}

static void test_fetch_vms_success_filters_entries_and_uses_helpers(void) {
    const char *body =
        "{\"vm_list\":["
        "{\"vm_ws_url\":\"wss://one\",\"vm_auth_token\":\"tok1\",\"vm_name\":\"one\",\"vm_id\":\"id-one\",\"default\":false},"
        "{\"vm_url\":\"wss://two\",\"vm_auth_token\":\"tok2\",\"default\":true},"
        "{\"vm_ws_url\":\"wss://missing-token\"},"
        "{\"vm_auth_token\":\"missing-url\"}"
        "]}";
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response_split(200, body, 5);

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);

    CHECK(count == 2, "VM count=%d", count);
    CHECK(g_request_count == 1, "fetch request count=%d", g_request_count);
    expect_url(&g_requests[0], "/fetch_vms");
    CHECK(g_requests[0].method == HTTP_METHOD_GET, "fetch should GET");
    CHECK(strcmp(g_requests[0].authorization, "Bearer access") == 0,
          "fetch auth mismatch: %s", g_requests[0].authorization);
    CHECK(strcmp(vms[0].vm_url, "wss://one") == 0, "first VM url mismatch");
    CHECK(strcmp(vms[0].vm_auth_token, "tok1") == 0, "first VM token mismatch");
    CHECK(strcmp(vms[0].vm_name, "one") == 0, "first VM name mismatch");
    CHECK(vms[0].vm_id != NULL && strcmp(vms[0].vm_id, "id-one") == 0,
          "first VM id mismatch");
    CHECK(!vms[0].is_default, "first VM should not be default");
    CHECK(strcmp(vms[1].vm_url, "wss://two") == 0, "second VM url mismatch");
    CHECK(strcmp(vms[1].vm_auth_token, "tok2") == 0, "second VM token mismatch");
    CHECK(strcmp(vms[1].vm_name, "") == 0, "missing VM name should become empty");
    CHECK(vms[1].vm_id == NULL, "missing VM id should be NULL");
    CHECK(vms[1].is_default, "second VM should be default");
    CHECK(vm_find_default(vms, count) == &vms[1], "default helper mismatch");
    CHECK(vm_find_by_url(vms, count, "wss://one") == &vms[0], "find by url mismatch");
    CHECK(vm_find_by_url(vms, count, "wss://missing") == NULL, "missing url found");

    vm_list_free(vms, count);
    CHECK(vms[0].vm_url == NULL && vms[0].vm_auth_token == NULL && vms[0].vm_name == NULL,
          "vm_list_free should clear first VM");
    CHECK(vms[0].vm_id == NULL, "vm_list_free should clear vm_id");
    vm_list_free(vms, count);
}

static void test_fetch_vms_respects_max(void) {
    const char *body =
        "{\"vm_list\":["
        "{\"vm_ws_url\":\"wss://one\",\"vm_auth_token\":\"tok1\"},"
        "{\"vm_ws_url\":\"wss://two\",\"vm_auth_token\":\"tok2\"}"
        "]}";
    vm_info_t vms[1] = {0};
    fake_queue_response(200, body);

    int count = vm_api_fetch_vms("access", vms, 1);

    CHECK(count == 1, "max=1 count=%d", count);
    CHECK(strcmp(vms[0].vm_url, "wss://one") == 0, "max first VM mismatch");
    vm_list_free(vms, count);
}

static void test_fetch_vms_auth_failure_is_not_retried(void) {
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(403, "");

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);

    CHECK(count == VM_API_ERR_AUTH, "fetch auth rc=%d", count);
    CHECK(g_request_count == 1, "auth fetch should not retry");
}

static void test_fetch_vms_retries_transient_failures_and_resets_response(void) {
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(500, "{\"error\":\"server\"}");
    fake_queue_error(ESP_FAIL, 400);
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);

    CHECK(count == 1, "retry fetch count=%d", count);
    CHECK(g_request_count == 3, "retry request count=%d", g_request_count);
    CHECK(strcmp(vms[0].vm_url, "wss://ok") == 0, "retry VM url mismatch");
    vm_list_free(vms, count);
}

// Each answer from the API is reported as its status comes in (the hook,
// vm_api_on_answer()): one whose body is then cut short included, none for a
// request that got no answer.
static int g_answers;
static void count_answer(void) { g_answers++; }
static void test_answers_are_reported_as_their_status_comes_in(void) {
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    vm_api_on_answer(count_answer);
    g_answers = 0;
    fake_queue_response(500, "{\"error\":\"server\"}");
    fake_queue_error(ESP_FAIL, 400);   // its body cut short
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1 && g_answers == 3, "answers reported=%d", g_answers);
    vm_list_free(vms, count);
    fake_reset();
    g_answers = 0;
    for (int i = 0; i < 4; i++) fake_queue_connect_failure();   // every attempt
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count < 0 && g_answers == 0, "no answer, none reported=%d", g_answers);
    vm_api_on_answer(NULL);
}

static void test_fetch_vms_retries_temporary_http_errors(void) {
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(408, "");
    fake_queue_response(429, "");
    fake_queue_response(503, "");
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);

    CHECK(count == 1, "retry fetch count=%d", count);
    CHECK(g_request_count == 4, "temporary HTTP retry count=%d", g_request_count);
    vm_list_free(vms, count);
}

// Each wait is its backoff plus a random part of its half, so devices that
// failed together spread out.
static void test_retry_waits_are_jittered(void) {
    static const struct { uint32_t random; int want[3]; } cases[] = {
        {0, {500, 1000, 2000}},          // never under the backoff
        {250, {750, 1250, 2250}},        // 250 % 251, % 501, % 1001
        {1000, {747, 1499, 3000}},       // 1000 % 251 = 247, % 501 = 499, % 1001 = 1000
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        fake_reset();
        g_random = cases[i].random;
        vm_info_t vms[VM_API_MAX_VMS] = {0};
        fake_queue_response(500, "");
        fake_queue_response(502, "");
        fake_queue_connect_failure();
        fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");

        int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);

        CHECK(count == 1, "case %zu: count=%d", i, count);
        CHECK(g_delay_count == 3, "case %zu: waits=%d", i, g_delay_count);
        for (int n = 0; n < 3; n++) {
            CHECK(g_delays_ms[n] == cases[i].want[n], "case %zu wait %d: %d ms, want %d", i, n,
                  g_delays_ms[n], cases[i].want[n]);
        }
        vm_list_free(vms, count);
    }
}

// A 429 or 503's Retry-After lengthens the wait, spread over the quarter
// after it; one that doesn't fit in the call's MAX_RETRY_WAIT_MS ends the
// retries, and any other status's is ignored.
static void test_retry_after_is_honored(void) {
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "3";
    fake_queue_response(503, "");
    g_responses[g_response_count - 1].retry_after = "0";   // none: the backoff
    fake_queue_response(500, "");
    g_responses[g_response_count - 1].retry_after = "9";   // not a 429 or 503
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);

    CHECK(count == 1, "count=%d", count);
    CHECK(g_delay_count == 3 && g_delays_ms[0] == 3000 && g_delays_ms[1] == 1000 && g_delays_ms[2] == 2000,
          "waits=%d: %d %d %d", g_delay_count, g_delays_ms[0], g_delays_ms[1], g_delays_ms[2]);
    vm_list_free(vms, count);

    fake_reset();
    vm_device_tokens_t tokens = {0};
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "11";
    CHECK(vm_api_mint_device_token("token", "id", &tokens) == VM_API_ERR_FAILED, "a long wait fails now");
    CHECK(g_request_count == 1 && g_delay_count == 0, "requests=%d waits=%d", g_request_count, g_delay_count);
    expect_empty_tokens(&tokens);

    fake_reset();
    fake_queue_response(503, "");
    g_responses[g_response_count - 1].retry_after = "10";   // the limit itself is waited out
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1 && g_delay_count == 1 && g_delays_ms[0] == 10000, "count=%d wait=%d", count, g_delays_ms[0]);
    vm_list_free(vms, count);

    // Devices told the same Retry-After spread out after it: over a second,
    // or a quarter of a longer one, and never past the call's budget.
    static const struct { const char *retry_after; uint32_t random; int want_ms; } spread[] = {
        {"2", 1500, 2499},    // 1500 % 1001
        {"8", 1500, 9500},    // 1500 % 2001
    };
    for (size_t i = 0; i < sizeof(spread) / sizeof(spread[0]); i++) {
        fake_reset();
        g_random = spread[i].random;
        fake_queue_response(429, "");
        g_responses[g_response_count - 1].retry_after = spread[i].retry_after;
        fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
        count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
        CHECK(count == 1 && g_delay_count == 1 && g_delays_ms[0] == spread[i].want_ms,
              "spread %zu: count=%d wait=%d", i, count, g_delays_ms[0]);
        vm_list_free(vms, count);
    }

    // A spread that doesn't fit the call's waits ends it: not cut to the limit,
    // where every device would come back together.
    fake_reset();
    g_random = 2250;
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "9";   // 9000 + 2250
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == VM_API_ERR_FAILED && g_request_count == 1 && g_delay_count == 0,
          "past the limit: count=%d requests=%d waits=%d", count, g_request_count, g_delay_count);

    // Nor is a later backoff cut to what is left: a 500 after a long
    // Retry-After isn't retried a millisecond later.
    fake_reset();
    g_random = 999;
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "9";   // 9000 + 999: 1 ms left
    fake_queue_response(500, "");                          // 1000 + 498 doesn't fit
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == VM_API_ERR_FAILED && g_request_count == 2 && g_delay_count == 1 && g_delays_ms[0] == 9999,
          "under the backoff: count=%d requests=%d waits=%d", count, g_request_count, g_delay_count);

    // A Retry-After under the backoff changes nothing: the backoff is waited.
    fake_reset();
    fake_queue_response(500, "");
    fake_queue_response(500, "");
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "1";
    fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1 && g_delay_count == 3 && g_delays_ms[2] == 2000, "short: count=%d wait=%d", count, g_delays_ms[2]);
    vm_list_free(vms, count);

    // The budget is the call's, not each wait's: a second Retry-After that no
    // longer fits ends it, and so does any failure once it is spent.
    fake_reset();
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "6";
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "6";
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == VM_API_ERR_FAILED && g_request_count == 2 && g_delay_count == 1 && g_delays_ms[0] == 6000,
          "budget: count=%d requests=%d waits=%d", count, g_request_count, g_delay_count);

    fake_reset();
    fake_queue_response(503, "");
    g_responses[g_response_count - 1].retry_after = "10";
    fake_queue_response(500, "");
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == VM_API_ERR_FAILED && g_request_count == 2 && g_delay_count == 1,
          "spent: count=%d requests=%d waits=%d", count, g_request_count, g_delay_count);

    CHECK(vm_api_parse_retry_after("120") == 120, "delta-seconds");
    CHECK(vm_api_parse_retry_after("999999999") == 86400, "capped at a day");
    static const char *const ignored[] = {NULL, "", "-1", "1.5", " 5", "5 ", "1234567890",
                                          "Wed, 21 Oct 2026 07:28:00 GMT"};
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        CHECK(vm_api_parse_retry_after(ignored[i]) == 0, "ignored %zu taken", i);
    }
}

// Under a caller's budget (vm_api_budget_begin(): device.list_vms), no request
// starts and no retry waits past it; a request in flight keeps its own
// timeout, so a refresh is never cut short after the server issued new tokens.
static void test_a_budget_bounds_requests_and_waits(void) {
    static const char ok[] = "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}";
    vm_info_t vms[VM_API_MAX_VMS] = {0};

    // A server that never answers: the request keeps its own timeout, and
    // with the budget spent nothing is retried.
    fake_queue_response(200, ok);
    g_responses[g_response_count - 1].stall_ms = 60000;
    vm_api_budget_begin(10000);
    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    vm_api_budget_end();
    CHECK(count == VM_API_ERR_FAILED && g_request_count == 1, "stall: count=%d requests=%d", count, g_request_count);
    CHECK(g_timeouts_ms[0] == 15000, "timeout %d ms", g_timeouts_ms[0]);

    // A wait must leave room for the request after it (2 s), so a
    // Retry-After that would fit the call's own waits ends it under the budget.
    fake_reset();
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "3";
    fake_queue_response(503, "");
    g_responses[g_response_count - 1].retry_after = "6";
    int64_t start = g_now_us;
    vm_api_budget_begin(10000);
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    vm_api_budget_end();
    CHECK(count == VM_API_ERR_FAILED && g_request_count == 2 && g_delay_count == 1 && g_delays_ms[0] == 3000,
          "budget: count=%d requests=%d waits=%d", count, g_request_count, g_delay_count);
    CHECK(g_now_us - start <= 10000 * 1000LL, "took %lld ms", (long long)((g_now_us - start) / 1000));

    // One that fits is waited.
    fake_reset();
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "3";
    fake_queue_response(503, "");
    g_responses[g_response_count - 1].retry_after = "4";
    fake_queue_response(200, ok);
    vm_api_budget_begin(10000);
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    vm_api_budget_end();
    CHECK(count == 1 && g_request_count == 3 && g_timeouts_ms[2] == 15000,
          "fits: count=%d requests=%d timeout=%d", count, g_request_count, g_timeouts_ms[2]);
    vm_list_free(vms, count);

    // The budget covers every call until it ends: no refresh starts with
    // under 2 s left.
    fake_reset();
    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    fake_queue_response(500, "");
    g_responses[g_response_count - 1].stall_ms = 8500;
    vm_api_budget_begin(10000);
    CHECK(vm_api_fetch_vms("access", vms, VM_API_MAX_VMS) == VM_API_ERR_FAILED, "slow fetch");
    CHECK(vm_api_refresh_device_token("access", "refresh", "id", &tokens, &method) == VM_API_ERR_FAILED,
          "a refresh with no time left was tried");
    vm_api_budget_end();
    CHECK(g_request_count == 1, "requests=%d", g_request_count);
    expect_empty_tokens(&tokens);

    // A refresh that starts in time and answers past the budget still gets
    // its tokens: the server has already replaced the old ones.
    fake_reset();
    fake_queue_response(401, "");
    g_responses[g_response_count - 1].stall_ms = 7000;
    fake_queue_response(200, "{\"access_token\":\"a2\",\"refresh_token\":\"r2\",\"expires_in\":3600}");
    g_responses[g_response_count - 1].stall_ms = 5000;
    vm_api_budget_begin(10000);
    CHECK(vm_api_fetch_vms("access", vms, VM_API_MAX_VMS) == VM_API_ERR_AUTH, "refused fetch");
    int rc = vm_api_refresh_device_token(NULL, "refresh", "id", &tokens, &method);
    vm_api_budget_end();
    CHECK(rc == 0 && tokens.access_token && !strcmp(tokens.access_token, "a2"), "late refresh: rc=%d", rc);
    vm_device_tokens_free(&tokens);

    // Once it ends, a call has no budget.
    fake_reset();
    fake_queue_response(200, ok);
    count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1 && g_timeouts_ms[0] == 15000, "after: count=%d timeout=%d", count, g_timeouts_ms[0]);
    vm_list_free(vms, count);
}

static void expect_fetch_failure_for_body(const char *body) {
    fake_reset();
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(200, body);
    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == VM_API_ERR_FAILED, "fetch should fail for body: %s", body);
    CHECK(g_request_count == 1, "bad fetch body should send one request");
}

static void test_wake_names_the_vm_with_the_device_token(void) {
    fake_queue_response(200, "{}");

    long retry_after_s = 7;
    int rc = vm_api_wake_vm("access", "vm-1", &retry_after_s);

    CHECK(rc == 0 && retry_after_s == -1, "wake rc=%d retry_after=%ld", rc, retry_after_s);
    CHECK(g_request_count == 1, "wake request count=%d", g_request_count);
    expect_url(&g_requests[0], "/vm/wake");
    CHECK(g_requests[0].method == HTTP_METHOD_POST, "wake should POST");
    CHECK(strcmp(g_requests[0].authorization, "Bearer access") == 0, "wake authorization mismatch");
    CHECK(strcmp(g_requests[0].content_type, "application/json") == 0, "wake content type mismatch");
    CHECK(strcmp(g_requests[0].body, "{\"vm_id\":\"vm-1\"}") == 0, "wake body: %s", g_requests[0].body);
    CHECK(g_live_clients == 0, "wake leaked a client");
}

// One attempt whatever the answer: the session's next unreachable connect
// sends another. A refusal comes back as an auth failure for the caller to
// leave alone; a limit (a 429, or a 503 that says when) and a missing wake each
// as their own answer, never waited out here, even with a short Retry-After.
static void test_wake_is_never_retried(void) {
    static const struct { int status; const char *retry_after; int rc; long want; } cases[] = {
        {401, "1", VM_API_ERR_AUTH, -1}, {403, "1", VM_API_ERR_AUTH, -1}, {404, "1", VM_API_ERR_NOT_FOUND, -1},
        {429, "1", VM_API_ERR_LIMITED, 1}, {429, NULL, VM_API_ERR_LIMITED, -1}, {500, "1", VM_API_ERR_FAILED, -1},
        {503, "1", VM_API_ERR_LIMITED, 1}, {503, NULL, VM_API_ERR_FAILED, -1}, {503, "soon", VM_API_ERR_FAILED, -1},
        {429, "soon", VM_API_ERR_LIMITED, -1}, {502, "1", VM_API_ERR_FAILED, -1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        fake_reset();
        fake_queue_response(cases[i].status, "");
        g_responses[g_response_count - 1].retry_after = cases[i].retry_after;
        long retry_after_s = 7;
        int rc = vm_api_wake_vm("access", "vm-1", &retry_after_s);
        CHECK(rc == cases[i].rc, "wake HTTP %d rc=%d", cases[i].status, rc);
        CHECK(retry_after_s == cases[i].want, "wake HTTP %d retry_after=%ld", cases[i].status, retry_after_s);
        CHECK(g_request_count == 1, "wake HTTP %d sent %d requests", cases[i].status, g_request_count);
        CHECK(g_delay_count == 0, "wake HTTP %d waited", cases[i].status);
    }
    fake_reset();
    fake_queue_connect_failure();
    CHECK(vm_api_wake_vm("access", "vm-1", NULL) == VM_API_ERR_FAILED, "wake without an answer");
    CHECK(g_request_count == 1 && g_delay_count == 0, "a failed wake was retried");
}

// A limited wake's Retry-After in either form: delta-seconds, or an HTTP-date counted from the response's own
// Date (never this device's clock when the server sent one); none, or one that isn't either form: -1.
static void test_wake_limit_reports_its_retry_after(void) {
    static const struct { const char *retry_after, *date; long want; } cases[] = {
        {"120", NULL, 120},
        {"0", NULL, 0},
        {"Thu, 05 Nov 2026 10:40:00 GMT", "Thu, 05 Nov 2026 09:40:00 GMT", 3600},
        {"Thu, 05 Nov 2026 09:00:00 GMT", "Thu, 05 Nov 2026 09:40:00 GMT", 0},   // passed already
        {NULL, NULL, -1},
        {"soon", NULL, -1},
        {"12s", NULL, -1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        fake_reset();
        fake_queue_response(429, "");
        g_responses[g_response_count - 1].retry_after = cases[i].retry_after;
        g_responses[g_response_count - 1].date = cases[i].date;
        long retry_after_s = 7;
        CHECK(vm_api_wake_vm("access", "vm-1", &retry_after_s) == VM_API_ERR_LIMITED, "case %zu: not limited", i);
        CHECK(retry_after_s == cases[i].want, "case %zu: retry_after=%ld want %ld", i, retry_after_s, cases[i].want);
    }
}

// A limit or a 404 whose body is cut short still counts: the status and headers came in first.
static void test_wake_answer_with_a_cut_short_body_still_counts(void) {
    fake_queue_error(ESP_FAIL, 429);
    g_responses[g_response_count - 1].retry_after = "3600";
    long retry_after_s = 7;
    CHECK(vm_api_wake_vm("access", "vm-1", &retry_after_s) == VM_API_ERR_LIMITED && retry_after_s == 3600,
          "cut-short 429: retry_after=%ld", retry_after_s);
    fake_reset();
    fake_queue_error(ESP_FAIL, 404);
    CHECK(vm_api_wake_vm("access", "vm-1", &retry_after_s) == VM_API_ERR_NOT_FOUND, "cut-short 404");
    fake_reset();
    fake_queue_error(ESP_FAIL, 200);
    CHECK(vm_api_wake_vm("access", "vm-1", &retry_after_s) == 0, "cut-short 200");
    fake_reset();
    fake_queue_error(ESP_FAIL, 500);
    CHECK(vm_api_wake_vm("access", "vm-1", &retry_after_s) == VM_API_ERR_FAILED, "cut-short 500");
    CHECK(g_request_count == 1 && g_delay_count == 0, "a cut-short wake was retried");
}

// Under a caller's budget a wake, as every other call, doesn't start with under 2 s left.
static void test_a_budget_bounds_the_wake(void) {
    fake_reset();
    vm_api_budget_begin(10000);
    g_now_us += 8500 * 1000LL;
    int rc = vm_api_wake_vm("access", "vm-1", NULL);
    vm_api_budget_end();
    CHECK(rc == VM_API_ERR_FAILED && g_request_count == 0, "spent budget: rc=%d requests=%d", rc, g_request_count);
    fake_reset();
    fake_queue_response(200, "{}");
    vm_api_budget_begin(10000);
    g_now_us += 7500 * 1000LL;
    rc = vm_api_wake_vm("access", "vm-1", NULL);
    vm_api_budget_end();
    CHECK(rc == 0 && g_request_count == 1, "budget left: rc=%d requests=%d", rc, g_request_count);
}

// A wake follows a redirect only when it keeps the method and body (307, 308), within the origin, as the Linux
// client does: a 301, 302 or 303 isn't followed.
static void test_wake_follows_only_method_keeping_redirects(void) {
    static const int kept[] = {307, 308}, changed[] = {301, 302, 303};
    for (size_t i = 0; i < 2; i++) {
        fake_reset();
        fake_queue_redirect(kept[i], "https://api.muse.ai/vm/wake2");
        fake_queue_response(200, "{}");
        CHECK(vm_api_wake_vm("access", "vm-1", NULL) == 0 && g_request_count == 2, "%d not followed", kept[i]);
    }
    for (size_t i = 0; i < 3; i++) {
        fake_reset();
        fake_queue_redirect(changed[i], "https://api.muse.ai/vm/wake2");
        fake_queue_response(200, "{}");
        CHECK(vm_api_wake_vm("access", "vm-1", NULL) == VM_API_ERR_FAILED && g_request_count == 1, "%d followed",
              changed[i]);
    }
}

// Any request with a body (mint, refresh, wake) follows a redirect only when it keeps the method and body (307,
// 308), as the Linux client does: a 301, 302 or 303 isn't followed, and the token goes nowhere else. A GET
// (fetch_vms) follows all of them within the origin.
static void test_only_gets_follow_method_changing_redirects(void) {
    static const int changed[] = {301, 302, 303};
    vm_device_tokens_t tokens = {0};
    for (size_t i = 0; i < 3; i++) {
        fake_reset();
        fake_queue_redirect(changed[i], "https://api.muse.ai/device_token/mint/v2");
        fake_queue_response(200, "{\"access_token\":\"a\",\"refresh_token\":\"r\"}");
        CHECK(vm_api_mint_device_token("token", "id", &tokens) == VM_API_ERR_FAILED && g_request_count == 1,
              "mint followed a %d (%d requests)", changed[i], g_request_count);
        vm_device_tokens_free(&tokens);

        fake_reset();
        fake_queue_redirect(changed[i], "https://api.muse.ai/device_token/refresh/v2");
        fake_queue_response(200, "{\"access_token\":\"a\",\"refresh_token\":\"r\"}");
        CHECK(vm_api_refresh_device_token(NULL, "r", "id", &tokens, NULL) == VM_API_ERR_FAILED
                  && g_request_count == 1,
              "refresh followed a %d (%d requests)", changed[i], g_request_count);
        vm_device_tokens_free(&tokens);

        fake_reset();
        vm_info_t vms[VM_API_MAX_VMS] = {0};
        fake_queue_redirect(changed[i], "https://api.muse.ai/v2/fetch_vms");
        fake_queue_response(200, "{\"vm_list\":[{\"vm_ws_url\":\"wss://ok\",\"vm_auth_token\":\"tok\"}]}");
        int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
        CHECK(count == 1 && g_request_count == 2, "fetch_vms didn't follow a %d (count=%d requests=%d)", changed[i],
              count, g_request_count);
        vm_list_free(vms, count);
    }
}

// A delta Retry-After is read whole, however long: 39 zeros then 3600 is an hour.
static void test_wake_long_delta_retry_after(void) {
    fake_queue_response(429, "");
    g_responses[g_response_count - 1].retry_after = "0000000000000000000000000000000000000003600";
    long retry_after_s = 7;
    CHECK(vm_api_wake_vm("access", "vm-1", &retry_after_s) == VM_API_ERR_LIMITED && retry_after_s == 3600,
          "long delta: retry_after=%ld", retry_after_s);
}

static void test_retry_after_s_forms(void) {
    CHECK(vm_api_retry_after_s("30", 0, 0) == 30, "delta");
    CHECK(vm_api_retry_after_s("99999999999999", 0, 0) == 86400, "a long delta is capped at a day");
    CHECK(vm_api_retry_after_s("Thu, 05 Nov 2026 09:41:00 GMT", 0, 1793871600) == 60, "a date from this clock");
    CHECK(vm_api_retry_after_s("Thu, 05 Nov 2026 09:41:00 GMT", 1793871630, 1793871600) == 30,
          "the server's Date first");
    CHECK(vm_api_retry_after_s("Thu, 05 Nov 2026 09:41:00 GMT", 0, 0) == -1, "a date with no clock");
    CHECK(vm_api_retry_after_s("Fri, 06 Nov 2026 09:41:00 GMT", 0, 1793871600) == 86400, "a far date is capped");
    CHECK(vm_api_retry_after_s("", 0, 0) == -1 && vm_api_retry_after_s(NULL, 0, 0) == -1, "none");
    CHECK(vm_api_retry_after_s("-5", 0, 0) == -1 && vm_api_retry_after_s("1.5", 0, 0) == -1, "not a form");
}

static void test_wake_bad_inputs_do_not_send_http(void) {
    long retry_after_s = 7;
    CHECK(vm_api_wake_vm(NULL, "vm-1", &retry_after_s) == VM_API_ERR_FAILED && retry_after_s == -1, "NULL token");
    CHECK(vm_api_wake_vm("", "vm-1", NULL) == VM_API_ERR_FAILED, "empty token");
    CHECK(vm_api_wake_vm("access", NULL, NULL) == VM_API_ERR_FAILED, "NULL vm id");
    CHECK(vm_api_wake_vm("access", "", NULL) == VM_API_ERR_FAILED, "empty vm id");
    CHECK(g_request_count == 0, "bad wake inputs sent HTTP");
}

static void test_fetch_vms_rejects_bad_json_shapes(void) {
    expect_fetch_failure_for_body("{\"not\":\"an array\"}");
    expect_fetch_failure_for_body("[{\"vm_ws_url\":\"wss://x\",\"vm_auth_token\":\"t\"}]");
    expect_fetch_failure_for_body("not json");
}

static void test_set_base_url_changes_fetch_target(void) {
    const struct {
        const char *override;
        const char *base;
    } cases[] = {
        {"https://api.muse.ai", "https://api.muse.ai"},
        {"https://hatch-api.meta.ai", "https://hatch-api.meta.ai"},
        {NULL, "https://api.muse.ai"},
        {"https://hatch-api.meta.ai", "https://hatch-api.meta.ai"},
        {"", "https://api.muse.ai"},
        // A base this build doesn't allow (muse_server_hosts.h) gets the default.
        {"https://custom-api.example.com", "https://api.muse.ai"},
        {"https://api.muse.ai.example.com", "https://api.muse.ai"},
    };
    const char *paths[] = {
        "/fetch_vms", "/device_token/mint",
        "/device_token/refresh", "/device_token/refresh",
    };
    const char *auth[] = {
        "Bearer access", "Bearer access",
        "Bearer access", "Bearer hatch_refresh:refresh",
    };
    const char *vm_body =
        "{\"vm_list\":[{\"vm_id\":\"vm-one\",\"vm_ws_url\":\"wss://v\",\"vm_auth_token\":\"t\"}]}";
    const char *token_body =
        "{\"access_token\":\"new-a\",\"refresh_token\":\"new-r\"}";

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        fake_reset();
        vm_api_set_base_url(cases[i].override);
        fake_queue_response(200, vm_body);
        fake_queue_response(200, token_body);
        fake_queue_response(401, "");
        fake_queue_response(200, token_body);

        vm_info_t vms[VM_API_MAX_VMS] = {0};
        int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
        CHECK(count == 1, "base %s: fetch count=%d", cases[i].base, count);
        vm_list_free(vms, count);

        vm_device_tokens_t tokens = {0};
        int rc = vm_api_mint_device_token("access", "link-id", &tokens);
        CHECK(rc == 0, "base %s: mint rc=%d", cases[i].base, rc);
        expect_token_pair(&tokens, "new-a", "new-r");
        vm_device_tokens_free(&tokens);

        vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
        rc = vm_api_refresh_device_token("access", "refresh", "link-id",
                                         &tokens, &method);
        CHECK(rc == 0, "base %s: refresh rc=%d", cases[i].base, rc);
        CHECK(method == VM_TOKEN_REFRESH_REFRESH_TOKEN,
              "base %s: refresh method=%d", cases[i].base, method);
        expect_token_pair(&tokens, "new-a", "new-r");
        vm_device_tokens_free(&tokens);

        CHECK(g_request_count == 4, "base %s: request count=%d",
              cases[i].base, g_request_count);
        for (size_t j = 0; j < sizeof(paths) / sizeof(paths[0]); ++j) {
            char expected[256];
            snprintf(expected, sizeof(expected), "%s%s",
                     cases[i].base, paths[j]);
            CHECK(strcmp(g_requests[j].url, expected) == 0,
                  "expected %s, got %s", expected, g_requests[j].url);
            CHECK(g_requests[j].method == (j == 0 ? HTTP_METHOD_GET : HTTP_METHOD_POST),
                  "unexpected method for %s", expected);
            CHECK(strcmp(g_requests[j].authorization, auth[j]) == 0,
                  "unexpected authorization for %s", expected);
        }
    }

    // Muse voice boards have their own account client, with no base override.
    fake_reset();
    fake_queue_response(200, vm_body);
    muse_account_vm_t vm = {0};
    CHECK(muse_account_api_find_vm("access", "", &vm) == 0,
          "Muse account lookup failed");
    CHECK(g_request_count == 1, "Muse account request count=%d", g_request_count);
    expect_url(&g_requests[0], "/fetch_vms");
    CHECK(g_requests[0].method == HTTP_METHOD_GET, "Muse account lookup should GET");
    CHECK(strcmp(g_requests[0].authorization, "Bearer access") == 0,
          "Muse account authorization mismatch");
    CHECK(strcmp(vm.vm_id, "vm-one") == 0 && strcmp(vm.vm_token, "t") == 0,
          "Muse account VM credential mismatch");
    free(vm.vm_token);
}

// ---- Per-VM credential isolation ------------------------------------------
//
// Preserve each fetch_vms entry's token independently and byte-for-byte so
// selecting one VM cannot accidentally select another VM's credential.

static void test_each_entry_keeps_its_own_token(void) {
    const char *body =
        "{\"vm_list\":["
        "{\"vm_ws_url\":\"wss://a.vm.example/\",\"vm_auth_token\":\"s0:tok-A\",\"vm_id\":\"vm-a\"},"
        "{\"vm_ws_url\":\"wss://b.vm.example/\",\"vm_auth_token\":\"s0:tok-B\",\"vm_id\":\"vm-b\"},"
        "{\"vm_ws_url\":\"wss://c.vm.example/\",\"vm_auth_token\":\"s0:tok-C\",\"vm_id\":\"vm-c\"}"
        "]}";
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(200, body);

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 3, "count=%d", count);

    CHECK(strcmp(vms[0].vm_id, "vm-a") == 0 && strcmp(vms[0].vm_auth_token, "s0:tok-A") == 0,
          "entry 0 mispaired: %s / %s", vms[0].vm_id, vms[0].vm_auth_token);
    CHECK(strcmp(vms[1].vm_id, "vm-b") == 0 && strcmp(vms[1].vm_auth_token, "s0:tok-B") == 0,
          "entry 1 mispaired: %s / %s", vms[1].vm_id, vms[1].vm_auth_token);
    CHECK(strcmp(vms[2].vm_id, "vm-c") == 0 && strcmp(vms[2].vm_auth_token, "s0:tok-C") == 0,
          "entry 2 mispaired: %s / %s", vms[2].vm_id, vms[2].vm_auth_token);

    // Separate allocations, so nothing can alias one VM's token onto another.
    CHECK(vms[0].vm_auth_token != vms[1].vm_auth_token
          && vms[1].vm_auth_token != vms[2].vm_auth_token,
          "tokens should not be shared between entries");

    vm_list_free(vms, count);
}

static void test_the_token_is_stored_byte_for_byte(void) {
    // The client must use *exactly* the value fetch_vms returned. Nothing in
    // the parser may trim, normalise or re-encode it.
    const char *token = "s0:AAAA+bbb/ccc==.dd-ee_ff.~gg";
    const char *body =
        "{\"vm_list\":[{\"vm_ws_url\":\"wss://a.vm.example/\","
        "\"vm_auth_token\":\"s0:AAAA+bbb/ccc==.dd-ee_ff.~gg\"}]}";
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(200, body);

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1, "count=%d", count);
    CHECK(strcmp(vms[0].vm_auth_token, token) == 0,
          "token altered: %s", vms[0].vm_auth_token);
    CHECK(strlen(vms[0].vm_auth_token) == strlen(token), "token length changed");

    vm_list_free(vms, count);
}

static void test_an_entry_without_a_token_is_dropped_not_defaulted(void) {
    // The neighbouring entry has a perfectly good token. Borrowing it — or
    // emitting an empty one for the caller to fill in — is what the "never
    // use another VM's token" rule forbids.
    const char *body =
        "{\"vm_list\":["
        "{\"vm_ws_url\":\"wss://no-token.vm.example/\",\"vm_id\":\"vm-x\"},"
        "{\"vm_ws_url\":\"wss://has-token.vm.example/\",\"vm_auth_token\":\"s0:tok-Y\",\"vm_id\":\"vm-y\"}"
        "]}";
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(200, body);

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1, "tokenless entry should be dropped, count=%d", count);
    CHECK(strcmp(vms[0].vm_id, "vm-y") == 0, "wrong survivor: %s", vms[0].vm_id);
    CHECK(strcmp(vms[0].vm_auth_token, "s0:tok-Y") == 0,
          "survivor token mismatch: %s", vms[0].vm_auth_token);

    vm_list_free(vms, count);
}

static void test_an_empty_token_never_reaches_a_connection(void) {
    // fetch_vms does accept an empty-string token — it is a string, so the
    // parser keeps the entry. vm_connect_params() is what refuses it, and the
    // two together are what matter: an empty bearer must never be sent.
    const char *body =
        "{\"vm_list\":[{\"vm_ws_url\":\"wss://a.vm.example/\","
        "\"vm_auth_token\":\"\",\"vm_id\":\"vm-a\"}]}";
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(200, body);

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 1, "count=%d", count);
    CHECK(vms[0].vm_auth_token != NULL && vms[0].vm_auth_token[0] == '\0',
          "expected an empty token to survive parsing");

    char vm_id[128] = {0};
    const char *token = NULL;
    CHECK(!vm_connect_params(&vms[0], vm_id, sizeof(vm_id), &token),
          "an empty token must not produce a connection");

    vm_list_free(vms, count);
}

static void test_selection_returns_a_whole_entry(void) {
    // vm_find_* hand back one entry, so the caller cannot pick a url from one
    // and a token from another.
    const char *body =
        "{\"vm_list\":["
        "{\"vm_ws_url\":\"wss://a.vm.example/\",\"vm_auth_token\":\"s0:tok-A\",\"default\":false},"
        "{\"vm_ws_url\":\"wss://b.vm.example/\",\"vm_auth_token\":\"s0:tok-B\",\"default\":true}"
        "]}";
    vm_info_t vms[VM_API_MAX_VMS] = {0};
    fake_queue_response(200, body);

    int count = vm_api_fetch_vms("access", vms, VM_API_MAX_VMS);
    CHECK(count == 2, "count=%d", count);

    const vm_info_t *by_url = vm_find_by_url(vms, count, "wss://a.vm.example/");
    CHECK(by_url != NULL, "find by url failed");
    CHECK(strcmp(by_url->vm_auth_token, "s0:tok-A") == 0,
          "by_url returned another VM's token: %s", by_url->vm_auth_token);

    const vm_info_t *def = vm_find_default(vms, count);
    CHECK(def != NULL, "find default failed");
    CHECK(strcmp(def->vm_url, "wss://b.vm.example/") == 0,
          "default url: %s", def->vm_url);
    CHECK(strcmp(def->vm_auth_token, "s0:tok-B") == 0,
          "default returned another VM's token: %s", def->vm_auth_token);

    CHECK(by_url != def, "distinct urls should select distinct entries");

    vm_list_free(vms, count);
}

static void test_find_helpers_handle_empty_inputs(void) {
    CHECK(vm_find_default(NULL, 0) == NULL, "empty default should be NULL");
    CHECK(vm_find_by_url(NULL, 0, "wss://one") == NULL, "empty find should be NULL");
    CHECK(vm_find_by_url(NULL, 0, NULL) == NULL, "NULL url find should be NULL");
}

#define RUN_TEST(fn) \
    do { \
        fake_reset(); \
        fn(); \
        printf("ok %s\n", #fn); \
    } while (0)

int main(void) {
    RUN_TEST(test_mint_success_uses_headers_and_escaped_body);
    RUN_TEST(test_answers_are_reported_as_their_status_comes_in);
    RUN_TEST(test_mint_bad_inputs_do_not_send_http);
    RUN_TEST(test_oversized_authorization_does_not_send_http);
    RUN_TEST(test_authorization_limit_is_unchanged);
    RUN_TEST(test_mint_rejects_malformed_or_partial_token_responses);
    RUN_TEST(test_mint_auth_failure_is_not_retried);
    RUN_TEST(test_authorization_header_failure_sends_nothing);
    RUN_TEST(test_redirect_within_the_origin_is_followed);
    RUN_TEST(test_redirect_to_another_origin_is_refused);
    RUN_TEST(test_refresh_success_via_access_token);
    RUN_TEST(test_refresh_reads_expires_in);
    RUN_TEST(test_http_date);
    RUN_TEST(test_a_refresh_that_may_have_been_used_is_never_sent_again);
    RUN_TEST(test_refresh_and_mint_carry_sdk_token);
    RUN_TEST(test_refresh_falls_back_to_refresh_token_on_401);
    RUN_TEST(test_refresh_does_not_fallback_on_403);
    RUN_TEST(test_refresh_no_fallback_without_refresh_token);
    RUN_TEST(test_refresh_fallback_auth_failure_leaves_output_empty);
    RUN_TEST(test_refresh_401_and_403_on_the_refresh_leg);
    RUN_TEST(test_refresh_fallback_400_is_not_retried);
    RUN_TEST(test_refresh_bad_inputs_do_not_send_http);
    RUN_TEST(test_refresh_skips_access_leg_when_asked);
    RUN_TEST(test_refresh_with_neither_credential_sends_no_http);
    RUN_TEST(test_refresh_without_access_uses_refresh_token_directly);
    RUN_TEST(test_fetch_vms_success_filters_entries_and_uses_helpers);
    RUN_TEST(test_fetch_vms_respects_max);
    RUN_TEST(test_fetch_vms_auth_failure_is_not_retried);
    RUN_TEST(test_fetch_vms_retries_transient_failures_and_resets_response);
    RUN_TEST(test_fetch_vms_retries_temporary_http_errors);
    RUN_TEST(test_retry_waits_are_jittered);
    RUN_TEST(test_retry_after_is_honored);
    RUN_TEST(test_a_budget_bounds_requests_and_waits);
    RUN_TEST(test_wake_names_the_vm_with_the_device_token);
    RUN_TEST(test_wake_is_never_retried);
    RUN_TEST(test_wake_limit_reports_its_retry_after);
    RUN_TEST(test_retry_after_s_forms);
    RUN_TEST(test_wake_answer_with_a_cut_short_body_still_counts);
    RUN_TEST(test_wake_long_delta_retry_after);
    RUN_TEST(test_wake_follows_only_method_keeping_redirects);
    RUN_TEST(test_only_gets_follow_method_changing_redirects);
    RUN_TEST(test_a_budget_bounds_the_wake);
    RUN_TEST(test_wake_bad_inputs_do_not_send_http);
    RUN_TEST(test_fetch_vms_rejects_bad_json_shapes);
    RUN_TEST(test_set_base_url_changes_fetch_target);
    RUN_TEST(test_each_entry_keeps_its_own_token);
    RUN_TEST(test_the_token_is_stored_byte_for_byte);
    RUN_TEST(test_an_entry_without_a_token_is_dropped_not_defaulted);
    RUN_TEST(test_an_empty_token_never_reaches_a_connection);
    RUN_TEST(test_selection_returns_a_whole_entry);
    RUN_TEST(test_find_helpers_handle_empty_inputs);
    return 0;
}
