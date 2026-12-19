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

/*
 * Muse's VM, over Link's Noise session (muse_link_req_*, which Link backs with
 * noise_ctrl_req_* in main/noise_control.h), for apps: the whole files app.run
 * and the console's loader read and write, and the worker that runs the app's
 * own requests (chat, files, state; muse_apps_vm.h). Routes and bounds are the
 * gadget's own (AGENTS.md, Requests to Muse's VM from your code): the VM's
 * Gadget API where Link's session takes it (MUSE_LINK_GADGET_API), the
 * daemon's routes on the device session over BLE.
 *
 * Every request carries the headers Muse's own chat requests on this session
 * do (components/muse/muse_chat_link.c): an x-request-id and the x-app-id.
 * A refusal's status and the first bytes of its body go to the log.
 */

#include <ctype.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "muse_apps_priv.h"
#include "muse_apps_vm.h"
#include "muse_link.h"

static const char *TAG = "muse_apps_vm";


/* ---- The gadget's headers ---- */

/* The app identity Muse's own chat requests on Link's session carry; the VM
 * depends on the name (AGENTS.md, Say Muse, never Hatch). */
#define APP_ID "hatch-web"
#define ERR_BYTES 128   /* of a refusal's body, for the log */

typedef struct {
    char id[40];
    const char *list[11];
} gadget_headers_t;

/* x-request-id and x-app-id, then Accept, Content-Type and Range as asked:
 * name, value pairs ending with NULL, as muse_link_req_open() takes them. */
static const char *const *gadget_headers(gadget_headers_t *h, const char *accept, const char *content_type,
                                         const char *range) {
    snprintf(h->id, sizeof(h->id), "muse-app-%08" PRIx32 "%08" PRIx32, esp_random(), esp_random());
    int n = 0;
    h->list[n++] = "x-request-id";
    h->list[n++] = h->id;
    h->list[n++] = "x-app-id";
    h->list[n++] = APP_ID;
    if (accept) {
        h->list[n++] = "Accept";
        h->list[n++] = accept;
    }
    if (content_type) {
        h->list[n++] = "Content-Type";
        h->list[n++] = content_type;
    }
    if (range) {
        h->list[n++] = "Range";
        h->list[n++] = range;
    }
    h->list[n] = NULL;
    return h->list;
}

/* The first bytes of a refusal's body, printable, for a log line. */
static void printable(char *out, size_t cap, const char *in, size_t n) {
    size_t k = 0;
    for (size_t i = 0; i < n && k + 1 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        out[k++] = c >= 0x20 && c < 0x7F ? (char)c : c == '\n' ? ' ' : '.';
    }
    if (cap) out[k] = '\0';
}

/* ---- A VM file's requests (plain C, tested on the host) ---- */

/* The file's GET path: MUSE_APPS_VM_FILE_PREFIX, then the home-relative path without its leading slashes,
 * percent-encoded but for its slashes. */
char *muse_apps_vm_file_path(const char *path) {
    while (*path == '/') path++;
    size_t prefix = strlen(MUSE_APPS_VM_FILE_PREFIX);
    char *out = malloc(prefix + strlen(path) * 3 + 1);
    if (!out) return NULL;
    memcpy(out, MUSE_APPS_VM_FILE_PREFIX, prefix);
    char *p = out + prefix;
    for (const unsigned char *c = (const unsigned char *)path; *c; c++) {
        if (isalnum(*c) || strchr("-._~/", *c)) {
            *p++ = (char)*c;
        } else {
            *p++ = '%';
            *p++ = "0123456789ABCDEF"[*c >> 4];
            *p++ = "0123456789ABCDEF"[*c & 15];
        }
    }
    *p = '\0';
    return out;
}

/* PUT's path on the Gadget API (MUSE_LINK_GADGET_API) for the home-relative path: the file's, replacing a file
 * there, its folders made. */
char *muse_apps_vm_write_path(const char *path) {
    char *file = muse_apps_vm_file_path(path);
    if (!file) return NULL;
    static const char flags[] = "&overwrite=true&create_parent=true";
    size_t n = strlen(file);
    char *out = realloc(file, n + sizeof(flags));
    if (!out) {
        free(file);
        return NULL;
    }
    memcpy(out + n, flags, sizeof(flags));
    return out;
}

/* POST /fs/upload's multipart body, on the device session over BLE (the daemon's write). */

/* The fields before the file's bytes: the path, replacing a file there, parent folders made. */
size_t muse_apps_vm_upload_head(char *out, size_t cap, const char *boundary, const char *path) {
    int n = snprintf(out, cap,
                     "--%s\r\nContent-Disposition: form-data; name=\"path\"\r\n\r\n%s\r\n"
                     "--%s\r\nContent-Disposition: form-data; name=\"overwrite\"\r\n\r\ntrue\r\n"
                     "--%s\r\nContent-Disposition: form-data; name=\"create_parent\"\r\n\r\ntrue\r\n"
                     "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"data\"\r\n"
                     "Content-Type: application/octet-stream\r\n\r\n",
                     boundary, path, boundary, boundary, boundary);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* What follows the file's bytes. */
size_t muse_apps_vm_upload_tail(char *out, size_t cap, const char *boundary) {
    int n = snprintf(out, cap, "\r\n--%s--\r\n", boundary);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* ---- end of the host-tested part ---- */

void muse_apps_vm_upload_type(char *content_type, size_t cap, char *boundary, size_t boundary_cap) {
    snprintf(boundary, boundary_cap, "muse-app-%08" PRIx32 "%08" PRIx32, esp_random(), esp_random());
    snprintf(content_type, cap, "multipart/form-data; boundary=%s", boundary);
}

/* ---- Whole files: app.run's download and the console's upload ---- */

#define POLL_MS 20
#define WRITE_REPLY 1024
#define SEND_WAIT_MS 5000
#define BODY_PIECE 4032         /* of a body: with its framing, under the smallest session's message (4 KB, BLE) */

// The reply to the one request in flight, written on the Noise session task.
// Frames of an earlier request (cancelled, or timed out) carry an older
// generation and are dropped, so they never touch the buffer.
static struct {
    SemaphoreHandle_t lock;
    uint32_t gen;
    uint8_t *buf;  // where this range goes
    size_t cap, len;
    int status;
    bool done, complete, too_large;
    char err[ERR_BYTES];  // the start of a refusal's body
    size_t err_len;
} s_r;

static SemaphoreHandle_t s_one;  // one read at a time

static void on_frame(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    xSemaphoreTake(s_r.lock, portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx == s_r.gen && !s_r.done) {
        if (status) s_r.status = status;
        bool ok = true;
        if (len && (s_r.status == 200 || s_r.status == 206)) {
            if (len > s_r.cap - s_r.len) {
                s_r.too_large = true;
                ok = false;
            } else {
                memcpy(s_r.buf + s_r.len, data, len);
                s_r.len += len;
            }
        } else if (len && s_r.status > 0) {
            size_t n = sizeof(s_r.err) - 1 - s_r.err_len;
            n = len < n ? len : n;
            memcpy(s_r.err + s_r.err_len, data, n);
            s_r.err_len += n;
        }
        s_r.complete = end && status >= 0 && ok;
        s_r.done = end || status < 0 || !ok;
    }
    xSemaphoreGive(s_r.lock);
}

static bool reply_done(void) {
    xSemaphoreTake(s_r.lock, portMAX_DELAY);
    bool done = s_r.done;
    xSemaphoreGive(s_r.lock);
    return done;
}

static void reply_start(uint8_t *buf, size_t cap) {
    s_r.buf = buf;
    s_r.cap = cap;
    s_r.len = 0;
    s_r.status = 0;
    s_r.done = s_r.complete = s_r.too_large = false;
    s_r.err_len = 0;
}

/* A request on Link's session: on the Gadget API when its path is one of the API's own (under /api/gadget/)
 * and the session takes it, else to the daemon. */
static int64_t vm_req_open(const char *verb, const char *path, const char *const *headers, bool end_body,
                           muse_link_req_cb cb, void *ctx) {
    static const char api[] = "/api/gadget/";
    if (MUSE_LINK_GADGET_API && !strncmp(path, api, sizeof(api) - 1)) {
        return muse_link_req_open_gadget_api(verb, path, headers, end_body, cb, ctx);
    }
    return muse_link_req_open(verb, path, headers, end_body, cb, ctx);
}

// GETs [offset, offset + want) into dst; waits for the reply or the deadline.
// Returns the HTTP status (or a negative noise_ctrl_req_cb status, 0 if it
// couldn't be sent, -3 on timeout) and the byte count in *got.
static int get_range(const char *url, size_t offset, size_t want, uint8_t *dst,
                     int64_t deadline_us, size_t *got, bool *too_large) {
    char range[48];
    snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)offset, (unsigned)(offset + want - 1));
    gadget_headers_t h;
    const char *const *headers = gadget_headers(&h, NULL, NULL, range);
    xSemaphoreTake(s_r.lock, portMAX_DELAY);
    uint32_t token = ++s_r.gen;
    reply_start(dst, want);
    xSemaphoreGive(s_r.lock);

    int64_t id = vm_req_open("GET", url, headers, true, on_frame, (void *)(uintptr_t)token);
    bool timed_out = false;
    while (id && !reply_done()) {
        if (esp_timer_get_time() >= deadline_us) {
            timed_out = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }

    xSemaphoreTake(s_r.lock, portMAX_DELAY);
    s_r.gen++;  // drop anything still to come
    s_r.buf = NULL;
    int status = s_r.status;
    bool complete = s_r.complete;
    *got = s_r.len;
    *too_large = s_r.too_large;
    char err[ERR_BYTES];
    printable(err, sizeof(err), s_r.err, s_r.err_len);
    xSemaphoreGive(s_r.lock);
    if (id && !complete) muse_link_req_cancel(id);
    if (status > 0 && status != 200 && status != 206 && status != 416) {
        ESP_LOGW(TAG, "GET %s: HTTP %d%s%s", url, status, err[0] ? ": " : "", err);
    }
    if (!id) return 0;
    if (timed_out) return -3;
    if (!complete && status >= 0) return -1;
    return status;
}

// The locks, made by the first caller; later ones wait on them. Callers can
// race here (the app task, the store, two image loaders), so the pair is
// published once, under a lock, and a loser's are deleted.
static portMUX_TYPE s_setup_mux = portMUX_INITIALIZER_UNLOCKED;

static bool setup(char *err, size_t err_len) {
    taskENTER_CRITICAL(&s_setup_mux);
    bool ready = s_one && s_r.lock;
    taskEXIT_CRITICAL(&s_setup_mux);
    if (!ready) {
        SemaphoreHandle_t one = xSemaphoreCreateMutex(), lock = xSemaphoreCreateMutex();
        taskENTER_CRITICAL(&s_setup_mux);
        if (!s_one && one && lock) {
            s_r.lock = lock;
            s_one = one;
            one = lock = NULL;
        }
        taskEXIT_CRITICAL(&s_setup_mux);
        if (one) vSemaphoreDelete(one);
        if (lock) vSemaphoreDelete(lock);
    }
    taskENTER_CRITICAL(&s_setup_mux);
    ready = s_one && s_r.lock;
    taskEXIT_CRITICAL(&s_setup_mux);
    if (!ready) {
        snprintf(err, err_len, "out of memory");
        return false;
    }
    return true;
}

bool muse_apps_vm_file_read(const char *path, size_t max_bytes, int timeout_ms,
                  uint8_t **out, size_t *len, char *err, size_t err_len) {
    *out = NULL;
    *len = 0;
    if (!setup(err, err_len)) return false;
    char *url = muse_apps_vm_file_path(path);
    if (!url) {
        snprintf(err, err_len, "out of memory");
        return false;
    }
    // The wait for another transfer (a long files.put) counts against the timeout too.
    int64_t start = esp_timer_get_time();
    int64_t deadline = start + (int64_t)timeout_ms * 1000;
    if (xSemaphoreTake(s_one, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        free(url);
        snprintf(err, err_len, "busy with another transfer");
        return false;
    }
    size_t chunk = muse_link_req_max_body();
    uint8_t *buf = NULL;
    size_t cap = 0, have = 0;
    bool ok = false;
    for (;;) {
        // One byte past the limit, to tell a file that's too large.
        size_t want = max_bytes + 1 - have;
        if (want > chunk) want = chunk;
        if (have + want > cap) {
            uint8_t *bigger = heap_caps_realloc(buf, have + want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!bigger) {
                snprintf(err, err_len, "out of memory for %u bytes", (unsigned)(have + want));
                break;
            }
            buf = bigger;
            cap = have + want;
        }
        size_t got = 0;
        bool too_large = false;
        int status = get_range(url, have, want, buf + have, deadline, &got, &too_large);
        if (status == 416) {  // starts at the end: the file ended on the last range
            ok = true;
            break;
        }
        if (status == 206 || (status == 200 && have == 0 && !too_large)) {
            have += got;
            if (have > max_bytes) {
                snprintf(err, err_len, "larger than %u bytes", (unsigned)max_bytes);
                break;
            }
            if (status == 200 || got < want) {  // the whole file, or its last range
                ok = true;
                break;
            }
            continue;
        }
        if (status == 0) {
            snprintf(err, err_len, "not connected to the VM");
        } else if (status == -3) {
            snprintf(err, err_len, "timed out after %u bytes", (unsigned)have);
        } else if (status == MUSE_LINK_REQ_TOO_LARGE || too_large) {
            snprintf(err, err_len, "the VM sent a frame too large for this board");
        } else if (status < 0) {
            snprintf(err, err_len, "the VM connection dropped");
        } else if (status == 404) {
            snprintf(err, err_len, "no such file on the VM");
        } else {
            snprintf(err, err_len, "the VM answered HTTP %d", status);
        }
        break;
    }
    xSemaphoreGive(s_one);
    ESP_LOGI(TAG, "%s: %s, %u bytes in %d ms", url, ok ? "read" : err, (unsigned)have,
             (int)((esp_timer_get_time() - start) / 1000));
    free(url);
    if (!ok) {
        free(buf);
        return false;
    }
    *out = buf;
    *len = have;
    return true;
}

bool muse_apps_vm_file_stream(const char *path, size_t max_bytes, int timeout_ms,
                              bool (*sink)(void *ctx, const uint8_t *data, size_t len), void *ctx, size_t *len,
                              char *err, size_t err_len) {
    *len = 0;
    if (!setup(err, err_len)) return false;
    char *url = muse_apps_vm_file_path(path);
    size_t chunk = muse_link_req_max_body();
    uint8_t *piece = heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!url || !piece) {
        free(url);
        free(piece);
        snprintf(err, err_len, "out of memory");
        return false;
    }
    xSemaphoreTake(s_one, portMAX_DELAY);
    int64_t start = esp_timer_get_time();
    int64_t deadline = start + (int64_t)timeout_ms * 1000;
    size_t have = 0;
    bool ok = false;
    for (;;) {
        size_t want = max_bytes + 1 - have;  // one byte past the limit tells a file too large
        if (want > chunk) want = chunk;
        size_t got = 0;
        bool too_large = false;
        int status = get_range(url, have, want, piece, deadline, &got, &too_large);
        if (status == 416) {  // starts at the end: the file ended on the last range
            ok = true;
            break;
        }
        if (status == 206 || (status == 200 && have == 0 && !too_large)) {
            if (have + got > max_bytes) {
                snprintf(err, err_len, "larger than %u bytes", (unsigned)max_bytes);
                break;
            }
            if (got && !sink(ctx, piece, got)) {
                snprintf(err, err_len, "couldn't store it after %u bytes", (unsigned)have);
                break;
            }
            have += got;
            if (status == 200 || got < want) {  // the whole file, or its last range
                ok = true;
                break;
            }
            continue;
        }
        if (status == 0) {
            snprintf(err, err_len, "not connected to the VM");
        } else if (status == -3) {
            snprintf(err, err_len, "timed out after %u bytes", (unsigned)have);
        } else if (status == MUSE_LINK_REQ_TOO_LARGE || too_large) {
            snprintf(err, err_len, "the VM sent a frame too large for this board");
        } else if (status < 0) {
            snprintf(err, err_len, "the VM connection dropped");
        } else if (status == 404) {
            snprintf(err, err_len, "no such file on the VM");
        } else {
            snprintf(err, err_len, "the VM answered HTTP %d", status);
        }
        break;
    }
    xSemaphoreGive(s_one);
    ESP_LOGI(TAG, "%s: %s, %u bytes in %d ms", url, ok ? "streamed" : err, (unsigned)have,
             (int)((esp_timer_get_time() - start) / 1000));
    free(url);
    free(piece);
    *len = have;
    return ok;
}

// Sends len bytes of a request's body in BODY_PIECE pieces, each waited for no longer than the deadline
// leaves; end ends the body with the last one. Stops early once stop() says so (an answer came first).
// 1 sent (or stopped), 0 a send failed, -1 the deadline passed.
static int send_pieces(int64_t id, const uint8_t *data, size_t len, bool end, int64_t deadline_us,
                       bool (*stop)(void)) {
    if (!len && !end) return 1;
    size_t off = 0;
    do {  // an empty body that ends still goes, as its end
        size_t k = len - off < BODY_PIECE ? len - off : BODY_PIECE;
        int64_t left_ms = (deadline_us - esp_timer_get_time()) / 1000;
        if (stop()) return 1;
        if (left_ms <= 0) return -1;
        if (!muse_link_req_send(id, data + off, k, end && off + k == len,
                                left_ms < SEND_WAIT_MS ? (int)left_ms : SEND_WAIT_MS)) {
            return esp_timer_get_time() >= deadline_us ? -1 : 0;  // its wait used up the time left
        }
        off += k;
    } while (off < len);
    return 1;
}

// Sends verb with a body of n parts (send_pieces) and waits for the reply, which goes
// in reply (NUL-terminated, cut short if longer): a refusal's body too. Returns the status as
// get_range() does.
static int send_parts(const char *verb, const char *route, const char *content_type, const uint8_t *const *parts,
                      const size_t *lens, int n, char *reply, size_t reply_cap, int64_t deadline_us) {
    gadget_headers_t h;
    const char *const *headers = gadget_headers(&h, "application/json", content_type, NULL);
    xSemaphoreTake(s_r.lock, portMAX_DELAY);
    uint32_t token = ++s_r.gen;
    reply_start((uint8_t *)reply, reply_cap - 1);
    xSemaphoreGive(s_r.lock);

    int64_t id = vm_req_open(verb, route, headers, false, on_frame, (void *)(uintptr_t)token);
    bool sent = id != 0, timed_out = false;
    for (int i = 0; sent && !timed_out && i < n; i++) {  // the last part ends the body, even an empty one
        int r = send_pieces(id, parts[i], lens[i], i == n - 1, deadline_us, reply_done);
        sent = r != 0;
        timed_out = r < 0;
    }
    while (sent && !timed_out && !reply_done()) {
        if (esp_timer_get_time() >= deadline_us) {
            timed_out = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }

    xSemaphoreTake(s_r.lock, portMAX_DELAY);
    s_r.gen++;
    s_r.buf = NULL;
    int status = s_r.status;
    bool complete = s_r.complete || s_r.too_large;  // a long reply is still an answer
    if (s_r.err_len) {
        printable(reply, reply_cap, s_r.err, s_r.err_len);
    } else {
        reply[s_r.len] = '\0';
    }
    xSemaphoreGive(s_r.lock);
    if (id && !complete) muse_link_req_cancel(id);
    if (status > 0 && (status < 200 || status >= 300)) {
        ESP_LOGW(TAG, "%s %s: HTTP %d%s%s", verb, route, status, reply[0] ? ": " : "", reply);
    }
    if (!id) return 0;
    if (timed_out) return -3;
    if (!complete && status >= 0) return -1;
    return status;
}

bool muse_apps_vm_file_write(const char *path, const uint8_t *data, size_t len, int timeout_ms,
                   char *err, size_t err_len) {
    if (!setup(err, err_len)) return false;
    char *reply = malloc(WRITE_REPLY);
#if MUSE_LINK_GADGET_API
    /* PUT /api/gadget/files: the file's bytes are the body. */
    char *head = muse_apps_vm_write_path(path);
    const char *verb = "PUT", *route = head, *ctype = "application/octet-stream";
    const uint8_t *parts[] = {data};
    size_t lens[] = {len};
#else
    char ctype[MUSE_APPS_VM_UPLOAD_TYPE_CAP], boundary[MUSE_APPS_VM_BOUNDARY_CAP];
    muse_apps_vm_upload_type(ctype, sizeof(ctype), boundary, sizeof(boundary));
    size_t head_cap = strlen(path) + MUSE_APPS_VM_UPLOAD_HEAD_EXTRA;
    char tail[MUSE_APPS_VM_BOUNDARY_CAP + 8];
    char *head = malloc(head_cap);
    const char *verb = "POST", *route = "/fs/upload";
    const uint8_t *parts[] = {(const uint8_t *)head, data, (const uint8_t *)tail};
    size_t lens[] = {head ? muse_apps_vm_upload_head(head, head_cap, boundary, path) : 0, len,
                     muse_apps_vm_upload_tail(tail, sizeof(tail), boundary)};
#endif
    if (!reply || !head) {
        free(reply);
        free(head);
        snprintf(err, err_len, "out of memory");
        return false;
    }
    // The wait for another transfer (a long files.put) counts against the timeout too.
    int64_t start = esp_timer_get_time();
    bool busy = xSemaphoreTake(s_one, pdMS_TO_TICKS(timeout_ms)) != pdTRUE;
    int status = busy ? 0 : send_parts(verb, route, ctype, parts, lens, sizeof(lens) / sizeof(lens[0]), reply,
                                       WRITE_REPLY, start + (int64_t)timeout_ms * 1000);
    if (!busy) xSemaphoreGive(s_one);
    bool ok = status >= 200 && status < 300;
    if (busy) {
        snprintf(err, err_len, "busy with another transfer");
    } else if (status == 0) {
        snprintf(err, err_len, "not connected to the VM");
    } else if (status == -3) {
        snprintf(err, err_len, "timed out");
    } else if (status < 0) {
        snprintf(err, err_len, "the VM connection dropped");
    } else if (!ok) {
        snprintf(err, err_len, "the VM answered HTTP %d: %.120s", status, reply);
    }
    ESP_LOGI(TAG, "write %s: %s, %u bytes in %d ms", path, ok ? "done" : err, (unsigned)len,
             (int)((esp_timer_get_time() - start) / 1000));
    free(reply);
    free(head);
    return ok;
}

/* ---- The app's own requests: the worker (muse_apps_vm.h) ----
 * Natives queue jobs; the worker, a task with its stack in PSRAM made at the
 * first job, runs them one at a time and may wait on the VM. Stopping an app
 * moves the epoch: its queued jobs are dropped and its request in flight is
 * cancelled. The worker stays for the next app. */

#define JOBS 8                  /* limits.ops, the chat's connects, and room */
#define WORKER_STACK 6144
#define WORKER_PRIORITY 3       /* above the app task, below the UI and the network */
#define WAKE_MS 100

typedef struct {
    muse_apps_job_fn run, drop;
    void *arg;
    uint32_t epoch;
} job_t;

static QueueHandle_t s_jobs;
static TaskHandle_t s_worker;
static bool s_worker_starting;
static portMUX_TYPE s_worker_mux = portMUX_INITIALIZER_UNLOCKED;
static atomic_uint s_epoch;     /* moved by muse_apps_vm_close_all() */
static uint32_t s_job_epoch;    /* the running job's: the worker only */

/* The worker's request in flight, written on the session task. */
static struct {
    SemaphoreHandle_t lock;
    uint32_t gen;
    TaskHandle_t waiter;
    uint8_t *buf;
    size_t cap, len;
    int status;
    bool done, complete, cut;
    char err[ERR_BYTES];
    size_t err_len;
} s_w;

static bool cancelled(void) {
    return s_job_epoch != atomic_load(&s_epoch);
}

static void worker(void *arg) {
    (void)arg;
    for (;;) {
        job_t j;
        if (xQueueReceive(s_jobs, &j, portMAX_DELAY) != pdTRUE) continue;
        if (j.epoch != atomic_load(&s_epoch)) {
            if (j.drop) j.drop(j.arg);
            continue;
        }
        s_job_epoch = j.epoch;
        j.run(j.arg);
    }
}

/* The worker and its queue, made by the first job. */
static bool worker_ready(void) {
    if (s_worker) return true;
    taskENTER_CRITICAL(&s_worker_mux);
    bool other = s_worker_starting;
    s_worker_starting = true;
    taskEXIT_CRITICAL(&s_worker_mux);
    if (other) return false;  // another task is making it right now
    if (!s_jobs) s_jobs = xQueueCreateWithCaps(JOBS, sizeof(job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_w.lock) s_w.lock = xSemaphoreCreateMutex();
    TaskHandle_t t = NULL;
    if (s_jobs && s_w.lock &&
        xTaskCreatePinnedToCoreWithCaps(worker, "muse_apps_vm", WORKER_STACK, NULL, WORKER_PRIORITY, &t,
                                        tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        t = NULL;
    }
    if (!t) ESP_LOGE(TAG, "couldn't start the apps' VM worker");
    taskENTER_CRITICAL(&s_worker_mux);
    s_worker = t;
    s_worker_starting = false;
    taskEXIT_CRITICAL(&s_worker_mux);
    return t != NULL;
}

bool muse_apps_vm_job(muse_apps_job_fn run, muse_apps_job_fn drop, void *arg) {
    if (!run || !worker_ready()) return false;
    job_t j = {run, drop, arg, atomic_load(&s_epoch)};
    return xQueueSend(s_jobs, &j, 0) == pdTRUE;
}

static void w_frame(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    TaskHandle_t wake = NULL;
    xSemaphoreTake(s_w.lock, portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx == s_w.gen && !s_w.done) {
        if (status) s_w.status = status;
        if (len && s_w.status >= 200 && s_w.status < 300) {
            size_t n = s_w.cap - s_w.len;
            if (len > n) {
                s_w.cut = true;  // more than asked for: keep what fits, and stop
            } else {
                n = len;
            }
            if (n) {
                memcpy(s_w.buf + s_w.len, data, n);
                s_w.len += n;
            }
        } else if (len && s_w.status > 0) {
            size_t n = sizeof(s_w.err) - 1 - s_w.err_len;
            n = len < n ? len : n;
            memcpy(s_w.err + s_w.err_len, data, n);
            s_w.err_len += n;
        }
        s_w.complete = end && status >= 0 && !s_w.cut;
        s_w.done = end || status < 0 || s_w.cut;
        wake = s_w.waiter;
    }
    xSemaphoreGive(s_w.lock);
    if (wake) xTaskNotifyGive(wake);
}

static bool w_done(void) {
    xSemaphoreTake(s_w.lock, portMAX_DELAY);
    bool done = s_w.done;
    xSemaphoreGive(s_w.lock);
    return done;
}

static bool w_stop(void) {
    return cancelled() || w_done();
}

static const char *describe(int status, char *buf, size_t cap) {
    switch (status) {
    case MUSE_APPS_VM_NOT_SENT: return "not sent: the session is down or busy";
    case MUSE_APPS_VM_DROPPED: return "dropped: the session or the stream ended";
    case MUSE_APPS_VM_TOO_LARGE: return "a reply frame too large for this board";
    case MUSE_APPS_VM_TIMEOUT: return "timed out";
    case MUSE_APPS_VM_CANCELLED: return "cancelled: the app stopped";
    default: snprintf(buf, cap, "HTTP %d", status); return buf;
    }
}

int muse_apps_vm_fetch(muse_apps_fetch_t *f) {
    f->reply_len = 0;
    f->reply_cut = false;
    f->error[0] = '\0';
    if (cancelled()) return MUSE_APPS_VM_CANCELLED;
    int64_t start = esp_timer_get_time();
    int64_t deadline = start + (int64_t)f->timeout_ms * 1000;
    ulTaskNotifyTake(pdTRUE, 0);  // a stale wake from an earlier request
    xSemaphoreTake(s_w.lock, portMAX_DELAY);
    uint32_t token = ++s_w.gen;
    s_w.waiter = xTaskGetCurrentTaskHandle();
    s_w.buf = f->reply;
    s_w.cap = f->reply ? f->reply_cap : 0;
    s_w.len = 0;
    s_w.status = 0;
    s_w.done = s_w.complete = s_w.cut = false;
    s_w.err_len = 0;
    xSemaphoreGive(s_w.lock);

    gadget_headers_t h;
    const char *accept = f->ndjson ? "application/x-ndjson" : f->json ? "application/json" : NULL;
    const char *content_type = f->body ? (f->content_type ? f->content_type : "application/json") : NULL;
    int64_t id = vm_req_open(f->verb, f->path, gadget_headers(&h, accept, content_type, f->range),
                             f->body == NULL, w_frame, (void *)(uintptr_t)token);
    bool sent = id != 0, timed_out = false, aborted = false;
    if (sent && f->body) {  // an answer that comes first (a refusal) ends it
        int r = send_pieces(id, f->body, f->body_len, true, deadline, w_stop);
        sent = r != 0;
        timed_out = r < 0;
    }
    while (sent && !timed_out && !w_done()) {
        if (cancelled()) {
            aborted = true;
            break;
        }
        int64_t left_ms = (deadline - esp_timer_get_time()) / 1000;
        if (left_ms <= 0) {
            timed_out = true;
            break;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(left_ms < WAKE_MS ? left_ms + 1 : WAKE_MS));
    }

    xSemaphoreTake(s_w.lock, portMAX_DELAY);
    s_w.gen++;  // drop anything still to come
    s_w.buf = NULL;
    s_w.waiter = NULL;
    int status = s_w.status;
    bool done = s_w.done, complete = s_w.complete;
    f->reply_len = s_w.len;
    f->reply_cut = s_w.cut;
    printable(f->error, sizeof(f->error), s_w.err, s_w.err_len);
    xSemaphoreGive(s_w.lock);
    if (id && !complete) muse_link_req_cancel(id);
    if (!id) {
        status = MUSE_APPS_VM_NOT_SENT;
    } else if (!(done && status > 0)) {  // no answer
        status = aborted ? MUSE_APPS_VM_CANCELLED : timed_out ? MUSE_APPS_VM_TIMEOUT
               : status < 0 ? status : MUSE_APPS_VM_DROPPED;
    }
    int ms = (int)((esp_timer_get_time() - start) / 1000);
    if (status >= 200 && status < 300) {
        ESP_LOGD(TAG, "%s %s: HTTP %d, %u bytes in %d ms", f->verb, f->path, status, (unsigned)f->reply_len, ms);
    } else if (status != MUSE_APPS_VM_CANCELLED) {
        char what[24];
        ESP_LOGW(TAG, "%s %s: %s in %d ms%s%s", f->verb, f->path, describe(status, what, sizeof(what)), ms,
                 f->error[0] ? ": " : "", f->error);
    }
    return status;
}

int64_t muse_apps_vm_open(const char *verb, const char *path, const char *accept, const char *body,
                          muse_link_req_cb cb, void *ctx) {
    gadget_headers_t h;
    int64_t id = vm_req_open(verb, path, gadget_headers(&h, accept, body ? "application/json" : NULL, NULL),
                             body == NULL, cb, ctx);
    if (id && body && !muse_link_req_send(id, body, strlen(body), true, SEND_WAIT_MS)) {
        muse_link_req_cancel(id);
        id = 0;
    }
    return id;
}

int32_t muse_apps_vm_error(int status) {
    switch (status) {
    case MUSE_APPS_VM_NOT_SENT:
    case MUSE_APPS_VM_DROPPED: return GADGET_ERR_OFFLINE;
    case MUSE_APPS_VM_TOO_LARGE:
    case 413: return GADGET_ERR_TOO_LARGE;
    case MUSE_APPS_VM_TIMEOUT:
    case 408:
    case 504: return GADGET_ERR_TIMEOUT;
    case 401:
    case 403: return GADGET_ERR_DENIED;
    case 404:
    case 410: return GADGET_ERR_NOT_FOUND;
    default: return GADGET_ERR_FAILED;
    }
}

size_t muse_apps_vm_json_escape(char *out, const char *text, size_t n) {
    char *o = out;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)text[i];
        const char *esc = c == '"' ? "\\\"" : c == '\\' ? "\\\\" : c == '\n' ? "\\n" : c == '\r' ? "\\r"
                        : c == '\t' ? "\\t" : c == '\b' ? "\\b" : c == '\f' ? "\\f" : NULL;
        if (esc) {
            *o++ = esc[0];
            *o++ = esc[1];
        } else if (c < 0x20) {
            o += sprintf(o, "\\u%04x", c);
        } else {
            *o++ = (char)c;
        }
    }
    return (size_t)(o - out);
}

/* The app stopped (after the chat and files modules let go of theirs): its
 * queued jobs are dropped and the worker's request in flight is cancelled,
 * at once. Nothing here waits. */
void muse_apps_vm_close_all(void) {
    atomic_fetch_add(&s_epoch, 1);
    if (s_worker) xTaskNotifyGive(s_worker);
}
