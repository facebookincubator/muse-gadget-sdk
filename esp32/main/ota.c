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

#include "muse_restart.h"
#include "ota.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

static const char *TAG __attribute__((unused)) = "link.ota";   // a build may compile its logs out

// Muse Gadget builds refuse Wi-Fi OTA by policy (ota.h), unless the
// same-board opt-in lets an image of this board through.
#if CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_GADGET_WIFI_OTA_SAME_BOARD
#define OTA_GADGET_REFUSES 1
#else
#define OTA_GADGET_REFUSES 0
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO && CONFIG_MUSE_GADGET_WIFI_OTA_SAME_BOARD && CONFIG_HOMEHUB_OTA_ENABLED
#define OTA_SAME_BOARD 1
#else
#define OTA_SAME_BOARD 0
#endif
// A Home Link build (no musegadgets BLE audio) checks the device model only: an image for another
// model with the same chip (another Home Link board) is refused before anything is written.
#if !CONFIG_MUSE_GADGET_BLE_AUDIO && CONFIG_HOMEHUB_OTA_ENABLED
#define OTA_MODEL_CHECK 1
#else
#define OTA_MODEL_CHECK 0
#endif
// Either check reads the download's first bytes (muse_image_id.h).
#define OTA_IMAGE_HEAD (OTA_SAME_BOARD || OTA_MODEL_CHECK)

static int s_ota_owner;   // ota_owner_t, changed only by compare-and-swap

bool ota_claim(ota_owner_t who) {
    int free_ = OTA_OWNER_NONE;
    // The Bluetooth update is one transfer that claims again at each begin; every Wi-Fi OTA is its own
    // download task, so a second one is refused like the other kind.
    return __atomic_compare_exchange_n(&s_ota_owner, &free_, (int)who, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
           || (who == OTA_OWNER_BLE && free_ == (int)who);
}

void ota_release(ota_owner_t who) {
    int mine = (int)who;
    __atomic_compare_exchange_n(&s_ota_owner, &mine, OTA_OWNER_NONE, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

ota_owner_t ota_owner(void) {
    return (ota_owner_t)__atomic_load_n(&s_ota_owner, __ATOMIC_ACQUIRE);
}

bool ota_is_enabled(void) {
#if CONFIG_HOMEHUB_OTA_ENABLED
    return true;
#else
    return false;
#endif
}

bool ota_wifi_refused(void) {
    return OTA_GADGET_REFUSES;
}

static bool token_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
           || c == '_' || c == '-';
}

// Appends [p, p + n) to out (at *len), printable only; false once full.
static bool put(char *out, size_t cap, size_t *len, const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (*len + 1 >= cap) {
            out[*len] = '\0';
            return false;
        }
        char c = p[i];
        out[(*len)++] = c >= 0x20 && c < 0x7F ? c : '?';
    }
    out[*len] = '\0';
    return true;
}

void ota_url_for_log(const char *url, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!url || !*url) {
        snprintf(out, cap, "(no URL)");
        return;
    }
    // A scheme ends before the first '/', '?' or '#'; a "://" later (in a query) isn't one.
    const char *colon = strchr(url, ':');
    const char *p = colon && colon < url + strcspn(url, "/?#") && strncmp(colon, "://", 3) == 0 ? colon + 3
                    : strncmp(url, "//", 2) == 0 ? url + 2   // scheme-relative: "//host/..."
                    : url;
    size_t auth_len = strcspn(p, "/?#");
    const char *host = p;
    for (size_t i = 0; i < auth_len; i++) {
        if (p[i] == '@') host = p + i + 1;   // userinfo (user:password@) dropped
    }
    size_t len = 0;
    bool fits = put(out, cap, &len, host, (size_t)(p + auth_len - host));
    const char *path = p + auth_len;
    size_t path_len = strcspn(path, "?#");
    for (size_t i = 0; fits && i < path_len;) {
        if (path[i] == '/') {
            fits = put(out, cap, &len, "/", 1);
            i++;
            continue;
        }
        size_t seg = strcspn(path + i, "/?#");
        bool tokenish = seg >= 32;
        for (size_t k = 0; tokenish && k < seg; k++) tokenish = token_char(path[i + k]);
        // A segment with an '@' may be userinfo the authority didn't take.
        if (tokenish || memchr(path + i, '@', seg)) {
            char masked[24];
            int m = snprintf(masked, sizeof(masked), "<%u chars>", (unsigned)seg);
            fits = put(out, cap, &len, masked, (size_t)m);
        } else {
            fits = put(out, cap, &len, path + i, seg);
        }
        i += seg;
    }
    if (fits && path[path_len] != '\0') {
        fits = put(out, cap, &len, " (query dropped)", 16);
    }
    if (!fits && cap > 4) {
        memcpy(out + cap - 4, "...", 4);
    }
}

void ota_log_refusal(const char *via, const char *url, const char *offered_version) {
    char target[128];
    ota_url_for_log(url, target, sizeof(target));
    char version[33] = "unknown (nothing downloaded)";
    if (offered_version && *offered_version) {
        size_t n = 0;
        put(version, sizeof(version), &n, offered_version, strnlen(offered_version, sizeof(version) - 1));
    }
    (void)via;   // used only by the log line, which a build may compile out
    ESP_LOGW(TAG, "%s refused: this Muse Gadget updates over Bluetooth (MCUmgr: the Muse app or a web updater), "
                  "not Wi-Fi OTA; offered version %s, from %s",
             via ? via : "OTA", version, target);
}

// A refusal by policy, reported the way ota_start reports everything else.
static bool refuse_by_policy(const char *url, ota_status_cb cb, void *user) {
    if (!ota_wifi_refused()) return false;
    ota_log_refusal("OTA", url, NULL);
    if (cb) {
        ota_event_t ev = {
            .result = OTA_RESULT_UNSUPPORTED,
            .detail = "unsupported: this Muse Gadget updates over Bluetooth (the Muse app or a web updater)",
            .new_version = NULL,
            .running_version = esp_app_get_description()->version,
        };
        cb(&ev, user);
    }
    return true;
}

#if CONFIG_MUSE_BOARD_ESP_MOSAICO && CONFIG_ESP_IRIS_OTA_DEFAULT_VIA_RECOVERY
#include "esp_ota_ops.h"
#include "esp_partition.h"
#endif

bool ota_installed_by_vibe_mode(void) {
#if CONFIG_MUSE_BOARD_ESP_MOSAICO && CONFIG_ESP_IRIS_OTA_DEFAULT_VIA_RECOVERY
    // Only an ESP-Mosaico build installed through its Vibe Mode firmware
    // (the ESP-Iris overlay, which links Espressif's app-side Recovery
    // support). On the board, Vibe Mode sits in `factory` (Vibe Mode 0.1,
    // Recovery ABI 1) or `vibe_mode`, app/test (0.2, ABI 2), beside its
    // `sysmeta` records and writes apps into an OTA slot: check all of that
    // is there, so nothing else that boots PENDING_VERIFY passes for it.
    const esp_partition_t *running = esp_ota_get_running_partition();
#if CONFIG_ESP_IRIS_RECOVERY_ABI >= 2
    const esp_partition_subtype_t vibe_subtype = ESP_PARTITION_SUBTYPE_APP_TEST;
#else
    const esp_partition_subtype_t vibe_subtype = ESP_PARTITION_SUBTYPE_APP_FACTORY;
#endif
    const esp_partition_t *factory = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, vibe_subtype, NULL);
    const esp_partition_t *sysmeta = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "sysmeta");
    esp_app_desc_t vibe_mode;
    esp_ota_img_states_t state;
    return running && factory && sysmeta
        && running->type == ESP_PARTITION_TYPE_APP
        && running->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN
        && running->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX
        && running->address != factory->address
        && esp_ota_get_partition_description(factory, &vibe_mode) == ESP_OK
        && esp_ota_get_state_partition(running, &state) == ESP_OK
        && state == ESP_OTA_IMG_PENDING_VERIFY
        // ota_start's own update, if one ever lands here, keeps its check.
        && !ota_verify_recorded_for_running();
#else
    return false;
#endif
}

#if CONFIG_HOMEHUB_OTA_ENABLED
#include "stack_monitor.h"
#include "config_store.h"
#include "esp_ota_ops.h"
#include <inttypes.h>
#include <stdint.h>

#include <stdlib.h>

#include "esp_system.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "https_redirect.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "muse_image_id.h"
#include "bootloader_common.h"

// A server that stops sending, or trickles, doesn't hold the update slot (and
// the setup operation waiting on its result): one socket read of the body
// waits at most OTA_READ_TIMEOUT_MS (connecting and reading headers,
// OTA_STALL_MS, as before), the download is given up once no body bytes have
// come for OTA_STALL_MS, and it has OTA_DEADLINE_MS in all. Both are checked
// between socket reads and bound each read's wait. Not bounded: a server that
// keeps sending bytes that never finish the headers, a chunk header or one TLS
// record holds one ESP-IDF call past the deadline (ESP-IDF 6.0.3 ignores a
// parser error while reading headers); the OTA boot's backstop
// (OTA_BOOT_TIMEOUT_MS) ends that boot anyway.
#define OTA_READ_TIMEOUT_MS        10000
#define OTA_STALL_MS               30000
#define OTA_DEADLINE_MS            (10 * 60 * 1000)
#define OTA_MAX_REDIRECTS          5
#define OTA_HTTP_TX_BUFFER_BYTES   4096
#define OTA_CHUNK_BYTES            2048   // read and written at a time
#define OTA_USER_AGENT_BYTES       64

// Why a download ended early.
enum { OTA_STOP_NONE, OTA_STOP_STALLED, OTA_STOP_DEADLINE, OTA_STOP_LOST, OTA_STOP_NO_LOCATION };

typedef struct {
    char *url;
    bool force;
    ota_status_cb cb;
    void *user;
    https_open_t open;      // the request and its redirects (https_redirect.h)
    int read_timeout_ms;    // per socket read, before the deadline clamps it
    int stop;               // OTA_STOP_*
    int64_t deadline_us;    // the whole download's
    bool in_body;           // the final response's body is being read
    int64_t progress_us;    // when the last body bytes came (HTTP_EVENT_ON_DATA)
} ota_ctx_t;

// Parse a leading "[v]MAJOR.MINOR.PATCH" into three components. Non-numeric
// suffixes (e.g. git-describe "-15-gabc-dirty") are ignored.
static void parse_ver(const char *s, long out[3]) {
    out[0] = out[1] = out[2] = 0;
    if (!s) return;
    if (*s == 'v' || *s == 'V') s++;
    for (int i = 0; i < 3 && *s; i++) {
        char *end;
        out[i] = strtol(s, &end, 10);
        if (end == s) break;
        s = end;
        if (*s == '.') s++; else break;
    }
}

// True if `cand` is a newer version than `cur`. Numeric semver components win;
// if they're equal, any string difference (a release X.Y.Z and its dev builds
// X.Y.Z+g<commit>[.dirty], cmake/version.cmake) counts as newer, and an
// identical string counts as not-newer. 999.0.0 was a placeholder every build
// carried before version.txt held a real release, so
// a device running it takes any version.
static bool version_is_newer(const char *cand, const char *cur) {
    if (cur && strcmp(cur, "999.0.0") == 0) return cand && strcmp(cand, cur) != 0;
    long a[3], b[3];
    parse_ver(cand, a);
    parse_ver(cur, b);
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i]) return a[i] > b[i];
    }
    if (cand && cur && strcmp(cand, cur) != 0) return true;
    return false;
}

static void emit(ota_ctx_t *ctx, ota_result_t result, const char *detail,
                 const char *new_version, const char *running_version) {
    if (!ctx->cb) return;
    ota_event_t ev = {
        .result = result,
        .detail = detail,
        .new_version = new_version,
        .running_version = running_version,
    };
    ctx->cb(&ev, ctx->user);
}

// The next socket read waits at most the time left before the deadline, and,
// once the body has started, before the stall limit, so a trickling server
// can't hold a single read past either (image_fetch.c does the same). The
// client raises an event after each socket read.
static void clamp_read_timeout(const ota_ctx_t *ctx, esp_http_client_handle_t client) {
    int64_t end_us = ctx->deadline_us;
    if (ctx->in_body && ctx->progress_us + OTA_STALL_MS * 1000LL < end_us) {
        end_us = ctx->progress_us + OTA_STALL_MS * 1000LL;
    }
    int64_t left_ms = (end_us - esp_timer_get_time()) / 1000;
    int timeout_ms = left_ms < 1 ? 1 : left_ms < ctx->read_timeout_ms ? (int)left_ms : ctx->read_timeout_ms;
    esp_http_client_set_timeout_ms(client, timeout_ms);
}

static esp_err_t ota_http_event_handler(esp_http_client_event_t *evt) {
    const char *phase = "ota download";
    ota_ctx_t *ctx = (ota_ctx_t *)evt->user_data;
    switch (evt->event_id) {
        case HTTP_EVENT_HEADERS_SENT:
            ESP_LOGI(TAG, "%s request headers sent", phase);
            break;
        case HTTP_EVENT_ON_HEADER:
#if CONFIG_HOMEHUB_DEV_BUILD
            ESP_LOGI(TAG, "%s response header: %s", phase,
                     evt->header_key ? evt->header_key : "<unknown>");
#endif
            if (ctx) {
                https_open_on_header(&ctx->open, evt->header_key, evt->header_value);
                clamp_read_timeout(ctx, evt->client);
            }
            break;
        case HTTP_EVENT_ON_HEADERS_COMPLETE:
            if (ctx) https_open_on_headers_complete(&ctx->open);
            break;
        case HTTP_EVENT_ON_DATA:
            if (ctx) {
                // A redirect's body, read with its headers, isn't the image's.
                if (ctx->in_body) ctx->progress_us = esp_timer_get_time();
                clamp_read_timeout(ctx, evt->client);
            }
            break;
        case HTTP_EVENT_ERROR:
            ESP_LOGW(TAG, "%s http event error", phase);
            break;
        default:
            break;
    }
    return ESP_OK;
}

#if CONFIG_HOMEHUB_DEV_BUILD
static void log_request_headers(const char *phase, const char *method,
                                const char *url, const char *user_agent) {
    (void)url;
    ESP_LOGI(TAG, "%s request: %s", phase, method);
    ESP_LOGI(TAG, "%s request header: User-Agent: %s",
             phase, user_agent ? user_agent : "");
    ESP_LOGI(TAG, "%s request header: Accept: <unset>", phase);
    ESP_LOGI(TAG, "%s request header: Range: <unset>", phase);
}
#else
static void log_request_headers(const char *phase, const char *method,
                                const char *url, const char *user_agent) {
    (void)phase;
    (void)method;
    (void)url;
    (void)user_agent;
}
#endif

// The record of an installed update (ota.h): "<partition address>:<ELF
// SHA-256>" in hex.
#define OTA_VERIFY_KEY "ota_verify"
#define OTA_VERIFY_LEN (8 + 1 + 64)

static void ota_verify_format(uint32_t address, const uint8_t sha[32], char out[OTA_VERIFY_LEN + 1]) {
    int n = snprintf(out, OTA_VERIFY_LEN + 1, "%08" PRIx32 ":", address);
    for (int i = 0; i < 32; i++) {
        n += snprintf(out + n, (size_t)(OTA_VERIFY_LEN + 1 - n), "%02x", sha[i]);
    }
}

bool ota_verify_recorded_for_running(void) {
    const esp_partition_t *part = esp_ota_get_running_partition();
    char want[OTA_VERIFY_LEN + 1], have[OTA_VERIFY_LEN + 2];
    if (!part || !config_get_str(OTA_VERIFY_KEY, have, sizeof(have))) {
        return false;
    }
    ota_verify_format(part->address, esp_app_get_description()->app_elf_sha256, want);
    return strcmp(have, want) == 0;
}

void ota_verify_forget(void) {
    config_erase_key(OTA_VERIFY_KEY);
}

// esp_app_desc_t's version and ELF SHA-256 in the image's first bytes.
#ifdef ESP_PLATFORM
_Static_assert(offsetof(esp_app_desc_t, version) == 16, "esp_app_desc_t.version");
_Static_assert(offsetof(esp_app_desc_t, app_elf_sha256) == 144, "esp_app_desc_t.app_elf_sha256");
#endif
#define HEAD_VERSION (MUSE_IMAGE_APP_DESC_OFFSET + 16)
#define HEAD_ELF_SHA (MUSE_IMAGE_APP_DESC_OFFSET + 144)

#if OTA_SAME_BOARD
static const char *who_short(const muse_image_info_t *info) {
    return info->product_code[0] ? info->product_code : info->board_id;
}
#endif

// Before each request (the first and every redirect's): the deadline, and
// the wait for connecting and the headers.
static bool before_request(void *user) {
    ota_ctx_t *ctx = user;
    if (esp_timer_get_time() >= ctx->deadline_us) {
        ctx->stop = OTA_STOP_DEADLINE;
        return false;
    }
    ctx->read_timeout_ms = OTA_STALL_MS;
    clamp_read_timeout(ctx, ctx->open.client);
    return true;
}

// Reads up to `len` bytes of the body, waiting through read timeouts while
// bytes keep coming. Returns how many, 0 at its end, or -1 once no bytes have
// come for OTA_STALL_MS, the deadline has passed or the connection failed
// (ctx->stop says which).
static int read_body(ota_ctx_t *ctx, esp_http_client_handle_t client, char *buf, int len) {
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (now >= ctx->deadline_us) {
            ctx->stop = OTA_STOP_DEADLINE;
            return -1;
        }
        if (now - ctx->progress_us >= OTA_STALL_MS * 1000LL) {
            ctx->stop = OTA_STOP_STALLED;
            return -1;
        }
        clamp_read_timeout(ctx, client);
        // A read that returns bytes after a timeout doesn't count as progress:
        // only the bytes' own arrival does (the ON_DATA event).
        int n = esp_http_client_read(client, buf, len);
        if (n > 0) return n;
        if (n == 0) return 0;
        if (n != -ESP_ERR_HTTP_EAGAIN) {
            ctx->stop = OTA_STOP_LOST;
            return -1;
        }
    }
}

// Exactly `len` bytes of the body, or fewer at its end or when read_body
// gives up.
static int read_full(ota_ctx_t *ctx, esp_http_client_handle_t client, char *buf, int len) {
    int got = 0;
    while (got < len) {
        int n = read_body(ctx, client, buf + got, len - got);
        if (n <= 0) break;
        got += n;
    }
    return got;
}

// The reason a download that ended early gives, else `otherwise`.
static void stop_reason(const ota_ctx_t *ctx, char *msg, size_t cap, const char *otherwise) {
    switch (ctx->stop) {
        case OTA_STOP_STALLED:
            snprintf(msg, cap, "download stalled: no data for %d s", OTA_STALL_MS / 1000);
            break;
        case OTA_STOP_DEADLINE:
            snprintf(msg, cap, "download took longer than %d min", OTA_DEADLINE_MS / 60000);
            break;
        case OTA_STOP_LOST:
            snprintf(msg, cap, "download failed: the connection ended");
            break;
        case OTA_STOP_NO_LOCATION:
            snprintf(msg, cap, "the server redirected without a location");
            break;
        default:
            snprintf(msg, cap, "%s", otherwise);
            break;
    }
}

#if CONFIG_HOMEHUB_OTA_BOOT
static void boot_status(const ota_event_t *ev, void *user);
static bool boot_claim_report(void);
#endif

// The download on a dedicated task (callers are often on the WS event-handler
// or BLE-host thread, which must not block): ESP-IDF's HTTP client and OTA
// writes. Reads the image's first bytes, checks them and the version, then
// writes, verifies, installs and reboots. Every way out reports once and frees
// the update slot, except an installed update's, which the restart ends.
static void ota_task(void *arg) {
    ota_ctx_t *ctx = (ota_ctx_t *)arg;
    char running[sizeof(esp_app_get_description()->version) + 1];
    memcpy(running, esp_app_get_description()->version, sizeof(running) - 1);
    running[sizeof(running) - 1] = '\0';
    char user_agent[OTA_USER_AGENT_BYTES];
    snprintf(user_agent, sizeof(user_agent), "HatchLink/%s", running);
    ESP_LOGI(TAG, "begin OTA (force=%d, running=%s)", ctx->force, running);
    log_request_headers("ota download", "GET", ctx->url, user_agent);

    ctx->deadline_us = esp_timer_get_time() + OTA_DEADLINE_MS * 1000LL;
    esp_http_client_config_t http_cfg = {
        .url = ctx->url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = user_agent,
        .timeout_ms = OTA_READ_TIMEOUT_MS,
        .keep_alive_enable = true,
        .disable_auto_redirect = true,   // https_open
        .buffer_size_tx = OTA_HTTP_TX_BUFFER_BYTES,
        .event_handler = ota_http_event_handler,
        .user_data = ctx,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    char *buf = malloc(OTA_CHUNK_BYTES);
    const esp_partition_t *target = NULL;
    esp_ota_handle_t update = 0;
    bool writing = false;
    ota_result_t result = OTA_RESULT_FAILED;
    char msg[96] = "out of memory";
    char new_version[33] = "";   // printable, for logs and the report
    char raw_version[33] = "";   // as the image has it, for the version gate
    uint8_t new_sha[32];
    const char *offered = NULL;
    char from[128];
    ota_url_for_log(ctx->url, from, sizeof(from));
    if (!client || !buf) goto done;

    ctx->open = (https_open_t){
        .client = client, .url = ctx->url, .max_redirects = OTA_MAX_REDIRECTS,
        .before_open = before_request, .user = ctx,
    };
    int status = 0;
    esp_err_t err = ESP_OK;
    https_open_result_t opened = https_open(&ctx->open, &status, &err);
    if (opened == HTTPS_OPEN_REFUSED) {
        ESP_LOGW(TAG, "Wi-Fi OTA refused: a redirect left https, from %s", from);
        result = OTA_RESULT_REFUSED;
        snprintf(msg, sizeof(msg), "refused: a redirect left https");
        goto done;
    }
    if (opened == HTTPS_OPEN_NO_LOCATION) ctx->stop = OTA_STOP_NO_LOCATION;
    if (opened != HTTPS_OPEN_OK) {
        char failed[64];
        snprintf(failed, sizeof(failed), "could not connect: %s", esp_err_to_name(err));
        stop_reason(ctx, msg, sizeof(msg), failed);
        goto done;
    }
    if (status != 200) {
        snprintf(msg, sizeof(msg), "server answered HTTP %d", status);
        goto done;
    }
    ctx->read_timeout_ms = OTA_READ_TIMEOUT_MS;   // the body
    clamp_read_timeout(ctx, client);

    // The image's first bytes (its header, app description and board
    // description: muse_image_id.h), checked before anything is written.
    ctx->progress_us = esp_timer_get_time();
    ctx->in_body = true;
    int head = read_full(ctx, client, buf, MUSE_IMAGE_HEAD_BYTES);
    if (head < (int)MUSE_IMAGE_HEAD_BYTES) {
        stop_reason(ctx, msg, sizeof(msg), "could not read the image's description");
        goto done;
    }
    memcpy(raw_version, buf + HEAD_VERSION, sizeof(raw_version) - 1);
    size_t version_len = 0;   // printable only: it's the server's until checked
    put(new_version, sizeof(new_version), &version_len, raw_version, strlen(raw_version));
    memcpy(new_sha, buf + HEAD_ELF_SHA, sizeof(new_sha));

#if OTA_IMAGE_HEAD
    // The image must be this board's (the same-board opt-in) or, on a Home
    // Link build, not another device model's.
    {
        muse_image_info_t info;
#if OTA_SAME_BOARD
        muse_image_verdict_t v = muse_image_check((const uint8_t *)buf, (size_t)head, true, &info);
        bool refuse = v != MUSE_IMAGE_OK;
#else
        // A Home Link build refuses what it knows is wrong: not an app image,
        // another chip or another device model. An image without a model (an
        // older build) installs as before.
        muse_image_verdict_t v = muse_image_check_model((const uint8_t *)buf, (size_t)head, &info);
        bool refuse = v == MUSE_IMAGE_NOT_APP || v == MUSE_IMAGE_WRONG_CHIP || v == MUSE_IMAGE_WRONG_MODEL;
#endif
        if (refuse) {
            char who[112];
            muse_image_describe(&info, who, sizeof(who));
            ESP_LOGW(TAG, "Wi-Fi OTA refused before writing: %s (offered %s; this is chip %u, %s %s), from %s",
                     muse_image_verdict_text(v), who, (unsigned)muse_board_desc.chip_id,
                     muse_board_desc.product_code, muse_board_desc.board_id, from);
            result = OTA_RESULT_REFUSED;
            snprintf(msg, sizeof(msg), "refused: %s", muse_image_verdict_text(v));
            goto done;
        }
#if OTA_SAME_BOARD
        ESP_LOGI(TAG, "image is this board's (%s)", who_short(&info));
#else
        ESP_LOGI(TAG, "image check: %s", muse_image_verdict_text(v));
#endif
    }
#endif
    offered = new_version;
    ESP_LOGI(TAG, "incoming version=%s", new_version);
    // The chip revision esp_https_ota checked before writing (esp_ota_end
    // checks it again).
    if (!bootloader_common_check_chip_revision_validity((const esp_image_header_t *)buf, true)) {
        ESP_LOGW(TAG, "Wi-Fi OTA refused before writing: built for another chip revision, from %s", from);
        result = OTA_RESULT_REFUSED;
        snprintf(msg, sizeof(msg), "refused: built for another chip revision");
        goto done;
    }

    if (!ctx->force && !version_is_newer(raw_version, running)) {
        ESP_LOGW(TAG, "skipping: %s not newer than %s", new_version, running);
        result = OTA_RESULT_SKIPPED;
        snprintf(msg, sizeof(msg), "image not newer than running version");
        goto done;
    }

    // esp_ota_write checks the image's first byte; esp_ota_end verifies the
    // whole image (chip, revision, SHA-256, and the signature when signing is
    // enabled) before it can boot.
    target = esp_ota_get_next_update_partition(NULL);
    err = target ? esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &update) : ESP_FAIL;
    if (err != ESP_OK) {
        snprintf(msg, sizeof(msg), "could not start writing: %s", esp_err_to_name(err));
        goto done;
    }
    writing = true;
    for (int n = head; n > 0; n = read_body(ctx, client, buf, OTA_CHUNK_BYTES)) {
        err = esp_ota_write(update, buf, (size_t)n);
        if (err != ESP_OK) {
            snprintf(msg, sizeof(msg), "write failed: %s", esp_err_to_name(err));
            goto done;
        }
        vTaskDelay(pdMS_TO_TICKS(1));   // yield between chunks
    }
    if (ctx->stop != OTA_STOP_NONE || !esp_http_client_is_complete_data_received(client)) {
        stop_reason(ctx, msg, sizeof(msg), "incomplete image received");
        goto done;
    }

    // The next boot holds this image to the health check (app.c), so record it
    // before the boot partition is switched.
    char record[OTA_VERIFY_LEN + 1];
    ota_verify_format(target->address, new_sha, record);
    if (!config_set_str(OTA_VERIFY_KEY, record)) {
        snprintf(msg, sizeof(msg), "could not record the update");
        goto done;
    }
    err = esp_ota_end(update);   // the handle is spent either way
    writing = false;
#if CONFIG_HOMEHUB_OTA_BOOT
    // The OTA boot's own download claims its outcome before it switches the
    // boot partition: once the boot's timeout has, nothing is installed.
    if (err == ESP_OK && ctx->cb == boot_status && !boot_claim_report()) {
        ota_verify_forget();
        snprintf(msg, sizeof(msg), "the OTA boot timed out first");
        goto done;
    }
#endif
    if (err == ESP_OK) err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ota_verify_forget();
        snprintf(msg, sizeof(msg), "verify/finish failed: %s", esp_err_to_name(err));
        goto done;
    }
    ESP_LOGI(TAG, "applied %s -> %s, rebooting", running, new_version);
    result = OTA_RESULT_APPLIED;
    snprintf(msg, sizeof(msg), "applied");

done:
    if (writing) esp_ota_abort(update);
    if (client) esp_http_client_cleanup(client);
    free(buf);
    if (result == OTA_RESULT_FAILED) ESP_LOGE(TAG, "%s, from %s", msg, from);
    emit(ctx, result, msg, offered, running);
    if (result == OTA_RESULT_APPLIED) {
        // Let any status notification flush before the reboot tears down the
        // link. The slot's claim (ota_claim) isn't given back: the restart ends it.
        vTaskDelay(pdMS_TO_TICKS(750));
        stack_monitor_record(NULL);
        muse_restart(MUSE_RESTART_OTA);
    }
    ota_release(OTA_OWNER_WIFI);   // a failed or skipped download: the slot is free again
    free(ctx->url);
    free(ctx);
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

// Whether `url` is an https URL ESP-IDF's client parses (https_url_canonical).
static bool url_valid(const char *url) {
    return url && *url && https_url_canonical(url, NULL, 0) > 0;
}

// The URL as a download opens it: without its fragment. NULL if it isn't one,
// or out of memory.
static char *open_url(const char *url) {
    size_t n = url && *url ? https_url_canonical(url, NULL, 0) : 0;
    char *copy = n ? malloc(n + 1) : NULL;
    if (copy) https_url_canonical(url, copy, n + 1);
    return copy;
}

// A URL that isn't https://, or one ESP-IDF's client can't parse (it would
// log it whole): refused at once, nothing downloaded.
static bool refuse_unless_https(const char *url, ota_status_cb cb, void *user) {
    if (!url || !*url || url_valid(url)) return false;
    char target[128];
    ota_url_for_log(url, target, sizeof(target));
    ESP_LOGW(TAG, "OTA refused: the URL isn't https://, from %s", target);
    if (cb) {
        ota_event_t ev = {
            .result = OTA_RESULT_REFUSED,
            .detail = "refused: the URL must be https://",
            .new_version = NULL,
            .running_version = esp_app_get_description()->version,
        };
        cb(&ev, user);
    }
    return true;
}

void ota_start(const char *url, bool force, ota_status_cb cb, void *user) {
    if (refuse_by_policy(url, cb, user)) return;
    if (refuse_unless_https(url, cb, user)) return;
    ota_ctx_t *ctx = url && *url ? calloc(1, sizeof(*ctx)) : NULL;
    if (ctx) {
        ctx->url = open_url(url);   // opened as validated: without its fragment
        ctx->force = force;
        ctx->cb = cb;
        ctx->user = user;
    }
    if (!ctx || !ctx->url) {
        ESP_LOGE(TAG, "could not start OTA: %s",
                 url && *url ? "out of memory" : "empty URL");
        if (ctx) free(ctx);
        if (cb) {
            ota_event_t ev = { .result = OTA_RESULT_FAILED,
                               .detail = url && *url ? "out of memory" : "empty url" };
            cb(&ev, user);
        }
        return;
    }
    if (!ota_claim(OTA_OWNER_WIFI)) {   // one update at a time, refused not queued
        bool wifi = ota_owner() == OTA_OWNER_WIFI;
        ESP_LOGW(TAG, "OTA refused: a %s update is running", wifi ? "Wi-Fi" : "Bluetooth");
        free(ctx->url);
        free(ctx);
        if (cb) {
            ota_event_t ev = { .result = OTA_RESULT_FAILED,
                               .detail = wifi ? "busy: a Wi-Fi update is running"
                                              : "busy: a Bluetooth update is running" };
            cb(&ev, user);
        }
        return;
    }
    // 16 KB stack: TLS handshake + flash writes during the OTA download.
    if (xTaskCreate(ota_task, "ota", 16384, ctx, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start OTA task");
        ota_release(OTA_OWNER_WIFI);
        free(ctx->url);
        free(ctx);
        if (cb) {
            ota_event_t ev = { .result = OTA_RESULT_FAILED,
                               .detail = "could not start ota task" };
            cb(&ev, user);
        }
    }
}

#if CONFIG_HOMEHUB_OTA_BOOT
// The OTA boot (ota.h): a remote update restarts and runs first thing in the
// next boot, before anything else takes memory.
#include "bootloader_common.h"   // bootloader_common_ota_select_valid()
#include "esp_partition.h"

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#if CONFIG_SOC_RTC_FAST_MEM_SUPPORTED || CONFIG_SOC_RTC_SLOW_MEM_SUPPORTED
#define OTA_BOOT_RETAINED RTC_NOINIT_ATTR
#else
#define OTA_BOOT_RETAINED __NOINIT_ATTR
#endif
#elif !defined(OTA_BOOT_RETAINED)
// Host tests may supply it to keep the record across simulated restarts.
#define OTA_BOOT_RETAINED
#endif

// Lets the RESTARTING result reach the caller before the restart.
#define OTA_RESTART_DELAY_MS       1500
#define OTA_BOOT_REQUEST_MAGIC     0x4c4f5431u
#define OTA_BOOT_OUTCOME_MAGIC     0x4c4f5432u
#define OTA_BOOT_TEXT_BYTES        1024
#define OTA_BOOT_DETAIL_BYTES      96
// The device is offline during the OTA boot, so a stalled download must not
// keep it there. The download's own limits end it first and report why (no
// data for OTA_STALL_MS, OTA_DEADLINE_MS in all); this backstop also covers
// bytes trickled inside one socket read, which the deadline can't interrupt. A
// restart before esp_ota_set_boot_partition() keeps the running image.
#define OTA_BOOT_TIMEOUT_MS        (OTA_DEADLINE_MS + 60 * 1000)

// A request waiting for its OTA boot, or the outcome of an OTA boot that did
// not install, kept with its request's URL. All-uint32 header and char arrays
// of whole words: no padding, so the checksum covers every byte before it.
typedef struct {
    uint32_t magic;
    uint32_t force;
    uint32_t result;                     // ota_result_t, for an outcome
    char url[OTA_BOOT_TEXT_BYTES];       // the request's
    char detail[OTA_BOOT_DETAIL_BYTES];  // an outcome's
    uint32_t checksum;
} ota_boot_record_t;

// Retained RAM: it survives a restart but not a power cycle, so a request
// runs in the next boot or not at all.
static OTA_BOOT_RETAINED ota_boot_record_t s_boot_record;

static uint32_t boot_record_checksum(void) {
    const uint8_t *bytes = (const uint8_t *)&s_boot_record;
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < offsetof(ota_boot_record_t, checksum); i++) {
        hash = (hash ^ bytes[i]) * 16777619u;
    }
    return hash;
}

static bool boot_record_is(uint32_t magic) {
    return s_boot_record.magic == magic
           && s_boot_record.checksum == boot_record_checksum();
}

static void save_boot_request(const char *url, bool force) {
    memset(&s_boot_record, 0, sizeof(s_boot_record));
    s_boot_record.magic = OTA_BOOT_REQUEST_MAGIC;
    s_boot_record.force = force;
    s_boot_record.result = OTA_RESULT_RESTARTING;
    strncpy(s_boot_record.url, url, sizeof(s_boot_record.url) - 1);
    s_boot_record.checksum = boot_record_checksum();
}

// The request becomes its outcome, keeping its URL.
static void save_boot_outcome(ota_result_t result, const char *detail) {
    s_boot_record.magic = OTA_BOOT_OUTCOME_MAGIC;
    s_boot_record.result = result;
    memset(s_boot_record.detail, 0, sizeof(s_boot_record.detail));
    strncpy(s_boot_record.detail, detail, sizeof(s_boot_record.detail) - 1);
    s_boot_record.checksum = boot_record_checksum();
}

// Whether a restart could roll the running image back: otadata still holds
// PENDING_VERIFY for it. Plain reads, as app.c's
// running_image_rollback_pending(): the caller can be the control session's
// task, whose stack may be in PSRAM, where a flash mapping (as in
// esp_ota_get_state_partition) asserts (muse_stack.h). A read that fails
// counts as yes, so the update then runs in this session.
static bool restart_may_roll_back(void) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) return true;
    if (running->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN
        || running->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX) {
        return false;   // a factory or test app: nothing to roll back to
    }
    const esp_partition_t *otadata =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    uint8_t slots = esp_ota_get_app_partition_count();
    if (!otadata || slots == 0) return true;
    int slot = running->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    for (int i = 0; i < 2; i++) {
        esp_ota_select_entry_t entry;
        if (esp_partition_read(otadata, (size_t)i * otadata->erase_size, &entry, sizeof(entry))
            != ESP_OK) {
            return true;
        }
        if (bootloader_common_ota_select_valid(&entry)
            && (int)((entry.ota_seq - 1) % slots) == slot
            && entry.ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            return true;
        }
    }
    return false;
}

void ota_start_or_restart(const char *url, bool force, ota_status_cb cb,
                          void *user) {
    if (boot_record_is(OTA_BOOT_OUTCOME_MAGIC)) {
        // The last OTA boot did not install. The same request (the same URL)
        // asked for again gets that outcome once instead of restarting again,
        // so repeating it cannot keep the device restarting. Another URL is
        // another update (a query may select the image): the outcome isn't
        // its own, and it runs.
        bool same = url && strcmp(url, s_boot_record.url) == 0;
        char detail[OTA_BOOT_DETAIL_BYTES + 16];
        snprintf(detail, sizeof(detail), "after restart: %s", s_boot_record.detail);
        ota_result_t result = (ota_result_t)s_boot_record.result;
        s_boot_record.magic = 0;
        if (same) {
            ESP_LOGW(TAG, "reporting the last OTA boot: %s", detail);
            if (cb) {
                ota_event_t ev = {
                    .result = result,
                    .detail = detail,
                    .running_version = esp_app_get_description()->version,
                };
                cb(&ev, user);
            }
            return;
        }
        ESP_LOGW(TAG, "the last OTA boot (%s) was another URL's; running this one", detail);
    }
    if (!url_valid(url) || strlen(url) >= OTA_BOOT_TEXT_BYTES
        || restart_may_roll_back() || ota_wifi_refused()
        || !ota_claim(OTA_OWNER_WIFI)) {
        // ota_start() reports an empty URL, one that isn't https:// (or that
        // its client can't parse), a refusal or a busy updater, with no restart. One too long to keep,
        // or a running image a restart would roll back, runs in this session
        // as before.
        ota_start(url, force, cb, user);
        return;
    }
    // The updater stays claimed until the restart, so a Bluetooth update
    // (SMP) cannot start in the moments before it.
    save_boot_request(url, force);
    ESP_LOGI(TAG, "restarting to run the OTA before anything else takes memory");
    if (cb) {
        ota_event_t ev = {
            .result = OTA_RESULT_RESTARTING,
            .detail = "restarting to run the OTA",
            .running_version = esp_app_get_description()->version,
        };
        cb(&ev, user);
    }
    muse_restart_soon_after(MUSE_RESTART_OTA, OTA_RESTART_DELAY_MS);
}

bool ota_boot_requested(void) {
    return boot_record_is(OTA_BOOT_REQUEST_MAGIC);
}

typedef struct {
    TaskHandle_t waiter;
    ota_result_t result;
    char detail[OTA_BOOT_DETAIL_BYTES];
} ota_boot_wait_t;

// Whichever comes first owns the OTA boot's outcome, the waiter's state and
// the record: the download (before it switches the boot partition, ota_task,
// or as it reports, boot_status) or the boot's timeout. The other touches
// none of them, and a download that comes second installs nothing.
enum { BOOT_CLAIM_NONE, BOOT_CLAIM_REPORT, BOOT_CLAIM_TIMEOUT };
static int s_boot_claim;

static bool boot_claim_timeout(void) {
    int none = BOOT_CLAIM_NONE;
    return __atomic_compare_exchange_n(&s_boot_claim, &none, BOOT_CLAIM_TIMEOUT, false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE);
}

// Taken now, or already the download's (before its switch).
static bool boot_claim_report(void) {
    int was = BOOT_CLAIM_NONE;
    return __atomic_compare_exchange_n(&s_boot_claim, &was, BOOT_CLAIM_REPORT, false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE)
           || was == BOOT_CLAIM_REPORT;
}

static void boot_status(const ota_event_t *ev, void *user) {
    if (!boot_claim_report()) return;   // after the timeout
    if (ev->result == OTA_RESULT_APPLIED) {
        // The OTA task reboots into the new image, which has nothing to
        // report; the waiter never wakes.
        s_boot_record.magic = 0;
        return;
    }
    ota_boot_wait_t *wait = (ota_boot_wait_t *)user;
    wait->result = ev->result;
    snprintf(wait->detail, sizeof(wait->detail), "%s", ev->detail ? ev->detail : "");
    xTaskNotifyGive(wait->waiter);
}

void ota_boot_run(bool (*join_network)(void)) {
    if (!boot_record_is(OTA_BOOT_REQUEST_MAGIC)) return;
    __atomic_store_n(&s_boot_claim, BOOT_CLAIM_NONE, __ATOMIC_RELEASE);
    // Replaced before anything else runs, so a panic or watchdog reset in this
    // boot cannot run the request again; it is reported like a failure.
    save_boot_outcome(OTA_RESULT_FAILED, "did not finish");
    ota_boot_wait_t wait = {
        .waiter = xTaskGetCurrentTaskHandle(),
        .result = OTA_RESULT_FAILED,
    };
    if (!join_network()) {
        snprintf(wait.detail, sizeof(wait.detail), "wifi did not connect");
    } else {
        ESP_LOGI(TAG, "OTA boot: running the OTA requested before the restart");
        ota_start(s_boot_record.url, s_boot_record.force, boot_status, &wait);   // copies the URL
        if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(OTA_BOOT_TIMEOUT_MS))) {
            if (boot_claim_timeout()) {
                snprintf(wait.detail, sizeof(wait.detail), "timed out");
            } else {
                // The download claimed it at the deadline: it is installing
                // (its task restarts the device) or reporting into `wait`.
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            }
        }
    }
    ESP_LOGW(TAG, "OTA boot did not install (%s); restarting", wait.detail);
    save_boot_outcome(wait.result, wait.detail);
    stack_monitor_record(NULL);
    muse_restart_soon(MUSE_RESTART_OTA);   // on the restart task's own stack
#ifdef ESP_PLATFORM
    for (;;) vTaskDelay(portMAX_DELAY);    // the restart task ends this boot
#endif
}
#endif  // CONFIG_HOMEHUB_OTA_BOOT

#else

bool ota_verify_recorded_for_running(void) {
    return false;
}

void ota_verify_forget(void) {
}

void ota_start(const char *url, bool force, ota_status_cb cb, void *user) {
    (void)force;
    if (refuse_by_policy(url, cb, user)) return;
    if (cb) {
        ota_event_t ev = {
            .result = OTA_RESULT_SKIPPED,
            .detail = "OTA disabled in this build",
            .new_version = NULL,
            .running_version = esp_app_get_description()->version,
        };
        cb(&ev, user);
    }
}

#endif

#if !CONFIG_HOMEHUB_OTA_BOOT

void ota_start_or_restart(const char *url, bool force, ota_status_cb cb,
                          void *user) {
    ota_start(url, force, cb, user);
}

bool ota_boot_requested(void) {
    return false;
}

void ota_boot_run(bool (*join_network)(void)) {
    (void)join_network;
}

#endif
