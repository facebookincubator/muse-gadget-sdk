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

#include <stdbool.h>
#include <stdint.h>

#define VM_API_MAX_VMS 8
#define VM_API_ERR_FAILED -1
#define VM_API_ERR_AUTH   -2
// A device-token mint or refresh refused with a 401: the token service says
// the credential will never work again (revoked, replaced or already used).
#define VM_API_ERR_REVOKED -3
// A wake the API limited (429, or 503 with a Retry-After) or has nothing to wake for (404): vm_api_wake_vm() only.
#define VM_API_ERR_LIMITED -4
#define VM_API_ERR_NOT_FOUND -5
// A device-token refresh that went and has no answer the device can keep: none came (a timeout, a cut connection),
// it was cut short, a 5xx other than a 503, or a 2xx without a pair. The token service may have rotated the pair (it
// takes a refresh token as the request arrives), so the stored refresh token may now be one behind, which it takes
// once more, never twice. vm_api_refresh_device_token() only: it never sends such a refresh again itself.
#define VM_API_ERR_UNANSWERED -6
#define VM_API_DEFAULT_BASE_URL "https://api.muse.ai"

typedef struct {
    char *vm_url;
    char *vm_auth_token;
    char *vm_name;
    char *vm_id;
    bool  is_default;
} vm_info_t;

typedef struct {
    char *access_token;
    char *refresh_token;
    // The access token's lifetime in seconds, from the response's expires_in
    // (0: absent or not a positive number).
    int64_t expires_in_s;
    // The response's Date header, unix seconds (0: none, not a strict
    // IMF-fixdate, or before 2024): the server's clock, for a gadget whose
    // own isn't set.
    int64_t server_date_s;
} vm_device_tokens_t;

// An HTTP Date header in RFC 7231's IMF-fixdate form ("Sun, 06 Nov 1994
// 08:49:37 GMT", the weekday matching the date), as unix seconds; 0 if it's
// anything else.
int64_t vm_api_parse_http_date(const char *s);

// A Retry-After header's delta-seconds (capped at a day); 0 for none, an
// HTTP-date or anything else.
unsigned vm_api_parse_retry_after(const char *s);

// A Retry-After header in either form, as seconds from now (capped at a day):
// delta-seconds, or an HTTP-date counted from the response's own Date
// (date_s), else from now_s (0: this clock isn't set). -1 for none, anything
// else, or an HTTP-date with no clock to count from; 0 for a time passed.
long vm_api_retry_after_s(const char *s, int64_t date_s, int64_t now_s);

// A wait of ms plus a random part of its half, so devices that failed
// together don't retry in the same instant. Never shorter than ms.
uint32_t vm_api_jittered_ms(uint32_t ms);

// Bounds the vm_api calls the calling task makes until vm_api_budget_end(),
// for an answer someone is waiting on (device.list_vms): no request starts,
// and no retry waits, past ms from now; the call fails then, never as an auth
// failure. A request already started keeps its own timeout (a refresh cut
// short could lose the tokens issued in its place), and ESP-IDF applies that
// to each read and write, so it doesn't bound a call in time: not for a
// watched task. One budget at a time (its callers hold the operation gate);
// other tasks' calls are unaffected.
void vm_api_budget_begin(uint32_t ms);
void vm_api_budget_end(void);

// When the API last answered, with any HTTP status (esp_timer time; 0: not
// since boot). Over HTTPS, so over a connection whose certificate checked out:
// the network the device is on reaches Muse.
int64_t vm_api_last_answer_us(void);
// Called as each such answer comes in, on the task that asked (set once, at
// boot).
void vm_api_on_answer(void (*hook)(void));
// Called with the Date of each such answer (unix seconds), as it comes in, on
// the task that asked (set once, at boot): the server's clock. The daily-wake
// profile's (CONFIG_HOMEHUB_DAILY_WAKE) only.
void vm_api_on_date(void (*hook)(int64_t date_s));
// When a request to the API last went out (esp_timer time; 0: none since boot).
int64_t vm_api_last_request_us(void);

typedef enum {
    VM_TOKEN_REFRESH_NONE = 0,
    VM_TOKEN_REFRESH_ACCESS_TOKEN,
    VM_TOKEN_REFRESH_REFRESH_TOKEN,
} vm_token_refresh_method_t;

// Override the API base, provisioned as api_url_v2. API paths are appended
// as-is. NULL or empty restores the compiled default.
void vm_api_set_base_url(const char *url);

// SDK token sent with device-token mint and refresh. NULL or empty sends none.
void vm_api_set_sdk_token(const char *sdk_token);

// Fetch VMs using the provided device access token.
// Writes up to max entries to out and returns the count, VM_API_ERR_AUTH
// on 401/403, or VM_API_ERR_FAILED on other errors.
// Caller must vm_list_free() the array entries when done.
int vm_api_fetch_vms(const char *access_token, vm_info_t *out, int max);

// Ask the API to start a suspended VM (POST /vm/wake), as the Muse app does
// before it connects. One attempt: the session reconnects either way, and the
// next connect the edge can't route sends another. Returns 0 (200 also answers
// for a VM already up), VM_API_ERR_AUTH on 401/403, VM_API_ERR_LIMITED on 429
// or on a 503 with a Retry-After (*retry_after_s: its Retry-After in seconds,
// vm_api_retry_after_s(), -1 for none), VM_API_ERR_NOT_FOUND on 404, or
// VM_API_ERR_FAILED. A redirect is followed only on a 307 or 308, within the
// origin. None of these says anything about the device token: only fetch_vms
// decides that.
int vm_api_wake_vm(const char *access_token, const char *vm_id, long *retry_after_s);

// Exchange a user/session token for a short-lived device token pair.
// Returns 0 on success, VM_API_ERR_REVOKED on 401, VM_API_ERR_AUTH on 403, or
// VM_API_ERR_FAILED. A redirect is followed only on a 307 or 308, within the
// origin, as for every request with a body; fetch_vms (a GET) follows any.
int vm_api_mint_device_token(const char *access_token, const char *device_id,
                             vm_device_tokens_t *out);

// Refresh an existing device token pair. Tries access_token first, then
// refresh_token with the service-specific prefix when the access token is
// rejected. Returns 0 on success and sets *method when non-NULL; otherwise
// VM_API_ERR_REVOKED when the last leg tried got a 401, VM_API_ERR_AUTH on a
// 403, VM_API_ERR_UNANSWERED when a request may have been used with no answer
// kept, or VM_API_ERR_FAILED (nothing used the token). A request is sent again
// only after a failure that proves the service never used it: connecting, the
// TLS handshake, a proxy or writing the request failed, or a 408, 429 or 503.
// A redirect is followed only on a 307 or 308, within the origin.
//
// Pass access_token = NULL to SKIP the access-token leg and go straight to the
// refresh token. Callers that just had the access token refused should do
// this: presenting it again cannot succeed, and on the first call after an idle
// period the server may accept it and mint a token that is dead on arrival.
int vm_api_refresh_device_token(const char *access_token,
                                const char *refresh_token,
                                const char *device_id,
                                vm_device_tokens_t *out,
                                vm_token_refresh_method_t *method);

void vm_device_tokens_free(vm_device_tokens_t *tokens);

void vm_list_free(vm_info_t *vms, int count);

const vm_info_t *vm_find_default(const vm_info_t *vms, int count);
const vm_info_t *vm_find_by_url(const vm_info_t *vms, int count, const char *url);
