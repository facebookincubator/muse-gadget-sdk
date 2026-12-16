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
 * The avatar face over the gadget's own session to Muse: what
 * mg_face_core.h decides, run on a worker task that exists only while there's
 * work (mg_face.h).
 */
#include "mg_face.h"

#if CONFIG_MUSE_AVATAR_FACE

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "config_store.h"
#include "identity.h"
#include "mg_face_core.h"
#include "mg_face_jpeg.h"
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
#include "mg_face_matte.h"
#include "mg_face_render_retry.h"
#endif
#include "muse_board.h"
#include "muse_bootguard.h"
#include "muse_home.h"
#include "muse_ui.h"
#include "noise_control.h"
#include "muse_voice.h"
#if CONFIG_MUSE_PIXEL_AVATAR && !CONFIG_MUSE_AVATAR_SYNC
#include "mbedtls/md.h"
#include "muse_avatar_render.h"
#include "muse_pixel_avatar.h"
/* pixel.image refuses a picture over MUSE_AVATAR_MAX_EDGE: the face's export is shrunk to this bound. */
_Static_assert(FACE_PIXEL_EDGE_MAX == MUSE_AVATAR_MAX_EDGE, "FACE_PIXEL_EDGE_MAX must be pixel.image's bound");
#endif
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
#include "muse_call.h"
#endif
#if CONFIG_MUSE_VIDEO
#include "muse_video.h"
#endif

/* "mg" prefixed like mg.session and mg.image: the Nordic UART mirrors it.
 * Never a byte of the picture, the ETag or the Muse's name: the slot, the
 * size and the ETag's tag only. */
static const char *const TAG = "mg.face";

#define FACE_NS          CONFIG_STORE_FACE_NS
#define FACE_KEY_REC     "rec"
#define FACE_KEY_PICK    "pick"
#define FACE_KEY_NAME    "name"
#define FACE_KEY_SIZE    "size"   /* Large (0, the default) or Small (1): Settings > Watch face's Size */
/* No internal RAM held while the face is idle or a call is on (the face
 * only draws now and then), on every board: its state, its
 * semaphores and every buffer it takes are PSRAM (the panel picture, Small's
 * sums, the scrim's rows, the TJpgDec pool, NVS reads); its
 * worker task exists only while there's work (the boot's check, a look, a
 * store, a Pick or Size change), started by mg_face_tick() on the app's own
 * loop (no timer, no task of its own) and deleted once nothing is due. The
 * worker's stack is internal while it runs (an NVS write from a PSRAM stack
 * asserts where spi_flash turns the cache off), except where flash writes
 * keep the cache on (CONFIG_MUSE_STACKS_IN_PSRAM): there its stack is PSRAM
 * (made once, kept) and only its control block is internal, made per run
 * and freed once the run's task is deleted (by mg_face_tick(), never by
 * itself). It never starts during a call or a video stream, nor when
 * internal RAM is short. Only a spinlock and a few atomic flags stay
 * internal. */
#define FACE_WORKER_STACK    4608   /* 2,504 B used at most (ESP-Mosaico: a fetch, decode and store; measured
                                       before the avatar's stand-in, whose buffers are PSRAM; face? shows each run's) */
#define FACE_WORKER_HEADROOM 8192   /* internal RAM the worker leaves, beside its stack */
#if CONFIG_MUSE_STACKS_IN_PSRAM
#define FACE_WORKER_INTERNAL sizeof(StaticTask_t)   /* the control block; the stack is PSRAM */
#else
#define FACE_WORKER_INTERNAL FACE_WORKER_STACK
#endif
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
#define FACE_PSRAM_BSS   EXT_RAM_BSS_ATTR
#else
#define FACE_PSRAM_BSS
#endif
#define FACE_MALLOC(n)   heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define FACE_REQ_MS      15000   /* one request's answer */
#define FACE_CHUNK_MAX   8192    /* a range at most this (and the session's frame bound) */

/* ---- State --------------------------------------------------------------- */

/* Internal: the spinlock and the flags other tasks set. Everything else is
 * PSRAM, read and written by the worker, the console, the command and the UI
 * under s_mux. */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static atomic_bool s_enabled;        /* mg_face_start ran: not SAFE, a colour panel */
static atomic_bool s_running;        /* a worker task exists */
#if CONFIG_MUSE_STACKS_IN_PSRAM
static StackType_t *s_w_stack FACE_PSRAM_BSS;   /* the worker's stack (PSRAM, made once) */
static StaticTask_t *s_w_tcb FACE_PSRAM_BSS;    /* its control block (internal, per run) */
static TaskHandle_t s_w_task FACE_PSRAM_BSS;    /* the run's task until face_reap() deletes it */
static atomic_bool s_w_done;                    /* the run is over: it suspended itself */
#endif
static face_sched_t s_sched FACE_PSRAM_BSS;
static face_pick_t s_pick FACE_PSRAM_BSS;
static bool s_pick_made FACE_PSRAM_BSS;             /* a Pick made this boot (mg_face_pick): the saved one doesn't override it */
static face_size_t s_size FACE_PSRAM_BSS;           /* the avatar face's Size (Large / Small) */
static bool s_size_made FACE_PSRAM_BSS;             /* a Size set this boot (mg_face_size_set), the same way */
static bool s_have FACE_PSRAM_BSS;                  /* a picture is stored (and checked) */
static bool s_from_avatar FACE_PSRAM_BSS;           /* ...the Muse's own avatar (s_rec.source), until a face.jpg */
static face_rec_t s_rec FACE_PSRAM_BSS;             /* its header */
static char s_name[FACE_NAME_MAX] FACE_PSRAM_BSS;   /* the Muse's name, "" until known */
static char s_node[FACE_NODE_MAX] FACE_PSRAM_BSS;
static char s_path[FACE_PATH_MAX] FACE_PSRAM_BSS;
static bool s_loaded FACE_PSRAM_BSS;                /* the boot's stored picture was looked at */
static bool s_unread FACE_PSRAM_BSS;                /* ...and couldn't be read then (not "none"): read again */
static bool s_shown FACE_PSRAM_BSS;                 /* the picture is on the face */
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
static face_render_retry_t s_redraw FACE_PSRAM_BSS; /* the stored picture drawn again (face_redraw) */
#endif
static uint64_t s_gen FACE_PSRAM_BSS;               /* sessions seen (a reopen counts) */
static uint32_t s_open_session FACE_PSRAM_BSS;      /* the session mg_face_tick saw open (noise_ctrl_session_live) */
static uint32_t s_look_session FACE_PSRAM_BSS;      /* the session this pass's look runs on: it ends with it */
static int64_t s_hold_until FACE_PSRAM_BSS;          /* the session task held until (mg_face_tick's) */
static atomic_bool s_check_now;
static atomic_bool s_pick_dirty;     /* a pick change: saved and drawn by the worker */
static atomic_bool s_size_dirty;     /* a Size change: saved and drawn again by the worker */
static atomic_uint s_forgets;        /* mg_face_forget() calls */
static atomic_bool s_forget_export_stuck;   /* the last Forget's answer: an export of it was still printing */
static unsigned s_forgets_seen FACE_PSRAM_BSS;
static char s_last[96] FACE_PSRAM_BSS;   /* the last look's outcome, for face? */
/* The ETag of a file refused for what it is (PNG, WebP, a bad JPEG): not read
 * again until it changes. */
static char s_refused[FACE_ETAG_MAX] FACE_PSRAM_BSS;
/* The largest JPEG this board's NVS takes (face_nvs_cap). */
static uint32_t s_cap FACE_PSRAM_BSS;   /* set by mg_face_start */
/* A face.set waiting for its look's result. */
static bool s_set_pending FACE_PSRAM_BSS;
static noise_ctrl_session_generation_t s_set_gen FACE_PSRAM_BSS;
static char s_set_id[64] FACE_PSRAM_BSS;
static uint32_t s_set_seq FACE_PSRAM_BSS;   /* the face.set pending: each accepted one's own (never 0) */
static uint32_t s_set_session FACE_PSRAM_BSS;   /* ...and the session it came on (noise_ctrl_session_live_of its generation) */
/* The worker's last run, for face?: its stack's high-water mark, internal RAM
 * before and lowest during it, how long it ran, how many runs, and starts put
 * off (a call, a stream, or short internal RAM). */
static unsigned s_w_stack_used FACE_PSRAM_BSS, s_w_int_before FACE_PSRAM_BSS, s_w_int_low FACE_PSRAM_BSS,
    s_w_ms FACE_PSRAM_BSS, s_w_runs FACE_PSRAM_BSS, s_w_deferred FACE_PSRAM_BSS;

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void set_last(const char *fmt, const char *what)
{
    taskENTER_CRITICAL(&s_mux);
    snprintf(s_last, sizeof(s_last), fmt, what);
    taskEXIT_CRITICAL(&s_mux);
}

/* ---- NVS ---------------------------------------------------------------- */

static void pick_save(face_pick_t pick)
{
    nvs_handle_t h;
    if (nvs_open(FACE_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, FACE_KEY_PICK, (uint8_t)pick);
        nvs_commit(h);
        nvs_close(h);
    }
}

static face_pick_t pick_load(void)
{
    nvs_handle_t h;
    uint8_t v = FACE_PICK_UNSET;
    if (nvs_open(FACE_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, FACE_KEY_PICK, &v);
        nvs_close(h);
    }
    return v == FACE_PICK_PIXEL || v == FACE_PICK_AVATAR ? (face_pick_t)v : FACE_PICK_UNSET;
}

static void size_save(face_size_t size)
{
    nvs_handle_t h;
    if (nvs_open(FACE_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, FACE_KEY_SIZE, (uint8_t)size);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* Large unless Small was saved (nothing saved, or anything else: Large). */
static face_size_t size_load(void)
{
    nvs_handle_t h;
    uint8_t v = FACE_SIZE_LARGE;
    if (nvs_open(FACE_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, FACE_KEY_SIZE, &v);
        nvs_close(h);
    }
    return v == FACE_SIZE_SMALL ? FACE_SIZE_SMALL : FACE_SIZE_LARGE;
}

static face_size_t size_now(void)
{
    taskENTER_CRITICAL(&s_mux);
    face_size_t size = s_size;
    taskEXIT_CRITICAL(&s_mux);
    return size;
}

static void name_load(char *out, size_t cap)
{
    nvs_handle_t h;
    out[0] = '\0';
    if (nvs_open(FACE_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = cap;
        if (nvs_get_str(h, FACE_KEY_NAME, out, &n) != ESP_OK) {
            out[0] = '\0';
        }
        nvs_close(h);
    }
}

static void name_save(const char *name)
{
    nvs_handle_t h;
    if (nvs_open(FACE_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, FACE_KEY_NAME, name);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* The stored record into a new PSRAM buffer; NULL if none. */
static void rec_erase(const char *why)
{
    nvs_handle_t h;
    if (nvs_open(FACE_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, FACE_KEY_REC);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "stored picture erased (%s)", why);
}

/* A stored record of a size no record has: never readable, so a bad record (as a damaged one), not a read that
 * failed now. Why (shorter than the shortest record header, an empty one included, or over the most a record holds),
 * or NULL. The boot's load erases it under pub_lock after checking again (a store committed meanwhile is kept). */
static const char *rec_bad_size(void)
{
    nvs_handle_t h;
    if (nvs_open(FACE_NS, NVS_READONLY, &h) != ESP_OK) {
        return NULL;
    }
    size_t n = 0;
    const char *why = NULL;
    if (nvs_get_blob(h, FACE_KEY_REC, NULL, &n) == ESP_OK) {
        why = n < FACE_REC_V1_SIZE ? "shorter than a record's header"
            : n > sizeof(face_rec_t) + FACE_JPEG_MAX ? "over the most a record holds" : NULL;
    }
    nvs_close(h);
    return why;
}

static uint8_t *rec_read(size_t *len)
{
    nvs_handle_t h;
    *len = 0;
    if (nvs_open(FACE_NS, NVS_READONLY, &h) != ESP_OK) {
        return NULL;
    }
    size_t n = 0;
    uint8_t *blob = NULL;
    /* (an empty one, or one over the most a record holds, isn't read: rec_bad_size() says so; the read has no side
     * effect) */
    if (nvs_get_blob(h, FACE_KEY_REC, NULL, &n) == ESP_OK && n > 0 && n <= sizeof(face_rec_t) + FACE_JPEG_MAX) {
        blob = FACE_MALLOC(n);
        if (blob && nvs_get_blob(h, FACE_KEY_REC, blob, &n) != ESP_OK) {
            free(blob);
            blob = NULL;
        }
    }
    nvs_close(h);
    *len = blob ? n : 0;
    return blob;
}

/* Stores a record without ever taking the room pairing, tokens and settings
 * need (face_nvs_plan: a quarter of the partition stays free). NVS writes the
 * new value whole before it drops the old one (a power cut leaves the old).
 * On a partition with room for one record only, the old goes first: the new
 * picture already decoded whole, so only a cut or a failed write in that
 * window loses both (the default face shows). An error before the record is
 * touched (refused, or no handle) keeps the old one, *tried false. Once the
 * in-place erase or the write ran (*tried), the error doesn't say which record
 * NVS holds: one that failed after its erase lost the old, and
 * ESP_ERR_NVS_REMOVE_FAILED wrote the new one (it wins at the next init) but
 * may have left the old beside it. */
static unsigned s_store_refused FACE_PSRAM_BSS;
static esp_err_t rec_write(const uint8_t *blob, size_t len, bool *tried)
{
    *tried = false;
    nvs_stats_t st;
    esp_err_t err = nvs_get_stats(NULL, &st);
    if (err != ESP_OK) {
        return err;
    }
    nvs_handle_t h;
    err = nvs_open(FACE_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    size_t old = 0;
    if (nvs_get_blob(h, FACE_KEY_REC, NULL, &old) != ESP_OK) {
        old = 0;
    }
    face_nvs_plan_t plan = face_nvs_plan((uint32_t)st.total_entries, (uint32_t)st.free_entries, (uint32_t)old,
                                         (uint32_t)len);
    ESP_LOGI(TAG, "nvs before: %u of %u entries free; record %u bytes (%u entries), old %u: %s",
             (unsigned)st.free_entries, (unsigned)st.total_entries, (unsigned)len,
             (unsigned)face_nvs_entries((uint32_t)len), (unsigned)old,
             plan == FACE_NVS_BESIDE ? "beside" : plan == FACE_NVS_IN_PLACE ? "in place" : "refused");
    if (plan == FACE_NVS_REFUSE) {
        nvs_close(h);
        s_store_refused++;
        ESP_LOGW(TAG, "store refused: it would cut into NVS's reserve (old picture kept; %u refused)",
                 s_store_refused);
        return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    }
    *tried = true;
    if (plan == FACE_NVS_IN_PLACE) {
        nvs_erase_key(h, FACE_KEY_REC);
        err = nvs_commit(h);
    }
    if (err == ESP_OK) {
        err = nvs_set_blob(h, FACE_KEY_REC, blob, len);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "store failed: %s", esp_err_to_name(err));
    } else if (nvs_get_stats(NULL, &st) == ESP_OK) {
        ESP_LOGI(TAG, "nvs after: %u of %u entries free", (unsigned)st.free_entries, (unsigned)st.total_entries);
    }
    return err;
}


/* ---- The face on screen ------------------------------------------------- */

#if CONFIG_MUSE_AVATAR_WHITE_MATTE
/* The matte's buffers make a render that fails for memory likelier. Such a
 * render, or a stored record that couldn't be read now, keeps both pictures
 * shown and draws the stored one again later, from flash only
 * (mg_face_render_retry.h): failed, or cleared once a picture is shown,
 * hidden or forgotten. */
static void face_redraw(bool failed)
{
    taskENTER_CRITICAL(&s_mux);
    if (failed) {
        face_render_retry_failed(&s_redraw, now_us());
    } else {
        face_render_retry_clear(&s_redraw);
    }
    int64_t wait = s_redraw.wait_us;
    taskEXIT_CRITICAL(&s_mux);
    if (failed) {
        ESP_LOGW(TAG, "stored picture: drawn again in %u ms", (unsigned)(wait / 1000));
    }
}

static bool face_redraw_due(int64_t now)
{
    taskENTER_CRITICAL(&s_mux);
    bool due = face_render_retry_due(&s_redraw, now);
    taskEXIT_CRITICAL(&s_mux);
    return due;
}

/* Set, and not due yet: what it waits for isn't tried before then. */
static bool face_redraw_waiting(int64_t now)
{
    taskENTER_CRITICAL(&s_mux);
    bool waiting = s_redraw.at_us != 0 && !face_render_retry_due(&s_redraw, now);
    taskEXIT_CRITICAL(&s_mux);
    return waiting;
}

static bool face_busy_elsewhere(void);

/* A stored picture owed to the screen at the next pass after a call or a
 * stream (its wait kept): a drawing that one put off. */
static void face_redraw_owed(void)
{
    taskENTER_CRITICAL(&s_mux);
    face_render_retry_now(&s_redraw, now_us());
    taskEXIT_CRITICAL(&s_mux);
}
#endif

/* The pictures handed to muse_ui and the Pick that decides them, one at a time:
 * a hand-off decided on the Pick (face_apply) is made wholly before a Pick's
 * change and its clears (mg_face_pick, any task), or decided after them. So no
 * picture of the last Pick reaches muse_ui after a Pixel pick, not even for a
 * moment. A mutex (PSRAM), held only across that: no I/O, no logging, no
 * rendering, nothing that waits on LVGL. Made at its first use, which may be a
 * Pick before mg_face_start (as pub_lock), published under s_mux; never freed.
 * show_take() returns the lock it took (NULL: none could be made, and none
 * was taken), and show_give() gives that one back. A Pick that gets none is
 * refused: it changes nothing. */
static SemaphoreHandle_t s_show_lock FACE_PSRAM_BSS;
static SemaphoreHandle_t show_lock(void)
{
    taskENTER_CRITICAL(&s_mux);
    SemaphoreHandle_t lock = s_show_lock;
    taskEXIT_CRITICAL(&s_mux);
    if (lock) {
        return lock;
    }
    SemaphoreHandle_t fresh = xSemaphoreCreateMutexWithCaps(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    taskENTER_CRITICAL(&s_mux);
    if (!s_show_lock) {
        s_show_lock = fresh;
        fresh = NULL;
    }
    lock = s_show_lock;
    taskEXIT_CRITICAL(&s_mux);
    if (fresh) {
        vSemaphoreDeleteWithCaps(fresh);   /* another caller's was published first: never taken */
    }
    return lock;
}
static SemaphoreHandle_t show_take(void)
{
    SemaphoreHandle_t lock = show_lock();
    if (lock && xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE) {
        lock = NULL;   /* (not taken: nothing to give back) */
    }
    return lock;
}
static void show_give(SemaphoreHandle_t lock)
{
    if (lock) {
        xSemaphoreGive(lock);
    }
}

/* The rows with text on the home (muse_home_geom), for the scrim. */
static int face_bands(int w, int h, face_band_t *b, int max)
{
    muse_home_geom_t g;
    muse_home_geom(w, h, muse_board->round, muse_board->corner_px, &g);
    int n = 0, top = g.top;
#define BAND(a, z) do { if (n < max) { b[n].y0 = (a) < 0 ? 0 : (a); b[n].y1 = (z) > h ? h : (z); n++; } } while (0)
    BAND(top + g.batt_top - 2, top + g.batt_top + g.batt_h + 2);
    BAND(top + g.time_top - 4, top + g.time_top + g.time_digits + 4);
    BAND(top + g.date_top - 4, top + g.date_top + g.date_caps + 4);
    /* Speaker and Call need none: their filled discs carry their own contrast,
     * and a band at Muse's line would cut the avatar's face in half (Mosaico). */
    BAND(g.dot_cy - g.dot_d - 4, g.dot_cy + g.dot_d + 4);
#undef BAND
    return n;
}

static int face_ring_px(int w, int h)
{
    muse_home_geom_t g;
    muse_home_geom(w, h, muse_board->round, muse_board->corner_px, &g);
    return g.ring > 0 ? g.ring : 0;
}

/* Decodes jpeg into a new panel buffer (PSRAM), as decoded (face_render);
 * with the matte, its white background matted over black. */
static uint16_t *face_decode(const uint8_t *jpeg, size_t len, const char **why, int *iw, int *ih, int *scale)
{
    int w = muse_board->width, h = muse_board->height;
    uint16_t *px = FACE_MALLOC((size_t)w * h * sizeof(uint16_t));
    if (!px) {
        *why = "out of memory";
        return NULL;
    }
    *why = mg_face_jpeg_decode(jpeg, len, px, w, h, iw, ih, scale);
    if (*why) {
        free(px);
        return NULL;
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    /* On the picture as decoded, before Small and the scrim (mg_face_matte.h). */
    muse_avatar_matte_stats_t matte;
    *why = mg_face_matte_render(px, w, h, *iw, *ih, *scale, &matte);
    if (*why) {
        free(px);
        return NULL;
    }
    if (matte.applied) {
        ESP_LOGI(TAG, "white matte: %u background pixels, %u soft edges", matte.removed, matte.softened);
    }
#endif
    return px;
}

/* The decoded px at the face's Size with the scrim baked in (face_render). */
static uint16_t *face_finish(uint16_t *px, face_size_t size, const char **why)
{
    int w = muse_board->width, h = muse_board->height;
    face_band_t bands[8];
    int n = face_bands(w, h, bands, 8);
    if (size == FACE_SIZE_SMALL) {
        uint32_t *work = FACE_MALLOC(face_small_work_words(w) * sizeof(uint32_t));
        if (!work) {
            free(px);
            *why = "out of memory";
            return NULL;
        }
        face_small_t sm;
        face_small_draw(px, w, h, muse_board->round, false, work, &sm);
        free(work);
        n = face_small_bands(bands, n, sm.top);
    }
    uint8_t *dark = FACE_MALLOC((size_t)h);
    if (!dark) {
        free(px);
        *why = "out of memory";
        return NULL;
    }
    face_scrim_rows(h, bands, n, h / 12, dark);   /* the bands fade over ~a twelfth; the edges over a quarter */
    face_bake(px, w, h, dark, muse_board->round, face_ring_px(w, h), false);
    free(dark);
    return px;
}

#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
/* The picture as it came, at the panel's size (no Size,
 * no scrim), for the calling screen, which shows it at 40 % behind
 * "Calling…": all avatar, no dark bands where the home's clock sits. Made
 * beside each face_render() (PSRAM, the worker's), handed to muse_ui by
 * face_apply(). */
static uint16_t *s_plain FACE_PSRAM_BSS;
static void face_plain_render(const uint8_t *jpeg, size_t len)
{
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    (void)jpeg;
    (void)len;   /* made by face_render, from the home's own decode and matte (face_plain_copy) */
#else
    free(s_plain);
    int w = muse_board->width, h = muse_board->height, iw, ih, sc;
    s_plain = FACE_MALLOC((size_t)w * h * sizeof(uint16_t));
    if (s_plain && mg_face_jpeg_decode(jpeg, len, s_plain, w, h, &iw, &ih, &sc)) {
        free(s_plain);
        s_plain = NULL;
    }
#endif
}
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
/* The calling screen's picture: a copy of px as decoded and matted, before
 * Size and the scrim. False: no memory for it. */
static bool face_plain_copy(const uint16_t *px)
{
    size_t bytes = (size_t)muse_board->width * muse_board->height * sizeof(uint16_t);
    free(s_plain);
    s_plain = FACE_MALLOC(bytes);
    if (s_plain) {
        memcpy(s_plain, px, bytes);
    }
    return s_plain != NULL;
}
#endif
static void face_plain_apply(bool show)
{
    if (show && s_plain) {
        muse_ui_face_plain_set(s_plain);   /* takes it */
    } else {
        free(s_plain);
        if (!show) {
            muse_ui_face_plain_set(NULL);   /* the pixel face or no picture: the calling screen stays black */
        }
    }
    s_plain = NULL;
}
static void face_plain_drop(void)
{
    free(s_plain);
    s_plain = NULL;
}
#else
static void face_plain_render(const uint8_t *jpeg, size_t len)
{
    (void)jpeg;
    (void)len;
}
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
static bool face_plain_copy(const uint16_t *px)
{
    (void)px;
    return true;
}
#endif
static void face_plain_apply(bool show)
{
    (void)show;
}
static void face_plain_drop(void) {}
#endif

/* Decodes jpeg into a new panel buffer (PSRAM) at the face's Size with the
 * scrim baked in: once per picture, Size change or boot, never per frame.
 * Small: the decoded panel picture area-averaged to 0.70 in
 * place, centered across, its ear row at the reference height, black around it
 * (face_small_draw), and the scrim only under the bands that reach into it.
 * NULL with *why on failure ("out of memory" is never the picture's fault).
 * With the matte, the calling screen's picture is made here too, from the same
 * decode and matte, and the two are made or dropped together. */
static uint16_t *face_render(const uint8_t *jpeg, size_t len, face_size_t size, const char **why, int *iw,
                             int *ih, int *scale)
{
    uint16_t *px = face_decode(jpeg, len, why, iw, ih, scale);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (px && !face_plain_copy(px)) {
        free(px);
        px = NULL;
        *why = "out of memory";
    }
#endif
    if (px) {
        px = face_finish(px, size, why);
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (!px) {
        face_plain_drop();
    }
#endif
    return px;
}

/* A store's commit (its last forget check, the saved pick, the published key and the picture) and a Forget (its
 * count, the erase and the revocation) one at a time, and on pixel builds a key's check and its publish together:
 * a Forget lands wholly before a store's commit (which then drops it) or wholly after it (which then erases it). */
static SemaphoreHandle_t s_pub_lock FACE_PSRAM_BSS;
/* The lock, made at its first use (PSRAM): the pixel pack's worker asks for the face's key from its first step,
 * which comes before mg_face_start(). NULL only when it can't be made (then mg_face_start() doesn't start). */
static SemaphoreHandle_t pub_lock(void)
{
    if (s_pub_lock) {
        return s_pub_lock;
    }
    SemaphoreHandle_t fresh = xSemaphoreCreateMutexWithCaps(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    taskENTER_CRITICAL(&s_mux);
    if (!s_pub_lock) {
        s_pub_lock = fresh;
        fresh = NULL;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (fresh) {
        vSemaphoreDeleteWithCaps(fresh);
    }
    return s_pub_lock;
}
static void pub_take(void)
{
    SemaphoreHandle_t lock = pub_lock();
    if (lock) {   /* (none only if it couldn't be made: then the face never started) */
        xSemaphoreTake(lock, portMAX_DELAY);
    }
}
static void pub_give(void)
{
    if (s_pub_lock) {
        xSemaphoreGive(s_pub_lock);
    }
}

/* No record stored, as against one that couldn't be read now. */
static bool rec_absent(void)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(FACE_NS, NVS_READONLY, &h);
    if (e != ESP_OK) {
        return e == ESP_ERR_NVS_NOT_FOUND;
    }
    size_t n = 0;
    e = nvs_get_blob(h, FACE_KEY_REC, NULL, &n);
    nvs_close(h);
    return e == ESP_ERR_NVS_NOT_FOUND;
}

#if CONFIG_MUSE_PIXEL_AVATAR && !CONFIG_MUSE_AVATAR_SYNC
/* The pixel pack's source key (no avatar sync here, so the stored picture is
 * its source): the JPEG's own digest, so a new picture hides a pack made from
 * the last one and the same picture keeps it. */
static bool face_pixel_key(const uint8_t *jpeg, size_t len, uint8_t key[32])
{
    static const char domain[] = "muse-pixel-face-v1";
    mbedtls_md_context_t md;
    mbedtls_md_init(&md);
    bool ok = !mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0) && !mbedtls_md_starts(&md) &&
              !mbedtls_md_update(&md, (const uint8_t *)domain, sizeof(domain)) &&
              !mbedtls_md_update(&md, jpeg, len) && !mbedtls_md_finish(&md, key);
    mbedtls_md_free(&md);
    return ok;
}
/* The stored face's generation: bumped by every store (under s_pub_lock, with its publish) and every Forget,
 * so a key read from the record before either is never published after it (mg_face_pixel_identity). */
static atomic_uint s_face_gen;
static void face_pixel_gen_bump(void)
{
    atomic_fetch_add(&s_face_gen, 1);
}
/* The face's key to the pixel pack (ok), or none (a face erased, or one whose key couldn't be computed); stored:
 * this is a new record's (or a Forget's), so the generation moves first. The caller holds pub_lock. */
static void face_pixel_identity_locked(const uint8_t key[32], bool ok, bool stored)
{
    if (stored) {
        face_pixel_gen_bump();
    }
    if (ok) {
        muse_pixel_avatar_identity(key);
    } else {
        muse_pixel_avatar_identity_unavailable();
    }
}
static void face_pixel_identity(const uint8_t key[32], bool ok, bool stored)
{
    pub_take();
    face_pixel_identity_locked(key, ok, stored);
    pub_give();
}
/* A Forget's: an export of the picture stops before the caller answers (after the revocation, outside the lock).
 * False: one was still printing after 1 s (its next line can't come, but the one under way might). */
static bool face_pixel_export_wait(void)
{
    return muse_pixel_avatar_export_wait();
}

/* The owner now (the pixel pack's: the pairing, the VM, the hand-set server and token), as its digest; false while
 * it isn't known (not paired, or a journal open). A stored record is that owner's only if it was stored for it
 * (face_rec_t's owner, in the record itself): its pixel key, export and validator are that owner's alone. */
static bool face_owner_now(uint8_t out[32])
{
    return muse_pixel_avatar_owner_key(out);
}

/* The stored record and its pixel key, or NULL with *why: MG_FACE_PIXEL_NONE (no stored face, a record that
 * doesn't check, or another owner's), MG_FACE_PIXEL_RETRY (it couldn't be read or hashed now). */
static uint8_t *face_pixel_stored(face_rec_t *hdr, const uint8_t **jpeg, uint8_t key[32], int *why)
{
    char node[FACE_NODE_MAX];
    taskENTER_CRITICAL(&s_mux);
    /* Before the boot's load (it waits for the healthy mark) the stored record is read as it is, read-only and
     * checked, so its pack shows from the first frame; the load revokes the key if it finds the record damaged. */
    bool have = s_have || !s_loaded || s_unread;   /* and while the boot's read failed: read it again here */
    memcpy(node, s_node, sizeof(node));
    taskEXIT_CRITICAL(&s_mux);
    if (!node[0]) {
        /* before mg_face_start(): the pairing's node id, as it will take it */
        snprintf(node, sizeof(node), "%s", identity_node_id());
    }
    *why = MG_FACE_PIXEL_NONE;
    if (!have) {
        return NULL;
    }
    size_t len;
    uint8_t *blob = rec_read(&len);
    if (!blob) {
        /* stored but not read: the flash read or its buffer failed; before the boot's load, there may be none */
        *why = s_loaded ? MG_FACE_PIXEL_RETRY : rec_absent() ? MG_FACE_PIXEL_NONE : MG_FACE_PIXEL_RETRY;
        return NULL;
    }
    if (face_rec_check(blob, len, node, hdr, jpeg) != FACE_REC_OK) {
        free(blob);
        return NULL;
    }
    uint8_t owner[32];
    if (!face_owner_now(owner)) {
        free(blob);
        *why = MG_FACE_PIXEL_RETRY;
        return NULL;
    }
    if (!face_rec_owned_by(hdr, owner)) {
        /* Another owner's (the VM changed), or stored before records kept theirs: shown, but no pixel key from it
         * and no export; the next look reads face.jpg again for this owner. */
        static bool told;
        if (!told) {
            told = true;
            ESP_LOGW(TAG, "the stored picture isn't this owner's (the VM changed, or it's from before): no pixel key, no export");
        }
        free(blob);
        return NULL;
    }
    if (!face_pixel_key(*jpeg, hdr->jpeg_len, key)) {
        free(blob);
        *why = MG_FACE_PIXEL_RETRY;
        return NULL;
    }
    *why = MG_FACE_PIXEL_KEY;
    return blob;
}

uint16_t *mg_face_pixel_picture(int *w, int *h, uint8_t key[32])
{
    face_rec_t hdr;
    const uint8_t *jpeg;
    int why;
    uint8_t *blob = face_pixel_stored(&hdr, &jpeg, key, &why);
    if (!blob) {
        return NULL;
    }
    int pw = muse_board->width, ph = muse_board->height, iw, ih, sc;
    uint16_t *px = FACE_MALLOC((size_t)pw * ph * sizeof(uint16_t));
    if (px && mg_face_jpeg_decode(jpeg, hdr.jpeg_len, px, pw, ph, &iw, &ih, &sc)) {
        free(px);
        px = NULL;
    }
    free(blob);
    face_fit(pw, ph, FACE_PIXEL_EDGE_MAX, w, h);   /* a panel over pixel.image's bound: the picture shrunk to it */
    if (px && (*w != pw || *h != ph)) {
        face_shrink(px, pw, ph, *w, *h);
    }
    return px;
}

int mg_face_pixel_identity(void)
{
    SemaphoreHandle_t lock = pub_lock();
    if (!lock) {
        return MG_FACE_PIXEL_RETRY;
    }
    unsigned gen = atomic_load(&s_face_gen);
    face_rec_t hdr;
    const uint8_t *jpeg;
    uint8_t key[32];
    int why;
    uint8_t *blob = face_pixel_stored(&hdr, &jpeg, key, &why);
    free(blob);
    xSemaphoreTake(lock, portMAX_DELAY);
    if (atomic_load(&s_face_gen) != gen) {
        why = MG_FACE_PIXEL_RETRY;   /* a store or a Forget came since the read: never published over it */
    } else if (why == MG_FACE_PIXEL_KEY) {
        muse_pixel_avatar_identity(key);
    }
    xSemaphoreGive(lock);
    return why;
}
#else
static bool face_pixel_key(const uint8_t *jpeg, size_t len, uint8_t key[32])
{
    (void)jpeg;
    (void)len;
    (void)key;
    return false;
}
static void face_pixel_gen_bump(void) {}
static void face_pixel_identity_locked(const uint8_t key[32], bool ok, bool stored)
{
    (void)key;
    (void)ok;
    (void)stored;
}
static void face_pixel_identity(const uint8_t key[32], bool ok, bool stored)
{
    (void)key;
    (void)ok;
    (void)stored;
}
static bool face_pixel_export_wait(void) { return true; }
static bool face_owner_now(uint8_t out[32])
{
    (void)out;
    return false;   /* no pixel pack: nothing exported, no owner kept */
}
#endif

/* The stored record is the owner's now (owner_now: face_owner_now's, NULL when unknown), so its validator (ETag,
 * length) may stand for the file on the VM: only for the owner that supplied it (another owner's same-length file
 * is read again, never taken as unchanged). Without the pixel pack nothing is exported and every record counts. */
static bool face_rec_is_mine(const face_rec_t *r, const uint8_t *owner_now)
{
#if CONFIG_MUSE_PIXEL_AVATAR && !CONFIG_MUSE_AVATAR_SYNC
    return face_rec_owned_by(r, owner_now);
#else
    (void)r;
    (void)owner_now;
    return true;
#endif
}

/* What shows now: the avatar face over the picture, or the default (face_apply). */
static void face_hand_over(uint16_t *rendered)
{
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    taskENTER_CRITICAL(&s_mux);
    bool show = face_avatar_shown(s_pick, s_have);
    bool unread = s_unread && !s_have;
    taskEXIT_CRITICAL(&s_mux);
    if (show && !rendered) {
        face_plain_drop();
        return;   /* not drawn: both pictures shown stay (never the calling screen's cleared alone) */
    }
    if (!unread) {
        face_redraw(false);   /* drawn or hidden: nothing to draw again (an unread record keeps its time to be read) */
    }
#else
    taskENTER_CRITICAL(&s_mux);
    bool show = face_avatar_shown(s_pick, s_have);
    taskEXIT_CRITICAL(&s_mux);
    if (show && !rendered) {
        face_plain_drop();
        return;   /* not drawn: both pictures shown stay (never the calling screen's cleared alone) */
    }
#endif
    face_plain_apply(show && rendered);
    if (show && rendered) {
        muse_ui_face_bg_set(rendered);   /* takes it */
        s_shown = true;
    } else {
        if (rendered) {
            free(rendered);
        }
        if (!show && s_shown) {
            muse_ui_face_bg_set(NULL);
            s_shown = false;
        }
    }
}

static void face_apply(uint16_t *rendered)
{
    SemaphoreHandle_t lock = show_take();   /* the Pick read there holds until both hand-offs are made */
    face_hand_over(rendered);
    show_give(lock);
}

/* A Forget since this pass began (mg_face_forget bumps s_forgets before it
 * erases): a job writes nothing of the last owner's back, and erases again
 * when one came while it wrote. */
static bool face_forgot(void)
{
    return atomic_load(&s_forgets) != s_forgets_seen;
}

/* The stored record is gone after it had loaded (not unreadable for the
 * moment; an in-place store that failed after its erase loses it too), found
 * damaged (why: a record that doesn't check, one of a size no record has, or
 * a picture the decoder refuses; erased with the Muse's name, as the boot's
 * load does, and dropped even when the erase fails), or no longer known (again:
 * a store that failed once its write was tried may have left the old record,
 * the new one or neither; read again as a record the boot couldn't read is, by
 * that store at once or, with the matte, at its time). What it was goes too,
 * under pub_lock as a store's commit: its header and validator (else a probe
 * matching them would say "unchanged" and the file would never be read again),
 * its pixel key, both pictures and any redraw's wait; not known yet (again),
 * both pictures stay shown until its readback draws them or finds it gone, and
 * one that can't draw for memory leaves them. A Forget since this pass began
 * clears all of it itself. Stores run on this worker, so none came since the
 * record was read. */
static void face_stored_gone(const char *damaged, bool again)
{
    pub_take();
    if (!face_forgot()) {
        if (damaged) {
            ESP_LOGW(TAG, "stored picture damaged (%s): erasing it", damaged);
            rec_erase("damaged");
            if (!rec_absent()) {
                /* (what's left is still bad: never read as a record, written over by the next store, erased
                 * again by the next boot's load) */
                ESP_LOGW(TAG, "stored picture not erased now: dropped all the same");
            }
            name_save("");
        }
        taskENTER_CRITICAL(&s_mux);
        if (damaged) {
            s_name[0] = '\0';
        }
        s_have = false;
        s_unread = again;
        s_from_avatar = false;
        memset(&s_rec, 0, sizeof(s_rec));
        taskEXIT_CRITICAL(&s_mux);
        face_pixel_identity_locked(NULL, false, true);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        if (again) {
            face_redraw(true);   /* read at its time (face_work_once) */
        }
#endif
        if (!again) {
            face_apply(NULL);   /* nothing stored: hidden */
        }
        if (again) {
            ESP_LOGW(TAG, "stored picture not known after a failed store: read again");
        } else if (!damaged) {
            ESP_LOGW(TAG, "stored picture gone: looked for again as with none stored");
        }
    }
    pub_give();
}

/* Renders the stored picture again (a pick change, the boot). */
static void face_show_stored(void)
{
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (face_busy_elsewhere()) {
        face_redraw_owed();   /* a call or a stream: drawn after it */
        return;
    }
#endif
    size_t len;
    uint8_t *blob = rec_read(&len);
    face_rec_t hdr;
    const uint8_t *jpeg;
    face_rec_check_t c = blob ? face_rec_check(blob, len, s_node, &hdr, &jpeg) : FACE_REC_SHORT;
    if (c != FACE_REC_OK) {
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        /* Damaged, of a size no record has, gone, or stored but not read now: read again later. */
        bool read = blob != NULL;
        free(blob);
        const char *bad = read ? face_rec_check_name(c) : rec_bad_size();
        if (bad) {
            face_stored_gone(bad, false);
            return;
        }
        if (rec_absent()) {
            face_stored_gone(NULL, false);
        } else {
            face_redraw(true);
            face_apply(NULL);
        }
        return;
#else
        free(blob);
        face_apply(NULL);
        return;
#endif
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (face_busy_elsewhere()) {
        free(blob);
        face_redraw_owed();   /* a call or a stream began during the read: drawn after it */
        return;
    }
#endif
    const char *why;
    int iw, ih, sc;
    uint16_t *px = face_render(jpeg, hdr.jpeg_len, size_now(), &why, &iw, &ih, &sc);
    face_plain_render(jpeg, hdr.jpeg_len);
    free(blob);
    if (!px) {
        ESP_LOGW(TAG, "stored picture not drawn: %s", why);
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (!px && strcmp(why, "out of memory") != 0) {
        face_stored_gone(why, false);   /* refused by the decoder: damaged, as the boot's load finds it */
        return;
    }
#endif
    /* Shown under pub_lock, as the boot's load and a store are: a Forget since this pass began wins (nothing of the
     * record shows; its pass clears the rest). */
    pub_take();
    if (face_forgot()) {
        pub_give();
        free(px);
        face_plain_drop();
        return;
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    face_redraw(!px && !strcmp(why, "out of memory"));   /* not drawn for memory: drawn again later */
#endif
    face_apply(px);
    pub_give();
}

/* The boot's look at the stored picture, once the boot is healthy (so the
 * recovery tiers and SAFE never depend on it): a damaged one is erased. */
static void face_boot_load(void)
{
    size_t len;
    uint8_t *blob = rec_read(&len);
    const char *bad = blob ? NULL : rec_bad_size();
    if (bad) {
        /* Erased as a bad record (the face is looked for again as with none stored: the avatar may stand in), under
         * pub_lock after checking again: a store's commit (the same lock) since the read is never erased. */
        pub_take();
        bad = rec_bad_size();
        if (bad) {
            ESP_LOGW(TAG, "stored record %s", bad);
            rec_erase(bad);
        }
        pub_give();
    }
    if (!blob) {
        bool absent = rec_absent();
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        if (bad && !absent) {
            /* Proven bad, though its erase failed: as with none stored, never read again as a record (written over
             * by the next store, erased again by the next boot's load), not a read to try again. */
            ESP_LOGW(TAG, "stored picture not erased now: dropped all the same");
            absent = true;
        }
        face_redraw(!absent);   /* stored, not read now: read again at its time (face_work_once) */
#endif
        taskENTER_CRITICAL(&s_mux);
        bool was_unread = s_unread;
        s_unread = !absent;   /* stored but not read now (the flash read or its buffer): read again later */
        taskEXIT_CRITICAL(&s_mux);
        if (absent && was_unread) {
            face_apply(NULL);   /* not known since a failed store (its pictures kept), now gone: they go */
        }
        if (absent) {
            ESP_LOGI(TAG, "no stored picture; face %s", s_pick == FACE_PICK_AVATAR ? "avatar" : "pixel");
        } else {
            ESP_LOGW(TAG, "stored picture couldn't be read now: read again at the next pass (and by a pixel export)");
        }
        return;
    }
    face_rec_t hdr;
    const uint8_t *jpeg;
    face_rec_check_t c = face_rec_check(blob, len, s_node, &hdr, &jpeg);
    bool draw = true;
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    /* Hidden (Pixel picked): read and checked for its validator and pixel key, not drawn. Drawn: not during a call
     * or a stream, which may have begun during the read; then it's read again after it. */
    taskENTER_CRITICAL(&s_mux);
    draw = face_avatar_shown(s_pick, true);
    taskEXIT_CRITICAL(&s_mux);
    if (c == FACE_REC_OK && draw && face_busy_elsewhere()) {
        free(blob);
        taskENTER_CRITICAL(&s_mux);
        s_unread = true;
        taskEXIT_CRITICAL(&s_mux);
        face_redraw_owed();
        return;
    }
#endif
    taskENTER_CRITICAL(&s_mux);
#if !CONFIG_MUSE_AVATAR_WHITE_MATTE
    bool was_unread = s_unread;   /* a read again (a failed store's, or the boot's that failed) */
#endif
    s_unread = false;
    taskEXIT_CRITICAL(&s_mux);
    const char *why = NULL;
    uint16_t *px = NULL;
    int iw = 0, ih = 0, sc = 1;
    uint8_t pixel_key[32];
    bool pixel_ok = false;
    if (c == FACE_REC_OK) {
        if (draw) {
            px = face_render(jpeg, hdr.jpeg_len, size_now(), &why, &iw, &ih, &sc);
            face_plain_render(jpeg, hdr.jpeg_len);
        }
        pixel_ok = face_pixel_key(jpeg, hdr.jpeg_len, pixel_key);
        /* its pixel key only for the owner it was stored for (another's, or one from before: shown, not published) */
        uint8_t owner_now[32];
        bool owned = face_owner_now(owner_now);
        pixel_ok = pixel_ok && face_rec_is_mine(&hdr, owned ? owner_now : NULL);
    }
    free(blob);
    if (c != FACE_REC_OK || (!px && why && strcmp(why, "out of memory") != 0)) {
        ESP_LOGW(TAG, "stored picture damaged (%s): erasing it", c != FACE_REC_OK ? face_rec_check_name(c) : why);
        face_pixel_identity(NULL, false, true);   /* a key read from it before this load goes too */
        face_plain_drop();
        rec_erase("damaged");
        name_save("");
        taskENTER_CRITICAL(&s_mux);
        s_name[0] = '\0';
        taskEXIT_CRITICAL(&s_mux);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        face_redraw(false);   /* erased: nothing left to read or draw again */
#endif
        return;
    }
#if !CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (!px && was_unread) {
        /* A read again not drawn for memory: left unread, read again at the next look (what's shown stays), so a
         * record a failed store left isn't taken as drawn and its ETag never reads "up to date" before it is. */
        taskENTER_CRITICAL(&s_mux);
        s_unread = true;
        taskEXIT_CRITICAL(&s_mux);
        face_plain_drop();
        ESP_LOGW(TAG, "stored picture not drawn for memory: read again at the next look");
        return;
    }
#endif
    /* The commit, under pub_lock as a store's: a Forget during the read wins wholly (nothing of the record shows
     * or is published; its pass clears the rest), one after it erases what this shows. */
    pub_take();
    if (face_forgot()) {
        pub_give();
        free(px);
        ESP_LOGI(TAG, "stored picture forgotten during its load: not shown");
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    s_have = true;
    s_rec = hdr;
    s_from_avatar = hdr.source == FACE_SRC_AVATAR;
    taskEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "stored picture: slot rec, %u bytes, %dx%d, etag #%08x; face %s, size %s",
             (unsigned)hdr.jpeg_len, iw, ih, (unsigned)face_etag_tag(hdr.etag),
             s_pick == FACE_PICK_AVATAR ? "avatar" : s_pick == FACE_PICK_PIXEL ? "pixel (picked)" : "pixel",
             face_size_name(size_now()));
    face_pixel_identity_locked(pixel_key, pixel_ok, false);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (!px && draw) {
        face_redraw(true);   /* kept, not drawn for memory: drawn again later */
    }
#endif
    face_apply(px);
    pub_give();
}

/* The boot's read of the stored record failed (not "none"): read it once more now; true while it still can't be. */
static bool face_record_unread(void)
{
    taskENTER_CRITICAL(&s_mux);
    bool again = s_unread && !s_have;
    taskEXIT_CRITICAL(&s_mux);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (again && (face_busy_elsewhere() || face_redraw_waiting(now_us()))) {
        return true;   /* read again at its time, not during a call or a stream: until then it stays unread */
    }
#endif
    if (again) {
        face_boot_load();
        taskENTER_CRITICAL(&s_mux);
        again = s_unread && !s_have;
        taskEXIT_CRITICAL(&s_mux);
    }
    return again;
}

/* ---- Requests on the session -------------------------------------------- */

typedef struct {
    SemaphoreHandle_t done;
    uint32_t gen;
    face_head_t head;
    uint8_t *buf;
    size_t cap, len;
    bool overflow, finished;
} face_req_t;

static face_req_t s_req FACE_PSRAM_BSS;
/* Both in PSRAM, made once (mg_face_start): taken by the worker and given by
 * the session task's callbacks, never with the cache off. */
static SemaphoreHandle_t s_req_lock FACE_PSRAM_BSS;

static void req_hdr(void *ctx, const char *name, size_t nl, const char *value, size_t vl)
{
    xSemaphoreTake(s_req_lock, portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx == s_req.gen && !s_req.finished) {
        face_head_header(&s_req.head, name, nl, value, vl);
    }
    xSemaphoreGive(s_req_lock);
}

static void req_frame(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
    bool signal = false;
    xSemaphoreTake(s_req_lock, portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx == s_req.gen && !s_req.finished) {
        if (status) {
            s_req.head.status = status;
        }
        if (len && s_req.buf) {
            size_t room = s_req.cap - s_req.len, n = len < room ? len : room;
            if (n < len) {
                s_req.overflow = true;
            }
            memcpy(s_req.buf + s_req.len, data, n);
            s_req.len += n;
        }
        if (end || status < 0 || s_req.overflow) {
            s_req.finished = true;
            signal = true;
        }
    }
    xSemaphoreGive(s_req_lock);
    if (signal) {
        xSemaphoreGive(s_req.done);
    }
}

/* One GET, answered or failed within FACE_REQ_MS. The reply's head in *head,
 * its body in buf; a body longer than cap fails it (a range, /identity). The
 * probe passes no buf: its body isn't kept. False if it never finished.
 * gadget: on the VM's Gadget API (the Muse's avatar), not the daemon. */
static bool face_request(const char *path, const char *const *headers, uint8_t *buf, size_t cap,
                         face_head_t *head, size_t *got, bool gadget)
{
    if (!s_look_session || noise_ctrl_session_live() != s_look_session) {
        /* The look's session closed: it ends here, with no request (one on a closed BLE session would ask the
         * phone to open another). */
        face_head_reset(head);
        head->status = -1;
        *got = 0;
        return false;
    }
    xSemaphoreTake(s_req_lock, portMAX_DELAY);
    uint32_t gen = ++s_req.gen;
    face_head_reset(&s_req.head);
    s_req.buf = buf;
    s_req.cap = cap;
    s_req.len = 0;
    s_req.overflow = s_req.finished = false;
    xSemaphoreGive(s_req_lock);
    xSemaphoreTake(s_req.done, 0);
    /* Bound to the look's session: it never waits for or asks for another, is never re-sent after that session's
     * unasked end (the phone's relay ending with BLE up), and fails with it (noise_control.h). */
    int64_t id = noise_ctrl_req_open_bound_hdr(s_look_session, gadget, "GET", path, headers, true, req_frame,
                                               req_hdr, (void *)(uintptr_t)gen);
    bool ok = id != 0;
    if (ok) {
        /* In 250 ms steps, ending with the look's session: a request still queued when it closed is refused
         * only when a later session takes it, and isn't waited for here. */
        ok = false;
        for (int waited = 0; !ok && waited < FACE_REQ_MS; waited += 250) {
            ok = xSemaphoreTake(s_req.done, pdMS_TO_TICKS(250)) == pdTRUE;
            if (!ok && noise_ctrl_session_live() != s_look_session) {
                break;
            }
        }
    }
    xSemaphoreTake(s_req_lock, portMAX_DELAY);
    bool overflow = s_req.overflow;
    *head = s_req.head;
    *got = s_req.len;
    s_req.gen++;   /* anything still to come is dropped */
    s_req.buf = NULL;
    xSemaphoreGive(s_req_lock);
    if (id && (!ok || overflow) && noise_ctrl_session_live() == s_look_session) {
        noise_ctrl_req_cancel(id);   /* (its session gone: nothing to cancel, and a cancel queued would be owed work) */
    }
    if (!ok && head->status == 0) {
        head->status = -1;
    }
    return ok && !overflow;
}


/* GET /identity answered 403 or 404 this boot (a session whose node role has
 * no such route, such as the phone-relayed device session): not asked again. */
static bool s_identity_refused;

/* Keeps the Muse's name (the label and NVS). A Forget during the save
 * erases again: the last owner's name never outlives it. */
static void name_store(const char *name)
{
    /* The check and the write under pub_lock, as a store's commit: a Forget lands wholly before (seen: nothing
     * written) or after (it erases this). */
    pub_take();
    bool write = !face_forgot() && strcmp(name, s_name) != 0;
    if (write) {
        taskENTER_CRITICAL(&s_mux);
        snprintf(s_name, sizeof(s_name), "%s", name);
        taskEXIT_CRITICAL(&s_mux);
        name_save(name);
    }
    pub_give();
    if (write) {
        ESP_LOGI(TAG, "the Muse's name: %u bytes (kept with the picture)", (unsigned)strlen(name));
    }
}

static void read_name(void)
{
    if (s_identity_refused) {
        return;
    }
    char *buf = FACE_MALLOC(FACE_IDENTITY_MAX);
    if (!buf) {
        return;
    }
    face_head_t head;
    size_t got = 0;
    char name[FACE_NAME_MAX];
    if (face_request("/identity", NULL, (uint8_t *)buf, FACE_IDENTITY_MAX, &head, &got, false) &&
        head.status == 200 && face_identity_name(buf, got, name, sizeof(name))) {
        name_store(name);
    } else {
        ESP_LOGW(TAG, "GET /identity: %d (%u bytes)", head.status, (unsigned)got);
        s_identity_refused = head.status == 403 || head.status == 404;
    }
    free(buf);
}

/* Downloads, checks and stores a changed picture: face.jpg, or the Muse's
 * own avatar on the Gadget API (gadget). NULL on success, else why. */
static const char *fetch_store(const face_head_t *probe, const char *path, bool gadget, uint32_t *out_len,
                               int *out_w, int *out_h)
{
    uint32_t total = probe->status == 206 ? probe->total : probe->content_length;
    /* The owner it's fetched for, before the first byte: a VM change (or re-pairing) before the commit drops it,
     * so one VM's bytes are never stored as another's. */
    uint8_t owner[32];
    bool owned = face_owner_now(owner);
    uint8_t *jpeg = FACE_MALLOC(total);
    if (!jpeg) {
        return "out of memory";
    }
    face_asm_t a = { .buf = jpeg, .total = total, .have = 0 };
    size_t chunk = noise_ctrl_req_max_body();
    if (chunk > FACE_CHUNK_MAX) chunk = FACE_CHUNK_MAX;
    if (chunk < 512) chunk = 512;
    uint8_t *piece = FACE_MALLOC(chunk);
    const char *err = piece ? NULL : "out of memory";
    char etag[FACE_ETAG_MAX];
    snprintf(etag, sizeof(etag), "%s", probe->etag);
    int ranges = 0;
    int64_t t0 = now_us();
    uint32_t first, last;
    while (!err && face_asm_next(&a, (uint32_t)chunk, &first, &last)) {
        char range[48];
        face_range_header(range, sizeof(range), first, last);
        const char *headers[5] = { "Range", range, NULL, NULL, NULL };
        if (etag[0] && !gadget) {
            headers[2] = "If-Range";
            headers[3] = etag;
        }
        face_head_t head;
        size_t got = 0;
        /* The first range is read straight into the copy, up to its whole length: a server that answers it with
         * the whole file (200, ignoring Range) fits whatever its size under the probe's; later ranges, a piece. */
        bool whole_ok = first == 0 && a.have == 0;
        uint8_t *into = whole_ok ? jpeg : piece;
        if (!face_request(path, headers, into, whole_ok ? total : chunk, &head, &got, gadget)) {
            err = head.status == -2 ? "a reply too large for the session" : "a range wasn't answered";
            break;
        }
        ranges++;
        if (gadget && strcmp(head.etag, etag) != 0) {
            err = "the avatar changed while it was read";   /* each range names its copy */
            break;
        }
        if (head.status == 206 && head.range_start_ok && head.have_total && head.total == total &&
            face_asm_put(&a, head.range_start, into, got) && got == last - first + 1) {
            continue;
        }
        /* A 200 (the server answered with the whole file, ignoring Range): taken as the copy only for the first
         * range, with the probe's ETag and exactly the expected length; else the file changed under us (an
         * If-Range that didn't match) or the reply doesn't hold the copy. */
        if (head.status == 200 && whole_ok && got == total && strcmp(head.etag, etag) == 0 &&
            face_asm_put(&a, 0, into, got)) {
            continue;
        }
        err = head.status == 200 ? "the file changed while it was read (or a whole reply of another length)"
                                 : "a range came back wrong";
    }
    free(piece);
    if (!err && a.have != total) {
        err = "short read";
    }
    if (err) {
        free(jpeg);
        return err;
    }
    int ms = (int)((now_us() - t0) / 1000);
    face_fmt_t fmt = face_sniff(jpeg, total);
    if (fmt != FACE_FMT_JPEG) {
        free(jpeg);
        return fmt == FACE_FMT_PNG ? "PNG refused: the face takes a baseline JPEG"
             : fmt == FACE_FMT_WEBP ? "WebP refused: the face takes a baseline JPEG" : "not a JPEG";
    }
    /* Decode whole before anything is stored: the old picture stays until
     * the new one verifies. */
    const char *why = NULL;
    int iw = 0, ih = 0, sc = 1;
    uint16_t *px = face_render(jpeg, total, size_now(), &why, &iw, &ih, &sc);
    if (!px) {
        free(jpeg);
        return why;
    }
    face_plain_render(jpeg, total);
    uint8_t pixel_key[32];
    bool pixel_ok = owned && face_pixel_key(jpeg, total, pixel_key);   /* (no owner known: stored, not published) */
    size_t cap = sizeof(face_rec_t) + total;
    uint8_t *blob = FACE_MALLOC(cap);
    size_t blen = blob ? face_rec_build_owned(blob, cap, jpeg, total, iw, ih, etag, s_node, s_name,
                                              gadget ? FACE_SRC_AVATAR : FACE_SRC_FILE, path, owned ? owner : NULL)
                       : 0;
    free(jpeg);
    /* The write and the commit, under pub_lock: a Forget (mg_face_forget, the same lock) came before them, and this
     * store writes nothing, or it comes after them (its answer after it), and erases all of it. */
    pub_take();
    if (face_forgot()) {
        pub_give();
        free(blob);
        free(px);
        return "forgotten meanwhile: not stored";
    }
    uint8_t owner_now[32];
    bool owned_now = face_owner_now(owner_now);
    if (owned_now != owned || (owned && memcmp(owner_now, owner, sizeof(owner)) != 0)) {
        pub_give();
        free(blob);
        free(px);
        face_plain_drop();   /* not stored: the old picture's plain one stays with muse_ui */
        return "the VM or the pairing changed meanwhile: not stored";
    }
    /* The same record already stored (an untagged copy fetched again, identical bytes and metadata): not written
     * again (no flash wear, and no window in which a reset finds neither). */
    size_t olen = 0;
    uint8_t *old = blen ? rec_read(&olen) : NULL;
    bool same = old && olen == blen && memcmp(old, blob, blen) == 0;
    free(old);
    bool tried = false;
    if (!blen || (!same && rec_write(blob, blen, &tried) != ESP_OK)) {
        /* Refused, or failed before the write: the old record is kept. Once the write was tried (rec_write), an old
         * record found gone was lost; else which one NVS holds isn't known, so nothing of the old one is trusted
         * and what's stored is read back (at once; with the matte, at its time). With none stored before there's
         * nothing to keep or lose (what's left is never taken up as a record: the next look stores the file again). */
        taskENTER_CRITICAL(&s_mux);
        bool had = s_have || s_unread;
        taskEXIT_CRITICAL(&s_mux);
        bool lost = tried && had && rec_absent();
        pub_give();
        free(blob);
        free(px);
        face_plain_drop();   /* not stored: the old picture's plain one stays with muse_ui */
        if (tried && had) {
            face_stored_gone(NULL, !lost);   /* what the old record was goes, both pictures included */
            if (!lost) {
                (void)face_record_unread();
            }
            return lost ? "couldn't store it (the old picture was lost)"
                        : "couldn't store it (the stored picture is read again)";
        }
        return had ? "couldn't store it (the old picture is kept)" : "couldn't store it";
    }
    if (same) {
        ESP_LOGI(TAG, "the same copy as the stored one: not written again");
    }
    face_rec_t hdr;
    memcpy(&hdr, blob, sizeof(hdr));
    free(blob);
    taskENTER_CRITICAL(&s_mux);
    s_have = true;
    s_unread = false;
    s_rec = hdr;
    s_from_avatar = gadget;
    face_pick_t before = s_pick;
    s_pick = face_pick_after_store(s_pick);
    face_pick_t after = s_pick;
    taskEXIT_CRITICAL(&s_mux);
    if (after != before) {
        pick_save(after);
        ESP_LOGI(TAG, "the first picture picked the avatar face");
    }
    ESP_LOGI(TAG, "stored%s: slot rec, %u bytes in %d ranges, %d ms, %dx%d (1/%d), etag #%08x",
             gadget ? " (the Muse's avatar)" : "", (unsigned)total, ranges, ms, iw, ih, sc,
             (unsigned)face_etag_tag(etag));
    face_pixel_identity_locked(pixel_key, pixel_ok, true);
    face_apply(px);   /* (a hand-off to muse_ui: it takes no lock) */
    pub_give();
    *out_len = total;
    *out_w = iw;
    *out_h = ih;
    return NULL;
}

/* Completes the face.set the look answers (seq: the one its pass claimed, with the session the look runs on): a
 * face.set accepted after that claim is left for its own look, never answered from this one. */
static void finish_set(uint32_t seq, bool ok, const char *code, const char *message, uint32_t bytes, int w, int h)
{
    taskENTER_CRITICAL(&s_mux);
    bool pending = seq && s_set_pending && s_set_seq == seq;
    noise_ctrl_session_generation_t gen = s_set_gen;
    char id[sizeof(s_set_id)];
    memcpy(id, s_set_id, sizeof(id));
    if (pending) {
        s_set_pending = false;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (!pending) {
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", ok);
    if (ok) {
        cJSON *p = cJSON_AddObjectToObject(result, "payload");
        cJSON_AddNumberToObject(p, "bytes", bytes);
        cJSON_AddNumberToObject(p, "width", w);
        cJSON_AddNumberToObject(p, "height", h);
    } else {
        cJSON *e = cJSON_AddObjectToObject(result, "error");
        cJSON_AddStringToObject(e, "code", code);
        cJSON_AddStringToObject(e, "message", message);
    }
    noise_ctrl_send_command_result(gen, id, result);
}

static char s_avatar_refused[FACE_ETAG_MAX] FACE_PSRAM_BSS;   /* the avatar copy last refused: its ETag... */
static uint32_t s_avatar_refused_url FACE_PSRAM_BSS;           /* ...on this URL (face_url_crc) */

/* fetch_store()'s refusals of the picture itself (not a baseline JPEG):
 * the same file is never read again. Anything else may pass. */
static bool refused_image(const char *err)
{
    return strncmp(err, "PNG", 3) == 0 || strncmp(err, "WebP", 4) == 0 || strstr(err, "JPEG") != NULL;
}

/* No face.jpg: the Muse's own avatar from the Gadget API, stored as the
 * face until a face.jpg comes (never asked to make one). Looked at again at
 * each session's open while it stands in. False: a failure that may pass
 * (no answer, a server error, short memory, a broken read or store),
 * looked at again after the usual wait; an answer (no avatar, unchanged,
 * stored, refused) is true. */
static bool avatar_look(void)
{
    /* PSRAM: the reply, the copy's URL, then what's taken from the reply. */
    char *buf = FACE_MALLOC(FACE_IDENTITY_MAX + FACE_AVATAR_URL_MAX + sizeof(face_identity_t));
    if (!buf) {
        return false;
    }
    char *url = buf + FACE_IDENTITY_MAX;
    face_identity_t *id = (face_identity_t *)(url + FACE_AVATAR_URL_MAX);
    face_head_t head;
    size_t identity_len = 0;
    if (!face_request(FACE_AVATAR_PATH, NULL, (uint8_t *)buf, FACE_IDENTITY_MAX, &head, &identity_len, true) ||
        head.status != 200) {
        ESP_LOGI(TAG, "avatar: GET " FACE_AVATAR_PATH ": %d", head.status);
        set_last("%s", "no face.jpg; the Muse's avatar wasn't answered");
        free(buf);
        /* No such route for this session: an answer, asked again at the next open. */
        return head.status == 403 || head.status == 404;
    }
    int edge = muse_board->width > muse_board->height ? muse_board->width : muse_board->height;
    /* The whole envelope validated once (avatar sync's guards, one complete parse, ok and an object result)
     * before anything, the name included, is taken from it. */
    if (!face_identity_parse(buf, identity_len, edge, id)) {
        ESP_LOGW(TAG, "avatar: GET " FACE_AVATAR_PATH ": a malformed or refused reply (%u bytes): nothing taken",
                 (unsigned)identity_len);
        set_last("%s", "no face.jpg; the Muse's identity wasn't usable");
        free(buf);
        return false;   /* tried again after the usual wait; the face shown stays */
    }
    if (!s_name[0] && id->name[0]) {
        name_store(id->name);
    }
    char stored[FACE_ETAG_MAX];
    static const char *const probe_headers[] = { "Range", "bytes=0-0", NULL };
    bool done = true;
    /* The copy covering the panel, else (too large to keep) the next one down. */
    for (int below = 0; below < 2; below++) {
        if (!face_identity_url(id, below, url, FACE_AVATAR_URL_MAX)) {
            if (!below && id->absent) {
                ESP_LOGI(TAG, "avatar: none in the identity yet");
                set_last("%s", "no face.jpg; the Muse has no avatar yet");
            } else if (!below) {
                /* An avatar whose URL isn't usable (off the Gadget API): retried; the face shown stays. */
                ESP_LOGW(TAG, "avatar: the identity has no usable avatar URL");
                set_last("%s", "no face.jpg; the Muse's identity wasn't usable");
                done = false;
            }
            break;
        }
        /* The stored avatar's ETag counts only for the URL it was read from (another rendition is a change); a
         * copy without an ETag is read again (its length alone says nothing: another picture can have it). */
        uint32_t url_crc = face_url_crc(url);
        uint8_t owner_now[32];
        bool owned = face_owner_now(owner_now);   /* (before the lock; the ETag is only its owner's) */
        taskENTER_CRITICAL(&s_mux);
        bool same_url = face_rec_from_url(&s_rec, s_have && s_from_avatar, url) &&
                        face_rec_is_mine(&s_rec, owned ? owner_now : NULL);
        snprintf(stored, sizeof(stored), "%s", same_url ? s_rec.etag : "");
        taskEXIT_CRITICAL(&s_mux);
        size_t got = 0;
        bool answered = face_request(url, probe_headers, NULL, 0, &head, &got, true);
        face_probe_t p = answered ? face_probe_decide(&head, stored, 0, s_cap) : FACE_PROBE_FAILED;
        if (p == FACE_PROBE_CHANGED && head.etag[0] && !strcmp(head.etag, s_avatar_refused) &&
            url_crc == s_avatar_refused_url) {
            p = FACE_PROBE_SAME;   /* refused before (not a baseline JPEG): not read again */
        }
        ESP_LOGI(TAG, "avatar look: %s (HTTP %d, %u bytes, etag #%08x)", face_probe_name(p), head.status,
                 (unsigned)(head.status == 206 ? head.total : head.content_length), (unsigned)face_etag_tag(head.etag));
        if (p == FACE_PROBE_TOO_LARGE) {
            continue;
        }
        if (p == FACE_PROBE_FAILED) {
            set_last("%s", "no face.jpg; the Muse's avatar wasn't answered");
            done = false;
        } else if (p == FACE_PROBE_CHANGED) {
            uint32_t len = 0;
            int w = 0, h = 0;
            const char *err = fetch_store(&head, url, true, &len, &w, &h);
            if (err) {
                ESP_LOGW(TAG, "avatar not stored: %s", err);
                set_last("the Muse's avatar not stored: %s", err);
                if (refused_image(err)) {
                    snprintf(s_avatar_refused, sizeof(s_avatar_refused), "%s", head.etag);
                    s_avatar_refused_url = url_crc;
                } else {
                    done = strncmp(err, "forgotten", 9) == 0;
                }
            } else {
                set_last("%s", "the Muse's avatar stored and shown");
            }
        } else if (p == FACE_PROBE_SAME) {
            set_last("%s", "the Muse's avatar, up to date");
        }
        break;
    }
    free(buf);
    return done;
}

/* One look: the name, then the file's size and ETag, then what to do. set_seq is the face.set it answers (0: none),
 * claimed by its pass together with the session the look runs on; only a forced look has one (forced when its pass
 * began, by s_check_now or a face.set pending then). A face.set accepted after that claim, on this session or a newer
 * one, never takes this look's answer, nor a refused ETag's "up to date" (refused_again counts only for unforced
 * looks). */
static void face_look(bool forced, uint32_t set_seq)
{
    if (!s_name[0] || forced) {
        read_name();
    }
    static const char *const probe_headers[] = { "Range", "bytes=0-0", NULL };
    face_head_t head;
    size_t got = 0;
    /* The body isn't kept (the one byte of a 206, or a 404's message). */
    bool answered = face_request(s_path, probe_headers, NULL, 0, &head, &got, false);
    /* A stored record the boot couldn't read is read again first, so what it is (face.jpg's or the avatar's)
     * decides this look: a face.jpg record that reads now is kept, never replaced by the avatar. */
    bool unread = face_record_unread();
    uint8_t owner_now[32];
    bool owned = face_owner_now(owner_now);   /* (read before the lock: it reads the settings) */
    taskENTER_CRITICAL(&s_mux);
    char stored[FACE_ETAG_MAX];
    /* The Muse's avatar standing in is never face.jpg's "unchanged", and a record is only for the owner that
     * supplied it (another's same-length untagged file is read again). */
    bool from_face = s_have && !s_from_avatar;
    bool mine = from_face && face_rec_is_mine(&s_rec, owned ? owner_now : NULL);
    /* Another known owner's face.jpg (the owner changed: hand-set server, VM or token): on a 404 the new VM's
     * avatar stands in as with none stored; the old picture stays on screen until it's stored. */
    bool foreign = owned && from_face && !mine;
    snprintf(stored, sizeof(stored), "%s", mine ? s_rec.etag : "");
    uint32_t stored_len = mine ? s_rec.jpeg_len : 0;
    taskEXIT_CRITICAL(&s_mux);
    face_probe_t p = answered ? face_probe_decide(&head, stored, stored_len, s_cap) : FACE_PROBE_FAILED;
    bool refused_again = p == FACE_PROBE_CHANGED && head.etag[0] && !strcmp(head.etag, s_refused);
    if (refused_again && !forced) {
        p = FACE_PROBE_SAME;
    }
    ESP_LOGI(TAG, "look: %s (HTTP %d, %u bytes, etag #%08x)", face_probe_name(p), head.status,
             (unsigned)(head.status == 206 ? head.total : head.content_length), (unsigned)face_etag_tag(head.etag));
    bool ok = p != FACE_PROBE_FAILED, avatar_failed = false;
    switch (p) {
    case FACE_PROBE_ABSENT:
        set_last("%s", "no picture on the VM yet");
        finish_set(set_seq, false, "not_found", "workspace/devices/<node_id>/face.jpg isn't there", 0, 0, 0);
        if (!from_face && !foreign && unread) {
            /* The stored record couldn't be read (the boot's read failed and so did this one): the avatar isn't
             * stored over it; the look is retried with the usual wait. */
            ESP_LOGW(TAG, "avatar: not stored now: the stored picture couldn't be read (retried)");
            set_last("%s", "no face.jpg; the stored picture couldn't be read: not replaced");
            ok = false;
        } else if (!from_face || foreign) {
            ok = avatar_look();   /* this owner's face.jpg stored before stays; another owner's is replaced */
            avatar_failed = !ok;
        }
        break;
    case FACE_PROBE_SAME:
        set_last("%s", refused_again ? "the file on the VM was refused" : "up to date");
        finish_set(set_seq, true, NULL, NULL, stored_len, s_rec.width, s_rec.height);
        break;
    case FACE_PROBE_TOO_LARGE:
        set_last("%s", "refused: too large for this gadget");
        finish_set(set_seq, false, "too_large", "the JPEG is larger than this gadget takes: make it smaller and call again", 0, 0, 0);
        break;
    case FACE_PROBE_CHANGED: {
        uint32_t len = 0;
        int w = 0, h = 0;
        const char *err = fetch_store(&head, s_path, false, &len, &w, &h);
        if (err) {
            ESP_LOGW(TAG, "not stored: %s", err);
            set_last("not stored: %s", err);
            ok = refused_image(err);
            if (ok) {
                snprintf(s_refused, sizeof(s_refused), "%s", head.etag);
            }
            finish_set(set_seq, false, "bad_image", err, 0, 0, 0);
        } else {
            set_last("%s", "stored and shown");
            finish_set(set_seq, true, NULL, NULL, len, w, h);
        }
        break;
    }
    default:
        set_last("%s", "no answer");
        finish_set(set_seq, false, "unreachable", "the gadget couldn't read the file", 0, 0, 0);
        break;
    }
    face_sched_on_look(&s_sched, ok, now_us());
    if (avatar_failed) {
        face_sched_unhold(&s_sched);   /* retried later, never keeping the session open for it */
    }
}

static void face_forget_now(void)
{
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    face_redraw(false);
#endif
    taskENTER_CRITICAL(&s_mux);
    s_have = false;
    s_unread = false;
    s_from_avatar = false;
    memset(&s_rec, 0, sizeof(s_rec));
    s_name[0] = '\0';
    s_pick = FACE_PICK_UNSET;
    s_size = FACE_SIZE_LARGE;   /* its key went with the rest (config_erase_face) */
    taskEXIT_CRITICAL(&s_mux);
    atomic_store(&s_size_dirty, false);
    if (s_shown) {
        muse_ui_face_bg_set(NULL);
        s_shown = false;
    }
    face_plain_apply(false);
    face_pixel_identity(NULL, false, false);   /* its pixel pack hides too, until a stored face's key returns */
}

/* A Size change (Settings or the console): saved, and the stored picture
 * drawn again at the new Size if the avatar face shows it (decoded and
 * scaled once, here, never per frame). */
static void face_size_changed(void)
{
    taskENTER_CRITICAL(&s_mux);
    face_size_t size = s_size;
    bool show = face_avatar_shown(s_pick, s_have);
    taskEXIT_CRITICAL(&s_mux);
    size_save(size);
    if (show) {
        face_show_stored();
    }
}

/* A call or a video stream is on: the face's work waits (nobody's looking at
 * it, and the call needs the RAM). */
static bool face_busy_elsewhere(void)
{
    bool busy = muse_voice_in_call();
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    busy = busy || muse_call_active();
#endif
#if CONFIG_MUSE_VIDEO
    busy = busy || muse_video_decoding();
#endif
    return busy;
}

/* Whether the worker has anything to do now (any task). */
static bool face_work_due(bool open, int64_t now)
{
    if (!muse_board || !muse_board->width) {
        return false;   /* the board and its UI first (this starts beside Link's session) */
    }
    taskENTER_CRITICAL(&s_mux);
    bool waits = !s_loaded && !muse_bootguard_is_healthy();   /* the boot's check waits for the healthy mark */
    bool due = atomic_load(&s_forgets) != s_forgets_seen || (!s_loaded && !waits) ||
               (s_loaded && face_sched_due(&s_sched, open, now));
    bool set = s_set_pending;   /* a face.set's look, or its retirement (face_work_once) */
    taskEXIT_CRITICAL(&s_mux);
    /* A Pick, a Size change or a look asked for before then waits with it, kept: face_work_once takes none of them
     * before the boot's check, and a worker going round on them meanwhile would spin. */
    due = due || (!waits && (set || atomic_load(&s_pick_dirty) || atomic_load(&s_size_dirty) ||
                             atomic_load(&s_check_now)));
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    due = due || face_redraw_due(now);
#endif
    return due;
}

#if CONFIG_MUSE_AVATAR_WHITE_MATTE
/* A Forget whose screen cleanup hasn't run yet (face_forget_now). */
static bool face_forget_pending(void)
{
    taskENTER_CRITICAL(&s_mux);
    bool pending = atomic_load(&s_forgets) != s_forgets_seen;
    taskEXIT_CRITICAL(&s_mux);
    return pending;
}

/* A call or a video stream is on and no Forget's cleanup waits: the rest of
 * the face's work (the boot's load, looks, Pick and Size renders, redraws)
 * waits for its end with nothing consumed, and a running worker ends. A
 * Forget's cleanup still runs on the worker under way; none is started for it
 * (face_kick_locked), so without one it runs after the call. */
static bool face_media_waits(void)
{
    return face_busy_elsewhere() && !face_forget_pending();
}
#endif

/* One pass over what's due (the worker's). */
static void face_work_once(void)
{
    unsigned forgets = atomic_load(&s_forgets);
    taskENTER_CRITICAL(&s_mux);   /* (s_forgets_seen is read under it on other tasks) */
    bool forgot = forgets != s_forgets_seen;
    s_forgets_seen = forgets;
    taskEXIT_CRITICAL(&s_mux);
    if (forgot) {
        face_forget_now();
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    /* A call's or a stream's memory first: the rest waits with nothing consumed, here and before each phase below
     * (one may begin during the last). A Forget newer than the one just cleared is the next pass's. */
    if (face_busy_elsewhere()) {
        return;
    }
#endif
    if (!s_loaded) {
        if (!muse_bootguard_is_healthy()) {
            return;   /* the boot's check waits for the healthy mark (recovery never depends on it) */
        }
        s_loaded = true;
        if (muse_ui_image_bits() == 2) {
            ESP_LOGI(TAG, "a 4-gray panel: no avatar face");
            atomic_store(&s_enabled, false);
            return;
        }
        face_boot_load();
        taskENTER_CRITICAL(&s_mux);
        face_sched_now(&s_sched, now_us());   /* the boot's one look, at the session's next open */
        taskEXIT_CRITICAL(&s_mux);
    } else {
        taskENTER_CRITICAL(&s_mux);
        bool again = s_unread && !s_have;
        taskEXIT_CRITICAL(&s_mux);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        /* At its time only (face_redraw): the boot's read once more, or the stored picture drawn again, from flash,
         * never a request to the VM. Not for a picture hidden meanwhile (a Pixel pick not yet seen here): the wait
         * just ends. Nor when a Pick or a Size change waits below: that draws the same picture anyway. */
        int64_t at = now_us();
        if (face_redraw_waiting(at)) {
            again = false;
        } else if (!again && face_redraw_due(at)) {
            taskENTER_CRITICAL(&s_mux);
            bool show = face_avatar_shown(s_pick, s_have);
            taskEXIT_CRITICAL(&s_mux);
            if (!show) {
                face_redraw(false);
            } else if (!atomic_load(&s_pick_dirty) && !atomic_load(&s_size_dirty)) {
                face_show_stored();
            }
        }
#endif
        if (again) {
            face_boot_load();   /* the boot's read failed: once more on each pass until it reads */
        }
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (face_busy_elsewhere()) {
        return;
    }
#endif
    if (atomic_exchange(&s_pick_dirty, false)) {
        taskENTER_CRITICAL(&s_mux);
        face_pick_t pick = s_pick;
        bool have = s_have;
        taskEXIT_CRITICAL(&s_mux);
        pick_save(pick);
        if (pick != FACE_PICK_AVATAR) {
            face_apply(NULL);   /* (mg_face_pick cleared both pictures) s_shown follows, and any redraw's wait ends */
        } else {
            /* A Size change owed too: saved, and one drawing for both. With the matte, not once a call or a stream
             * began during the save: the Size waits for its own step after it, and only that step draws (also when
             * the call has ended since this check). */
            bool with_size = have;
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
            with_size = with_size && !face_busy_elsewhere();
#endif
            if (with_size && atomic_exchange(&s_size_dirty, false)) {
                face_size_changed();
            } else if (have && (with_size || !atomic_load(&s_size_dirty))) {
                face_show_stored();
            }
            atomic_store(&s_check_now, true);   /* the selection's one look */
        }
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (face_busy_elsewhere()) {
        return;
    }
#endif
    if (atomic_exchange(&s_size_dirty, false)) {
        face_size_changed();
    }
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (face_busy_elsewhere()) {
        return;   /* (a look under way when one begins still finishes) */
    }
#endif
    int64_t now = now_us();
    bool forced = atomic_exchange(&s_check_now, false);
    /* A face.set forces its look while the session it came on is the one open; with none open, it's answered
     * "unreachable" below. One whose session another has replaced is retired unanswered (its result would be for a
     * session that's gone), and it forces nothing on the new one. The session, that retirement and the face.set this
     * pass's look answers are read together, so one accepted on a newer session meanwhile is neither retired as the
     * old one's nor answered by the old session's look. The scheduled looks are left as they are. */
    taskENTER_CRITICAL(&s_mux);
    uint32_t session = noise_ctrl_session_live();
    bool gone = s_set_pending && session && s_set_session != session;
    if (gone) {
        s_set_pending = false;
    }
    uint32_t set_seq = s_set_pending ? s_set_seq : 0;
    forced = forced || s_set_pending;
    taskEXIT_CRITICAL(&s_mux);
    bool open = session != 0;
    if (gone) {
        ESP_LOGI(TAG, "face.set: another session replaced its own before its look: dropped");
    }
    if (forced) {
        taskENTER_CRITICAL(&s_mux);
        face_sched_now(&s_sched, now);
        taskEXIT_CRITICAL(&s_mux);
    }
    taskENTER_CRITICAL(&s_mux);
    bool due = face_sched_due(&s_sched, open, now);
    taskEXIT_CRITICAL(&s_mux);
    if (due) {
        s_look_session = session;   /* the look is this session's: once it closes, no further request */
        face_look(forced, set_seq);
    } else if (forced && !open) {
        finish_set(set_seq, false, "unreachable", "no session open", 0, 0, 0);
    }
}

static size_t int_free(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

/* The worker: what's due, then gone (its stack and control block go back to
 * the heap once the idle task has cleaned up). */
/* The face is the node's (workspace/devices/<node_id>): a setup that gives
 * the gadget a new node id moves it there, from the next job on. */
static void face_sync_node(void)
{
    const char *node = identity_node_id();
    if (strcmp(s_node, node) != 0) {
        snprintf(s_node, sizeof(s_node), "%s", node);
        snprintf(s_path, sizeof(s_path), "/fs/raw/" FACE_PATH_FMT, s_node);
        ESP_LOGI(TAG, "node id changed: the face is now read for it");
    }
}

static void face_worker(void *arg)
{
    (void)arg;
    int64_t t0 = now_us();
    size_t low = int_free();
    for (;;) {
        face_sync_node();
        face_work_once();
        size_t f = int_free();
        low = f < low ? f : low;
        atomic_store(&s_running, false);
        /* More came in meanwhile (a face.set during a look): go round again,
         * unless another kick has started a new worker. */
        bool more = atomic_load(&s_enabled) && face_work_due(noise_ctrl_session_live() != 0, now_us());
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        more = more && !face_media_waits();   /* during a call or a stream: ends, nothing consumed */
#endif
        bool expect = false;
        if (!more || !atomic_compare_exchange_strong(&s_running, &expect, true)) {
            break;
        }
    }
    unsigned used = FACE_WORKER_STACK - (unsigned)uxTaskGetStackHighWaterMark(NULL);
    unsigned ms = (unsigned)((now_us() - t0) / 1000);
    taskENTER_CRITICAL(&s_mux);
    s_w_stack_used = used;
    s_w_int_low = (unsigned)low;
    s_w_ms = ms;
    s_w_runs++;
    unsigned before = s_w_int_before;
    taskEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "worker done in %u ms: stack %u of %u B used; internal free %u B before it, %u B lowest during",
             ms, used, (unsigned)FACE_WORKER_STACK, before, (unsigned)low);
#if CONFIG_MUSE_STACKS_IN_PSRAM
    atomic_store(&s_w_done, true);
    vTaskSuspend(NULL);   /* deleted from outside (face_reap): a static task that deletes itself can't be freed safely */
#else
    vTaskDelete(NULL);
#endif
}

#if CONFIG_MUSE_STACKS_IN_PSRAM
/* The last run's task, once it has suspended itself: deleted (not running,
 * so at once) and its control block freed. True when none is left. */
static bool face_reap(void)
{
    if (!s_w_task) {
        return true;
    }
    if (!atomic_load(&s_w_done) || eTaskGetState(s_w_task) != eSuspended) {
        return false;
    }
    vTaskDelete(s_w_task);
    heap_caps_free(s_w_tcb);
    s_w_task = NULL;
    s_w_tcb = NULL;
    atomic_store(&s_w_done, false);
    return true;
}

static bool face_worker_start(void)
{
    if (!s_w_stack) {
        s_w_stack = heap_caps_malloc(FACE_WORKER_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   /* kept */
    }
    s_w_tcb = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_w_task = s_w_stack && s_w_tcb
                   ? xTaskCreateStatic(face_worker, "mg_face", FACE_WORKER_STACK, NULL, 2, s_w_stack, s_w_tcb)
                   : NULL;
    if (!s_w_task) {
        heap_caps_free(s_w_tcb);
        s_w_tcb = NULL;
    }
    return s_w_task != NULL;
}
#else
static bool face_reap(void)
{
    return true;
}

static bool face_worker_start(void)
{
    return xTaskCreate(face_worker, "mg_face", FACE_WORKER_STACK, NULL, 2, NULL) == pdPASS;
}
#endif

/* The reap and the start (face_kick_locked), one caller at a time: the app's
 * tick, face.set, a Forget and the pick and size setters all kick. */
static atomic_flag s_kick_guard = ATOMIC_FLAG_INIT;

static void face_kick_locked(void)
{
    if (!face_reap() || !atomic_load(&s_enabled) || atomic_load(&s_running)) {
        return;   /* the last run's task not gone yet: the next tick */
    }
    if (!face_work_due(noise_ctrl_session_live() != 0, now_us())) {
        return;
    }
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (face_busy_elsewhere() || largest < FACE_WORKER_INTERNAL + FACE_WORKER_HEADROOM) {
        taskENTER_CRITICAL(&s_mux);
        s_w_deferred++;
        taskEXIT_CRITICAL(&s_mux);
        return;   /* the next tick tries again */
    }
    bool expect = false;
    if (!atomic_compare_exchange_strong(&s_running, &expect, true)) {
        return;
    }
    size_t before = int_free();
    taskENTER_CRITICAL(&s_mux);
    s_w_int_before = (unsigned)before;
    taskEXIT_CRITICAL(&s_mux);
    if (!face_worker_start()) {
        atomic_store(&s_running, false);
        ESP_LOGW(TAG, "worker not started (no memory); trying again later");
    }
}

/* Starts the worker if work is due and none runs (any task; never blocks:
 * another caller at it already is enough, the next tick looks again). */
static void face_kick(void)
{
    if (atomic_flag_test_and_set(&s_kick_guard)) {
        return;
    }
    face_kick_locked();   /* the task's delete and allocations: no spinlock held */
    atomic_flag_clear(&s_kick_guard);
}

/* ---- The public side ---------------------------------------------------- */

void mg_face_start(void)
{
    /* On the app's task at boot (an internal stack: NVS reads). Starts no
     * task: mg_face_tick() starts the worker when there's work. */
    if (atomic_load(&s_enabled) || muse_bootguard_mode() == MUSE_BOOT_SAFE) {
        return;   /* once; never in SAFE */
    }
    snprintf(s_node, sizeof(s_node), "%s", identity_node_id());
    snprintf(s_path, sizeof(s_path), "/fs/raw/" FACE_PATH_FMT, s_node);
    face_sched_init(&s_sched);
    s_cap = FACE_JPEG_MAX;
    nvs_stats_t st;
    if (nvs_get_stats(NULL, &st) == ESP_OK) {
        s_cap = face_nvs_cap((uint32_t)st.total_entries);
        ESP_LOGI(TAG, "nvs: %u of %u entries free; the face takes JPEGs up to %u bytes", (unsigned)st.free_entries,
                 (unsigned)st.total_entries, (unsigned)s_cap);
    }
    face_pick_t saved = pick_load();
    face_size_t saved_size = size_load();
    taskENTER_CRITICAL(&s_mux);
    if (!s_pick_made) {
        s_pick = saved;   /* (a Pick made before this wins over the saved one) */
    }
    bool size_owed = s_size_made && s_size != saved_size;   /* (and so does a Size, which the worker then saves) */
    if (!s_size_made) {
        s_size = saved_size;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (size_owed) {
        atomic_store(&s_size_dirty, true);
    }
    name_load(s_name, sizeof(s_name));
    size_t free0 = int_free();
    size_t big0 = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_req.done = xSemaphoreCreateBinaryWithCaps(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_req_lock = xSemaphoreCreateMutexWithCaps(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* (a Pick may have made the show lock already: the same one) */
    bool locks = s_req.done && s_req_lock && pub_lock() && show_lock() != NULL;
    if (!locks) {
        /* Only this attempt's own, which nothing else uses before the face starts; pub_lock and the show lock
         * stay, as the pixel worker and a Pick may hold them. */
        if (s_req.done) {
            vSemaphoreDeleteWithCaps(s_req.done);
        }
        if (s_req_lock) {
            vSemaphoreDeleteWithCaps(s_req_lock);
        }
        s_req.done = NULL;
        s_req_lock = NULL;
        ESP_LOGE(TAG, "couldn't start");
        return;
    }
    atomic_store(&s_enabled, true);
    size_t free1 = int_free();
    size_t big1 = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    /* (Another task's allocation in between would show here too.) */
    ESP_LOGI(TAG, "internal bytes held by the face: %d (internal free %u -> %u, largest block %u -> %u; worker "
             "only while there's work)",
             free0 >= free1 ? (int)(free0 - free1) : -(int)(free1 - free0), (unsigned)free0, (unsigned)free1,
             (unsigned)big0, (unsigned)big1);
}

void mg_face_tick(void)
{
    if (!atomic_load(&s_enabled)) {
        return;
    }
    uint32_t session = noise_ctrl_session_live();
    bool open = session != 0;
    int64_t now = now_us();
    /* A new session's owner (read before the lock: it reads the settings): another known owner's face.jpg gets a
     * look per open, as no face.jpg does, so the new VM's avatar can stand in. */
    uint8_t owner_now[32];
    bool owned = open && session != s_open_session && face_owner_now(owner_now);
    taskENTER_CRITICAL(&s_mux);
    if (open && session != s_open_session) {   /* a new session, even one that replaced the last since the tick */
        bool foreign = owned && s_have && !s_from_avatar && !face_rec_is_mine(&s_rec, owner_now);
        if (s_loaded && (!s_have || s_from_avatar || foreign)) {
            face_sched_open(&s_sched, now);   /* no face.jpg: one look per open, never holding the session */
        }
        face_sched_on_session(&s_sched, ++s_gen, now);   /* a look owed goes now */
    }
    s_open_session = session;
    int64_t until = 0;
    bool wants = face_sched_wants(&s_sched, now, &until);
    taskEXIT_CRITICAL(&s_mux);
    /* The device session's active task: only while a look is owed; ended
     * as soon as it isn't. */
    if (wants && until != s_hold_until) {
        noise_ctrl_task_hold(NOISE_TASK_WAIT_FACE, (uint32_t)((until - now + 999) / 1000));
        s_hold_until = until;
    } else if (!wants && s_hold_until) {
        noise_ctrl_task_hold(NOISE_TASK_WAIT_FACE, 0);
        s_hold_until = 0;
    }
    face_kick();
}

bool mg_face_forget(const char *why)
{
    /* The record, the name and the pick go now, on the caller's task (a
     * reset may restart right after); the screen lets go on the worker. */
    pub_take();   /* a store's commit lands wholly before this (and is erased here) or sees it and drops */
    atomic_fetch_add(&s_forgets, 1);   /* first: a job writing now sees it (face_forgot) */
    face_pixel_gen_bump();             /* and a pixel key read before this is never published */
    bool erased = config_erase_face();
    face_pixel_identity_locked(NULL, false, true);   /* its pixel pack hides now */
    pub_give();
    bool quiet = face_pixel_export_wait();   /* and an export of it stops before the caller answers */
    atomic_store(&s_forget_export_stuck, !quiet);
    ESP_LOGI(TAG, "picture and name %s (%s)%s", erased ? "erased" : "NOT erased", why ? why : "forget",
             quiet ? "" : "; an export of it was still printing after 1 s");
    face_kick();   /* the screen lets go now (or at the next tick) */
    return erased && quiet;   /* never ok while an export of it may still print */
}

const char *mg_face_own_path(void)
{
    if (!s_path[0]) {
        snprintf(s_node, sizeof(s_node), "%s", identity_node_id());
        snprintf(s_path, sizeof(s_path), "/fs/raw/" FACE_PATH_FMT, s_node);
    }
    return s_path + strlen("/fs/raw/");
}

uint32_t mg_face_max_bytes(void)
{
    return s_cap ? s_cap : FACE_JPEG_MAX;
}

cJSON *mg_face_command(cJSON *params, const char *request_id, noise_ctrl_session_generation_t generation)
{
    uint32_t byte_len = 0;
    char etag[FACE_ETAG_MAX];
    const char *code, *message;
    cJSON *result;
    if (!atomic_load(&s_enabled)) {
        code = "unavailable";
        message = "this gadget has no avatar face";
    } else if (face_set_parse(params, mg_face_own_path(), s_cap, &byte_len, etag, sizeof(etag), &code,
                              &message)) {
        taskENTER_CRITICAL(&s_mux);
        /* One at a time, per session: one pending from a session that has gone (this command's is newer) is
         * retired unanswered, as results reach only their own session. */
        bool stale = s_set_pending && s_set_gen != generation;
        bool busy = s_set_pending && !stale;
        if (!busy) {
            s_set_pending = true;
            s_set_seq = s_set_seq + 1 ? s_set_seq + 1 : 1;
            s_set_gen = generation;
            s_set_session = noise_ctrl_session_live_of(generation);   /* its own, even before it takes requests */
            snprintf(s_set_id, sizeof(s_set_id), "%s", request_id ? request_id : "");
        }
        taskEXIT_CRITICAL(&s_mux);
        if (busy) {
            code = "busy";
            message = "a face.set is already being read; try again shortly";
        } else {
            if (stale) {
                ESP_LOGI(TAG, "face.set: the one pending from a closed session dropped");
            }
            ESP_LOGI(TAG, "face.set: %u bytes", (unsigned)byte_len);
            face_kick();   /* its look: forced on its session's next pass (face_work_once) */
            result = cJSON_CreateObject();
            cJSON_AddBoolToObject(result, "_async", true);
            return result;
        }
    }
    ESP_LOGW(TAG, "face.set refused: %s", message);
    result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", false);
    cJSON *e = cJSON_AddObjectToObject(result, "error");
    cJSON_AddStringToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", message);
    return result;
}

bool mg_face_avatar_picked(void)
{
    taskENTER_CRITICAL(&s_mux);
    bool v = s_pick == FACE_PICK_AVATAR;
    taskEXIT_CRITICAL(&s_mux);
    return v;
}

/* mg_face_pick's: false when refused (no memory for the show lock, before the
 * face starts), the Pick then unchanged; for the console's answer. */
static bool face_pick_set(bool avatar)
{
    /* From any task (Settings runs on LVGL's, whose stack may be in PSRAM):
     * the pick changes now, its NVS write and drawing happen on the face's
     * worker. */
    face_pick_t pick = avatar ? FACE_PICK_AVATAR : FACE_PICK_PIXEL;
    SemaphoreHandle_t lock = show_take();   /* after a hand-off under way, which then can't follow these clears */
    if (!lock) {
        /* No show lock could be made (no memory, before the face's start): refused, nothing changed (the Pick, the
         * pictures, the saved one), as it can't be ordered against the pictures handed over. Picked again, it takes. */
        ESP_LOGW(TAG, "face pick refused: no memory for its lock (%s not picked)", avatar ? "avatar" : "pixel");
        return false;
    }
    taskENTER_CRITICAL(&s_mux);
    s_pick = pick;
    s_pick_made = true;
    taskEXIT_CRITICAL(&s_mux);
    if (!avatar) {
        muse_ui_face_bg_set(NULL);
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
        muse_ui_face_plain_set(NULL);   /* any task; s_plain stays the worker's */
#endif
    }
    show_give(lock);
    ESP_LOGI(TAG, "face picked: %s", avatar ? "avatar" : "pixel");
    atomic_store(&s_pick_dirty, true);
    face_kick();
    return true;
}

void mg_face_pick(bool avatar)
{
    (void)face_pick_set(avatar);
}

bool mg_face_size_small(void)
{
    return size_now() == FACE_SIZE_SMALL;
}

void mg_face_size_set(bool small)
{
    /* From any task (Settings runs on LVGL's): the Size changes now, its NVS
     * write and the new drawing happen on the face's worker. */
    face_size_t size = small ? FACE_SIZE_SMALL : FACE_SIZE_LARGE;
    taskENTER_CRITICAL(&s_mux);
    bool changed = s_size != size;
    s_size = size;
    s_size_made = true;
    taskEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "size picked: %s", face_size_name(size));
    if (changed) {
        atomic_store(&s_size_dirty, true);
        face_kick();
    }
}

void mg_face_label(char *out, size_t cap)
{
    taskENTER_CRITICAL(&s_mux);
    snprintf(out, cap, "%s", face_label(s_name));
    taskEXIT_CRITICAL(&s_mux);
}

bool mg_face_console(const char *line)
{
    if (!strcmp(line, "face?")) {
        taskENTER_CRITICAL(&s_mux);
        bool have = s_have;
        bool from_avatar = s_from_avatar;
        unsigned len = have ? s_rec.jpeg_len : 0;
        unsigned tag = have ? face_etag_tag(s_rec.etag) : 0;
        int w = have ? s_rec.width : 0, h = have ? s_rec.height : 0;
        face_pick_t pick = s_pick;
        face_size_t size = s_size;
        bool named = s_name[0] != '\0';
        char last[sizeof(s_last)];
        memcpy(last, s_last, sizeof(last));
        int64_t next = s_sched.next_us;
        unsigned runs = s_w_runs, used = s_w_stack_used, ms = s_w_ms, before = s_w_int_before, low = s_w_int_low,
                 deferred = s_w_deferred;
        taskEXIT_CRITICAL(&s_mux);
        char line_out[400];
        /* int= internal free/largest now; worker: running or not, its runs,
         * the last one's stack use, internal free before and lowest during
         * it, its time, and starts put off (a call, a stream, short RAM). */
        snprintf(line_out, sizeof(line_out),
                 "face pick=%s size=%s shown=%d stored=%d src=%s bytes=%u pic=%dx%d etag=#%08x name=%s session=%d "
                 "next=%llds cap=%u int=%u/%u worker=%s runs=%u stack=%u/%u int_before=%u int_low=%u ms=%u "
                 "deferred=%u last=%s",
                 pick == FACE_PICK_AVATAR ? "avatar" : pick == FACE_PICK_PIXEL ? "pixel" : "unset",
                 face_size_name(size), s_shown, have, !have ? "-" : from_avatar ? "avatar" : "face.jpg", len, w, h, tag,
                 named ? "known" : "default",
                 noise_ctrl_session_live() != 0,
                 next ? (long long)((next - now_us()) / 1000000) : -1LL, (unsigned)s_cap, (unsigned)int_free(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 atomic_load(&s_running) ? "running" : "none", runs, used, (unsigned)FACE_WORKER_STACK, before, low,
                 ms, deferred, last[0] ? last : "-");
        ESP_LOGI(TAG, "%s", line_out);
        printf("@%s\n", line_out);
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "face.check")) {
        atomic_store(&s_check_now, true);
        face_kick();
        printf("@face.check queued\n");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "face.pick=avatar") || !strcmp(line, "face.pick=pixel")) {
        bool ok = face_pick_set(line[10] == 'a');
        printf(ok ? "@%s ok\n" : "@%s refused: no memory for its lock\n", line);
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "face.size=large") || !strcmp(line, "face.size=small")) {
        mg_face_size_set(line[10] == 's');
        printf("@%s ok\n", line);
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "face.erase")) {
        /* Its answer says whether the record went: a failed erase leaves it (and its pack's key) for the restart. */
        bool ok = mg_face_forget("console");
        printf(ok ? "@face.erase ok\n"
                  : atomic_load(&s_forget_export_stuck) ? "@face.erase timeout: an export of the picture didn't stop\n"
                                                        : "@face.erase failed: the stored picture wasn't erased\n");
        fflush(stdout);
        return true;
    }
    return false;
}

#endif  // CONFIG_MUSE_AVATAR_FACE
