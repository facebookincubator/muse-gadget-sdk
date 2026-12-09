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

/*
 * Optional attestation of the VM in a device-key handshake.
 *
 * A device key bound to a VM that must attest (device_key.h: any kind other
 * than the standard one) needs the VM's evidence from msg2 checked, bound to
 * the responder's static key and this handshake's client nonce, against
 * trusted time. The SDK carries the evidence but does not interpret it: a
 * product supplies the verifier as a component named by the build property
 * DEVICE_KEY_ATTESTATION_COMPONENT (docs/product-integration.md). That sets
 * NOISE_DEVICE_KEY_ATTESTATION to 1 for every component that uses this one.
 *
 * Without a verifier, NOISE_DEVICE_KEY_ATTESTATION is 0 and such bindings fail
 * closed: setup refuses them (error_attestation_unsupported) and a stored one
 * is never dialled.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef NOISE_DEVICE_KEY_ATTESTATION
#define NOISE_DEVICE_KEY_ATTESTATION 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *bundle;
    size_t bundle_len;
    const uint8_t *responder_static_key; /* 32 bytes */
    const uint8_t *client_nonce;         /* 32 bytes */
    uint64_t now_unix_s;
    /* Monotonic time (esp_timer_get_time(), microseconds) after which the
     * result is of no use because the server has dropped the handshake; 0 for
     * none. Only noise_device_key_attestation_verify_on_worker() reads it. */
    int64_t deadline_us;
} noise_device_key_attestation_request_t;

typedef struct {
    bool ok;
    /* Verifier label ("ok", "nonce_mismatch", ...); never NULL. */
    const char *error;
    /* An authenticated lower bound on the current time (Unix seconds) that
     * the verified evidence carries, or 0. It raises the trusted-time floor
     * (noise_device_key_time.h). */
    uint64_t authenticated_unix_s;
    /* The check could not run or finish for a reason on this device (out of
     * memory, no worker task, the handshake deadline); the failure says
     * nothing about the evidence. */
    bool local;
} noise_device_key_attestation_result_t;

typedef void (*noise_device_key_attestation_verify_fn)(void *ctx,
                                           const noise_device_key_attestation_request_t *request,
                                           noise_device_key_attestation_result_t *result);

/* Polled by the verifier between expensive steps; returning true stops the
 * check there with the local error "deadline_exceeded". */
typedef bool (*noise_device_key_attestation_expired_fn)(void *ctx);

#if NOISE_DEVICE_KEY_ATTESTATION

/* Supplied by the verifier component. Checks request->bundle for the VM whose
 * static key and this handshake's client nonce the request names, at
 * request->now_unix_s; polls `expired` (may be NULL) and gives up with the
 * local error "deadline_exceeded" once it returns true. Must fail closed:
 * result->ok only for evidence that verified. Firmware runs it on the worker
 * below. */
void noise_device_key_attestation_verify_until(noise_device_key_attestation_expired_fn expired,
                                       void *expired_ctx,
                                       const noise_device_key_attestation_request_t *request,
                                       noise_device_key_attestation_result_t *result);

/* Supplied by the verifier component: the name of the boolean setup
 * capability that tells the phone this build can bind to a VM that must
 * attest (true when noise_ctrl_attestation_supported(); see app.c). */
const char *noise_device_key_attestation_capability(void);

/* Optional ctx for noise_device_key_attestation_verify_on_worker(). */
typedef struct {
    /* Polled while waiting; true gives up with the local error "cancelled". */
    bool (*cancelled)(void *arg);
    void *arg;
} noise_device_key_attestation_worker_ctx_t;

/* Firmware only: noise_device_key_attestation_verify_until() on a short-lived worker
 * task with its own stack (PSRAM when the build allows task stacks there), so
 * the caller's stack needs no headroom for the verifier. `ctx` is a
 * noise_device_key_attestation_worker_ctx_t or NULL.
 *
 * The caller waits at most until request->deadline_us (or
 * NOISE_DEVICE_KEY_HANDSHAKE_TIMEOUT_MS when that is 0), or until ctx's
 * `cancelled` says so, and then returns the local error "deadline_exceeded"
 * or "cancelled". The worker works on its own copy of the request, stops at
 * its next primitive, drops to the lowest application priority and frees
 * everything when it ends; until then further checks fail at once with the
 * local error "worker_busy". Every failure to run is local and fails closed. */
void noise_device_key_attestation_verify_on_worker(void *ctx,
                                           const noise_device_key_attestation_request_t *request,
                                           noise_device_key_attestation_result_t *result);

#endif /* NOISE_DEVICE_KEY_ATTESTATION */

#ifdef __cplusplus
}
#endif
