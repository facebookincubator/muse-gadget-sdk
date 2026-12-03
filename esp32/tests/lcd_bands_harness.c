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

/* boards/muse_lcd_bands.c with a fake wire that can lose a piece's done
 * (tests/test_lcd_bands_recovery.py). */
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>

/* The sender's copy of a piece from LVGL's buffer is the real memcpy, intercepted here (the production file has no
 * test hook): "claimedcopy" runs LVGL's flush-wait timeout as that copy begins, after the sender checked the band's
 * count and claimed its copy (one locked step); "slowcopy" makes it slow (the sender preempted mid-copy) and
 * observes its end. The production flag is never touched. */
static void copy_point(void);
static void *harness_memcpy(void *d, const void *src, size_t n);
#undef memcpy   /* (a libc's own, fortified) */
#define memcpy(d, src, n) harness_memcpy(d, src, n)

#include "../components/muse/boards/muse_lcd_bands.c"
#undef memcpy

static const uint8_t *s_slow_lo, *s_slow_hi;   /* a copy from here is the slow one (once) */
static const uint8_t *s_band_lo, *s_band_hi;   /* LVGL's buffer: a copy from it is a piece's (main sets it) */
static atomic_int s_slow_in, s_giveup_waiting, s_seq, s_copy_end_seq, s_handback_seq;
static void *harness_memcpy(void *d, const void *src, size_t n)
{
    const uint8_t *p = src;
    if (s_band_lo && p >= s_band_lo && p < s_band_hi) {
        copy_point();   /* between the claim and the copy */
    }
    if (s_slow_lo && p >= s_slow_lo && p < s_slow_hi) {
        s_slow_lo = NULL;
        atomic_store(&s_slow_in, 1);
        /* The copy runs on only once LVGL's give-up is waiting for it (inside band_give_up's wait, a handshake: no
         * sleep), so the hand-back can't come before this copy's end unless the give-up stops waiting. */
        while (!atomic_load(&s_giveup_waiting) && !atomic_load(&s_handback_seq)) sched_yield();   /* (or it didn't wait) */
        memcpy(d, src, n);
        atomic_store(&s_copy_end_seq, atomic_fetch_add(&s_seq, 1) + 1);   /* the copy's real end */
        return d;
    }
    return memcpy(d, src, n);
}

int64_t fake_now_us = 1000000;
char fake_log[16384];

void fake_logf(char level, const char *tag, const char *fmt, ...)
{
    size_t n = strlen(fake_log);
    if (n > sizeof fake_log - 512) {
        return;
    }
    n += snprintf(fake_log + n, sizeof fake_log - n, "%c %s: ", level, tag);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(fake_log + n, sizeof fake_log - n, fmt, ap);
    va_end(ap);
    snprintf(fake_log + n, sizeof fake_log - n, "\n");
}

/* The wire: pieces in flight, done in order; one may be lost. */
static esp_lcd_panel_io_color_trans_done_cb_t s_done_cb;
static int s_in_flight, s_pieces_sent, s_lose_piece = -1, s_lost;
static int s_flush_ready, s_async, s_invalidated;
static lv_display_flush_wait_cb_t s_wait_cb;
static esp_lv_adapter_draw_bitmap_cb_t s_draw_cb;
static struct fake_disp { int unused; } s_fake_disp;
static struct fake_obj { int unused; } s_screen, s_top, s_sys;

static bool wire_done_one(void)
{
    if (s_in_flight - s_lost <= 0) {
        return false;
    }
    s_in_flight--;
    esp_lcd_panel_io_event_data_t e = { 0 };
    s_done_cb(NULL, &e, NULL);
    return true;
}

static void wire_drain(void)
{
    while (wire_done_one()) {
    }
}

static void wire_send(void)
{
    if (s_pieces_sent++ == s_lose_piece) {
        s_lost++;   /* on the wire for good: its done never comes */
    }
    s_in_flight++;
}

SemaphoreHandle_t xSemaphoreCreateCounting(int max, int initial)
{
    struct fake_sem *s = calloc(1, sizeof *s);
    s->max = max;
    s->count = initial;
    return s;
}
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return xSemaphoreCreateCounting(1, 0); }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return xSemaphoreCreateCounting(1, 1); }

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    while (s->count == 0 && ticks && wire_done_one()) {   /* blocked: the wire goes on */
    }
    if (s->count > 0) {
        s->count--;
        return pdTRUE;
    }
    if (ticks == portMAX_DELAY) {
        printf("HANG: an unbounded wait that nothing will end\n%s", fake_log);
        fflush(stdout);
        abort();
    }
    fake_now_us += (int64_t)ticks * 1000;
    return pdFALSE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    if (s->count >= s->max) {
        return pdFALSE;
    }
    s->count++;
    return pdTRUE;
}

BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken)
{
    (void)woken;
    return xSemaphoreGive(s);
}

UBaseType_t uxSemaphoreGetCount(SemaphoreHandle_t s) { return (UBaseType_t)s->count; }

QueueHandle_t xQueueCreate(int cap, size_t item)
{
    struct fake_queue *q = calloc(1, sizeof *q);
    q->cap = cap;
    q->item = item;
    return q;
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks)
{
    if (q->n == q->cap) {
        if (ticks == portMAX_DELAY) {
            printf("HANG: a full queue nothing drains\n");
            abort();
        }
        return pdFALSE;
    }
    memcpy(q->buf[q->n++], item, q->item);
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks)
{
    (void)ticks;
    if (!q->n) {
        return pdFALSE;
    }
    memcpy(item, q->buf[0], q->item);
    memmove(q->buf[0], q->buf[1], sizeof q->buf[0] * (size_t)--q->n);
    return pdTRUE;
}

BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                                   TaskHandle_t *out, BaseType_t core)
{
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)out; (void)core;
    return pdPASS;
}

/* "late": the lost piece's done turns up inside piece_lost's settle window. */
static int s_late_step, s_late_ready, s_late_out;
int fake_te_level;
static int64_t s_delay_extra_us;   /* "vstart": the task resumes this late from each delay */
static int s_late_sleeps;   /* "vstart": sleeps the late wake applied to */
static atomic_int s_threaded;   /* "slowcopy": the sender runs on its own thread; a delay yields to it */
void vTaskDelay(TickType_t ticks)
{
    if (atomic_load(&s_threaded)) {
        atomic_store(&s_giveup_waiting, 1);   /* (the give-up's wait for the copy: the copy may run on) */
        sched_yield();
        return;
    }
    fake_now_us += (int64_t)ticks * 1000 + s_delay_extra_us;
    s_late_sleeps += s_delay_extra_us > 0;
    fake_after_wait();
    if (s_late_step == 1 && s_settling) {
        int ready = s_flush_ready;
        s_late_step = 2;
        s_lost = 0;
        wire_drain();
        s_late_ready = s_flush_ready - ready;   /* what the late done ended: nothing */
        s_late_out = s_chunks_out;
    }
}

esp_err_t esp_lcd_panel_io_register_event_callbacks(esp_lcd_panel_io_handle_t io, const esp_lcd_panel_io_callbacks_t *cbs,
                                                    void *ctx)
{
    (void)io;
    (void)ctx;
    s_done_cb = cbs->on_color_trans_done;
    return ESP_OK;
}

static int s_fail_draw = -1, s_draws;   /* this draw (0, 1, ...) fails: the driver takes no piece */
static void lvgl_reuses_buffer(void);
static int s_cp_armed, s_cp_inflight, s_cp_reuse_after, s_cp_drawn, s_cp_reused;

esp_err_t esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t p, int x1, int y1, int x2, int y2, const void *data)
{
    (void)p; (void)x1; (void)y1; (void)x2; (void)y2;
    if (s_draws++ == s_fail_draw) {
        return ESP_FAIL;
    }
    s_cp_drawn++;
    s_cp_reused += ((const uint8_t *)data)[0] == 0xEE;   /* (a piece copied from the buffer after LVGL reused it) */
    if (s_cp_reuse_after) {   /* (LVGL's wait for the copy over: it reuses its buffer now) */
        s_cp_reuse_after = 0;
        lvgl_reuses_buffer();
    }
    wire_send();
    return ESP_OK;
}

esp_err_t esp_lcd_panel_io_tx_param(esp_lcd_panel_io_handle_t io, int cmd, const void *param, size_t n)
{
    (void)io; (void)cmd; (void)param; (void)n;
    return ESP_OK;
}

static int64_t s_first_tx;   /* "vstart": when a write's first pixels went */
static int s_fail_tx;        /* "vfail": the next transfers refused */
esp_err_t esp_lcd_panel_io_tx_color(esp_lcd_panel_io_handle_t io, int cmd, const void *data, size_t n)
{
    (void)io; (void)cmd; (void)data; (void)n;
    if (s_fail_tx > 0) {
        s_fail_tx--;
        return ESP_FAIL;
    }
    if (!s_first_tx) s_first_tx = fake_now_us;
    wire_send();
    return ESP_OK;
}

void lv_display_set_color_format(lv_display_t *d, int f) { (void)d; (void)f; }
void lv_display_flush_ready(lv_display_t *d) { (void)d; s_flush_ready++; }
void lv_display_set_flush_wait_cb(lv_display_t *d, lv_display_flush_wait_cb_t cb) { (void)d; s_wait_cb = cb; }
int lv_async_call(lv_async_cb_t cb, void *arg)
{
    s_async++;
    cb(arg);
    return 0;
}
lv_obj_t *lv_screen_active(void) { return &s_screen; }
lv_obj_t *lv_layer_top(void) { return &s_top; }
lv_obj_t *lv_layer_sys(void) { return &s_sys; }
void lv_obj_invalidate(lv_obj_t *o) { (void)o; s_invalidated++; }
void esp_lv_adapter_set_default_display_idf_callback_registration_enabled(bool on) { (void)on; }
lv_display_t *esp_lv_adapter_register_display(const esp_lv_adapter_display_config_t *cfg)
{
    (void)cfg;
    return &s_fake_disp;
}
esp_err_t esp_lv_adapter_set_draw_bitmap_callbacks(lv_display_t *d, const esp_lv_adapter_draw_bitmap_callbacks_t *cbs,
                                                   void *ctx)
{
    (void)d;
    (void)ctx;
    s_draw_cb = cbs->custom_draw_bitmap;
    return ESP_OK;
}
bool esp_lv_adapter_display_notify_color_trans_done_from_isr(lv_display_t *d)
{
    lv_display_flush_ready(d);   /* the adapter's tear mode none: flush_ready from the interrupt */
    return false;
}

/* --- what LVGL and the send task do, one step at a time --- */

#define W 466
#define ROWS 116   /* a band: 4 pieces of 32 rows (and one of 20) */
static uint8_t s_band[W * 2 * ROWS];

static void lvgl_reuses_buffer(void) { memset(s_band, 0xEE, sizeof s_band); }
static bool send_step(void);
static void *sender_thread(void *arg) { (void)arg; send_step(); return NULL; }
static void copy_point(void)
{
    if (!s_cp_armed) return;
    s_cp_armed = 0;
    s_cp_inflight = band_revoke();   /* LVGL's flush wait times out here */
    if (s_cp_inflight) {
        s_cp_reuse_after = 1;        /* it waits for the copy, then reuses the buffer */
    } else {
        lvgl_reuses_buffer();        /* nothing in flight: it reuses the buffer at once */
    }
}

/* LVGL sends a band (its flush_cb through the adapter); 0 if queued. */
static int lvgl_flush(void)
{
    esp_err_t err = s_draw_cb(&s_fake_disp, NULL, 0, 0, W, ROWS, s_band, NULL);
    if (err != ESP_OK) {
        lv_display_flush_ready(&s_fake_disp);   /* the adapter, on a failed draw */
    }
    return err;
}

/* A band of n rows (one piece when n <= 32). */
static int lvgl_flush_rows(int n)
{
    esp_err_t err = s_draw_cb(&s_fake_disp, NULL, 0, 0, W, n, s_band, NULL);
    if (err != ESP_OK) {
        lv_display_flush_ready(&s_fake_disp);
    }
    return err;
}

/* LVGL's wait_for_flushing with the callback set: how long it took, in ms. */
static long lvgl_wait(void)
{
    if (!s_wait_cb) {
        printf("HANG: LVGL would busy-wait (no flush_wait_cb)\n");
        abort();
    }
    int64_t t0 = fake_now_us;
    s_wait_cb(&s_fake_disp);
    return (long)((fake_now_us - t0) / 1000);
}

/* The send task takes what's queued. */
static int k_buf;
static bool send_step(void)
{
    band_t b;
    if (!xQueueReceive(s_bands, &b, 0)) {
        return false;
    }
    if (!b.data) {
        if (wire_idle(0)) {
            s_call(s_call_arg);
        }
        xSemaphoreGive(s_call_done);
        return true;
    }
    send_band(&b, &k_buf);
    return true;
}

static void fill(uint8_t *dst, int stride, int row, int rows, void *arg)
{
    (void)dst; (void)stride; (void)row; (void)rows; (void)arg;
}

/* "vstale": a fill that takes 80 us a row (a whole 466-row frame in 37.3 ms, past a refresh and a scan). */
static void slow_fill(uint8_t *dst, int stride, int row, int rows, void *arg)
{
    (void)dst; (void)stride; (void)row; (void)arg;
    fake_now_us += (int64_t)rows * 80;
    fake_after_wait();
}

static void report(const char *what, long wait_ms)
{
    printf("%s wait=%ld flush_ready=%d async=%d invalidated=%d free=%u out=%d lost_pieces=%u lost_flushes=%u "
           "in_flight=%d\n", what, wait_ms, s_flush_ready, s_async, s_invalidated, (unsigned)uxSemaphoreGetCount(s_chunk_free),
           s_chunks_out, (unsigned)s_lost_pieces, (unsigned)s_lost_flushes, s_in_flight - s_lost);
}

static void setup(void)
{
    esp_lv_adapter_display_config_t cfg = { 0 };
    cfg.profile.ver_res = 466;
    if (!muse_lcd_bands_register(cfg, ROWS, (size_t)W * 2 * 32)) {
        printf("register failed\n");
        exit(1);
    }
}

/* TE's edges at their own times up to now (a 16.8 ms refresh, high 600 us of it from s_te_next). */
static int64_t s_te_next;
static bool s_te_live;   /* TE's edges follow the fake clock through every wait (fake_after_wait) */
static void te_catch_up(void);
void fake_after_wait(void)
{
    if (s_te_live) te_catch_up();
}
static void te_catch_up(void)
{
    int64_t now = fake_now_us;
    while (s_te_next + 600 <= now) {
        fake_now_us = s_te_next, fake_te_level = 1, on_te(NULL);
        fake_now_us = s_te_next + 600, fake_te_level = 0, on_te(NULL);
        s_te_next += 16800;
    }
    fake_now_us = now;
}


#if CONFIG_MUSE_VIDEO
/* "slowgroup": a call's video as window groups whose write is the fill's time, ~19 ms a group (rows 16-464 in 8
 * windows), and one in seven SLOWPCT % of that - the slow tail of a loaded call. */
static int64_t s_g_ns_row;
static int s_g_slow;
static void gfill(uint8_t *dst, int stride, int x, int y, int w, int rows, void *arg)
{
    (void)dst; (void)stride; (void)x; (void)y; (void)w; (void)arg;
    int64_t ns = s_g_ns_row * rows;
    if (s_g_slow) ns = ns * (getenv("SLOWPCT") ? atoi(getenv("SLOWPCT")) : 145) / 100;
    fake_now_us += ns / 1000;
    fake_after_wait();
}
#endif

int main(int argc, char **argv)
{
    s_band_lo = s_band;
    s_band_hi = s_band + sizeof s_band;
    const char *t = argc > 1 ? argv[1] : "";
    setup();
#if CONFIG_MUSE_VIDEO
    if (!strcmp(t, "slowgroup")) {
        muse_lcd_bands_set_te_phase(300, "host");
        s_te_on = true;
        s_te_live = true;
        s_te_next = fake_now_us;
        fake_now_us += 3 * 16800;
        te_catch_up();
        s_fixed_us = 160, s_ns_per_kb = 50000;   /* (the call's own measure: 160 + 50/KB) */
        static muse_board_win_t win[8];
        for (int i = 0; i < 8; i++) win[i] = (muse_board_win_t){ 0, (int16_t)(16 + 56 * i), 240, 56 };
        s_g_ns_row = (getenv("BASEUS") ? atoll(getenv("BASEUS")) : 19000) * 1000 / 448;   /* (~19 ms a group) */
        int frames = argc > 2 ? atoi(argv[2]) : 600, slow_n = 0;
        uint32_t met0 = s_te_win.torn, n0 = s_te_win.n;
        int64_t t_all = fake_now_us;
        for (int f = 0; f < frames; f++) {
            static uint32_t rs = 12345;
            rs = rs * 1103515245u + 12345u;
            s_g_slow = (rs >> 16) % 7 == 0;   /* (one in seven, at no particular phase) */
            slow_n += s_g_slow;
            windows_job_t j = { 0, 0, 8, win, gfill, NULL };
            send_windows(&j);
            wire_drain();
            rs = rs * 1103515245u + 12345u;
            fake_now_us += 4000 + (int64_t)((rs >> 16) % 17000);   /* (the next picture, at any phase) */
            te_catch_up();
        }
        int lines = 0;
        for (const char *q = fake_log; (q = strstr(q, "met: a window group, rows ")); q++) lines++;
        printf("slowgroup groups=%u met=%u slow=%d met_lines=%d held=%u\n", (unsigned)(s_te_win.n - n0),
               (unsigned)(s_te_win.torn - met0), slow_n, lines, (unsigned)s_te_win.held);
        printf("slowgroup_time ms=%lld\n", (long long)((fake_now_us - t_all) / 1000));
        printf("--log--\n%s", fake_log);
        return 0;
    }
#endif
    if (!strcmp(t, "vstale")) {
        /* A video frame ready past the chase's window, its task woken 14 ms late from every wait: it starts only
         * three refreshes on, and its slow write (37.3 ms) crosses the next scan. It counts as meeting it. */
        muse_lcd_bands_set_te_phase(300, "host");
        s_te_on = true;
        s_te_live = true;
        s_te_next = fake_now_us;
        fake_now_us += 3 * 16800;
        te_catch_up();
        int64_t f = s_te_next - 16800 + 300;   /* (the last scan's start) */
        fake_now_us = f + 10000;              /* ready 10 ms behind the scan at row 0 */
        te_catch_up();
        int64_t ready = fake_now_us;
        s_delay_extra_us = 14000;
        s_first_tx = 0;
        uint32_t met0 = s_te_video.torn, n0 = s_te_video.n;
        frame_job_t j = { 0, 0, W, 466, 32, slow_fill, NULL };
        send_frame(&j);
        wire_drain();
        s_delay_extra_us = 0;
        s_te_live = false;
        printf("vstale waited_refreshes=%lld frames=%u met=%u\n", (long long)((s_first_tx - ready) / 16800),
               (unsigned)(s_te_video.n - n0), (unsigned)(s_te_video.torn - met0));
        printf("--log--\n");
        return 0;
    }
    if (!strcmp(t, "vstart")) {
        /* A video frame whose first piece is ready far past its window waits for the next scan's (800 us behind it
         * at its first row); one whose task resumes 14 ms late from each wait goes from inside a window or by the
         * old hold, never at once outside it. */
        muse_lcd_bands_set_te_phase(300, "host");
        s_te_on = true;
        s_te_next = fake_now_us;
        fake_now_us += 3 * 16800;
        te_catch_up();
        int64_t f = s_te_next - 16800 + 300;   /* (the last scan's start: its fall, 600 after its rise, less the lead) */
        fake_now_us = f + 10000;              /* 10 ms behind the scan at row 0 */
        te_catch_up();
        s_first_tx = 0;
        frame_job_t j = { 0, 0, W, 466, 32, fill, NULL };
        send_frame(&j);
        wire_drain();
        printf("vwait behind_next=%lld\n", (long long)(s_first_tx - (f + 16800)));
        /* Each frame ready 10-14 ms behind the scan at row 0, past its window, with every sleep woken 14 ms late
         * and TE's edges going on through the waits: it goes inside a window or by the old hold, never outside. */
        s_te_live = true;
        s_delay_extra_us = 14000;
        s_late_sleeps = 0;
        int bad = 0;
        uint32_t met0 = s_te_video.torn;
        for (int i = 0; i < 20; i++) {
            int64_t fall, p, scan;
            te_now(&fall, &p, &scan);
            int64_t g = fall + p;
            while (g + p <= fake_now_us) g += p;   /* (the next scan's start after now) */
            fake_now_us = g + 10000 + i * 200;
            te_catch_up();
            s_first_tx = 0;
            send_frame(&j);
            wire_drain();
            te_now(&fall, &p, &scan);
            g = fall;
            while (g > s_first_tx) g -= p;
            while (g + p <= s_first_tx) g += p;
            int64_t b = s_first_tx - g;
            bad += b < 800 || b >= 3800;
        }
        s_delay_extra_us = 0;
        s_te_live = false;
        printf("vlate bad=%d met=%u late_sleeps=%d\n", bad, (unsigned)(s_te_video.torn - met0), s_late_sleeps);
        printf("--log--\n");
        return 0;
    }
    if (!strcmp(t, "slowcopy")) {
        /* LVGL gives a band up while a piece's copy, slow this once (the real memcpy, the sender preempted in it),
         * is in flight on the sender's thread: the buffer is handed back only after that copy's real end, the copy
         * holds the band's bytes (not LVGL's next drawing), and the piece isn't sent. */
        memset(s_band, 0x11, sizeof s_band);
        s_slow_lo = s_band;
        s_slow_hi = s_band + sizeof s_band;
        lvgl_flush();
        atomic_store(&s_threaded, 1);
        pthread_t sender;
        pthread_create(&sender, NULL, sender_thread, NULL);
        while (!atomic_load(&s_slow_in)) sched_yield();   /* the copy has started */
        band_give_up();                                    /* LVGL's give-up, with the copy in flight */
        atomic_store(&s_handback_seq, atomic_fetch_add(&s_seq, 1) + 1);
        lvgl_reuses_buffer();                              /* LVGL has its buffer back: it draws into it */
        pthread_join(sender, NULL);
        atomic_store(&s_threaded, 0);
        wire_drain();
        printf("slowcopy after_copy=%d copied=%d drawn=%d\n",
               atomic_load(&s_copy_end_seq) && atomic_load(&s_handback_seq) > atomic_load(&s_copy_end_seq),
               s_chunk[0][0] == 0x11 && s_chunk[0][W * 2 - 1] == 0x11, s_cp_drawn);
        printf("--log--\n");
        return 0;
    }
    if (!strcmp(t, "claimedcopy")) {
        /* LVGL's flush wait for a band times out after the sender claimed the copy of its first piece, before the
         * copy: LVGL waits for that copy before reusing its buffer, the piece isn't sent (the band is no longer
         * the latest), and nothing is read from the buffer after. */
        memset(s_band, 0x11, sizeof s_band);
        s_cp_armed = 1;
        lvgl_flush();
        send_step();
        wire_drain();
        printf("claimedcopy inflight=%d drawn=%d reused=%d copying=%d\n", s_cp_inflight, s_cp_drawn, s_cp_reused,
               (int)s_band_copying);
        printf("--log--\n");
        return 0;
    }
    if (!strcmp(t, "revoke")) {
        /* LVGL's flush wait for band A times out with A's last piece still out; A's done comes after that, before
         * LVGL queues B (B already armed): it ends nothing, and B ends with its own piece. */
        s_lose_piece = s_pieces_sent + 3;   /* (A's last of four pieces: its done held back) */
        lvgl_flush();
        send_step();
        int fr0 = s_flush_ready;
        lvgl_wait();                         /* FLUSH_WAIT_MS: LVGL gives A up */
        int fr1 = s_flush_ready;
        s_lose_piece = -1;
        s_lost = 0;
        wire_drain();                        /* A's late done */
        printf("revoke1 timeout_ready=%d late_ready=%d busy=%d\n", fr1 - fr0, s_flush_ready - fr1, (int)s_band_busy);
        int fr2 = s_flush_ready;
        lvgl_flush_rows(20);                 /* B */
        send_step();
        wire_drain();
        printf("revoke2 ready=%d busy=%d\n", s_flush_ready - fr2, (int)s_band_busy);
        printf("--log--\n");
        return 0;
    }
    if (!strcmp(t, "stale")) {
        /* LVGL gave band A up (its flush wait timed out) and queued B, one piece, while A's last piece was still on
         * the wire: A's late done must not end B, and B is done only once its own piece is. */
        lvgl_flush();
        send_step();                 /* A's pieces out; its last still in flight */
        int fr0 = s_flush_ready;
        lvgl_flush_rows(20);         /* B */
        int sent0 = s_pieces_sent;
        send_step();                 /* B: A's last done first, then B's piece */
        printf("stale1 busy=%d flush_ready=%d sent=%d\n", (int)s_band_busy, s_flush_ready - fr0, s_pieces_sent - sent0);
        wire_drain();
        printf("stale2 busy=%d flush_ready=%d\n", (int)s_band_busy, s_flush_ready - fr0);
        /* Both queued, A given up before it was taken: A's buffer isn't read, B goes. */
        lvgl_flush();
        lvgl_flush_rows(20);
        sent0 = s_pieces_sent;
        send_step();
        printf("stale3 sent=%d\n", s_pieces_sent - sent0);
        send_step();
        wire_drain();
        printf("stale4 sent=%d busy=%d\n", s_pieces_sent - sent0, (int)s_band_busy);
        printf("--log--\n");
        return 0;
    }
    if (!strcmp(t, "normal")) {
        for (int i = 0; i < 3; i++) {
            lvgl_flush();
            send_step();
            wire_drain();
            report("band", lvgl_wait());
        }
    } else if (!strcmp(t, "lost")) {
        s_lose_piece = 2;   /* the band's third piece never comes back */
        lvgl_flush();
        send_step();
        report("lost", lvgl_wait());
        s_lose_piece = -1;
        lvgl_flush();
        send_step();
        wire_drain();
        report("next", lvgl_wait());
    } else if (!strcmp(t, "late")) {
        s_lose_piece = 1;
        s_late_step = 1;     /* the lost done turns up after all, while piece_lost settles */
        lvgl_flush();
        send_step();
        lvgl_wait();
        printf("settle delivered=%d ended=%d out=%d\n", s_late_step == 2, s_late_ready, s_late_out);
        report("late", 0);
        s_lose_piece = -1;
        lvgl_flush();
        send_step();
        wire_drain();
        report("next", lvgl_wait());
    } else if (!strcmp(t, "failed_piece")) {
        s_fail_draw = 1;   /* the band's second piece fails to go out; the rest go, the last done comes */
        lvgl_flush();
        send_step();
        wire_drain();
        long w = lvgl_wait();
        printf("failed_piece faults=%u\n", (unsigned)fake_display_faults);
        report("failed", w);
    } else if (!strcmp(t, "stuck")) {
        /* The send task never takes the band (stuck in the driver). */
        lvgl_flush();
        report("stuck", lvgl_wait());
        int a = lvgl_flush();
        long w2 = lvgl_wait();
        uint32_t faults = fake_display_faults;
        int b = lvgl_flush();   /* the queue is full now */
        long w3 = lvgl_wait();
        printf("second=%d wait2=%ld third=%d wait3=%ld faults3=%u\n", a, w2, b, w3,
               (unsigned)(fake_display_faults - faults));
        report("after", 0);
    } else if (!strcmp(t, "vfail")) {
        /* A call's video: three frames, the second's transfer refused by the panel. The call's frame count (its end
         * line's) is the two that were written. */
        muse_lcd_bands_set_te_phase(300, "harness");
        s_te_on = true;
        frame_job_t j = { 0, 0, W, ROWS, 32, fill, NULL };
        uint32_t f0, m0, g0, gm0, f1, m1, g1, gm1;
        muse_lcd_bands_video_met(&f0, &m0, &g0, &gm0);
        for (int i = 0; i < 3; i++) {
            s_te_fall = fake_now_us - 3000, s_te_rise = s_te_fall - 600, s_te_period = 16840, s_te_blank = 600;
            if (i == 1) s_fail_tx = 1;
            send_frame(&j);
            wire_drain();
            fake_now_us += 20000;
        }
        muse_lcd_bands_video_met(&f1, &m1, &g1, &gm1);
        printf("vfail frames=%u\n", (unsigned)(f1 - f0));
    } else if (!strcmp(t, "frame")) {
        s_lose_piece = 1;
        frame_job_t j = { 0, 0, W, ROWS, 32, fill, NULL };
        send_frame(&j);
        report("frame", 0);
        s_lose_piece = -1;
        send_frame(&j);
        wire_drain();
        report("frame2", 0);
    }
    printf("--log--\n%s", fake_log);
    return 0;
}
