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

// See ble_commands_task.h.

#include "sdkconfig.h"

#if CONFIG_HOMEHUB_BLE_COMMANDS

#include "ble_commands_task.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "noise_control.h"

typedef struct {
    char command[24];
    char request_id[64];
    uint64_t session_generation;
    cJSON *params;
} job_t;

static QueueHandle_t s_jobs;

// A NULL job is ble_commands_session_ended()'s cleanup, in queue order.
static void worker(void *arg) {
    (void)arg;
    job_t *job;
    for (;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) != pdTRUE) continue;
        if (!job) {
            ble_commands_cleanup();
            continue;
        }
        cJSON *result = ble_commands_run(job->command, job->params);
        noise_ctrl_send_command_result(job->session_generation, job->request_id, result);
        cJSON_Delete(job->params);
        free(job);
    }
}

void ble_commands_session_ended(void) {
    if (!s_jobs) return;   // no command has run: nothing to clean up
    job_t *cleanup = NULL;
    // The queue holds at most 4 commands; wait briefly rather than skip.
    if (xQueueSend(s_jobs, &cleanup, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW("link.ble_cmd", "session ended: BLE cleanup not queued");
    }
}

cJSON *ble_commands_handle(const char *command, const cJSON *params,
                           const char *request_id, uint64_t session_generation) {
    if (!ble_commands_handles(command)) return ble_commands_error("unsupported", "unknown BLE command");
    if (!request_id || strlen(request_id) >= sizeof(((job_t *)0)->request_id)) {
        return ble_commands_error("invalid_params", "request_id is invalid");
    }
    if (!s_jobs) {
        s_jobs = xQueueCreate(4, sizeof(job_t *));
        // NimBLE calls and cJSON results need some stack; 6 KB in internal RAM.
        if (!s_jobs || xTaskCreate(worker, "ble_cmd", 6144, NULL, 4, NULL) != pdPASS) {
            if (s_jobs) vQueueDelete(s_jobs);
            s_jobs = NULL;
            return ble_commands_error("out_of_memory", "failed to start the BLE command task");
        }
    }
    job_t *job = calloc(1, sizeof(*job));
    if (!job) return ble_commands_error("out_of_memory", "out of memory");
    strncpy(job->command, command, sizeof(job->command) - 1);
    strncpy(job->request_id, request_id, sizeof(job->request_id) - 1);
    job->session_generation = session_generation;
    job->params = params ? cJSON_Duplicate(params, 1) : NULL;
    if ((params && !job->params) || xQueueSend(s_jobs, &job, 0) != pdTRUE) {
        cJSON_Delete(job->params);
        free(job);
        return ble_commands_error("busy", "too many BLE commands queued; try again");
    }
    cJSON *async = cJSON_CreateObject();
    cJSON_AddBoolToObject(async, "_async", true);
    return async;
}

#endif  // CONFIG_HOMEHUB_BLE_COMMANDS
