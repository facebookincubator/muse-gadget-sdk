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
 * Short-lived setup tasks (Wi-Fi scan refresh, provisioning, a pairing timeout)
 * whose stacks go to PSRAM on boards that opt in with
 * CONFIG_HOMEHUB_SETUP_TASKS_IN_PSRAM, sparing internal RAM.
 *
 * That option needs code and read-only data in PSRAM: flash and NVS writes
 * then leave the cache on. Elsewhere a flash write from a task with a PSRAM
 * stack asserts in esp_task_stack_is_sane_cache_disabled().
 *
 * A task started with helper_task_create() must end with helper_task_delete(),
 * whether it deletes itself (NULL) or another task cancels it: a plain
 * vTaskDelete() frees neither the stack nor the TCB of a task created WithCaps.
 *
 * Its end allocates nothing. A WithCaps task deleting itself has ESP-IDF create
 * a cleanup task in internal RAM, and abort() when it can't (idf_additions.c),
 * as muse_stack.h says; setup runs short of internal RAM, and a BLE peer can
 * pin some before setup is confirmed. So a helper ending itself hands itself
 * to FreeRTOS's timer service task and waits there, and that task deletes it
 * as another task, which waits until it's off every core and frees its stack
 * and TCB without allocating (as the attestation worker's abandoned task is,
 * noise_device_key_attestation_worker.cpp).
 *
 * The workers a BLE peer can start at will before setup is confirmed
 * (main/ble_server.c's delayed disconnect, subscribe, get_device_info,
 * pairing_ready and client_finished workers) aren't helpers: they stay plain tasks, whose
 * creation just fails when internal RAM is short.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if CONFIG_HOMEHUB_SETUP_TASKS_IN_PSRAM && CONFIG_SPIRAM_FETCH_INSTRUCTIONS && CONFIG_SPIRAM_RODATA
#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"
#include "freertos/timers.h"
#define HELPER_TASK_STACK_IN_PSRAM 1
#else
#define HELPER_TASK_STACK_IN_PSRAM 0
#endif

static inline BaseType_t helper_task_create(TaskFunction_t fn, const char *name,
                                            uint32_t stack_bytes, void *arg,
                                            UBaseType_t priority, TaskHandle_t *out)
{
#if HELPER_TASK_STACK_IN_PSRAM
    return xTaskCreateWithCaps(fn, name, stack_bytes, arg, priority, out,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return xTaskCreate(fn, name, stack_bytes, arg, priority, out);
#endif
}

#if HELPER_TASK_STACK_IN_PSRAM
// On the timer service task: deletes a helper that handed itself over and waits, parked.
static inline void helper_task_reap(void *task, uint32_t unused)
{
    (void)unused;
    vTaskDeleteWithCaps((TaskHandle_t)task);
}
#endif

static inline void helper_task_delete(TaskHandle_t task)
{
#if HELPER_TASK_STACK_IN_PSRAM
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (task == NULL || task == self) {
        // FreeRTOS's own queue, made at boot: a full one only delays this.
        while (xTimerPendFunctionCall(helper_task_reap, self, 0, portMAX_DELAY) != pdPASS) {
        }
        vTaskSuspend(NULL);   // deleted here by helper_task_reap()
    }
    vTaskDeleteWithCaps(task);
#else
    vTaskDelete(task);
#endif
}
