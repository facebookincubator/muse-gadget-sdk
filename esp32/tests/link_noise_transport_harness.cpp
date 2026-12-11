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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <sys/types.h>
#include "esp_log.h"
#include "noise_upgrade.h"

static const char *TAG = "noise-test";
struct esp_tls_t {};
static bool s_running = true;
static const char *s_auth_token = "synthetic";
static const char *s_vm_id = "synthetic-vm";
static const char *s_noise_host = "synthetic.example";
#define NOISE_PATH "/v1/noise"
#define ESP_TLS_ERR_SSL_WANT_READ (-6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-6901)
static constexpr int64_t WS_FRAME_TIMEOUT_US = 15000000;
static int64_t now;
static std::string reply;
static size_t reply_pos;
static int64_t esp_timer_get_time() { return now; }
static void vTaskDelay(int ticks) { now += ticks * 1000; }
// noise_control.cpp's TLS retry wait (it also feeds the Link session's watchdog there).
static void io_retry_wait(void) { vTaskDelay(1); }
static ssize_t write_all(esp_tls_t *, const char *, size_t n) { return n; }
static ssize_t esp_tls_conn_read(esp_tls_t *, char *out, size_t n) {
    size_t take = std::min(n, reply.size() - reply_pos);
    memcpy(out, reply.data() + reply_pos, take);
    reply_pos += take;
    return take;
}
static void esp_tls_conn_destroy(esp_tls_t *) {}

#include "noise_device_key_auth.h"

// These are extracted from the checked-out production source by the runner.
#include "noise_reconnect.inc"
#include "noise_upgrade.inc"
static void note_attempt_failed(const char *) {}
// noise_control.h's hook (noise_ctrl_on_vm_unreachable()), recorded.
typedef void (*noise_ctrl_vm_unreachable_cb)(const char *vm_id);
static std::string unreachable_vm;
static unsigned unreachable_calls;
static void record_unreachable(const char *vm_id) {
    unreachable_vm = vm_id;
    unreachable_calls++;
}
static noise_ctrl_vm_unreachable_cb s_vm_unreachable_cb = record_unreachable;
static session_result_t upgrade_result(esp_tls_t *tls) {
#include "noise_upgrade_result.inc"
    return SESSION_OK;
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

static unsigned classification_failures;

static void expect_status(const char *response, int expected) {
    reply = response;
    reply_pos = 0;
    now = 0;
    int got = upgrade_result(nullptr);
    if (got != expected) {
        fprintf(stderr, "expected session result %d, got %d for %s", expected, got, response);
        classification_failures++;
    }
}

static void test_upgrade_status_classification(void) {
    expect_status("HTTP/1.1 101 Switching Protocols\r\n\r\n", SESSION_OK);
    expect_status("HTTP/1.1 401 Unauthorized\r\n\r\n", SESSION_AUTH_FAILED);
    expect_status("HTTP/1.1 403 Forbidden\r\n\r\n", SESSION_AUTH_FAILED);
    expect_status("HTTP/1.0 401 Unauthorized\r\n\r\n", SESSION_AUTH_FAILED);
    expect_status("HTTP/1.1 500 Internal Server Error\r\n\r\n", SESSION_FAILED);
    expect_status("not http\r\n\r\n", SESSION_FAILED);
    expect_status("HTTP/1", SESSION_FAILED);
}

// A 5xx is a plain failure for the backoff; it also hands the session's VM to
// the app to wake. Nothing else does.
static void test_an_unreachable_vm_is_handed_over_to_wake(void) {
    unreachable_calls = 0;
    expect_status("HTTP/1.1 502 Bad Gateway\r\nx-hatch-resolution-status: fail_ip_registry_not_found\r\n\r\n",
                  SESSION_FAILED);
    CHECK(unreachable_calls == 1, "502: %u wake hand-overs", unreachable_calls);
    CHECK(unreachable_vm == "synthetic-vm", "502 named %s", unreachable_vm.c_str());
    expect_status("HTTP/1.1 503 Service Unavailable\r\n\r\n", SESSION_FAILED);
    CHECK(unreachable_calls == 2, "503: %u wake hand-overs", unreachable_calls);

    const char *others[] = {
        "HTTP/1.1 101 Switching Protocols\r\n\r\n", "HTTP/1.1 401 Unauthorized\r\n\r\n",
        "HTTP/1.1 403 Forbidden\r\n\r\n", "HTTP/1.1 404 Not Found\r\n\r\n", "not http\r\n\r\n", "HTTP/1",
    };
    for (const char *response : others) {
        reply = response;
        reply_pos = 0;
        now = 0;
        (void)upgrade_result(nullptr);
    }
    CHECK(unreachable_calls == 2, "other answers handed over %u", unreachable_calls - 2);
}

static void test_reconnect_policy_requests_vm_refresh_after_short_failures(void) {
    uint32_t backoff = 1000;
    uint8_t failures = 0;

    CHECK(update_reconnect_policy(SESSION_FAILED, 100, &backoff, &failures) == 0,
          "first short failure should not request refresh");
    CHECK(backoff == 2000, "first backoff=%u", (unsigned)backoff);
    CHECK(failures == 1, "first failures=%u", failures);

    CHECK(update_reconnect_policy(SESSION_FAILED, 200, &backoff, &failures) == 0,
          "second short failure should not request refresh");
    CHECK(backoff == 4000, "second backoff=%u", (unsigned)backoff);
    CHECK(failures == 2, "second failures=%u", failures);

    CHECK(update_reconnect_policy(SESSION_FAILED, 300, &backoff, &failures) == 1,
          "third short failure should request VM refresh");
    CHECK(backoff == 8000, "third backoff=%u", (unsigned)backoff);
    CHECK(failures == 0, "refresh should reset short failure counter");
}

static void test_reconnect_policy_resets_after_stable_session(void) {
    uint32_t backoff = 8000;
    uint8_t failures = 2;

    CHECK(update_reconnect_policy(SESSION_FAILED, 31000, &backoff, &failures) == 0,
          "stable session should not request refresh");
    CHECK(backoff == 1000, "stable session should reset backoff");
    CHECK(failures == 0, "stable session should reset failures");
}

static void test_reconnect_policy_auth_failure_uses_long_backoff(void) {
    uint32_t backoff = 4000;
    uint8_t failures = 2;

    CHECK(update_reconnect_policy(SESSION_AUTH_FAILED, 10, &backoff, &failures) == 0,
          "auth failure already has explicit auth status");
    CHECK(backoff == 60000, "auth failure backoff=%u", (unsigned)backoff);
    CHECK(failures == 0, "auth failure should reset generic failures");
}

// Device-key results (close codes, VM proof, attestation, time) take their
// own backoff, never request a VM refresh, and reset network failure counts.
static void test_reconnect_policy_device_auth_results(void) {
    const struct {
        session_result_t session;
        noise_device_key_auth_result_t device;
    } cases[] = {
        {SESSION_DEVICE_KEY_UNKNOWN, NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN},
        {SESSION_DEVICE_KEY_REVOKED, NOISE_DEVICE_KEY_AUTH_KEY_REVOKED},
        {SESSION_DEVICE_STORE_LOCKED, NOISE_DEVICE_KEY_AUTH_STORE_LOCKED},
        {SESSION_DEVICE_REJECTED, NOISE_DEVICE_KEY_AUTH_REJECTED},
        {SESSION_DEVICE_AUTH_UNAVAILABLE, NOISE_DEVICE_KEY_AUTH_UNAVAILABLE},
        {SESSION_VM_PROOF_MISMATCH, NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH},
        {SESSION_DEVICE_HANDSHAKE_INVALID, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID},
        {SESSION_ATTESTATION_FAILED, NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED},
        {SESSION_TIME_UNTRUSTED, NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED},
        {SESSION_DEVICE_KEY_UNUSABLE, NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE},
        {SESSION_DEVICE_AUTH_LOCAL_ERROR, NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR},
    };
    for (const auto &c : cases) {
        CHECK(session_result_for(c.device) == c.session, "%s maps to its session result",
              noise_device_key_auth_result_name(c.device));
        CHECK(device_auth_result_of(c.session) == c.device, "%s maps back",
              noise_device_key_auth_result_name(c.device));
        for (uint32_t streak : {1u, 2u, 3u, 50u}) {
            s_device_auth_streak = streak;
            uint32_t backoff = 1000;
            uint8_t failures = 2;
            CHECK(update_reconnect_policy(c.session, 10, &backoff, &failures) == 0,
                  "%s must not request a VM refresh", noise_device_key_auth_result_name(c.device));
            CHECK(backoff == noise_device_key_auth_retry_delay_ms(c.device, streak),
                  "%s streak %u backoff=%u", noise_device_key_auth_result_name(c.device),
                  (unsigned)streak, (unsigned)backoff);
            CHECK(failures == 0, "device results reset the short-failure count");
        }
    }
    CHECK(session_result_for(NOISE_DEVICE_KEY_AUTH_IO_FAILED) == SESSION_FAILED, "I/O is network");
    CHECK(session_result_for(NOISE_DEVICE_KEY_AUTH_CLOSED) == SESSION_FAILED, "close is network");
    CHECK(session_result_for(NOISE_DEVICE_KEY_AUTH_OK) == SESSION_OK, "ok");
    CHECK(device_auth_result_of(SESSION_AUTH_FAILED) == NOISE_DEVICE_KEY_AUTH_OK,
          "bearer rejection is not a device-auth result");
    s_device_auth_streak = 0;
}

int main(void) {
    test_reconnect_policy_device_auth_results();
    test_reconnect_policy_requests_vm_refresh_after_short_failures();
    test_reconnect_policy_resets_after_stable_session();
    test_reconnect_policy_auth_failure_uses_long_backoff();
    test_upgrade_status_classification();
    test_an_unreachable_vm_is_handed_over_to_wake();
    CHECK(classification_failures == 0, "%u HTTP auth classification cases failed",
          classification_failures);
    return 0;
}
