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

/* main/helper_task.h with its stacks in PSRAM, against a fake FreeRTOS: a helper that ends itself never deletes
 * itself WithCaps (ESP-IDF then creates a cleanup task in internal RAM, and aborts when it can't); it hands itself
 * to the timer service task, which deletes it as another task, allocating nothing. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "freertos/timers.h"
#include "helper_task.h"

#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "%s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } } while (0)

static TaskHandle_t g_current = (TaskHandle_t)0x1000;
static int g_self_deletes, g_other_deletes, g_pends, g_suspends;
static TaskHandle_t g_deleted;
static PendedFunction_t g_pended;
static void *g_pended_arg;
static jmp_buf g_parked;

TaskHandle_t xTaskGetCurrentTaskHandle(void) { return g_current; }

void vTaskDeleteWithCaps(TaskHandle_t task) {
    if (task == NULL || task == g_current) {
        g_self_deletes++;   /* the path that allocates a cleanup task */
        return;
    }
    g_other_deletes++;
    g_deleted = task;
}

BaseType_t xTimerPendFunctionCall(PendedFunction_t fn, void *arg1, uint32_t arg2, TickType_t ticks) {
    (void)arg2;
    CHECK(ticks == portMAX_DELAY, "the hand-off should wait for room in the timer queue");
    g_pends++;
    g_pended = fn;
    g_pended_arg = arg1;
    return pdPASS;
}

void vTaskSuspend(TaskHandle_t task) {
    CHECK(task == NULL, "only a helper parks itself");
    g_suspends++;
    longjmp(g_parked, 1);   /* never resumed: the timer task deletes it */
}

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                       TaskHandle_t *out) {
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)out;
    return pdFAIL;
}
void vTaskDelete(TaskHandle_t task) { (void)task; CHECK(0, "a WithCaps helper deleted with vTaskDelete"); }
BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                               TaskHandle_t *out, uint32_t caps) {
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)out; (void)caps;
    return pdFAIL;
}

static void reset(void) {
    g_current = (TaskHandle_t)0x1000;
    g_self_deletes = g_other_deletes = g_pends = g_suspends = 0;
    g_deleted = NULL;
    g_pended = NULL;
    g_pended_arg = NULL;
}

/* A helper ending itself, as NULL or by its own handle. */
static void ends_itself(TaskHandle_t as) {
    reset();
    TaskHandle_t self = g_current;
    if (!setjmp(g_parked)) {
        helper_task_delete(as);
        CHECK(0, "a helper ending itself went on running");
    }
    CHECK(g_self_deletes == 0, "a helper deleted itself WithCaps (an allocating cleanup task)");
    CHECK(g_pends == 1 && g_pended && g_pended_arg == (void *)self && g_suspends == 1,
          "the helper should hand itself to the timer task and park (pends=%d suspends=%d)", g_pends, g_suspends);

    g_current = (TaskHandle_t)0x2000;   /* the timer service task */
    g_pended(g_pended_arg, 0);
    CHECK(g_self_deletes == 0 && g_other_deletes == 1 && g_deleted == self,
          "the timer task should delete the parked helper as another task");
}

int main(void) {
    ends_itself(NULL);
    ends_itself((TaskHandle_t)0x1000);

    /* Cancelling another helper deletes it at once, which allocates nothing either. */
    reset();
    helper_task_delete((TaskHandle_t)0x3000);
    CHECK(g_other_deletes == 1 && g_deleted == (TaskHandle_t)0x3000 && g_pends == 0 && g_self_deletes == 0,
          "cancelling another helper should delete it directly");
    puts("ok");
    return 0;
}
