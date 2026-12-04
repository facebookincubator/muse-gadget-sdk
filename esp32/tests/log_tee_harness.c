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

/* The log tee (components/log_tee) on threads: many tasks logging at once, logging from inside the logger,
 * from an interrupt, and a reset holding the tee off. FreeRTOS mutexes are pthread mutexes with an owner and
 * timed takes; a task is a thread; ticks are milliseconds. */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "esp_log_write.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "log_tee.h"

#define TASKS 8
#define LINES 3000
#define CONSOLE_BYTES (8u << 20)

static void fail_at(const char *file, int line, const char *fmt, ...)
{
    va_list args;
    fprintf(stderr, "%s:%d: ", file, line);
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
    exit(1);
}
#define CHECK(c, ...) do { if (!(c)) fail_at(__FILE__, __LINE__, __VA_ARGS__); } while (0)

/* ---- FreeRTOS on pthreads ---- */

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    void *owner;
} fake_mutex_t;

static __thread int t_task;          /* its address is the task's handle */
static __thread bool t_in_isr;

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    fake_mutex_t *f = calloc(1, sizeof(*f));
    pthread_mutex_init(&f->m, NULL);
    pthread_cond_init(&f->c, NULL);
    return f;
}

void vSemaphoreDelete(SemaphoreHandle_t s) { free(s); }

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ms)
{
    fake_mutex_t *f = s;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    until.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&f->m);
    CHECK(f->owner != &t_task, "a task took a mutex it holds (it would deadlock on the device)");
    while (f->owner) {
        if (ms == portMAX_DELAY) {
            pthread_cond_wait(&f->c, &f->m);
        } else if (pthread_cond_timedwait(&f->c, &f->m, &until) == ETIMEDOUT && f->owner) {
            pthread_mutex_unlock(&f->m);
            return pdFALSE;
        }
    }
    f->owner = &t_task;
    pthread_mutex_unlock(&f->m);
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    fake_mutex_t *f = s;
    pthread_mutex_lock(&f->m);
    CHECK(f->owner == &t_task, "a task gave a mutex it doesn't hold");
    f->owner = NULL;
    pthread_cond_broadcast(&f->c);
    pthread_mutex_unlock(&f->m);
    return pdTRUE;
}

void *xSemaphoreGetMutexHolder(SemaphoreHandle_t s)
{
    fake_mutex_t *f = s;
    pthread_mutex_lock(&f->m);
    void *owner = f->owner;
    pthread_mutex_unlock(&f->m);
    return owner;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &t_task; }
BaseType_t xTaskGetSchedulerState(void) { return taskSCHEDULER_RUNNING; }
bool xPortCanYield(void) { return !t_in_isr; }

/* ---- the ESP log hook and the console behind it ---- */

static _Atomic(vprintf_like_t) g_hook;
static pthread_mutex_t g_console_lock = PTHREAD_MUTEX_INITIALIZER;
static char *g_console;
static size_t g_console_len;
static __thread bool t_log_from_console;   /* the console logs a line of its own while printing this one */
static __thread bool t_log_from_sink;      /* a sink logs (breaking its contract) while taking this line */

vprintf_like_t esp_log_set_vprintf(vprintf_like_t sink)
{
    return atomic_exchange(&g_hook, sink);
}

static int log_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
static int log_line(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int r = atomic_load(&g_hook)(format, args);
    va_end(args);
    return r;
}

static int console(const char *format, va_list args)
{
    char line[1024];
    int n = vsnprintf(line, sizeof(line), format, args);
    pthread_mutex_lock(&g_console_lock);
    if (n > 0 && g_console_len + (size_t)n < CONSOLE_BYTES) {
        memcpy(g_console + g_console_len, line, (size_t)n);
        g_console_len += (size_t)n;
        g_console[g_console_len] = 0;
    }
    pthread_mutex_unlock(&g_console_lock);
    if (t_log_from_console) {
        t_log_from_console = false;
        log_line("I (2) nest: logged by the console\n");
    }
    return n;
}

static size_t console_count(const char *needle)
{
    pthread_mutex_lock(&g_console_lock);
    size_t k = 0;
    for (const char *p = g_console; (p = strstr(p, needle)) != NULL; p++) {
        k++;
    }
    pthread_mutex_unlock(&g_console_lock);
    return k;
}

/* ---- sinks ---- */

/* Each test line: "I (<n>) t<task>: n=<n> <payload>|<check>\n", payload n % 300 characters. */
static uint32_t check_of(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ (unsigned char)s[i]) * 16777619u;
    }
    return h;
}

static void payload_of(int task, int n, char *out)
{
    int len = n % 300;
    for (int i = 0; i < len; i++) {
        out[i] = (char)('a' + (task * 7 + n + i) % 26);
    }
    out[len] = 0;
}

typedef struct {
    atomic_int inside;               /* sinks never overlap: the tee hands out one line at a time */
    int next[TASKS];                 /* each task's lines arrive in order, each once */
    int lines;
    int other;                       /* lines not from the concurrency test */
    int stale;                       /* lines turned away: they came in before a reset */
    char last[512];
} seen_t;

static seen_t g_a, g_b;
static atomic_int g_any_inside;
static size_t g_buf_bytes = 160;   /* the tee's buffer: the largest line_bytes added so far */

static atomic_int g_generation;     /* a reset's count: a line keeps the one it came in with (wanted_a) */
static atomic_int g_stall_ms;       /* sink A holds the lock this long on its next "stall" line */
static atomic_int g_stalling;       /* sink A is inside its stall */

static void take(seen_t *s, const char *text, size_t len, size_t full)
{
    CHECK(atomic_fetch_add(&g_any_inside, 1) == 0, "two sinks ran at once: the line buffer was shared");
    CHECK(atomic_fetch_add(&s->inside, 1) == 0, "a sink ran twice at once");
    CHECK(strlen(text) == len, "len %zu doesn't match the text (%zu)", len, strlen(text));
    CHECK(len == (full < g_buf_bytes ? full : g_buf_bytes - 1), "len %zu for a %zu-byte line", len, full);
    int ts, task, n;
    if (sscanf(text, "I (%d) t%d: n=%d ", &ts, &task, &n) == 3) {
        char payload[400];
        payload_of(task, n, payload);
        char want[600];
        int wn = snprintf(want, sizeof(want), "I (%d) t%d: n=%d %s|", ts, task, n, payload);
        int wfull = snprintf(want + wn, sizeof(want) - (size_t)wn, "%08x\n", check_of(payload, strlen(payload))) + wn;
        CHECK(full == (size_t)wfull, "line t%d n=%d: full %zu, want %d", task, n, full, wfull);
        CHECK(memcmp(text, want, len) == 0, "line t%d n=%d arrived torn:\n%s\nwant\n%s", task, n, text, want);
        CHECK(task >= 0 && task < TASKS && s->next[task] == n,
              "task %d: line %d arrived, %d was next (lost, doubled or out of order)", task, n, s->next[task]);
        s->next[task]++;
        s->lines++;
        if ((n & 63) == 0) {
            sched_yield();           /* stretch the time the lock is held */
        }
    } else {
        s->other++;
        snprintf(s->last, sizeof(s->last), "%s", text);
    }
    if (t_log_from_sink) {
        t_log_from_sink = false;
        log_line("I (3) nest: logged by a sink\n");
    }
    atomic_fetch_sub(&s->inside, 1);
    atomic_fetch_sub(&g_any_inside, 1);
}

/* A: every line, stamped with the generation it came in with; a line from before a reset is turned away. */
static bool wanted_a(uint32_t *token)
{
    *token = (uint32_t)atomic_load(&g_generation);
    return true;
}

static void line_a(const char *text, size_t len, size_t full, uint32_t token)
{
    if (strstr(text, "stall:") && atomic_load(&g_stall_ms)) {
        atomic_store(&g_stalling, 1);
        usleep((useconds_t)atomic_exchange(&g_stall_ms, 0) * 1000);
        atomic_store(&g_stalling, 0);
    }
    if (token != (uint32_t)atomic_load(&g_generation)) {
        g_a.stale++;
        return;
    }
    take(&g_a, text, len, full);
}

static void line_b(const char *text, size_t len, size_t full, uint32_t token)
{
    CHECK(token == 7, "B's token didn't come back with its line");
    take(&g_b, text, len, full);
}

/* B only wants the even tasks' lines, and the lines of tasks that aren't test tasks. */
static __thread int t_id = -1;
static bool wanted_b(uint32_t *token)
{
    *token = 7;
    return t_id < 0 || t_id % 2 == 0;
}

static const log_tee_sink_t g_sink_a = {.line_bytes = 512, .wanted = wanted_a, .line = line_a};
static const log_tee_sink_t g_sink_b = {.line_bytes = 160, .wanted = wanted_b, .line = line_b};

static bool never(uint32_t *token) { (void)token; return false; }
static void unused_line(const char *t, size_t l, size_t f, uint32_t k)
{
    (void)t; (void)l; (void)f; (void)k;
    CHECK(0, "an unwanted sink got a line");
}
static const log_tee_sink_t g_spare[3] = {
    {.line_bytes = 64, .wanted = never, .line = unused_line},
    {.line_bytes = 64, .wanted = never, .line = unused_line},
    {.line_bytes = 64, .wanted = never, .line = unused_line},
};

/* ---- tests ---- */

static void test_adding_sinks(void)
{
    CHECK(log_tee_add(&g_sink_b), "first sink refused");
    CHECK(atomic_load(&g_hook) != console, "the hook wasn't installed");
    /* With only B's 160 bytes, a long line reaches B cut (take() compares what it got with the line's start). */
    char payload[400];
    payload_of(0, 299, payload);
    g_b.next[0] = 299;
    log_line("I (%d) t%d: n=%d %s|%08x\n", 299, 0, 299, payload, check_of(payload, strlen(payload)));
    CHECK(g_b.lines == 1, "B didn't get the long line");
    CHECK(log_tee_add(&g_sink_a), "second sink refused");
    g_buf_bytes = 512;
    CHECK(log_tee_add(&g_sink_a), "the same sink again isn't a no-op");
    CHECK(log_tee_add(&g_spare[0]) && log_tee_add(&g_spare[1]), "third or fourth sink refused");
    CHECK(!log_tee_add(&g_spare[2]), "a fifth sink was taken");
    /* The buffer grew for A: the same long line reaches A whole. */
    g_a.next[0] = g_b.next[0] = 299;
    log_line("I (%d) t%d: n=%d %s|%08x\n", 299, 0, 299, payload, check_of(payload, strlen(payload)));
    CHECK(g_a.lines == 1 && g_b.lines == 2, "long line: A %d, B %d", g_a.lines, g_b.lines);
    memset(g_a.next, 0, sizeof(g_a.next));
    memset(g_b.next, 0, sizeof(g_b.next));
    g_a.lines = g_b.lines = 0;
}

static void *logger(void *arg)
{
    t_id = (int)(intptr_t)arg;
    char payload[400];
    for (int n = 0; n < LINES; n++) {
        payload_of(t_id, n, payload);
        log_line("I (%d) t%d: n=%d %s|%08x\n", n, t_id, n, payload, check_of(payload, strlen(payload)));
    }
    return NULL;
}

static void test_tasks_logging_at_once(void)
{
    uint32_t missed = log_tee_missed();
    pthread_t t[TASKS];
    for (int i = 0; i < TASKS; i++) {
        CHECK(pthread_create(&t[i], NULL, logger, (void *)(intptr_t)i) == 0, "thread");
    }
    for (int i = 0; i < TASKS; i++) {
        pthread_join(t[i], NULL);
    }
    for (int i = 0; i < TASKS; i++) {
        CHECK(g_a.next[i] == LINES, "A got %d of task %d's %d lines", g_a.next[i], i, LINES);
        CHECK(g_b.next[i] == (i % 2 == 0 ? LINES : 0), "B got %d of task %d's lines", g_b.next[i], i);
    }
    CHECK(console_count(": n=") == (size_t)TASKS * LINES + 2, "console printed %zu lines", console_count(": n="));
    CHECK(log_tee_missed() == missed, "lines missed with no reason to");
}

static void test_logging_from_the_console(void)
{
    /* The console prints after the sinks have their line and the lock is free: a line it logs is a line. */
    int a = g_a.other, b = g_b.other;
    uint32_t missed = log_tee_missed();
    t_log_from_console = true;
    log_line("I (1) outer: printed by the console\n");
    CHECK(g_a.other == a + 2 && g_b.other == b + 2, "both lines didn't reach the sinks");
    CHECK(strcmp(g_a.last, "I (2) nest: logged by the console\n") == 0, "sink A: %s", g_a.last);
    CHECK(log_tee_missed() == missed, "a line logged by the console was missed");
    CHECK(console_count("nest: logged by the console") == 1, "the console's own line wasn't printed");
}

static void test_logging_from_a_sink(void)
{
    /* Against the contract, a sink (B, the first added) logs: no deadlock, the line being handed out isn't
     * overwritten (A, after B, still gets it whole), and the sink's own line goes to the console only, counted. */
    int a = g_a.other;
    uint32_t missed = log_tee_missed();
    t_log_from_sink = true;
    log_line("I (1) outer: a sink logs while taking this\n");
    CHECK(g_a.other == a + 1 && strcmp(g_a.last, "I (1) outer: a sink logs while taking this\n") == 0,
          "the line was overwritten under the sinks: %s", g_a.last);
    CHECK(log_tee_missed() == missed + 1, "the sink's line wasn't counted as missed");
    CHECK(console_count("nest: logged by a sink") == 1, "the sink's line didn't reach the console");
}

static void test_logging_from_an_interrupt(void)
{
    int a = g_a.other;
    uint32_t missed = log_tee_missed();
    t_in_isr = true;
    log_line("I (1) isr: no waiting here\n");
    t_in_isr = false;
    CHECK(g_a.other == a, "a sink got a line from an interrupt");
    CHECK(log_tee_missed() == missed + 1, "the interrupt's line wasn't counted");
    CHECK(console_count("isr: no waiting here") == 1, "the interrupt's line didn't reach the console");
}

static void *one_line(void *arg)
{
    log_line("I (1) wait: %s\n", (const char *)arg);
    return NULL;
}

static void wait_for_stall(void)
{
    for (int i = 0; i < 2000 && !atomic_load(&g_stalling); i++) {
        usleep(1000);
    }
    CHECK(atomic_load(&g_stalling), "the stalling line never reached the sink");
}

static void test_a_reset_while_a_line_waits(void)
{
    /* A line comes in, then waits for the lock (a sink holds it); a reset happens meanwhile. The line reaches the
     * sink with the generation it came in with, and is turned away: nothing logged before a reset lands after it. */
    int a = g_a.other, stale = g_a.stale;
    uint32_t missed = log_tee_missed();
    atomic_store(&g_stall_ms, 300);
    pthread_t holder, waiter;
    pthread_create(&holder, NULL, one_line, "stall: holds the lock");
    wait_for_stall();
    pthread_create(&waiter, NULL, one_line, "came in before the reset");
    usleep(100 * 1000);
    atomic_fetch_add(&g_generation, 1);
    pthread_join(holder, NULL);
    pthread_join(waiter, NULL);
    CHECK(g_a.stale == stale + 2, "the lines from before the reset weren't turned away (%d)", g_a.stale - stale);
    CHECK(g_a.other == a, "a line from before the reset was taken after it: %s", g_a.last);
    CHECK(log_tee_missed() == missed, "a line that only waited was missed");
    CHECK(console_count("came in before the reset") == 1, "the waiting line didn't reach the console");
    log_line("I (1) wait: after the reset\n");
    CHECK(g_a.other == a + 1 && strstr(g_a.last, "after the reset"), "a line after the reset was lost");
}

static void test_the_wait_runs_out(void)
{
    /* Held past the tee's wait: the line goes to the console without the sinks, and is counted. */
    int a = g_a.other;
    uint32_t missed = log_tee_missed();
    atomic_store(&g_stall_ms, 1300);
    pthread_t holder, waiter;
    pthread_create(&holder, NULL, one_line, "stall: holds the lock too long");
    wait_for_stall();
    pthread_create(&waiter, NULL, one_line, "logged during a stuck sink");
    pthread_join(waiter, NULL);
    pthread_join(holder, NULL);
    CHECK(g_a.other == a + 1 && strstr(g_a.last, "holds the lock too long"), "the stalling line itself was lost");
    CHECK(log_tee_missed() == missed + 1, "the line given up on wasn't counted");
    CHECK(console_count("logged during a stuck sink") == 1, "the line given up on didn't reach the console");
}

int main(void)
{
    g_console = calloc(1, CONSOLE_BYTES + 1);
    atomic_store(&g_hook, console);
    test_adding_sinks();
    test_tasks_logging_at_once();
    test_logging_from_the_console();
    test_logging_from_a_sink();
    test_logging_from_an_interrupt();
    test_a_reset_while_a_line_waits();
    test_the_wait_runs_out();
    printf("log tee: %d tasks x %d lines, missed %u\n", TASKS, LINES, (unsigned)log_tee_missed());
    return 0;
}
