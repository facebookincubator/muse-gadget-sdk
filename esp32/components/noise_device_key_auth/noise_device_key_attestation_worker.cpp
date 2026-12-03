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

#include "noise_device_key_attestation.h"

#include <atomic>
#include <cstring>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "noise_device_key_auth.h"

static const char *TAG = "device_key.attest";

// Sized for a certificate-chain verifier (one measured near 5 KiB deep with
// -fstack-usage on the ESP32-C5, 9.3 KiB on the host at -O0). The stack is
// freed after each check, so PSRAM boards get the generous size. A verifier
// that needs more defines NOISE_DEVICE_KEY_ATTESTATION_STACK.
#if CONFIG_SPIRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM \
    && CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
#define ATTESTATION_STACK_DEFAULT (16 * 1024)
#define ATTESTATION_STACK_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
#define ATTESTATION_STACK_DEFAULT (10 * 1024)
#define ATTESTATION_STACK_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#endif
#ifdef NOISE_DEVICE_KEY_ATTESTATION_STACK
#define ATTESTATION_STACK NOISE_DEVICE_KEY_ATTESTATION_STACK
#else
#define ATTESTATION_STACK ATTESTATION_STACK_DEFAULT
#endif

namespace {

// How often the waiting caller looks at its deadline and `cancelled`.
constexpr int64_t kPollUs = 50 * 1000;

enum job_state : int {
    JOB_RUNNING,    // the worker verifies, the caller waits
    JOB_DONE,       // the worker finished first: the caller owns the job
    JOB_ABANDONED,  // the caller gave up first: the worker owns the job
};

// Internal RAM (atomics are not safe in PSRAM on every target). The worker
// reads only this copy of the request, so the caller can free its buffers
// as soon as it returns.
struct job_t {
    std::atomic<int> state{JOB_RUNNING};
    // Set when the caller gives up; the verifier stops at its next primitive.
    std::atomic<bool> stop{false};
    int64_t deadline_us = 0;
    SemaphoreHandle_t done = nullptr;
    TaskHandle_t task = nullptr;
    uint8_t *bundle = nullptr;  // PSRAM-preferred copy
    noise_device_key_attestation_request_t request = {};
    noise_device_key_attestation_result_t result = {false, "not_run", 0, true};
    uint8_t responder_static_key[32] = {};
    uint8_t client_nonce[32] = {};
};

// Abandoned workers that have not ended yet.
std::atomic<int> s_abandoned{0};

bool job_expired(void *arg) {
    auto *job = static_cast<job_t *>(arg);
    return job->stop.load() || esp_timer_get_time() >= job->deadline_us;
}

void free_job(job_t *job) {
    heap_caps_free(job->bundle);
    if (job->done) vSemaphoreDelete(job->done);
    job->~job_t();
    heap_caps_free(job);
}

// On the timer service task, once an abandoned worker has nothing left to do.
void reap_abandoned(void *arg, uint32_t) {
    auto *job = static_cast<job_t *>(arg);
    vTaskDeleteWithCaps(job->task);
    free_job(job);
    s_abandoned.fetch_sub(1);
}

void attestation_task(void *arg) {
    auto *job = static_cast<job_t *>(arg);
    int64_t start = esp_timer_get_time();
    noise_device_key_attestation_verify_until(job_expired, job, &job->request, &job->result);
    // Log first: once the job is DONE the caller may delete this task, which
    // must not happen inside the logger.
    ESP_LOGI(TAG, "attestation %s in %d ms (stack left %u B)", job->result.error,
             (int)((esp_timer_get_time() - start) / 1000),
             (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    int running = JOB_RUNNING;
    if (job->state.compare_exchange_strong(running, JOB_DONE)) {
        xSemaphoreGive(job->done);
    } else {
        // The caller has returned and nobody waits for this job: free the
        // bundle now and let the timer task delete this task and the rest.
        ESP_LOGW(TAG, "attestation ended after its caller gave up");
        heap_caps_free(job->bundle);
        job->bundle = nullptr;
        while (xTimerPendFunctionCall(reap_abandoned, job, 0, pdMS_TO_TICKS(100)) != pdPASS) {
        }
    }
    // Deleted by the caller or reap_abandoned(); IDF frees it only once off every core (idf_additions.c).
    vTaskSuspend(nullptr);
}

}  // namespace

extern "C" void noise_device_key_attestation_verify_on_worker(void *ctx,
                                                      const noise_device_key_attestation_request_t *request,
                                                      noise_device_key_attestation_result_t *result) {
    *result = {false, "worker_unavailable", 0, true};
    const auto *options = static_cast<const noise_device_key_attestation_worker_ctx_t *>(ctx);
    if (s_abandoned.load() > 0) {
        // An earlier check that missed its deadline has not ended yet.
        result->error = "worker_busy";
        return;
    }
    int64_t deadline = request->deadline_us;
    if (deadline <= 0) {
        deadline = esp_timer_get_time() + (int64_t)NOISE_DEVICE_KEY_HANDSHAKE_TIMEOUT_MS * 1000;
    }
    if (esp_timer_get_time() >= deadline) {
        result->error = "deadline_exceeded";
        return;
    }

    void *slot = heap_caps_malloc(sizeof(job_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!slot) {
        ESP_LOGE(TAG, "attestation worker: out of memory");
        result->error = "out_of_memory";
        return;
    }
    auto *job = new (slot) job_t();
    job->deadline_us = deadline;
    job->done = xSemaphoreCreateBinary();
    const size_t len = request->bundle_len;
    job->bundle = static_cast<uint8_t *>(heap_caps_malloc_prefer(
        len ? len : 1, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT));
    if (!job->done || !job->bundle) {
        ESP_LOGE(TAG, "attestation worker: out of memory");
        free_job(job);
        result->error = "out_of_memory";
        return;
    }
    if (request->bundle && len) memcpy(job->bundle, request->bundle, len);
    if (request->responder_static_key) {
        memcpy(job->responder_static_key, request->responder_static_key, 32);
    }
    if (request->client_nonce) memcpy(job->client_nonce, request->client_nonce, 32);
    // Missing inputs stay missing, so the verifier labels them as before.
    job->request = {request->bundle ? job->bundle : nullptr, len,
                    request->responder_static_key ? job->responder_static_key : nullptr,
                    request->client_nonce ? job->client_nonce : nullptr, request->now_unix_s,
                    deadline};

    TaskHandle_t worker = nullptr;
    if (xTaskCreateWithCaps(attestation_task, "vm_attest", ATTESTATION_STACK, job,
                            uxTaskPriorityGet(nullptr), &worker,
                            ATTESTATION_STACK_CAPS) != pdPASS) {
        ESP_LOGE(TAG, "attestation worker could not start");
        free_job(job);
        return;
    }
    job->task = worker;

    const char *gave_up = nullptr;
    for (;;) {
        int64_t left = deadline - esp_timer_get_time();
        if (left <= 0) {
            gave_up = "deadline_exceeded";
            break;
        }
        if (options && options->cancelled && options->cancelled(options->arg)) {
            gave_up = "cancelled";
            break;
        }
        int64_t slice_ms = ((left < kPollUs ? left : kPollUs) + 999) / 1000;
        TickType_t ticks = pdMS_TO_TICKS(slice_ms);
        if (xSemaphoreTake(job->done, ticks ? ticks : 1) == pdTRUE) break;
    }
    if (gave_up) {
        // Lower the worker while it is certainly alive: once abandoned it
        // may end and be deleted at any moment.
        job->stop.store(true);
        vTaskPrioritySet(worker, tskIDLE_PRIORITY + 1);
        s_abandoned.fetch_add(1);
        int running = JOB_RUNNING;
        if (job->state.compare_exchange_strong(running, JOB_ABANDONED)) {
            ESP_LOGW(TAG, "attestation %s; the worker finishes on its own", gave_up);
            *result = {false, gave_up, 0, true};
            return;
        }
        // It finished just now: its result stands.
        s_abandoned.fetch_sub(1);
    }
    vTaskDeleteWithCaps(worker);
    *result = job->result;
    free_job(job);
}
