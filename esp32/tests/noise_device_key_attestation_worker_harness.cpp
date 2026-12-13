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

// Runs components/noise_device_key_auth/noise_device_key_attestation_worker.cpp on host
// threads (tests/attestation_worker_fakes) with a scripted verifier: the
// caller's wait is bounded by the handshake deadline or `cancelled`, an
// abandoned worker works on its own copy and frees everything when it ends,
// and no wait is unbounded.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "noise_device_key_attestation.h"
#include "noise_device_key_auth.h"

using Bytes = std::vector<uint8_t>;
using namespace std::chrono_literals;

static void fail_at(const char *file, int line, const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "%s:%d: ", file, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
    _exit(1);  // parked tasks are never joined: no static destructors under them
}

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) fail_at(__FILE__, __LINE__, __VA_ARGS__);   \
    } while (0)

// ---- Clock and log -----------------------------------------------------------

static const auto g_start = std::chrono::steady_clock::now();

extern "C" int64_t esp_timer_get_time(void) {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now() - g_start)
        .count();
}

extern "C" void fake_log(const char *tag, const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (getenv("WORKER_HARNESS_VERBOSE")) fprintf(stderr, "%s: %s\n", tag, line);
}

// ---- Heap --------------------------------------------------------------------

static std::mutex g_heap_mu;
static std::map<void *, unsigned> g_live_allocs;  // pointer -> preferred caps
static std::vector<std::pair<size_t, unsigned>> g_alloc_log;
static int g_allocs_until_failure = -1;  // 0: the next allocation fails

static void *counted_alloc(size_t size, unsigned caps) {
    std::lock_guard<std::mutex> lock(g_heap_mu);
    if (g_allocs_until_failure == 0) {
        g_allocs_until_failure = -1;
        return nullptr;
    }
    if (g_allocs_until_failure > 0) g_allocs_until_failure--;
    void *p = malloc(size);
    g_live_allocs[p] = caps;
    g_alloc_log.emplace_back(size, caps);
    return p;
}

extern "C" void *heap_caps_malloc(size_t size, unsigned caps) {
    return counted_alloc(size, caps);
}

extern "C" void *heap_caps_malloc_prefer(size_t size, size_t num, ...) {
    va_list ap;
    va_start(ap, num);
    unsigned first = va_arg(ap, unsigned);
    va_end(ap);
    return counted_alloc(size, first);
}

extern "C" void heap_caps_free(void *ptr) {
    if (!ptr) return;
    std::lock_guard<std::mutex> lock(g_heap_mu);
    CHECK(g_live_allocs.erase(ptr) == 1, "freed %p twice or never allocated it", ptr);
    free(ptr);
}

static size_t live_allocs() {
    std::lock_guard<std::mutex> lock(g_heap_mu);
    return g_live_allocs.size();
}

// ---- Tasks -------------------------------------------------------------------

struct fake_task {
    std::thread thread;
    std::mutex mu;
    std::condition_variable cv;
    bool suspend_asked = false;
    bool parked = false;
    std::atomic<unsigned> priority{0};
    TaskFunction_t fn = nullptr;
    void *arg = nullptr;
};

static thread_local fake_task *t_self = nullptr;
static const unsigned kCallerPriority = 5;
static std::atomic<int> g_live_tasks{0}, g_tasks_created{0};
static std::atomic<bool> g_fail_task_create{false}, g_task_returned{false};
static std::atomic<unsigned> g_last_stack_depth{0}, g_last_stack_caps{0};
static std::atomic<int> g_priority_sets{0};
static std::atomic<unsigned> g_last_priority_set{0};
static std::atomic<int> g_unbounded_waits{0};

extern "C" BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *name,
                                          uint32_t stack_depth, void *arg, UBaseType_t priority,
                                          TaskHandle_t *out, UBaseType_t caps) {
    (void)name;
    if (g_fail_task_create) return pdFAIL;
    g_last_stack_depth = stack_depth;
    g_last_stack_caps = caps;
    auto *task = new fake_task;
    task->fn = fn;
    task->arg = arg;
    task->priority = priority;
    g_live_tasks++;
    g_tasks_created++;
    // As with IDF's WithCaps wrapper, the task may run before *out is set.
    task->thread = std::thread([task] {
        t_self = task;
        task->fn(task->arg);
        g_task_returned = true;  // a FreeRTOS task never returns
    });
    task->thread.detach();
    if (out) *out = task;
    return pdPASS;
}

// Stops the calling task for good: nothing here resumes a task, and a deleted
// one never runs again.
static void park(fake_task *self, std::unique_lock<std::mutex> &lock) {
    self->parked = true;
    self->cv.notify_all();
    self->cv.wait(lock, [] { return false; });
}

// Between FreeRTOS calls (never inside one, as outside a critical section): a
// task being deleted stops here.
static void scheduling_point() {
    fake_task *self = t_self;
    if (!self) return;
    std::unique_lock<std::mutex> lock(self->mu);
    if (self->suspend_asked) park(self, lock);
}

extern "C" void vTaskSuspend(TaskHandle_t task) {
    fake_task *self = t_self;
    CHECK(self && (task == nullptr || task == self), "only self-suspension is modelled");
    std::unique_lock<std::mutex> lock(self->mu);
    park(self, lock);
}

// As IDF 6.0.3 does (esp_additions/idf_additions.c, prvTaskDeleteWithCaps):
// suspend the task, wait until it is off every core, then free it. Here it
// stops at its next scheduling point or its own suspend, wherever it is.
extern "C" void vTaskDeleteWithCaps(TaskHandle_t task) {
    CHECK(task && task != t_self, "a worker must not delete itself");
    std::unique_lock<std::mutex> lock(task->mu);
    task->suspend_asked = true;
    task->cv.wait(lock, [task] { return task->parked; });
    g_live_tasks--;  // its thread stays parked: freed, it never runs again
}

extern "C" UBaseType_t uxTaskPriorityGet(TaskHandle_t task) {
    if (task) return task->priority;
    return t_self ? t_self->priority.load() : kCallerPriority;
}

extern "C" void vTaskPrioritySet(TaskHandle_t task, UBaseType_t priority) {
    CHECK(task, "vTaskPrioritySet(NULL) not expected");
    task->priority = priority;
    g_last_priority_set = priority;
    g_priority_sets++;
}

extern "C" UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task) {
    (void)task;
    return 0;
}

// ---- Binary semaphores -------------------------------------------------------

struct fake_semaphore {
    std::mutex mu;
    std::condition_variable cv;
    bool given = false;
};

static std::atomic<int> g_live_semaphores{0};
static std::atomic<bool> g_fail_semaphore{false};

extern "C" SemaphoreHandle_t xSemaphoreCreateBinary(void) {
    if (g_fail_semaphore) return nullptr;
    g_live_semaphores++;
    return new fake_semaphore;
}

extern "C" BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
    std::unique_lock<std::mutex> lock(s->mu);
    auto given = [s] { return s->given; };
    if (ticks == portMAX_DELAY) {
        g_unbounded_waits++;
        s->cv.wait(lock, given);
    } else if (!s->cv.wait_for(lock, std::chrono::milliseconds(ticks), given)) {
        return pdFALSE;
    }
    s->given = false;
    return pdTRUE;
}

extern "C" BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    scheduling_point();
    {
        // Its taker returns only once the give has let go of the semaphore, as
        // IDF's take re-enters the queue's critical section before returning.
        std::lock_guard<std::mutex> lock(s->mu);
        s->given = true;
        s->cv.notify_all();
    }
    scheduling_point();
    return pdTRUE;
}

extern "C" void vSemaphoreDelete(SemaphoreHandle_t s) {
    delete s;
    g_live_semaphores--;
}

// ---- Timer service task ------------------------------------------------------

static std::mutex g_timer_mu;
static std::condition_variable g_timer_cv;
static std::deque<std::function<void()>> g_timer_queue;
static bool g_timer_stop;
static std::atomic<int> g_pend_calls{0}, g_pend_failures_left{0};

extern "C" BaseType_t xTimerPendFunctionCall(PendedFunction_t fn, void *arg1, uint32_t arg2,
                                             TickType_t ticks) {
    g_pend_calls++;
    CHECK(ticks != portMAX_DELAY, "unbounded wait on the timer queue");
    if (g_pend_failures_left.load() > 0) {
        g_pend_failures_left--;  // a full timer queue
        std::this_thread::sleep_for(std::chrono::milliseconds(ticks < 5 ? ticks : 5));
        return pdFAIL;
    }
    {
        std::lock_guard<std::mutex> lock(g_timer_mu);
        g_timer_queue.push_back([fn, arg1, arg2] { fn(arg1, arg2); });
        g_timer_cv.notify_all();
    }
    scheduling_point();  // the timer task may delete it now
    return pdPASS;
}

static void timer_service() {
    for (;;) {
        std::function<void()> work;
        {
            std::unique_lock<std::mutex> lock(g_timer_mu);
            g_timer_cv.wait(lock, [] { return g_timer_stop || !g_timer_queue.empty(); });
            if (g_timer_queue.empty()) return;
            work = std::move(g_timer_queue.front());
            g_timer_queue.pop_front();
        }
        work();
    }
}

// ---- The verifier the worker runs --------------------------------------------

enum class Mode {
    Accept,       // returns at once
    Cooperative,  // runs until `expired`, like the real verifier between primitives
    Stall,        // ignores `expired` until released
};

static std::atomic<Mode> g_mode{Mode::Accept};
// The caller's `cancelled`; with g_finish_cancels, an accepting verifier sets
// it as it finishes.
static std::atomic<bool> g_cancel{false}, g_finish_cancels{false};
static std::atomic<bool> g_release{false}, g_verifying{false}, g_stall_saw_expiry{false};
static std::atomic<int> g_verify_calls{0};
static std::mutex g_seen_mu;
static Bytes g_seen_bundle, g_seen_responder, g_seen_nonce;
static const uint8_t *g_seen_bundle_ptr;
static int64_t g_seen_deadline;
static uint64_t g_seen_now;
static unsigned g_seen_priority;
static volatile uint32_t g_sink;

extern "C" void noise_device_key_attestation_verify_until(noise_device_key_attestation_expired_fn expired,
                                                  void *expired_ctx,
                                                  const noise_device_key_attestation_request_t *req,
                                                  noise_device_key_attestation_result_t *res) {
    g_verify_calls++;
    g_verifying = true;
    {
        std::lock_guard<std::mutex> lock(g_seen_mu);
        g_seen_bundle.assign(req->bundle, req->bundle + req->bundle_len);
        g_seen_responder.assign(req->responder_static_key, req->responder_static_key + 32);
        g_seen_nonce.assign(req->client_nonce, req->client_nonce + 32);
        g_seen_bundle_ptr = req->bundle;
        g_seen_deadline = req->deadline_us;
        g_seen_now = req->now_unix_s;
        g_seen_priority = uxTaskPriorityGet(nullptr);
    }
    // Keeps reading the request, so ASan sees any use of the caller's buffers.
    auto touch = [req] {
        uint32_t sum = 0;
        for (size_t i = 0; i < req->bundle_len; i++) sum += req->bundle[i];
        sum += req->responder_static_key[0] + req->client_nonce[31];
        g_sink = sum;
    };
    switch (g_mode.load()) {
        case Mode::Accept:
            touch();
            *res = {true, "ok", 1787100000ull, false};
            if (g_finish_cancels) {
                std::this_thread::sleep_for(std::chrono::milliseconds(g_verify_calls % 3 * 25));
                g_cancel = true;
            }
            break;
        case Mode::Cooperative:
            while (!expired(expired_ctx)) {
                touch();
                std::this_thread::sleep_for(1ms);
            }
            *res = {false, "deadline_exceeded", 0, true};
            break;
        case Mode::Stall:
            while (!g_release) {
                touch();
                std::this_thread::sleep_for(1ms);
            }
            g_stall_saw_expiry = expired(expired_ctx);
            *res = {true, "ok", 1787100000ull, false};
            break;
    }
    g_verifying = false;
}

// ---- Helpers -----------------------------------------------------------------

// Request buffers on the heap, so freeing them right after the call lets ASan
// catch a worker still reading them.
struct Call {
    uint8_t *bundle = nullptr;
    size_t bundle_len = 0;
    uint8_t *responder = nullptr;
    uint8_t *nonce = nullptr;
    noise_device_key_attestation_request_t req = {};

    explicit Call(int64_t deadline_us, size_t len = 3000) : bundle_len(len) {
        bundle = static_cast<uint8_t *>(malloc(len ? len : 1));
        for (size_t i = 0; i < len; i++) bundle[i] = static_cast<uint8_t>(i * 7 + 1);
        responder = static_cast<uint8_t *>(malloc(32));
        nonce = static_cast<uint8_t *>(malloc(32));
        memset(responder, 0x41, 32);
        memset(nonce, 0x42, 32);
        req = {bundle, len, responder, nonce, 1787184000, deadline_us};
    }
    ~Call() { release(); }
    void release() {
        free(bundle);
        free(responder);
        free(nonce);
        bundle = responder = nonce = nullptr;
    }
    Call(const Call &) = delete;
    Call &operator=(const Call &) = delete;
};

struct Outcome {
    noise_device_key_attestation_result_t result;
    int64_t elapsed_ms;
};

static Outcome verify(Call &call, void *ctx = nullptr) {
    Outcome out = {};
    out.result = {true, "unset", 99, false};
    int64_t t0 = esp_timer_get_time();
    noise_device_key_attestation_verify_on_worker(ctx, &call.req, &out.result);
    out.elapsed_ms = (esp_timer_get_time() - t0) / 1000;
    CHECK(out.result.error != nullptr, "no label");
    return out;
}

static bool is(const noise_device_key_attestation_result_t &r, bool ok, const char *label, bool local) {
    return r.ok == ok && strcmp(r.error, label) == 0 && r.local == local;
}

static int64_t in_ms(int64_t ms) { return esp_timer_get_time() + ms * 1000; }

// Every task, semaphore and allocation is gone within `ms`.
static void expect_quiet(const char *what, int ms = 3000) {
    int64_t until = in_ms(ms);
    for (;;) {
        if (g_live_tasks == 0 && g_live_semaphores == 0 && live_allocs() == 0) return;
        if (esp_timer_get_time() >= until) break;
        std::this_thread::sleep_for(2ms);
    }
    CHECK(false, "%s: %d tasks, %d semaphores, %zu allocations left", what, g_live_tasks.load(),
          g_live_semaphores.load(), live_allocs());
}

// ---- Tests -------------------------------------------------------------------

static void test_verdict_comes_back() {
    g_mode = Mode::Accept;
    Call call(in_ms(2000));
    {
        std::lock_guard<std::mutex> lock(g_heap_mu);
        g_alloc_log.clear();
    }
    Outcome out = verify(call);
    CHECK(is(out.result, true, "ok", false) && out.result.authenticated_unix_s == 1787100000ull,
          "verdict: %s", out.result.error);
    // Finished work is torn down before the call returns.
    CHECK(g_live_tasks == 0 && g_live_semaphores == 0 && live_allocs() == 0,
          "resources left after a finished check");
    std::lock_guard<std::mutex> lock(g_seen_mu);
    CHECK(g_seen_bundle == Bytes(call.bundle, call.bundle + call.bundle_len), "bundle bytes");
    CHECK(g_seen_bundle_ptr != call.bundle, "the worker must read its own copy");
    CHECK(g_seen_responder == Bytes(32, 0x41) && g_seen_nonce == Bytes(32, 0x42), "binding");
    CHECK(g_seen_deadline == call.req.deadline_us && g_seen_now == call.req.now_unix_s,
          "deadline and time passed through");
    CHECK(g_seen_priority == kCallerPriority, "the worker runs at the caller's priority");
    CHECK(g_last_stack_depth == 10 * 1024
              && g_last_stack_caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          "no-PSRAM worker stack");
    std::lock_guard<std::mutex> heap(g_heap_mu);
    bool internal_job = false, psram_bundle = false;
    for (const auto &a : g_alloc_log) {
        if (a.second & MALLOC_CAP_INTERNAL) internal_job = true;
        if (a.first == call.bundle_len && (a.second & MALLOC_CAP_SPIRAM)) psram_bundle = true;
    }
    CHECK(internal_job && psram_bundle, "job in internal RAM, bundle copy PSRAM-preferred");
}

static void test_default_deadline_is_the_handshake_timeout() {
    g_mode = Mode::Accept;
    Call call(0);
    int64_t before = esp_timer_get_time();
    Outcome out = verify(call);
    int64_t after = esp_timer_get_time();
    CHECK(is(out.result, true, "ok", false), "no deadline given: %s", out.result.error);
    const int64_t timeout = static_cast<int64_t>(NOISE_DEVICE_KEY_HANDSHAKE_TIMEOUT_MS) * 1000;
    std::lock_guard<std::mutex> lock(g_seen_mu);
    CHECK(g_seen_deadline >= before + timeout && g_seen_deadline <= after + timeout,
          "default deadline %lld not within the handshake timeout", (long long)g_seen_deadline);
}

static void test_passed_deadline_starts_nothing() {
    int created = g_tasks_created, calls = g_verify_calls;
    Call call(esp_timer_get_time() - 1);
    Outcome out = verify(call);
    CHECK(is(out.result, false, "deadline_exceeded", true), "late: %s", out.result.error);
    CHECK(g_tasks_created == created && g_verify_calls == calls, "work started after the deadline");
    expect_quiet("passed deadline", 0);
}

static void test_cooperative_verifier_stops_at_the_deadline() {
    g_mode = Mode::Cooperative;
    Call call(in_ms(150));
    Outcome out = verify(call);
    CHECK(is(out.result, false, "deadline_exceeded", true), "cooperative: %s", out.result.error);
    CHECK(out.elapsed_ms >= 140 && out.elapsed_ms < 1500, "returned after %lld ms",
          (long long)out.elapsed_ms);
    call.release();
    expect_quiet("cooperative deadline");
}

static void test_stalled_worker_is_abandoned_and_cleans_up() {
    g_mode = Mode::Stall;
    g_release = false;
    g_stall_saw_expiry = false;
    int sets = g_priority_sets;
    Call call(in_ms(150));
    Outcome out = verify(call);
    CHECK(is(out.result, false, "deadline_exceeded", true), "stalled: %s", out.result.error);
    CHECK(out.elapsed_ms >= 140 && out.elapsed_ms < 1500, "waited %lld ms past a 150 ms deadline",
          (long long)out.elapsed_ms);
    CHECK(g_verifying && g_live_tasks == 1, "the worker is left running");
    CHECK(g_priority_sets == sets + 1 && g_last_priority_set == tskIDLE_PRIORITY + 1,
          "an abandoned worker drops to the lowest application priority");
    // The handshake frees its buffers as soon as the call returns.
    call.release();
    std::this_thread::sleep_for(20ms);

    // While it runs, another check is refused at once and starts nothing.
    int created = g_tasks_created, calls = g_verify_calls;
    {
        g_mode = Mode::Accept;
        Call second(in_ms(2000));
        Outcome busy = verify(second);
        CHECK(is(busy.result, false, "worker_busy", true), "second check: %s", busy.result.error);
        CHECK(busy.elapsed_ms < 100 && g_tasks_created == created && g_verify_calls == calls,
              "a busy refusal must not wait or start a worker");
        g_mode = Mode::Stall;
    }

    // It ends on its own: a full timer queue is retried, then the timer task
    // deletes it and frees the job.
    int pends = g_pend_calls;
    g_pend_failures_left = 2;
    g_release = true;
    expect_quiet("abandoned worker");
    CHECK(g_pend_calls == pends + 3, "reap pended %d times", g_pend_calls.load() - pends);
    CHECK(g_stall_saw_expiry, "the abandoned worker's expiry check must report the stop");

    g_mode = Mode::Accept;
    Call third(in_ms(2000));
    Outcome after = verify(third);
    CHECK(is(after.result, true, "ok", false), "after the reap: %s", after.result.error);
    expect_quiet("after the reap", 0);
}

static bool cancel_requested(void *arg) {
    return static_cast<std::atomic<bool> *>(arg)->load();
}

static void test_cancel_returns_promptly() {
    g_mode = Mode::Stall;
    g_release = false;
    g_stall_saw_expiry = false;
    g_cancel = false;
    noise_device_key_attestation_worker_ctx_t ctx = {cancel_requested, &g_cancel};
    std::thread stopper([] {
        std::this_thread::sleep_for(60ms);
        g_cancel = true;
    });
    Call call(in_ms(5000));
    Outcome out = verify(call, &ctx);
    stopper.join();
    CHECK(is(out.result, false, "cancelled", true), "cancelled: %s", out.result.error);
    CHECK(out.elapsed_ms >= 50 && out.elapsed_ms < 1000, "cancel took %lld ms",
          (long long)out.elapsed_ms);
    call.release();
    g_release = true;
    expect_quiet("cancelled worker");
    // Long before its deadline, so only the caller's stop can say this.
    CHECK(g_stall_saw_expiry, "a cancelled worker's expiry check must report the stop");
    g_mode = Mode::Accept;
}

// The verifier finishes just as the caller gives up: either verdict, and the
// job and the worker are freed once, after the give.
static void test_finished_as_the_caller_gives_up() {
    g_mode = Mode::Accept;
    g_finish_cancels = true;
    noise_device_key_attestation_worker_ctx_t ctx = {cancel_requested, &g_cancel};
    for (int i = 0; i < 20; i++) {
        g_cancel = false;
        Call call(in_ms(5000));
        Outcome out = verify(call, &ctx);
        CHECK(is(out.result, true, "ok", false) || is(out.result, false, "cancelled", true),
              "finished at the cancel: %s", out.result.error);
        call.release();
        expect_quiet("finished at the cancel");
    }
    g_finish_cancels = false;
}

static void test_local_failures_leak_nothing() {
    g_mode = Mode::Accept;
    {
        g_fail_task_create = true;
        Call call(in_ms(1000));
        Outcome out = verify(call);
        g_fail_task_create = false;
        CHECK(is(out.result, false, "worker_unavailable", true), "no task: %s", out.result.error);
        expect_quiet("no task", 0);
    }
    {
        g_fail_semaphore = true;
        Call call(in_ms(1000));
        Outcome out = verify(call);
        g_fail_semaphore = false;
        CHECK(is(out.result, false, "out_of_memory", true), "no semaphore: %s", out.result.error);
        expect_quiet("no semaphore", 0);
    }
    for (int which : {0, 1}) {  // the job, then the bundle copy
        int created = g_tasks_created;
        {
            std::lock_guard<std::mutex> lock(g_heap_mu);
            g_allocs_until_failure = which;
        }
        Call call(in_ms(1000));
        Outcome out = verify(call);
        CHECK(is(out.result, false, "out_of_memory", true), "allocation %d: %s", which,
              out.result.error);
        CHECK(g_tasks_created == created, "allocation %d: started a worker", which);
        expect_quiet("allocation failure", 0);
    }
    {
        // An empty bundle still reaches the verifier, which labels it.
        Call call(in_ms(1000), 0);
        Outcome out = verify(call);
        CHECK(is(out.result, true, "ok", false), "empty bundle: %s", out.result.error);
        std::lock_guard<std::mutex> lock(g_seen_mu);
        CHECK(g_seen_bundle.empty(), "empty bundle passed through");
        expect_quiet("empty bundle", 0);
    }
}

int main() {
    std::thread timer(timer_service);
    test_verdict_comes_back();
    test_default_deadline_is_the_handshake_timeout();
    test_passed_deadline_starts_nothing();
    test_cooperative_verifier_stops_at_the_deadline();
    test_stalled_worker_is_abandoned_and_cleans_up();
    test_cancel_returns_promptly();
    test_finished_as_the_caller_gives_up();
    test_local_failures_leak_nothing();
    CHECK(g_unbounded_waits == 0, "%d unbounded semaphore waits", g_unbounded_waits.load());
    CHECK(!g_task_returned, "a worker returned from its task function instead of parking");
    {
        std::lock_guard<std::mutex> lock(g_timer_mu);
        g_timer_stop = true;
        g_timer_cv.notify_all();
    }
    timer.join();
    printf("attestation worker harness: all checks passed\n");
    return 0;
}
