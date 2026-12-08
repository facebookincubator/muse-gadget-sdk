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

// The boot from app_main() (main.c) through app_run() (app.c) to the OTA
// boot's dispatch, against stubs that record each step: an OTA boot
// (CONFIG_HOMEHUB_OTA_BOOT) watches the SAFE key from its start, recovers
// storage and joins Wi-Fi, and starts no UI, audio or BLE before the update
// runs; a normal boot starts them all.
// test_link_ota.py generates boot_under_test.inc from the two sources.

#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

static char trace[2048];
static bool ota_requested;
static jmp_buf ota_ran;

static void step(const char *name) {
    strncat(trace, name, sizeof(trace) - strlen(trace) - 2);
    strcat(trace, " ");
}

#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI
static const char *TAG = "link.app";

// FreeRTOS, cJSON and the app's own statics, as app_run() uses them.
typedef void *SemaphoreHandle_t;
typedef struct { int unused; } StaticSemaphore_t;
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
static int handle;
static SemaphoreHandle_t xSemaphoreCreateBinary(void) { return &handle; }
static SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *buf) { return buf; }
static int xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }
static void vTaskDelay(int ticks) { (void)ticks; }
typedef struct { void *(*malloc_fn)(size_t); void (*free_fn)(void *); } cJSON_Hooks;
static void cJSON_InitHooks(cJSON_Hooks *hooks) { (void)hooks; }
static void *psram_malloc(size_t n) { return malloc(n); }
static SemaphoreHandle_t s_operation_gate, s_muse_joined, s_auth_lock, s_setup_window_lock,
    s_session_tokens_lock;
static bool s_owner_wipe_due;

typedef struct { char version[32]; } esp_app_desc_t;
static const esp_app_desc_t desc = { "1.0.0" };
static const esp_app_desc_t *esp_app_get_description(void) { return &desc; }

typedef enum { MUSE_BOOT_NORMAL, MUSE_BOOT_SAFE } muse_boot_mode_t;
typedef enum { LINK_WIFI_NONE, LINK_WIFI_OPTIONAL } link_wifi_t;
typedef enum { LED_STATE_BOOT } led_state_t;
#define OWNER_WIPE_KEY "owner_wipe"
#define CONFIG_KEY_NOT_FOUND 0
#define CONFIG_RECOVER_RESTORED 1

// Steps that recover storage, or start what an OTA boot must not.
static void config_store_init(void) { step("config_store_init"); }
static bool config_resume_owner_reset(void) { step("config_resume_owner_reset"); return true; }
static void owner_data_resume(void) { step("owner_data_resume"); }
static int config_key_lookup(const char *key) { (void)key; return CONFIG_KEY_NOT_FOUND; }
static bool config_reprovision_open(void) { return false; }
static int config_reprovision_recover(void) { step("config_reprovision_recover"); return 0; }
static bool config_erase_key(const char *key) { (void)key; return true; }
static void wifi_known_init(void) {}
static void wifi_mgr_init(void) { step("wifi_mgr_init"); }
static void identity_init(void) { step("identity_init"); }
static void muse_glue_start(void) { step("muse_glue_start"); }              // the UI's boot task, apps, BLE companion
static void muse_glue_start_ota_boot(void) { step("safe_key_watch"); }   // the SAFE key watch alone
static void muse_glue_storage_ready(void) { step("muse_glue_storage_ready"); }   // releases the UI's boot task
static void muse_glue_ota_boot_ready(void) { step("ota_boot_board_up"); }        // the board as SAFE mode has it
static void mg_glue_start(void) { step("mg_glue_start"); }                  // musegadgets BLE
static bool mg_glue_queue_forget(const char *why) { (void)why; return true; }
static void button_safe_entry_watch(void) { step("button_safe_entry_watch"); }

static void muse_boot_mark(const char *name) { (void)name; }
static bool link_events_init(void) { return true; }
static void muse_restart_log_boot(const char *tag) { (void)tag; }
static muse_boot_mode_t muse_bootguard_begin(void) { return MUSE_BOOT_NORMAL; }
static muse_boot_mode_t muse_bootguard_mode(void) { return MUSE_BOOT_NORMAL; }
static void muse_charge_dark_hold(void) {}
static void log_banner(const esp_app_desc_t *d) { (void)d; }
static const char *identity_setup_node_id(void) { return "gadget-000000"; }
static const char *identity_device_id(void) { return "id"; }
static const char *identity_mac(void) { return "mac"; }
static const char *identity_sdk_token(void) { return ""; }
static void link_pairing_init(const char *a, const char *b, const char *c, const char *d, const char *e) {
    (void)a, (void)b, (void)c, (void)d, (void)e;
}
static void link_pairing_set_gadget(link_wifi_t wifi, bool gadget) { (void)wifi, (void)gadget; }
static void vm_api_set_sdk_token(const char *token) { (void)token; }
static bool led_status_init(void) { step("led_status_init"); return true; }
static void led_status_set_state(led_state_t state) { (void)state; }
static void heap_snapshot(const char *label) { (void)label; }

static bool ota_boot_requested(void) { return ota_requested; }
static bool join_wifi_for_ota_boot(void) { return true; }
static void ota_boot_run(bool (*join)(void)) {   // does not return on the device
    step("ota_boot_run");
    join();
    longjmp(ota_ran, 1);
}

bool app_ota_boot(void);
void app_run(void);
void app_main(void);

#include "boot_under_test.inc"

static size_t at(const char *name) {
    const char *p = strstr(trace, name);
    return p ? (size_t)(p - trace) : (size_t)-1;
}

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "%s: failed: %s\ntrace: %s\n", mode, #cond, trace); \
            exit(1);                                                      \
        }                                                                 \
    } while (0)

int main(void) {
    for (int ota = 0; ota <= 1; ota++) {
        const char *mode = ota ? "OTA boot" : "normal boot";
        trace[0] = '\0';
        ota_requested = ota;
        if (!setjmp(ota_ran)) app_main();
        printf("%s: %s\n", mode, trace);
        static const char *const ui[] = {
            "muse_glue_start", "muse_glue_storage_ready",
#if CONFIG_MUSE_GADGET_BLE_AUDIO
            "mg_glue_start",
#endif
        };
        if (ota) {
            size_t run = at("ota_boot_run");
            CHECK(run != (size_t)-1);
            CHECK(at("safe_key_watch") < at("config_store_init"));   // the SAFE key's window is the boot's start
            CHECK(at("config_resume_owner_reset") < run && at("owner_data_resume") < run);
            CHECK(at("wifi_mgr_init") < run);
            CHECK(at("owner_data_resume") < at("ota_boot_board_up") && at("ota_boot_board_up") < run);
            for (size_t i = 0; i < sizeof(ui) / sizeof(ui[0]); i++) CHECK(at(ui[i]) > run);
            CHECK(at("session") == (size_t)-1);
        } else {
            for (size_t i = 0; i < sizeof(ui) / sizeof(ui[0]); i++) CHECK(at(ui[i]) != (size_t)-1);
            CHECK(at("ota_boot_run") == (size_t)-1 && at("session") != (size_t)-1);
            CHECK(at("safe_key_watch") == (size_t)-1 && at("ota_boot_board_up") == (size_t)-1);
        }
    }
    puts("boot order harness passed");
    return 0;
}
