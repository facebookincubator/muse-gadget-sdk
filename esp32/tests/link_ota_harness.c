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

#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "ota.h"
#include "esp_app_desc.h"
#include "muse_image_id.h"

static esp_app_desc_t running = { .version = "1.2.0+g1234abcd" };
static int callbacks;
static ota_result_t last_result;
static char last_detail[96];

const esp_app_desc_t *esp_app_get_description(void) { return &running; }

static void on_result(const ota_event_t *event, void *user) {
    assert(user == &callbacks);
    callbacks++;
    last_result = event->result;
    snprintf(last_detail, sizeof(last_detail), "%s", event->detail);
    if (event->running_version) {
        assert(strcmp(event->running_version, running.version) == 0);
    }
}

#define VIBE_MODE_BUILD (CONFIG_MUSE_BOARD_ESP_MOSAICO && CONFIG_ESP_IRIS_OTA_DEFAULT_VIA_RECOVERY)
/* A Muse Gadget build: Wi-Fi OTA refused by policy, or (the opt-in) only an
 * image of this board, checked before anything is written. */
#define GADGET_REFUSES (CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_GADGET_WIFI_OTA_SAME_BOARD)
#define SAME_BOARD (CONFIG_MUSE_GADGET_BLE_AUDIO && CONFIG_MUSE_GADGET_WIFI_OTA_SAME_BOARD \
                    && CONFIG_HOMEHUB_OTA_ENABLED)
/* A Home Link build: ota.c reads the download's first bytes for the device model check too. */
#define IMAGE_HEAD (SAME_BOARD || (!CONFIG_MUSE_GADGET_BLE_AUDIO && CONFIG_HOMEHUB_OTA_ENABLED))
/* The test sends image heads with this build's model to a Home Link build: LINK_MODEL_TEST,
 * with the model in muse_image_id.c (MUSE_DEVICE_MODEL_HASH). */
#ifndef LINK_MODEL_TEST
#define LINK_MODEL_TEST 0
#endif

#if CONFIG_HOMEHUB_OTA_ENABLED || VIBE_MODE_BUILD
#include "esp_ota_ops.h"
static const esp_partition_t ota_0 = {
    .type = ESP_PARTITION_TYPE_APP, .subtype = ESP_PARTITION_SUBTYPE_APP_OTA_0,
    .address = 0x20000, .label = "ota_0" };
static const esp_partition_t *running_part = &ota_0;
const esp_partition_t *esp_ota_get_running_partition(void) { return running_part; }
#endif

#if VIBE_MODE_BUILD
/* The ESP-Mosaico's retained layout (partitions_mosaico.csv): Vibe Mode in
 * `factory`, its records in `sysmeta`. Each piece can go missing. The test
 * names the subtype for Vibe Mode 0.2 (app/test). */
#ifndef VIBE_SUBTYPE
#define VIBE_SUBTYPE ESP_PARTITION_SUBTYPE_APP_FACTORY
#endif
static const esp_partition_t factory_part = {
    .type = ESP_PARTITION_TYPE_APP, .subtype = VIBE_SUBTYPE,
    .address = 0x10000, .label = "factory" };
static const esp_partition_t sysmeta_part = {
    .type = ESP_PARTITION_TYPE_DATA, .subtype = ESP_PARTITION_SUBTYPE_DATA_NVS,
    .address = 0xc000, .label = "sysmeta" };
static bool has_factory = true, has_sysmeta = true, factory_app_valid = true;
static esp_ota_img_states_t running_state = ESP_OTA_IMG_PENDING_VERIFY;
const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char *label) {
    if (type == ESP_PARTITION_TYPE_APP && subtype == VIBE_SUBTYPE && !label) {
        return has_factory ? &factory_part : NULL;
    }
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_DATA_NVS);
    assert(label && strcmp(label, "sysmeta") == 0);
    return has_sysmeta ? &sysmeta_part : NULL;
}
esp_err_t esp_ota_get_partition_description(const esp_partition_t *partition,
                                           esp_app_desc_t *app_desc) {
    assert(partition == &factory_part);
    memset(app_desc, 0, sizeof(*app_desc));
    return factory_app_valid ? ESP_OK : -1;
}
esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition,
                                      esp_ota_img_states_t *state) {
    assert(partition == running_part);
    *state = running_state;
    return ESP_OK;
}
#endif

#if CONFIG_HOMEHUB_OTA_ENABLED
#include <stdlib.h>
#include <strings.h>
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "stack_monitor.h"
#include "bootloader_common.h"

/* NVS: just the update record. */
static char record[128];
static bool record_set_fails;
bool config_get_str(const char *key, char *out, size_t cap) {
    assert(strcmp(key, "ota_verify") == 0);
    snprintf(out, cap, "%s", record);
    return record[0] != '\0';
}
bool config_set_str(const char *key, const char *value) {
    assert(strcmp(key, "ota_verify") == 0);
    if (record_set_fails) return false;
    snprintf(record, sizeof(record), "%s", value);
    return true;
}
bool config_erase_key(const char *key) {
    assert(strcmp(key, "ota_verify") == 0);
    record[0] = '\0';
    return true;
}
static const esp_partition_t ota_1 = {
    .type = ESP_PARTITION_TYPE_APP, .subtype = ESP_PARTITION_SUBTYPE_APP_OTA_1,
    .address = 0x620000, .label = "ota_1" };
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *start_from) {
    assert(start_from == NULL);
    return running_part == &ota_0 ? &ota_1 : &ota_0;
}

void *esp_crt_bundle_attach;
static esp_app_desc_t incoming = { .version = "1.0.1" };
static TaskFunction_t pending_task;
static void *pending_arg;
/* What a download did: requests opened, OTA writes begun, finished (esp_ota_end)
 * and aborted, boot partitions set, restarts, HTTP clients cleaned up. */
static int opens, begins, finishes, aborts, boots, reboots, cleanups, redirections;
/* The client's read timeout at the last header read and the first body read. */
static int header_timeout_ms, body_timeout_ms;
static int64_t last_data_us;   /* when the body's last bytes came */
static esp_err_t finish_result;

BaseType_t xTaskCreate(TaskFunction_t task, const char *name,
                       unsigned stack_depth, void *params,
                       unsigned priority, TaskHandle_t *out_handle) {
    (void)name; (void)stack_depth; (void)priority; (void)out_handle;
    assert(!pending_task);
    pending_task = task;
    pending_arg = params;
    return pdPASS;
}

void vTaskDelete(TaskHandle_t task) { (void)task; }
void vTaskDelay(int ticks) { (void)ticks; }
void esp_restart(void) { reboots++; }
void stack_monitor_record(stack_monitor_t *state) { (void)state; }
const char *esp_err_to_name(esp_err_t err) { (void)err; return "fake error"; }

/* The clock, moved on by the server's waits. */
static int64_t now_us = 1000000;
int64_t esp_timer_get_time(void) { return now_us; }

/* The image the server sends: a header naming `chip`, incoming's description
 * (version, ELF SHA-256) and a board description, or none; then filler. */
#define IMAGE_BYTES 5000
static uint8_t image[IMAGE_BYTES];
static const uint8_t *image_model;   /* the board description's device model (8 bytes), or none */
static void make_image(uint16_t chip, const char *product, const char *board, uint8_t flags) {
    memset(image, 0x5a, sizeof(image));
    image[0] = 0xE9;
    image[12] = (uint8_t)chip;
    image[13] = (uint8_t)(chip >> 8);
    const uint32_t app_magic = 0xABCD5432u;
    memcpy(image + 32, &app_magic, 4);
    memcpy(image + 32 + 16, incoming.version, sizeof(incoming.version));
    memcpy(image + 32 + 144, incoming.app_elf_sha256, sizeof(incoming.app_elf_sha256));
    if (product) {
        muse_board_desc_t d = { .magic = MUSE_BOARD_DESC_MAGIC, .layout = 1, .flags = flags, .chip_id = chip };
        snprintf(d.product_code, sizeof(d.product_code), "%s", product);
        snprintf(d.board_id, sizeof(d.board_id), "%s", board);
        if (image_model) {
            d.flags |= MUSE_BOARD_DESC_F_MODEL;
            memcpy(d.model_hash, image_model, sizeof(d.model_hash));
        }
        memcpy(image + MUSE_IMAGE_BOARD_DESC_OFFSET, &d, sizeof(d));
    }
}
/* This build's own image: this board's on the same-board opt-in, else one
 * without a board description (an older build's), which a Home Link build takes. */
static void make_own_image(void) {
#if SAME_BOARD
    make_image(9, "W175", "waveshare_s3_175c", 3);
#else
    make_image(9, NULL, NULL, 0);
#endif
}

/* The server: one answer per request, in order. */
typedef struct {
    int status;
    const char *location;   /* a redirect's target */
    const char *location2;  /* a second Location header */
    const char *body;       /* a redirect's body, read with its headers */
    int64_t header_us;      /* how long the headers take */
    bool stalls;            /* the body stops coming after stall_at bytes */
    size_t stall_at;
    bool trickles;          /* a byte every TRICKLE_US */
    int64_t overshoot_us;   /* how far past its timeout a trickled read runs (bytes inside one TLS record) */
    size_t pause_at;        /* the body pauses after this many bytes ... */
    int64_t pause_us;       /* ... for this long, then carries on */
    int64_t pause_late_us;  /* the bytes before the pause come this far into their read */
} answer_t;
#define TRICKLE_US (9 * 1000000LL)
#define MAX_ANSWERS 8
static answer_t answers[MAX_ANSWERS];
static int answer_count, answer_next;
static char opened[MAX_ANSWERS][128];   /* each request's URL */
static void serve(answer_t a) {
    assert(answer_count < MAX_ANSWERS);
    answers[answer_count++] = a;
}

struct fake_esp_http_client {
    char url[128];
    int timeout_ms;
    esp_http_client_event_cb_t handler;
    void *user;
    const answer_t *answer;
    size_t sent;
    bool open;
    /* Body bytes read with the headers, handed to the next reads, kept
     * across a close as ESP-IDF keeps them. */
    const char *cached;
    size_t cached_len;
    int64_t paused_us;   /* how long the pause has lasted */
};

static void http_event(esp_http_client_handle_t c, esp_http_client_event_id_t id, const void *data, int len) {
    esp_http_client_event_t ev = { .event_id = id, .user_data = c->user, .data = (void *)data,
                                   .data_len = len, .client = c };
    if (c->handler) c->handler(&ev);
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config) {
    assert(config->disable_auto_redirect && config->timeout_ms > 0);
    esp_http_client_handle_t c = calloc(1, sizeof(*c));
    assert(c);
    snprintf(c->url, sizeof(c->url), "%s", config->url);
    c->timeout_ms = config->timeout_ms;
    c->handler = config->event_handler;
    c->user = config->user_data;
    return c;
}
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len) {
    assert(write_len == 0 && !c->open && answer_next < answer_count);
    snprintf(opened[answer_next], sizeof(opened[0]), "%s", c->url);
    c->answer = &answers[answer_next++];
    c->sent = 0;
    c->open = true;
    opens++;
    http_event(c, HTTP_EVENT_HEADERS_SENT, NULL, 0);
    return ESP_OK;
}
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c) {
    const answer_t *a = c->answer;
    assert(c->open);
    if (a->header_us > (int64_t)c->timeout_ms * 1000) {   /* one socket read times out */
        now_us += (int64_t)c->timeout_ms * 1000;
        return -1;
    }
    header_timeout_ms = c->timeout_ms;
    now_us += a->header_us;
    const char *locations[] = { a->location, a->location2 };
    for (int i = 0; i < 2; i++) {
        if (!locations[i]) continue;
        esp_http_client_event_t ev = { .event_id = HTTP_EVENT_ON_HEADER, .user_data = c->user, .client = c,
                                       .header_key = "location", .header_value = locations[i] };
        c->handler(&ev);
    }
    http_event(c, HTTP_EVENT_ON_HEADERS_COMPLETE, NULL, 0);
    if (a->body) {   /* ESP-IDF raises ON_DATA for it as it reads the headers */
        c->cached = a->body;
        c->cached_len = strlen(a->body);
        esp_http_client_event_t ev = { .event_id = HTTP_EVENT_ON_DATA, .user_data = c->user, .client = c,
                                       .data = (void *)a->body, .data_len = (int)c->cached_len };
        c->handler(&ev);
    }
    return a->status == 200 ? IMAGE_BYTES : 0;
}
int esp_http_client_get_status_code(esp_http_client_handle_t c) {
    return c->answer ? c->answer->status : 0;
}
/* The URL's scheme, host and port: "https://host:port" up to the path. */
static size_t origin_len(const char *url) {
    const char *auth = strstr(url, "://");
    return auth ? (size_t)(auth + 3 - url) + strcspn(auth + 3, "/?#") : 0;
}
esp_err_t esp_http_client_set_url(esp_http_client_handle_t c, const char *url) {
    redirections++;
    /* ESP-IDF drops what it cached when the host or port changes. */
    size_t n = origin_len(url);
    if (n != origin_len(c->url) || strncasecmp(url, c->url, n) != 0) c->cached_len = 0;
    snprintf(c->url, sizeof(c->url), "%s", url);
    return ESP_OK;
}
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *key, const char *value) {
    (void)c;
    assert(strcasecmp(key, "Host") == 0 && value && *value);
    return ESP_OK;
}
/* ESP-IDF v6.0.3's: on an https origin only an absolute https:// Location
 * (a relative one is refused too), else a refusal that logs it. */
esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t c) {
    assert(c->answer->location);
    if (strncasecmp(c->url, "https://", 8) == 0
        && strncasecmp(c->answer->location, "https://", 8) != 0) {
        printf("esp-http-client: HTTPS origin can only redirect to https:// targets (got %s)\n", c->answer->location);
        return ESP_ERR_HTTP_REDIRECT_DOWNGRADE;
    }
    return esp_http_client_set_url(c, c->answer->location);
}
esp_err_t esp_http_client_get_url(esp_http_client_handle_t c, char *url, int len) {
    snprintf(url, (size_t)len, "%s", c->url);
    return ESP_OK;
}
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t c, int timeout_ms) {
    assert(timeout_ms > 0);
    c->timeout_ms = timeout_ms;
    return ESP_OK;
}
/* Like the real client: keeps reading until it has `len` bytes or the body
 * ends, raising an event after each socket read (which may change the
 * timeout), and stops at a socket read that times out: with what it has, or
 * -ESP_ERR_HTTP_EAGAIN if nothing. */
int esp_http_client_read(esp_http_client_handle_t c, char *buffer, int len) {
    const answer_t *a = c->answer;
    assert(c->open && a->status == 200 && len > 0);
    if (c->sent == 0 && !body_timeout_ms) body_timeout_ms = c->timeout_ms;
    int64_t read_start = now_us;
    int got = 0;
    if (c->cached_len) {
        got = (size_t)len < c->cached_len ? len : (int)c->cached_len;
        memcpy(buffer, c->cached, (size_t)got);
        c->cached += got;
        c->cached_len -= (size_t)got;
    }
    while (got < len && c->sent < IMAGE_BYTES) {
        int64_t wait_us = (int64_t)c->timeout_ms * 1000;
        if (a->pause_us && c->sent == a->pause_at && c->paused_us < a->pause_us) {
            int64_t rest = a->pause_us - c->paused_us;
            int64_t left = read_start + wait_us - now_us;   /* this read's wait still to run */
            if (left <= rest) {   /* this read times out in the pause */
                now_us += left;
                c->paused_us += left;
                return got ? got : -ESP_ERR_HTTP_EAGAIN;
            }
            now_us += rest;          /* the bytes come back inside this read */
            c->paused_us = a->pause_us;
        }
        if ((a->stalls && c->sent >= a->stall_at) || (a->trickles && wait_us < TRICKLE_US)) {
            now_us += wait_us + (a->trickles ? a->overshoot_us : 0);
            return got ? got : -ESP_ERR_HTTP_EAGAIN;
        }
        size_t n = IMAGE_BYTES - c->sent;
        if ((size_t)(len - got) < n) n = (size_t)(len - got);
        if (a->stalls && a->stall_at - c->sent < n) n = a->stall_at - c->sent;
        bool to_pause = false;
        if (a->pause_us && c->paused_us < a->pause_us && c->sent < a->pause_at && a->pause_at - c->sent <= n) {
            n = a->pause_at - c->sent;
            to_pause = true;
        }
        if (to_pause) now_us += a->pause_late_us;
        if (a->trickles) {
            now_us += TRICKLE_US;
            n = 1;
        }
        memcpy(buffer + got, image + c->sent, n);
        c->sent += n;
        got += (int)n;
        last_data_us = now_us;
        http_event(c, HTTP_EVENT_ON_DATA, buffer + got - n, (int)n);
    }
    return got;
}
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t c) {
    return c->sent == IMAGE_BYTES;
}
esp_err_t esp_http_client_close(esp_http_client_handle_t c) {
    c->open = false;
    return ESP_OK;
}
esp_err_t esp_http_client_clear_response_buffer(esp_http_client_handle_t c) {
    c->cached_len = 0;
    return ESP_OK;
}

/* The chip revision check before writing. */
static bool revision_fails;
bool bootloader_common_check_chip_revision_validity(const esp_image_header_t *image_header, bool check_max_revision) {
    assert(image_header && check_max_revision);
    return !revision_fails;
}
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) {
    cleanups++;
    free(c);
    return ESP_OK;
}

/* Flash: esp_ota_write must be handed the image, in order. */
static size_t written;
static bool write_fails, boot_fails;
esp_err_t esp_ota_begin(const esp_partition_t *partition, size_t image_size, esp_ota_handle_t *out_handle) {
    assert(partition == esp_ota_get_next_update_partition(NULL) && image_size == OTA_WITH_SEQUENTIAL_WRITES);
    begins++;
    written = 0;
    *out_handle = 7;
    return ESP_OK;
}
esp_err_t esp_ota_write(esp_ota_handle_t handle, const void *data, size_t size) {
    assert(handle == 7 && written + size <= IMAGE_BYTES && memcmp(data, image + written, size) == 0);
    if (write_fails) return ESP_FAIL;
    written += size;
    return ESP_OK;
}
esp_err_t esp_ota_end(esp_ota_handle_t handle) {
    assert(handle == 7 && written == IMAGE_BYTES);
    finishes++;
    return finish_result;
}
esp_err_t esp_ota_abort(esp_ota_handle_t handle) {
    assert(handle == 7);
    aborts++;
    return ESP_OK;
}
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *partition) {
    assert(partition == esp_ota_get_next_update_partition(NULL));
    boots++;
    return boot_fails ? ESP_FAIL : ESP_OK;
}

static const char *expected_url = "https://example.com/update.bin";

/* One download, from the answers queued with serve(); how it ended. It
 * always reports once and frees the update slot (a restart would end an
 * installed one's). */
static ota_result_t run(const char *url, bool force) {
    record[0] = '\0';
    opens = begins = finishes = aborts = boots = reboots = cleanups = redirections = callbacks = 0;
    header_timeout_ms = body_timeout_ms = 0;
    ota_start(url, force, on_result, &callbacks);
    if (pending_task) {
        TaskFunction_t task = pending_task;
        pending_task = NULL;
        task(pending_arg);
        assert(cleanups == 1);
    }
    answer_count = answer_next = 0;
    assert(callbacks == 1 && ota_owner() == OTA_OWNER_NONE);
    return last_result;
}

static void attempt(const char *version, bool force, ota_result_t expected) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", version);
    make_own_image();
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, force) == expected);
    assert(opens == 1);
    bool wrote = expected != OTA_RESULT_SKIPPED;
    assert(begins == wrote && finishes == wrote && aborts == 0);
    assert(boots == (expected == OTA_RESULT_APPLIED) && reboots == (expected == OTA_RESULT_APPLIED));
    /* Only an applied update leaves a record, naming its partition and image. */
    assert((record[0] != '\0') == (expected == OTA_RESULT_APPLIED));
}

/* The boot after an update: its record names the running image only. */
static void check_record(void) {
    memset(incoming.app_elf_sha256, 0xa5, sizeof(incoming.app_elf_sha256));
    incoming.app_elf_sha256[31] = 0x01;
    running_part = &ota_0;
    attempt("1000.0.0", false, OTA_RESULT_APPLIED);
    assert(strcmp(record, "00620000:a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5"
                          "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a501") == 0);
    assert(!ota_verify_recorded_for_running());   /* still the old image */
    running_part = &ota_1;                         /* rebooted into it */
    assert(!ota_verify_recorded_for_running());   /* another image there */
    running.app_elf_sha256[31] = 0x01;
    memset(running.app_elf_sha256, 0xa5, 31);
    assert(ota_verify_recorded_for_running());
    ota_verify_forget();
    assert(!ota_verify_recorded_for_running());
    memset(running.app_elf_sha256, 0, sizeof(running.app_elf_sha256));
    running_part = &ota_0;

    /* A write that fails: dropped, nothing recorded. */
    write_fails = true;
    make_own_image();
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, false) == OTA_RESULT_FAILED && strstr(last_detail, "write failed"));
    assert(begins == 1 && aborts == 1 && finishes == 0 && boots == 0 && record[0] == '\0');
    write_fails = false;
    /* Verified but not made the boot image: the record is forgotten. */
    boot_fails = true;
    make_own_image();
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, false) == OTA_RESULT_FAILED && strstr(last_detail, "verify/finish failed"));
    assert(finishes == 1 && boots == 1 && aborts == 0 && reboots == 0 && record[0] == '\0');
    boot_fails = false;

    /* No record, no install: the boot partition is never switched. */
    record_set_fails = true;
    make_own_image();
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, false) == OTA_RESULT_FAILED);
    assert(begins == 1 && finishes == 0 && aborts == 1 && boots == 0 && reboots == 0);
    record_set_fails = false;
}

/* One update at a time with the Bluetooth update (MCUmgr SMP). */
static void check_claim(void) {
    assert(ota_owner() == OTA_OWNER_NONE);
    assert(ota_claim(OTA_OWNER_BLE) && ota_claim(OTA_OWNER_BLE));   /* its holder may claim again */
    callbacks = 0;
    ota_start(expected_url, false, on_result, &callbacks);
    assert(!pending_task);   /* refused at once: no download task, nothing queued */
    assert(callbacks == 1 && last_result == OTA_RESULT_FAILED);
    assert(strstr(last_detail, "busy"));
    ota_release(OTA_OWNER_WIFI);   /* not its claim: nothing changes */
    assert(ota_owner() == OTA_OWNER_BLE);
    ota_release(OTA_OWNER_BLE);
    /* A download holds it until it ends; the Bluetooth update is refused meanwhile. */
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    make_own_image();
    serve((answer_t){ .status = 200 });
    finish_result = ESP_FAIL;
    callbacks = 0;
    ota_start(expected_url, false, on_result, &callbacks);
    assert(pending_task && ota_owner() == OTA_OWNER_WIFI);
    assert(!ota_claim(OTA_OWNER_BLE));
    TaskFunction_t task = pending_task;
    pending_task = NULL;
    /* A second Wi-Fi OTA meanwhile: refused at once, the first keeps the slot. */
    ota_start(expected_url, false, on_result, &callbacks);
    assert(!pending_task && callbacks == 1 && last_result == OTA_RESULT_FAILED && strstr(last_detail, "busy"));
    assert(ota_owner() == OTA_OWNER_WIFI);
    callbacks = 0;
    task(pending_arg);   /* fails: the slot is free again */
    answer_count = answer_next = 0;
    assert(callbacks == 1 && last_result == OTA_RESULT_FAILED);
    assert(ota_owner() == OTA_OWNER_NONE && ota_claim(OTA_OWNER_BLE));
    ota_release(OTA_OWNER_BLE);
    finish_result = ESP_OK;
}

/* Every Wi-Fi OTA downloads over https, through every redirect. */
static void check_https_only(void) {
    /* A URL that isn't https://: refused at once, no task, nothing downloaded. */
    static const char *const plain[] = {
        "http://user:pw@ota.example.com:8080/fw/update.bin?sig=secret-token-value#frag",
        "HTTP://example.com/update.bin", "ftp://example.com/update.bin", "example.com/update.bin",
        "https:/example.com/update.bin",
        /* https, but not a URL ESP-IDF's client parses (it would log it whole). */
        "https://ota_host.example.com/update.bin?X-Amz-Signature=secret-token-value",
    };
    /* A fragment is never sent: the download opens the URL without it (ESP-IDF
     * refuses "#" right after a host, and would log the URL whole). */
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    static const struct { const char *given, *opened; } fragment[] = {
        { "https://example.com/update.bin#preview", "https://example.com/update.bin" },
        { "https://user:pw@example.com#preview", "https://user:pw@example.com" },
    };
    for (unsigned i = 0; i < sizeof(fragment) / sizeof(fragment[0]); i++) {
        make_own_image();
        serve((answer_t){ .status = 200 });
        assert(run(fragment[i].given, false) == OTA_RESULT_APPLIED);
        assert(opens == 1 && strcmp(opened[0], fragment[i].opened) == 0);
    }
    for (unsigned i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
        assert(run(plain[i], false) == OTA_RESULT_REFUSED);
        assert(strcmp(last_detail, "refused: the URL must be https://") == 0);
        assert(opens == 0);
    }
    /* A redirect that doesn't resolve to an https URL: never opened, nothing
     * written, and never handed to the HTTP client, whose own refusal logs
     * the whole Location (the test checks the output for the query). */
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    static const char *const off[] = {
        "http://cdn.example.com/update.bin?X-Amz-Signature=secret-token-value",
        "HTTP://cdn.example.com/update.bin", "ftp://cdn.example.com/update.bin",
        "https:update.bin", "/fw/update 2.bin",
    };
    for (unsigned i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
        make_own_image();
        serve((answer_t){ .status = 302, .location = off[i] });
        serve((answer_t){ .status = 200 });
        assert(run(expected_url, false) == OTA_RESULT_REFUSED);
        assert(strcmp(last_detail, "refused: a redirect left https") == 0);
        assert(opens == 1 && begins == 0 && record[0] == '\0');
        assert(redirections == 0);
    }
    /* Relative Locations resolve against the URL that answered (RFC 3986)
     * and install from there. */
    static const struct { const char *location, *opened; } relative[] = {
        { "/releases/current.bin", "https://example.com/releases/current.bin" },
        { "current.bin?v=2", "https://example.com/current.bin?v=2" },
        { "./fw/../current.bin", "https://example.com/current.bin" },
        { "//cdn.example.com/current.bin", "https://cdn.example.com/current.bin" },
    };
    for (unsigned i = 0; i < sizeof(relative) / sizeof(relative[0]); i++) {
        make_own_image();
        serve((answer_t){ .status = 302, .location = relative[i].location });
        serve((answer_t){ .status = 200 });
        assert(run(expected_url, false) == OTA_RESULT_APPLIED);
        assert(opens == 2 && strcmp(opened[1], relative[i].opened) == 0);
        assert(begins == 1 && reboots == 1);
    }
    /* Redirects that stay on https install. */
    make_own_image();
    serve((answer_t){ .status = 302, .location = "HTTPS://cdn.example.com/a" });
    serve((answer_t){ .status = 307, .location = "https://cdn.example.com/update.bin" });
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, false) == OTA_RESULT_APPLIED);
    assert(opens == 3 && strcmp(opened[2], "https://cdn.example.com/update.bin") == 0);
    assert(begins == 1 && reboots == 1);
    /* Five redirects are followed, not a sixth. */
    for (int i = 0; i < 6; i++) serve((answer_t){ .status = 302, .location = "https://cdn.example.com/next" });
    assert(run(expected_url, false) == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "server answered HTTP 302") == 0 && opens == 6 && begins == 0);
}

/* What esp_https_ota did before writing, and what it allowed. */
static void check_esp_https_ota_parity(void) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    /* A redirect within the origin whose body came with its headers: the
     * image that follows is the image, not that body. */
    make_own_image();
    serve((answer_t){ .status = 302, .location = "https://example.com/update.bin?v=2",
                      .body = "<html><body>Moved</body></html>" });
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, false) == OTA_RESULT_APPLIED);
    assert(redirections == 1 && begins == 1 && reboots == 1);
    /* Headers that take 15 s still arrive (as before); after 30 s, given up. */
    make_own_image();
    serve((answer_t){ .status = 200, .header_us = 15 * 1000000LL });
    assert(run(expected_url, false) == OTA_RESULT_APPLIED);
    assert(header_timeout_ms == 30000 && body_timeout_ms == 10000);   /* headers 30 s, body reads 10 s */
    serve((answer_t){ .status = 200, .header_us = 35 * 1000000LL });
    assert(run(expected_url, false) == OTA_RESULT_FAILED && begins == 0);
    /* A redirect with two Locations (ESP-IDF would join them), or with none. */
    serve((answer_t){ .status = 302, .location = "http://cdn.example.com/a?sig=1",
                      .location2 = "https://cdn.example.com/update.bin" });
    assert(run(expected_url, false) == OTA_RESULT_REFUSED && redirections == 0);
    serve((answer_t){ .status = 302 });
    assert(run(expected_url, false) == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "the server redirected without a location") == 0 && redirections == 0);
    /* A page that isn't an app image, even forced: refused before anything
     * is erased or written. */
    memset(image, '<', sizeof(image));
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, true) == OTA_RESULT_REFUSED);
    assert(strcmp(last_detail, "refused: not an app image") == 0 && begins == 0);
    /* Another chip revision's image: refused before writing. */
    make_own_image();
    revision_fails = true;
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, false) == OTA_RESULT_REFUSED);
    assert(strcmp(last_detail, "refused: built for another chip revision") == 0 && begins == 0);
    revision_fails = false;
}

/* A pause in the body: given up once no bytes have come for 30 s, counted
 * from the bytes themselves, not from when a read returned them; a shorter
 * pause installs. */
static void check_pauses(void) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    make_own_image();
    /* 1000 bytes, then 35 s of nothing, then the rest: a read that returned
     * those bytes on a timeout doesn't restart the 30 s. */
    serve((answer_t){ .status = 200, .pause_at = 1000, .pause_us = 35 * 1000000LL });
    int64_t start = now_us;
    assert(run(expected_url, false) == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "download stalled: no data for 30 s") == 0);
    assert(begins == 1 && aborts == 1 && boots == 0 && reboots == 0);
    assert(now_us - start <= 31 * 1000000LL);
    serve((answer_t){ .status = 200, .pause_at = 1000, .pause_us = 25 * 1000000LL });
    assert(run(expected_url, false) == OTA_RESULT_APPLIED);
    /* The bytes before the pause come 4 s into their read: the stall is still
     * reported 30 s after them, not at the next whole read. */
    serve((answer_t){ .status = 200, .pause_at = 1000, .pause_us = 60 * 1000000LL,
                      .pause_late_us = 4 * 1000000LL });
    assert(run(expected_url, false) == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "download stalled: no data for 30 s") == 0);
    assert(now_us - last_data_us <= 30 * 1000000LL + 1000);
    /* A redirect's body doesn't start the next hops' stall clock: two more
     * hops whose headers take 20 s each still get their 30 s apiece. */
    serve((answer_t){ .status = 302, .location = "https://example.com/a", .body = "<html>moved</html>" });
    serve((answer_t){ .status = 302, .location = "https://example.com/b", .header_us = 20 * 1000000LL });
    serve((answer_t){ .status = 200, .header_us = 20 * 1000000LL });
    assert(run(expected_url, false) == OTA_RESULT_APPLIED);
    /* The version gate compares the image's own bytes: the same version,
     * with characters the log shows as '?', is not newer. */
    char saved[sizeof(running.version)];
    memcpy(saved, running.version, sizeof(saved));
    snprintf(running.version, sizeof(running.version), "%s", "1.2.3-\xce\xb2");
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1.2.3-\xce\xb2");
    make_own_image();
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, false) == OTA_RESULT_SKIPPED);
    memcpy(running.version, saved, sizeof(saved));
}

/* A server that answers and then stops sending, or trickles, never holds the
 * update slot: the download is given up and reported, the slot is free again,
 * and nothing it sent is installed. */
static void check_stalls(void) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    make_own_image();
    /* 200, then nothing. */
    int64_t start = now_us;
    serve((answer_t){ .status = 200, .stalls = true, .stall_at = 0 });
    assert(run(expected_url, false) == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "download stalled: no data for 30 s") == 0);
    assert(begins == 0 && reboots == 0);
    assert(now_us - start <= 40 * 1000000LL);   /* the stall limit and one read's wait */
    /* Partway through the image: what was written is dropped. */
    serve((answer_t){ .status = 200, .stalls = true, .stall_at = 3000 });
    assert(run(expected_url, false) == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "download stalled: no data for 30 s") == 0);
    assert(begins == 1 && aborts == 1 && finishes == 0 && boots == 0 && reboots == 0 && record[0] == '\0');
    /* A byte every 9 s, each inside one read's wait, runs into the deadline. */
    start = now_us;
    serve((answer_t){ .status = 200, .trickles = true });
    assert(run(expected_url, false) == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "download took longer than 10 min") == 0);
    assert(begins == 0 && reboots == 0);
    assert(now_us - start <= (10 * 60 + 10) * 1000000LL);   /* not one read's wait past it */
}

#if CONFIG_HOMEHUB_OTA_BOOT
/* The OTA boot (CONFIG_HOMEHUB_OTA_BOOT): a remote update restarts and runs first in the next boot. */
#define URL "https://example.com/update.bin"
static int notified;
static bool notify_times_out;
static jmp_buf blocked;
#if !VIBE_MODE_BUILD
#include "bootloader_common.h"
/* otadata, read plainly (never mapped): the running slot's entry in the first
 * copy, in this state. The CRC stands in as 1. */
static esp_ota_img_states_t boot_running_state = ESP_OTA_IMG_VALID;
static bool otadata_read_fails;
static const esp_partition_t otadata_part = {
    .type = ESP_PARTITION_TYPE_DATA, .subtype = ESP_PARTITION_SUBTYPE_DATA_OTA,
    .address = 0xd000, .label = "otadata", .erase_size = 0x1000 };
const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char *label) {
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_DATA_OTA && !label);
    return &otadata_part;
}
uint8_t esp_ota_get_app_partition_count(void) { return 2; }
esp_err_t esp_partition_read(const esp_partition_t *partition, size_t src_offset, void *dst,
                             size_t size) {
    assert(partition == &otadata_part && size == sizeof(esp_ota_select_entry_t));
    if (otadata_read_fails) return -1;
    esp_ota_select_entry_t entry;
    memset(&entry, 0xff, sizeof(entry));
    if (src_offset == 0) {
        entry.ota_seq = running_part == &ota_0 ? 1 : 2;
        entry.ota_state = boot_running_state;
        entry.crc = 1;
    }
    memcpy(dst, &entry, size);
    return ESP_OK;
}
bool bootloader_common_ota_select_valid(const esp_ota_select_entry_t *s) {
    return s->ota_seq != UINT32_MAX && s->crc == 1;
}
#endif

static void run_pending_task(void) {
    assert(pending_task);
    TaskFunction_t task = pending_task;
    pending_task = NULL;
    task(pending_arg);
}

TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &notified; }

void xTaskNotifyGive(TaskHandle_t task) {
    assert(task == &notified);
    notified++;
}

/* Stands in for the scheduler: the waiter runs the task it started, on the
 * harness's clock (ticks are milliseconds here); a task that runs past the
 * wait counts as a timeout. If it never wakes the waiter, return to the test
 * instead of blocking. */
unsigned ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t ticks) {
    (void)clear_on_exit;
    if (notify_times_out) return 0;
    int64_t start = now_us;
    if (!notified && pending_task) run_pending_task();
    if (!notified) longjmp(blocked, 1);
    notified = 0;
    return now_us - start > (int64_t)ticks * 1000 ? 0 : 1;
}

static void reset_counts(void) {
    opens = begins = finishes = aborts = boots = reboots = cleanups = redirections = callbacks = 0;
    record[0] = '\0';
    answer_count = answer_next = 0;
}

/* The server's answer for the OTA boot's download: this build's image. */
static void serve_image(answer_t a) {
    make_own_image();
    serve(a);
}

static bool join_ok(void) { return true; }
static bool join_fails(void) { return false; }
/* A panic or watchdog reset while joining: control never comes back. */
static bool join_resets(void) { longjmp(blocked, 1); }

/* The request replies RESTARTING and restarts without downloading (the
 * harness's muse_restart_soon_after restarts at once). It holds the updater
 * until the restart, so a Bluetooth update (SMP) can't start meanwhile. */
static void request_restart(bool force) {
    reset_counts();
    assert(!ota_boot_requested());
    ota_start_or_restart(URL, force, on_result, &callbacks);
    assert(callbacks == 1);
    assert(last_result == OTA_RESULT_RESTARTING);
    assert(opens == 0 && reboots == 1 && !pending_task);
    assert(ota_boot_requested());
    assert(ota_owner() == OTA_OWNER_WIFI && !ota_claim(OTA_OWNER_BLE));
    ota_release(OTA_OWNER_WIFI);   /* the restart clears it */
    reset_counts();
}

static void ota_boot_installs(void) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    finish_result = ESP_OK;
    request_restart(false);
    serve_image((answer_t){ .status = 200 });
    /* The OTA task reboots into the new image; the waiter never wakes. */
    if (!setjmp(blocked)) {
        ota_boot_run(join_ok);
        assert(!"an installed image does not return to the waiter");
    }
    assert(opens == 1 && finishes == 1 && boots == 1 && reboots == 1);
    assert(callbacks == 0);
    assert(record[0] != '\0');   /* the boot verify record, as for any Wi-Fi update */
    /* Consumed before it ran: no later boot repeats it. */
    assert(!ota_boot_requested());
    ota_boot_run(join_ok);
    assert(opens == 1);
    /* The new image has no outcome to report, so the next request restarts. */
    request_restart(false);
    ota_boot_run(join_fails);
    ota_start_or_restart(URL, false, NULL, NULL);
}

static void ota_boot_resets(void) {
    /* A reset anywhere in the OTA boot, here while joining Wi-Fi, does not run
     * the request again: the next boot is a normal one. */
    request_restart(false);
    if (!setjmp(blocked)) {
        ota_boot_run(join_resets);
        assert(!"a reset does not return");
    }
    assert(!ota_boot_requested());
    assert(opens == 0);
    /* The next request reports it instead of restarting. */
    ota_start_or_restart(URL, false, on_result, &callbacks);
    assert(callbacks == 1);
    assert(last_result == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "after restart: did not finish") == 0);
    assert(!pending_task && reboots == 0);
}

static void ota_boot_fails(void) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    finish_result = ESP_FAIL;
    request_restart(true);
    serve_image((answer_t){ .status = 200 });
    ota_boot_run(join_ok);
    assert(opens == 1 && finishes == 1 && boots == 0 && reboots == 1);
    assert(callbacks == 0);
    assert(!ota_boot_requested());
    /* The next request gets that outcome instead of restarting again. */
    reset_counts();
    ota_start_or_restart(URL, false, on_result, &callbacks);
    assert(callbacks == 1);
    assert(last_result == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "after restart: verify/finish failed: fake error") == 0);
    assert(!pending_task && reboots == 0 && opens == 0);
    /* Reported once; the request after it restarts again. */
    request_restart(false);
    /* The same path with another query is another request (a query may pick
     * the image): it restarts for its own update. */
    ota_boot_run(join_fails);
    reset_counts();
    ota_start_or_restart(URL "?version=2", false, on_result, &callbacks);
    assert(callbacks == 1 && last_result == OTA_RESULT_RESTARTING && reboots == 1);
    ota_release(OTA_OWNER_WIFI);   /* the restart clears it */
    ota_boot_run(join_fails);
    ota_start_or_restart(URL "?version=2", false, NULL, NULL);   /* its outcome, consumed */
    request_restart(false);
    /* Without Wi-Fi, the outcome is kept without a download. */
    ota_boot_run(join_fails);
    assert(opens == 0 && reboots == 1);
    reset_counts();
    ota_start_or_restart(URL, false, on_result, &callbacks);
    assert(last_result == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "after restart: wifi did not connect") == 0);
    finish_result = ESP_OK;
    /* A download that never reports does not keep the device in the OTA
     * boot. One that finishes after the boot gave up installs nothing, even
     * a good image, and its report changes nothing: the outcome is still the
     * timeout, and the waiter, gone on, isn't woken. */
    for (int good = 1; good >= 0; good--) {
        finish_result = good ? ESP_OK : ESP_FAIL;
        request_restart(false);
        serve_image((answer_t){ .status = 200 });
        notify_times_out = true;
        ota_boot_run(join_ok);
        notify_times_out = false;
        assert(reboots == 1 && opens == 0);
        run_pending_task();   /* the download, late */
        assert(opens == 1 && finishes == 1 && boots == 0 && notified == 0 && record[0] == '\0');
        reset_counts();
        ota_start_or_restart(URL, false, on_result, &callbacks);
        assert(last_result == OTA_RESULT_FAILED);
        assert(strcmp(last_detail, "after restart: timed out") == 0);
    }
    finish_result = ESP_OK;
}

/* An outcome is its own request's: after an OTA boot that didn't install,
 * a request for another URL (a later release, forced) restarts and runs,
 * and the failed one's outcome is never reported. */
static void ota_boot_outcome_is_its_requests(void) {
    static const char *later = "https://example.com/later-release.bin";
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    finish_result = ESP_FAIL;
    request_restart(false);
    serve_image((answer_t){ .status = 200 });
    ota_boot_run(join_ok);
    assert(finishes == 1 && boots == 0 && reboots == 1);
    finish_result = ESP_OK;
    reset_counts();
    ota_start_or_restart(later, true, on_result, &callbacks);
    assert(callbacks == 1 && last_result == OTA_RESULT_RESTARTING && reboots == 1);
    assert(ota_boot_requested() && opens == 0);
    ota_release(OTA_OWNER_WIFI);   /* the restart clears it */
    reset_counts();
    serve_image((answer_t){ .status = 200 });
    if (!setjmp(blocked)) {
        ota_boot_run(join_ok);
        assert(!"an installed image does not return to the waiter");
    }
    assert(opens == 1 && strcmp(opened[0], later) == 0 && boots == 1);
    /* Nothing is left to report: the next request restarts for its own. */
    request_restart(false);
    ota_boot_run(join_fails);
    ota_start_or_restart(URL, false, NULL, NULL);
}

/* The OTA boot downloads with the same limits as any Wi-Fi OTA: a server that
 * stalls or trickles is given up by the download itself, before the OTA boot's
 * own backstop, and the next request reports the download's reason. */
static void ota_boot_limits(void) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    request_restart(false);
    serve_image((answer_t){ .status = 200, .stalls = true, .stall_at = 0 });
    ota_boot_run(join_ok);
    assert(opens == 1 && begins == 0 && reboots == 1 && !ota_boot_requested());
    reset_counts();
    ota_start_or_restart(URL, false, on_result, &callbacks);
    assert(callbacks == 1 && last_result == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "after restart: download stalled: no data for 30 s") == 0);
    /* Even when its last read runs a little past the deadline (a trickle inside
     * one TLS record), the download still reports before the backstop. */
    request_restart(false);
    serve_image((answer_t){ .status = 200, .trickles = true, .overshoot_us = 5 * 1000000LL });
    ota_boot_run(join_ok);
    assert(opens == 1 && begins == 0 && reboots == 1);
    reset_counts();
    ota_start_or_restart(URL, false, on_result, &callbacks);
    assert(callbacks == 1 && last_result == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "after restart: download took longer than 10 min") == 0);
    /* A URL that isn't https://, or that ESP-IDF's client can't parse, is
     * refused at once, with no restart. */
    static const char *const refused[] = { "http://example.com/update.bin", "https://ota_host.example.com/u.bin" };
    for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        reset_counts();
        ota_start_or_restart(refused[i], false, on_result, &callbacks);
        assert(callbacks == 1 && last_result == OTA_RESULT_REFUSED);
        assert(strcmp(last_detail, "refused: the URL must be https://") == 0);
        assert(reboots == 0 && !pending_task && !ota_boot_requested() && ota_owner() == OTA_OWNER_NONE);
    }
}

static void runs_in_session(void) {
    /* A restart would roll back an image still PENDING_VERIFY. */
#if !VIBE_MODE_BUILD
    boot_running_state = ESP_OTA_IMG_PENDING_VERIFY;
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    reset_counts();
    serve_image((answer_t){ .status = 200 });
    ota_start_or_restart(URL, false, on_result, &callbacks);
    assert(callbacks == 0 && !ota_boot_requested());
    run_pending_task();
    assert(callbacks == 1 && last_result == OTA_RESULT_APPLIED && opens == 1);
    boot_running_state = ESP_OTA_IMG_VALID;
    /* So would one whose state can't be read. */
    otadata_read_fails = true;
    reset_counts();
    serve_image((answer_t){ .status = 200 });
    ota_start_or_restart(URL, false, on_result, &callbacks);
    assert(callbacks == 0 && !ota_boot_requested() && reboots == 0);
    run_pending_task();
    assert(callbacks == 1 && last_result == OTA_RESULT_APPLIED && opens == 1);
    otadata_read_fails = false;
#endif
    /* Another update holds the updater: refused as busy, no restart. */
    assert(ota_claim(OTA_OWNER_BLE));
    reset_counts();
    ota_start_or_restart(URL, false, on_result, &callbacks);
    assert(callbacks == 1 && last_result == OTA_RESULT_FAILED && strstr(last_detail, "busy"));
    assert(reboots == 0 && !ota_boot_requested());
    ota_release(OTA_OWNER_BLE);
    /* An empty URL fails at once. */
    reset_counts();
    ota_start_or_restart("", false, on_result, &callbacks);
    assert(callbacks == 1 && last_result == OTA_RESULT_FAILED);
    assert(strcmp(last_detail, "empty url") == 0);
    assert(!pending_task && !ota_boot_requested());
}
#else
/* Without the option, every request runs in the session, as ota_start() does. */
static void runs_in_session(void) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    record[0] = '\0';
    opens = begins = finishes = aborts = boots = reboots = cleanups = callbacks = 0;
    make_own_image();
    serve((answer_t){ .status = 200 });
    ota_start_or_restart("https://example.com/update.bin", false, on_result, &callbacks);
    assert(callbacks == 0 && !ota_boot_requested());
    assert(pending_task);
    TaskFunction_t task = pending_task;
    pending_task = NULL;
    task(pending_arg);
    answer_count = answer_next = 0;
    assert(callbacks == 1 && last_result == OTA_RESULT_APPLIED && opens == 1);
    ota_boot_run(NULL);
    assert(opens == 1 && reboots == 1);
}
#endif
#endif

/* Only a Vibe Mode install, on the ESP-Mosaico's Vibe Mode build, passes. */
static void check_vibe_mode(void) {
#if VIBE_MODE_BUILD
    running_part = &ota_0;
    assert(ota_installed_by_vibe_mode());
    has_factory = false;                       /* no Vibe Mode partition */
    assert(!ota_installed_by_vibe_mode());
    has_factory = true;
    factory_app_valid = false;                 /* no app in it */
    assert(!ota_installed_by_vibe_mode());
    factory_app_valid = true;
    has_sysmeta = false;                       /* not the retained layout */
    assert(!ota_installed_by_vibe_mode());
    has_sysmeta = true;
    running_part = &factory_part;              /* Vibe Mode itself */
    assert(!ota_installed_by_vibe_mode());
    running_part = &ota_0;
    running_state = ESP_OTA_IMG_VALID;         /* already accepted */
    assert(!ota_installed_by_vibe_mode());
    running_state = ESP_OTA_IMG_PENDING_VERIFY;
#if CONFIG_HOMEHUB_OTA_ENABLED
    /* ota_start's own update keeps its health check. */
    assert(config_set_str("ota_verify", "00020000:"
                          "0000000000000000000000000000000000000000000000000000000000000000"));
    assert(ota_verify_recorded_for_running());
    assert(!ota_installed_by_vibe_mode());
    ota_verify_forget();
#endif
    assert(ota_installed_by_vibe_mode());
#else
    assert(!ota_installed_by_vibe_mode());
#endif
}

#if SAME_BOARD || LINK_MODEL_TEST
/* One attempt with a real image head (the same-board opt-in, or a Home Link
 * build's model check): the check runs before esp_ota_begin and the first
 * write, so a refused image never reaches flash. */
static bool redirect_first;   /* an https redirect before the image */
static void same_board_attempt(uint16_t chip, const char *product, const char *board, uint8_t flags,
                               ota_result_t expected, const char *detail) {
    snprintf(incoming.version, sizeof(incoming.version), "%s", "1000.0.0");
    memset(incoming.app_elf_sha256, 0x3c, sizeof(incoming.app_elf_sha256));
    make_image(chip, product, board, flags);
    if (redirect_first) serve((answer_t){ .status = 302, .location = "https://cdn.example.com/update.bin" });
    serve((answer_t){ .status = 200 });
    assert(run(expected_url, false) == expected);
    assert(begins == (expected == OTA_RESULT_APPLIED));   /* no esp_ota_begin, no write */
    assert(aborts == 0);
    assert(reboots == (expected == OTA_RESULT_APPLIED));
    if (detail) {
        assert(strstr(last_detail, detail));
    }
    printf("attempt: %s\n", last_detail);
}
#endif

#if SAME_BOARD
static void check_same_board(void) {
    assert(ota_is_enabled() && !ota_wifi_refused());
    /* The default Home Link image, built for the C5. */
    same_board_attempt(23, "", "none", 0, OTA_RESULT_REFUSED, "another chip");
    /* A Home Link image for this chip: it would pass ESP-IDF's chip id check. */
    same_board_attempt(9, "", "none", 0, OTA_RESULT_REFUSED, "another board");
    same_board_attempt(9, "SCW1", "sensecap_watcher", 3, OTA_RESULT_REFUSED, "another board");
    same_board_attempt(9, "W175", "waveshare_s3_175", 3, OTA_RESULT_REFUSED, "another board");
    same_board_attempt(9, NULL, NULL, 0, OTA_RESULT_REFUSED, "no board description");
    same_board_attempt(9, "W175", "waveshare_s3_175c", 1, OTA_RESULT_REFUSED, "no Bluetooth update");
    same_board_attempt(9, "W175", "waveshare_s3_175c", 3, OTA_RESULT_APPLIED, NULL);
    /* After a redirect, the image is checked the same way. */
    redirect_first = true;
    same_board_attempt(9, "W175", "waveshare_s3_175c", 3, OTA_RESULT_APPLIED, NULL);
    same_board_attempt(23, "", "none", 0, OTA_RESULT_REFUSED, "another chip");
    redirect_first = false;
}
#endif

#if LINK_MODEL_TEST
/* A Home Link build (this one: an S3 with no product code, board "none", its own device model):
 * another model's image is refused before anything is written; its own model's, an image without
 * a model (an older build) and one without a board description install; another chip's is refused. */
static const uint8_t other_model[8] = { 0x6f, 0x74, 0x68, 0x65, 0x72, 0x21, 0x21, 0x21 };
static void check_link_model(void) {
    assert(ota_is_enabled() && !ota_wifi_refused());
    assert(muse_board_desc.flags & MUSE_BOARD_DESC_F_MODEL);
    image_model = other_model;
    same_board_attempt(9, "", "none", MUSE_BOARD_DESC_F_MODEL, OTA_RESULT_REFUSED, "another device model");
    image_model = muse_board_desc.model_hash;
    same_board_attempt(9, "", "none", MUSE_BOARD_DESC_F_MODEL, OTA_RESULT_APPLIED, NULL);
    same_board_attempt(23, "", "none", MUSE_BOARD_DESC_F_MODEL, OTA_RESULT_REFUSED, "another chip");
    image_model = NULL;
    same_board_attempt(9, "", "none", 0, OTA_RESULT_APPLIED, NULL);     /* no model: an older image */
    same_board_attempt(9, NULL, NULL, 0, OTA_RESULT_APPLIED, NULL);     /* no board description at all */
    /* After a redirect, the image is checked the same way. */
    redirect_first = true;
    image_model = other_model;
    same_board_attempt(9, "", "none", MUSE_BOARD_DESC_F_MODEL, OTA_RESULT_REFUSED, "another device model");
    redirect_first = false;
    image_model = NULL;
}
#endif

int main(void) {
#if GADGET_REFUSES
    /* Refused at once: no task, no download, nothing written; logged. */
    assert(ota_wifi_refused());
    callbacks = 0;
    ota_start("https://user:pw@ota.example.com:8443/fw/esp32c5/homelink-1.3.0.bin"
              "?X-Amz-Signature=secret-token-value#frag", true, on_result, &callbacks);
    assert(callbacks == 1 && last_result == OTA_RESULT_UNSUPPORTED);
    assert(strstr(last_detail, "unsupported"));
#if CONFIG_HOMEHUB_OTA_ENABLED
    assert(!pending_task && opens == 0 && ota_owner() == OTA_OWNER_NONE);
#endif
    ota_start("https://example.com/update.bin", false, NULL, NULL);
#if CONFIG_HOMEHUB_OTA_BOOT
    /* A remote update is refused the same way, with no restart. */
    callbacks = 0;
    ota_start_or_restart("https://example.com/update.bin", true, on_result, &callbacks);
    assert(callbacks == 1 && last_result == OTA_RESULT_UNSUPPORTED);
    assert(reboots == 0 && !ota_boot_requested() && ota_owner() == OTA_OWNER_NONE);
#endif
    puts("OTA harness passed");
    return 0;
#endif
#if LINK_MODEL_TEST
    check_link_model();
    puts("OTA harness passed");
    return 0;
#endif
#if SAME_BOARD
    check_same_board();
    attempt("1.0.1", false, OTA_RESULT_SKIPPED);   /* this board's image, older: the version gate still applies */
    puts("OTA harness passed");
    return 0;
#endif
#if CONFIG_HOMEHUB_OTA_ENABLED
    assert(ota_is_enabled());
    attempt("1.0.1", false, OTA_RESULT_SKIPPED);
    attempt("1.2.0+g1234abcd", false, OTA_RESULT_SKIPPED);   /* the same image */
    attempt("1000.0.0", false, OTA_RESULT_APPLIED);
    attempt("1.0.1", true, OTA_RESULT_APPLIED);
    check_https_only();
    check_esp_https_ota_parity();
    check_stalls();
    check_pauses();
    check_record();
    check_claim();
    finish_result = ESP_FAIL;
    attempt("1000.0.0", false, OTA_RESULT_FAILED);   /* and forgets the record */
    finish_result = ESP_OK;
#if CONFIG_HOMEHUB_OTA_BOOT
    ota_boot_installs();
    ota_boot_resets();
    ota_boot_fails();
    ota_boot_outcome_is_its_requests();
    ota_boot_limits();
#endif
    runs_in_session();
#else
    // No network, task or flash fakes are linked in this configuration.
    // A dependency on any of those operations would fail the link.
    assert(!ota_is_enabled());
    const char *urls[] = { "https://example.com/update.bin", "", NULL };
    for (unsigned i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
        for (int force = 0; force <= 1; force++) {
            callbacks = 0;
            ota_start(urls[i], force, on_result, &callbacks);
            assert(callbacks == 1);
            assert(last_result == OTA_RESULT_SKIPPED);
            assert(strcmp(last_detail, "OTA disabled in this build") == 0);
            ota_start(urls[i], force, NULL, NULL);
            callbacks = 0;
            ota_start_or_restart(urls[i], force, on_result, &callbacks);
            assert(callbacks == 1);
            assert(last_result == OTA_RESULT_SKIPPED);
        }
    }
    assert(!ota_boot_requested());
    ota_boot_run(NULL);
    assert(!ota_verify_recorded_for_running());
    ota_verify_forget();
#endif
    check_vibe_mode();
    puts("OTA harness passed");
    return 0;
}
