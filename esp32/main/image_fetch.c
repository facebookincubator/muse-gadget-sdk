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

#include "image_fetch.h"
#include "vm_file_path.h"
#include "led_status.h"
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
#include "epd_panel.h"
#endif
#include "noise_control.h"
#include "sdkconfig.h"
#if CONFIG_HOMEHUB_DAILY_WAKE
#include "daily_wake.h"
#endif

#if CONFIG_HOMEHUB_DISPLAY_COMMANDS

#include <ctype.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "noise_tunnel_internal.h"

// A BLE-only gadget has no network of its own: only files from the VM, over
// the device session; a URL is refused, and the HTTP client stays out of the
// image (esp32/AGENTS.md, BLE only).
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
#define IMAGE_FETCH_HTTP 0
#else
#define IMAGE_FETCH_HTTP 1
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
// The P4's ROM has no TJpgDec; it decodes with the JPEG peripheral instead.
#define JPEG_PERIPHERAL (CONFIG_SOC_JPEG_DECODE_SUPPORTED && !CONFIG_ESP_ROM_HAS_JPEG_DECODE)
#if JPEG_PERIPHERAL
#include "driver/jpeg_decode.h"
#else
#include "rom/tjpgd.h"   /* the ROM's decoder: the only global jd_* an image links (cmake/rom_tjpgd.cmake) */
#endif
#if CONFIG_MUSE_GADGET_BLE_SESSION
#include "mg_ble.h"
#endif

static const char *TAG = "link.image";

// Task stacks: for a file from the VM, and for a URL, whose TLS handshake
// runs on it.
#define FETCH_STACK_BYTES   6144
#define FETCH_TLS_STACK     8192
// Free byte-addressable RAM a URL's download needs before it may start, beyond
// its stack: the decoder pool, HTTP client and socket buffers, and mbedTLS's
// 16 KB receive and 4 KB send record buffers plus handshake scratch. The
// receive buffer needs one contiguous block, so without PSRAM it rarely fits
// next to the Noise session.
#if CONFIG_HOMEHUB_LED_BACKEND_MUSE && CONFIG_SPIRAM && CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC
// On boards with the full UI, mbedTLS allocates from PSRAM, so HTTPS only adds a little
// socket state and needs no large internal block. The display backends keep
// the sizes they were tuned with.
#define FETCH_TLS_BYTES     (8 * 1024)
#define FETCH_TLS_BLOCK     1
#else
#define FETCH_TLS_BYTES     (26 * 1024)
#define FETCH_TLS_BLOCK     (17 * 1024)
#endif
// Left for Wi-Fi, lwIP and the Noise session: never start a download that
// would go below it, and abort one if free RAM drops under the floor.
#define FETCH_RESERVE_BYTES (4 * 1024)
#define FETCH_FLOOR_BYTES   (3 * 1024)
// Per socket operation, and for the whole download: a server that trickles
// bytes never trips the first, and would otherwise hold the task, its
// buffers and the busy flag indefinitely.
#define FETCH_TIMEOUT_MS    10000
#define FETCH_DEADLINE_MS   60000
#define FETCH_MAX_REDIRECTS 3
// A file from the VM is read in Range requests of at most
// noise_ctrl_req_max_body() bytes into one buffer, each sent once the last is
// drawn: the daemon may send a reply in one frame, which must fit the session's
// receive buffers, and the session can't be paused while a slow screen catches
// up. The buffer goes in PSRAM where there is some.
#if CONFIG_SPIRAM
#define VM_CAPS             (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
#define VM_CAPS             MALLOC_CAP_8BIT
#endif
#define VM_POLL_MS          20
#define VM_PATH_PREFIX      "/fs/raw/"
// Smaller ranges cost round trips: only shrink without PSRAM when the maximum
// will not fit, and refuse rather than going below this.
#define VM_MIN_CHUNK        (2 * 1024)
// Leave room for the range allocation's heap header, alignment and optional
// poisoning canaries; otherwise a range sized to all available bytes fails
// the post-allocation check by its own allocator overhead.
#define VM_CHUNK_ALLOC_BYTES 32
// The GET verb, Range header and separators in noise_ctrl_req_open's copy,
// beyond the path. Enough for two unsigned 32-bit offsets in the header.
#define VM_REQUEST_BYTES    64
// Raw RGB565 is read and drawn this many rows at a time.
#define RAW_ROWS            4
#if !JPEG_PERIPHERAL
// Work pool for the ROM JPEG decoder, the size its documentation asks for.
#define JPEG_POOL_BYTES     3100
// Largest block the decoder emits: a 16x16 MCU.
#define JPEG_MCU_PIXELS     (16 * 16)
#else
// The JPEG peripheral decodes a whole file at once, from PSRAM.
#define JPEG_MAX_BYTES      (4 * 1024 * 1024)
#define JPEG_FIRST_BYTES    (64 * 1024)
// Rows drawn per call, within led_status_draw_rect's limit.
#define JPEG_BAND_ROWS      16
#endif

typedef struct {
    char *url;  // or, for a file from the VM, the request path
    bool vm;
    int row;
    int gray_levels;
    bool gray_started;
    image_fetch_done_cb done;
    void *user;
    esp_http_client_handle_t http;
    int width, height;
    int64_t deadline_us;
    // A file from the VM: the buffer for one range, what is in it, and where
    // the next range starts.
    uint8_t *body;
    size_t chunk, body_len, body_pos;
    size_t next_offset;
    // Two bytes read to sniff the format, handed back to the first read.
    uint8_t peek[2];
    size_t peek_len;
    size_t bytes;
    bool eof;
    bool low_memory;
    bool timed_out;
    bool left_https;   // a redirect went somewhere other than https
    // JPEG output placement and one MCU converted for the panel.
    int x0, y0;
#if !JPEG_PERIPHERAL
    uint16_t mcu[JPEG_MCU_PIXELS];
#else
    char err[48];
#endif
} fetch_t;

// Boards with the full UI also take IMAGE_FETCH_CENTRE, which centres a JPEG down the
// screen and starts raw data at the top. The display backends don't.
#if CONFIG_HOMEHUB_LED_BACKEND_MUSE
#define CENTRED(f) ((f)->row == IMAGE_FETCH_CENTRE)
#define MIN_ROW    IMAGE_FETCH_CENTRE
#else
#define CENTRED(f) false
#define MIN_ROW    0
#endif
// The row raw data starts at, and the top of the space a JPEG must fit.
#define TOP_ROW(f) (CENTRED(f) ? 0 : (f)->row)

static atomic_bool s_busy;
#if CONFIG_MUSE_AVATAR_SYNC
bool image_fetch_busy(void) { return atomic_load(&s_busy); }
#endif
// Bands downloads have drawn, ever: see image_fetch_drawn().
static atomic_uint s_bands_drawn;

static bool draw_rect(fetch_t *f, int x, int y, int w, int h, const uint16_t *pixels) {
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
    if (f->gray_levels && !f->gray_started) {
        led_status_draw_gray_begin();
        f->gray_started = true;
    }
#else
    (void)f;
#endif
    if (!led_status_draw_rect(x, y, w, h, pixels)) return false;
    atomic_fetch_add(&s_bands_drawn, 1);
    return true;
}

// Byte-addressable internal RAM. MALLOC_CAP_INTERNAL alone also counts
// IRAM that only takes 32-bit accesses, which malloc() never hands out.
#define BYTE_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

static size_t internal_free(void) {
    return heap_caps_get_free_size(BYTE_CAPS);
}

static void log_memory(const char *stage) {
    ESP_LOGI(TAG, "%s: int=%uK/%uK min=%uK dma=%uK/%uK min=%uK", stage,
             (unsigned)(internal_free() / 1024),
             (unsigned)(heap_caps_get_largest_free_block(BYTE_CAPS) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(BYTE_CAPS) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_DMA) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_DMA) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_DMA) / 1024));
}

// Bound the next socket operation by the time left. False once it is up,
// when the next operation is left 1 ms so that a call in progress returns.
#if IMAGE_FETCH_HTTP
static bool within_deadline(fetch_t *f) {
    int64_t left_ms = (f->deadline_us - esp_timer_get_time()) / 1000;
    if (left_ms <= 0) {
        f->timed_out = true;
        esp_http_client_set_timeout_ms(f->http, 1);
        return false;
    }
    esp_http_client_set_timeout_ms(f->http,
                                   left_ms < FETCH_TIMEOUT_MS ? (int)left_ms : FETCH_TIMEOUT_MS);
    return true;
}
#endif

static int vm_read(fetch_t *f, uint8_t *buf, size_t len);

// Read up to `len` bytes, waiting for all of them unless the body ends.
// Returns the count read, or -1 on a network error, low memory or timeout.
static int fetch_read(fetch_t *f, uint8_t *buf, size_t len) {
    size_t have = 0;
    while (have < len && f->peek_len) {
        buf[have++] = f->peek[0];
        f->peek[0] = f->peek[1];
        f->peek_len--;
    }
    if (f->vm) {
        int n = vm_read(f, buf + have, len - have);
        return n < 0 ? -1 : (int)have + n;
    }
#if IMAGE_FETCH_HTTP
    while (have < len && !f->eof) {
        if (internal_free() < FETCH_FLOOR_BYTES) {
            f->low_memory = true;
            return -1;
        }
        if (!within_deadline(f)) return -1;
        int n = esp_http_client_read(f->http, (char *)buf + have, (int)(len - have));
        if (n < 0) return -1;
        if (n == 0) {
            if (esp_http_client_is_complete_data_received(f->http)) f->eof = true;
            else return -1;
        }
        have += (size_t)n;
        f->bytes += (size_t)n;
    }
#endif
    return (int)have;
}

// ---- Raw RGB565 --------------------------------------------------------------

static const char *draw_raw(fetch_t *f, int *rows_drawn) {
    const size_t row_bytes = (size_t)f->width * sizeof(uint16_t);
    uint8_t *buf = malloc(RAW_ROWS * row_bytes);
    if (!buf) return "out of memory";
    const char *err = NULL;
    int y = TOP_ROW(f);
    for (;;) {
        int n = fetch_read(f, buf, RAW_ROWS * row_bytes);
        if (n < 0) {
            err = f->low_memory ? "memory ran low" : "download failed";
            break;
        }
        if (n % row_bytes != 0) {
            err = "raw data must be whole rows of RGB565, high byte first";
            break;
        }
        int rows = n / (int)row_bytes;
        if (y + rows > f->height) {
            err = "image runs past the last row";
            break;
        }
        if (rows && !draw_rect(f, 0, y, f->width, rows, (const uint16_t *)buf)) {
            err = "display write failed";
            break;
        }
        y += rows;
        if (rows < RAW_ROWS) break;
    }
    free(buf);
    *rows_drawn = y - TOP_ROW(f);
    return err;
}

// ---- JPEG --------------------------------------------------------------------

#if !JPEG_PERIPHERAL

static UINT jpeg_in(JDEC *jd, BYTE *buf, UINT len) {
    fetch_t *f = jd->device;
    if (buf) {
        int n = fetch_read(f, buf, len);
        return n < 0 ? 0 : (UINT)n;
    }
    // Skip: read into the MCU buffer, which is free between output calls.
    UINT skipped = 0;
    while (skipped < len) {
        UINT chunk = len - skipped;
        if (chunk > sizeof(f->mcu)) chunk = sizeof(f->mcu);
        int n = fetch_read(f, (uint8_t *)f->mcu, chunk);
        if (n <= 0) break;
        skipped += (UINT)n;
    }
    return skipped;
}

static UINT jpeg_out(JDEC *jd, void *bitmap, JRECT *rect) {
    fetch_t *f = jd->device;
    int w = rect->right - rect->left + 1;
    int h = rect->bottom - rect->top + 1;
    const uint8_t *rgb = bitmap;
    if (w <= 0 || h <= 0 || w * h > JPEG_MCU_PIXELS) return 0;
    for (int i = 0; i < w * h; i++, rgb += 3) {
        uint16_t px = ((rgb[0] & 0xF8) << 8) | ((rgb[1] & 0xFC) << 3) | (rgb[2] >> 3);
        f->mcu[i] = (uint16_t)((px >> 8) | (px << 8));
    }
    return draw_rect(f, f->x0 + rect->left, f->y0 + rect->top, w, h, f->mcu);
}

static const char *draw_jpeg(fetch_t *f, int *out_w, int *out_h, int *out_scale) {
    void *pool = malloc(JPEG_POOL_BYTES);
    if (!pool) return "out of memory";
    const char *err = NULL;
    // The ROM decoder doesn't clear this, and a JPEG with no SOF0 would
    // otherwise decode with whatever MCU size was on the stack.
    JDEC jd = {0};
    JRESULT rc = jd_prepare(&jd, jpeg_in, pool, JPEG_POOL_BYTES, f);
    if (rc == JDR_OK) {
        // Shrink by the smallest power of two that fits below `row`.
        int avail = f->height - TOP_ROW(f);
        uint8_t scale = 0;
        while (scale < 3 && ((int)(jd.width >> scale) > f->width
                             || (int)(jd.height >> scale) > avail)) {
            scale++;
        }
        int w = (int)(jd.width >> scale), h = (int)(jd.height >> scale);
        *out_w = w;
        *out_h = h;
        *out_scale = 1 << scale;
        if (w > f->width || h > avail) {
            err = "JPEG is too large even at 1/8 scale";
        } else {
            f->x0 = (f->width - w) / 2;
            f->y0 = CENTRED(f) ? (f->height - h) / 2 : f->row;
            rc = jd_decomp(&jd, jpeg_out, scale);
        }
    }
    if (!err && rc != JDR_OK) {
        err = f->low_memory ? "memory ran low"
            : rc == JDR_INP ? "download failed"
            : rc == JDR_INTR ? "display write failed"
            : rc == JDR_FMT3 ? "unsupported JPEG: use baseline, not progressive"
            : "not a valid JPEG";
    }
    free(pool);
    return err;
}

#else

// The whole body, in PSRAM.
static const char *read_jpeg(fetch_t *f, uint8_t **out, size_t *out_len) {
    // A file from the VM has no length up front, and its last range is still
    // in f->body once eof is set.
    int64_t total = f->vm ? -1 : esp_http_client_get_content_length(f->http);
    if (total > JPEG_MAX_BYTES) return "JPEG is too large to download";
    size_t cap = total > 0 ? (size_t)total : JPEG_FIRST_BYTES, len = 0;
    uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    const char *err = buf ? NULL : "out of memory";
    while (!err && !(f->eof && f->body_pos == f->body_len)
           && (total <= 0 || len < (size_t)total)) {
        if (len == cap && cap == JPEG_MAX_BYTES) {
            uint8_t probe;
            int n = fetch_read(f, &probe, 1);
            if (n < 0) err = f->low_memory ? "memory ran low" : "download failed";
            else if (n > 0) err = "JPEG is too large to download";
            break;
        }
        if (len == cap) {
            size_t bigger_cap = cap * 2 < JPEG_MAX_BYTES ? cap * 2 : JPEG_MAX_BYTES;
            uint8_t *bigger = heap_caps_realloc(buf, bigger_cap, MALLOC_CAP_SPIRAM);
            if (!bigger) {
                err = "out of memory";
                break;
            }
            buf = bigger;
            cap = bigger_cap;
        }
        int n = fetch_read(f, buf + len, cap - len);
        if (n < 0) {
            err = f->low_memory ? "memory ran low" : "download failed";
            break;
        }
        len += (size_t)n;
    }
    if (!err && total > 0 && len < (size_t)total) err = "download failed";
    if (err && strcmp(err, "out of memory") == 0) f->low_memory = true;
    if (err) {
        free(buf);
        return err;
    }
    *out = buf;
    *out_len = len;
    return NULL;
}

// Checks every header segment up to the scan, because the IDF 6.0.1 driver
// indexes its tables with the file's table numbers and counts unchecked. Only
// segments the driver reads or skips by their length pass, so that both walk
// the same bytes. It also widens the frame size to whole MCUs: the size the
// peripheral writes out, and width x height must divide by 8 for it.
static const char *jpeg_frame(uint8_t *p, size_t len, int *w, int *h, int *stride,
                              int *rows, bool *grey) {
    const char *bad = "not a valid JPEG";
    int tables = 0;
    bool frame = false;
    size_t i = 2;
    while (i + 4 <= len && p[i] == 0xFF) {
        uint8_t m = p[i + 1];
        if (m == 0xFF) {
            i++;
            continue;
        }
        size_t seg = (size_t)p[i + 2] << 8 | p[i + 3];
        if (seg < 2 || i + 2 + seg > len) return bad;
        uint8_t *at = p + i + 4, *end = p + i + 2 + seg;
        if (m == 0xDB) {   // quantisation tables, at most 4
            while (at < end) {
                size_t n = 1 + 64 * ((*at >> 4) ? 2 : 1);
                if ((*at >> 4) > 1 || (*at & 15) > 3 || ++tables > 4 || (size_t)(end - at) < n) return bad;
                at += n;
            }
        } else if (m == 0xC4) {   // Huffman tables: DC or AC, number 0 or 1
            while (at < end) {
                if (end - at < 17 || (*at >> 4) > 1 || (*at & 15) > 1) return bad;
                size_t n = 0;
                for (int k = 1; k <= 16; k++) n += at[k];
                if (n > ((*at >> 4) ? 162u : 12u) || (size_t)(end - at) < 17 + n) return bad;
                at += 17 + n;
            }
        } else if (m == 0xC0) {   // baseline frame
            if (frame || seg < 11) return bad;
            int nf = at[5], hv = at[7];
            if ((nf != 1 && nf != 3) || seg != 8 + 3 * (size_t)nf || at[0] != 8) return bad;
            for (int k = 0; k < nf; k++) {
                if (at[8 + 3 * k] > 3) return bad;
            }
            frame = true;
            *h = at[1] << 8 | at[2];
            *w = at[3] << 8 | at[4];
            *grey = nf == 1;
            if (!*w || !*h) return bad;
            bool chroma_full = nf == 1 || (at[10] == 0x11 && at[13] == 0x11);
            if (!chroma_full || (nf == 1 ? hv != 0x11 : hv != 0x11 && hv != 0x21 && hv != 0x22)) {
                return "unsupported JPEG: use 4:4:4, 4:2:2 or 4:2:0 sampling";
            }
            int mw = (hv >> 4) * 8, mh = (hv & 15) * 8;
            *stride = (*w + mw - 1) / mw * mw;
            *rows = (*h + mh - 1) / mh * mh;
            at[1] = *rows >> 8;
            at[2] = *rows & 0xFF;
            at[3] = *stride >> 8;
            at[4] = *stride & 0xFF;
        } else if (m == 0xC2) {
            return "unsupported JPEG: use baseline, not progressive";
        } else if (m == 0xDD) {   // restart interval
            if (seg != 4) return bad;
        } else if (m == 0xDA) {   // start of scan: DC and AC tables 0 or 1
            if (!frame || !tables || seg < 8) return bad;
            int ns = at[0];
            if (ns < 1 || ns > 3 || seg != 6 + 2 * (size_t)ns) return bad;
            for (int k = 0; k < ns; k++) {
                if ((at[2 + 2 * k] >> 4) > 1 || (at[2 + 2 * k] & 15) > 1) return bad;
            }
            return NULL;
        } else if ((m & 0xF0) != 0xE0 && m != 0xFE) {
            return bad;   // the driver skips only APPn and COM by their length
        }
        i += 2 + seg;
    }
    return bad;
}

// The mean of the s x s block at (x, y), as RGB565.
static uint16_t jpeg_block(const uint8_t *px, int stride, bool grey, int x, int y, int s) {
    uint32_t r = 0, g = 0, b = 0;
    for (int dy = 0; dy < s; dy++) {
        for (int dx = 0; dx < s; dx++) {
            size_t at = (size_t)(y + dy) * stride + x + dx;
            if (grey) {
                r += px[at] >> 3;
                g += px[at] >> 2;
                b += px[at] >> 3;
            } else {
                uint16_t v = px[2 * at] << 8 | px[2 * at + 1];
                r += v >> 11;
                g += (v >> 5) & 63;
                b += v & 31;
            }
        }
    }
    int n = s * s;
    return (uint16_t)((r / n) << 11 | (g / n) << 5 | (b / n));
}

static const char *draw_jpeg(fetch_t *f, int *out_w, int *out_h, int *out_scale) {
    uint8_t *in = NULL, *px = NULL, *band = NULL;
    size_t in_len = 0;
    jpeg_decoder_handle_t dec = NULL;
    const char *err = read_jpeg(f, &in, &in_len);
    int w = 0, h = 0, stride = 0, rows = 0;
    bool grey = false;
    if (!err) err = jpeg_frame(in, in_len, &w, &h, &stride, &rows, &grey);
    // Shrink by the smallest power of two that fits below `row`.
    int avail = f->height - TOP_ROW(f), scale = 0;
    if (!err) {
        while (scale < 3 && ((w >> scale) > f->width || (h >> scale) > avail)) scale++;
        *out_w = w >> scale;
        *out_h = h >> scale;
        *out_scale = 1 << scale;
        if (*out_w > f->width || *out_h > avail) err = "JPEG is too large even at 1/8 scale";
    }
    if (!err) {
        const jpeg_decode_engine_cfg_t eng = { .timeout_ms = 1000 };
        const jpeg_decode_memory_alloc_cfg_t mem = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
        size_t px_cap = 0;
        px = jpeg_alloc_decoder_mem((size_t)stride * rows * (grey ? 1 : 2), &mem, &px_cap);
        band = malloc((size_t)*out_w * JPEG_BAND_ROWS * sizeof(uint16_t));
        esp_err_t e = px && band ? jpeg_new_decoder_engine(&eng, &dec) : ESP_ERR_NO_MEM;
        if (e != ESP_OK) {
            f->low_memory = e == ESP_ERR_NO_MEM;
            snprintf(f->err, sizeof(f->err), "JPEG decoder: %s", esp_err_to_name(e));
            err = f->low_memory ? "out of memory" : f->err;
        } else {
            const jpeg_decode_cfg_t cfg = {
                .output_format = grey ? JPEG_DECODE_OUT_FORMAT_GRAY : JPEG_DECODE_OUT_FORMAT_RGB565,
                .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_RGB,   /* high byte first */
                .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
            };
            uint32_t got = 0;
            e = jpeg_decoder_process(dec, &cfg, in, in_len, px, px_cap, &got);
            if (e == ESP_ERR_NO_MEM) {
                f->low_memory = true;
                err = "out of memory";
            } else if (e == ESP_ERR_TIMEOUT) {
                err = "JPEG decode timed out";
            } else if (e != ESP_OK || got != (uint32_t)stride * rows * (grey ? 1 : 2)) {
                err = "not a valid JPEG";
            }
        }
    }
    free(in);
    if (!err) {
        int s = 1 << scale;
        f->x0 = (f->width - *out_w) / 2;
        f->y0 = CENTRED(f) ? (f->height - *out_h) / 2 : f->row;
        for (int y = 0; y < *out_h && !err; y += JPEG_BAND_ROWS) {
            int n = *out_h - y < JPEG_BAND_ROWS ? *out_h - y : JPEG_BAND_ROWS;
            uint8_t *o = band;
            for (int r = 0; r < n; r++) {
                for (int x = 0; x < *out_w; x++, o += 2) {
                    uint16_t v = jpeg_block(px, stride, grey, x * s, (y + r) * s, s);
                    o[0] = v >> 8;
                    o[1] = v & 0xFF;
                }
            }
            if (!draw_rect(f, f->x0, f->y0 + y, *out_w, n, (const uint16_t *)band)) {
                err = "display write failed";
            }
        }
    }
    if (dec) jpeg_del_decoder_engine(dec);
    free(px);
    free(band);
    return err;
}

#endif

// ---- File from the VM --------------------------------------------------------

// The reply to the one GET /fs/raw in flight, written into the download's
// buffer on the Noise session task. Frames of an earlier request, cancelled
// or timed out, carry an older generation and are dropped, so the download
// task never waits on them and they never touch the buffer.
static struct {
    SemaphoreHandle_t lock;
    uint32_t gen;
    uint8_t *buf;        // set only while a request is in flight
    size_t cap, len;
    int status;          // HTTP status, or a noise_ctrl_req_cb failure below 0
    bool done;
    bool complete;       // the whole body arrived
    bool too_large;      // more than was asked for
} s_vm;

// How one request for a range ended.
typedef struct {
    size_t len;
    int status;
    bool complete, too_large, not_sent;
} vm_reply_t;

static void vm_on_frame(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    xSemaphoreTake(s_vm.lock, portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx == s_vm.gen && !s_vm.done) {
        if (status) s_vm.status = status;
        // Only a 206's body is the range, or a 200's the whole file.
        bool ok = true;
        if (len && (s_vm.status == 200 || s_vm.status == 206)) {
            if (len > s_vm.cap - s_vm.len) {
                s_vm.too_large = true;
                ok = false;
            } else {
                memcpy(s_vm.buf + s_vm.len, data, len);
                s_vm.len += len;
            }
        }
        s_vm.complete = end && status >= 0 && ok;
        s_vm.done = end || status < 0 || !ok;
    }
    xSemaphoreGive(s_vm.lock);
}

static bool vm_done(void) {
    xSemaphoreTake(s_vm.lock, portMAX_DELAY);
    bool done = s_vm.done;
    xSemaphoreGive(s_vm.lock);
    return done;
}

// GETs the next f->chunk bytes into f->body and waits for the whole reply or
// the deadline.
static void vm_get_range(fetch_t *f, vm_reply_t *out) {
    memset(out, 0, sizeof(*out));
    char range[48];
    snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)f->next_offset,
             (unsigned)(f->next_offset + f->chunk - 1));
    const char *headers[] = {"Range", range, NULL};
    xSemaphoreTake(s_vm.lock, portMAX_DELAY);
    uint32_t token = ++s_vm.gen;
    s_vm.buf = f->body;
    s_vm.cap = f->chunk;
    s_vm.len = 0;
    s_vm.status = 0;
    s_vm.done = s_vm.complete = s_vm.too_large = false;
    xSemaphoreGive(s_vm.lock);

#if CONFIG_MUSE_GADGET_BLE_SESSION
    // Over the device session the file comes through the phone's BLE link:
    // the gadget's own activity (link modes' active), so each range
    // arrives at the short interval, not the ready mode's 30 ms (a
    // 47 KB picture took 13 s at ready).
    mg_ble_link_action("VM file download");
#endif
    int64_t id = noise_ctrl_req_open("GET", f->url, headers, true, vm_on_frame,
                                     (void *)(uintptr_t)token);
    while (id && !vm_done()) {
        if (esp_timer_get_time() >= f->deadline_us) {
            f->timed_out = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(VM_POLL_MS));
    }

    xSemaphoreTake(s_vm.lock, portMAX_DELAY);
    s_vm.gen++;  // drop anything still to come for this request
    s_vm.buf = NULL;
    out->len = s_vm.len;
    out->status = s_vm.status;
    out->complete = s_vm.complete;
    out->too_large = s_vm.too_large;
    xSemaphoreGive(s_vm.lock);
    out->not_sent = !id;
    if (id && !out->complete) noise_ctrl_req_cancel(id);
}

// Reads the next range into f->body. False if it can't.
static bool vm_next_range(fetch_t *f, vm_reply_t *out) {
    f->body_len = f->body_pos = 0;
    vm_get_range(f, out);
    if (!out->complete) return false;
    if (out->status == 416) {
        // Starts at the end: an empty file, or the last range was full.
        f->eof = true;
        return true;
    }
    // A daemon ignoring Range sends the whole file, fine if it fits.
    if (out->status != 206 && !(out->status == 200 && f->next_offset == 0)) return false;
    f->body_len = out->len;
    f->next_offset += out->len;
    f->bytes += out->len;
    if (out->status == 200 || out->len < f->chunk) f->eof = true;
    return true;
}

// fetch_read for a file from the VM: from the buffer, refilled a range at a
// time. Returns the count read, or -1 if a range can't be had.
static int vm_read(fetch_t *f, uint8_t *buf, size_t len) {
    size_t have = 0;
    while (have < len) {
        if (f->body_pos == f->body_len) {
            if (f->eof) break;
            vm_reply_t r;
            if (!vm_next_range(f, &r)) {
                ESP_LOGW(TAG, "%s at %u: status %d, %u bytes%s", f->url,
                         (unsigned)f->next_offset, r.status, (unsigned)r.len,
                         r.complete ? "" : ", incomplete");
                return -1;
            }
            continue;
        }
        size_t n = f->body_len - f->body_pos;
        if (n > len - have) n = len - have;
        memcpy(buf + have, f->body + f->body_pos, n);
        f->body_pos += n;
        have += n;
    }
    return (int)have;
}

// Reads the first range, ready to read the file. False with result->message
// set if it can't.
static bool vm_open(fetch_t *f, image_fetch_result_t *result, char *msg, size_t msg_len) {
    ESP_LOGI(TAG, "GET %s, %u bytes at a time", f->url, (unsigned)f->chunk);
    vm_reply_t r;
    if (vm_next_range(f, &r)) return true;
    if (r.not_sent) {
        result->message = "could not send the request to the VM";
    } else if (f->timed_out) {
        result->message = "download timed out";
    } else if (r.too_large) {
        result->message = "the VM ignored Range and sent the whole file";
    } else if (r.status == NOISE_CTRL_REQ_TOO_LARGE) {
        result->message = "the VM sent a frame too large for this board";
    } else if (r.status < 0) {
        result->message = "the VM connection dropped";
    } else {
        snprintf(msg, msg_len, "VM answered HTTP %d", r.status);
        result->message = msg;
    }
    return false;
}

// ---- Task --------------------------------------------------------------------

#if IMAGE_FETCH_HTTP
// esp_http_client_read keeps reading until it has all it was asked for, so a
// server trickling bytes holds a single call far past the deadline. It
// raises an event after each socket read, which re-clamps the next one.
static esp_err_t on_http_event(esp_http_client_event_t *evt) {
    fetch_t *f = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA || evt->event_id == HTTP_EVENT_ON_HEADER) {
        within_deadline(f);
    }
    return ESP_OK;
}

// Is the client's current URL still https? A URL is fetched over HTTPS only,
// through every redirect: never in cleartext.
static bool still_https(fetch_t *f) {
    // get_url truncates; the scheme is all that is needed.
    char url[16];
    if (esp_http_client_get_url(f->http, url, sizeof(url)) != ESP_OK) return false;
    return strncasecmp(url, "https://", 8) == 0;
}

static esp_err_t open_following_redirects(fetch_t *f, int *status) {
    for (int i = 0;; i++) {
        if (!within_deadline(f)) return ESP_ERR_TIMEOUT;
        esp_err_t err = esp_http_client_open(f->http, 0);
        if (err != ESP_OK) return err;
        esp_http_client_fetch_headers(f->http);
        *status = esp_http_client_get_status_code(f->http);
        bool redirect = *status == 301 || *status == 302 || *status == 303
                     || *status == 307 || *status == 308;
        if (!redirect || i == FETCH_MAX_REDIRECTS) return ESP_OK;
        err = esp_http_client_set_redirection(f->http);
        esp_http_client_close(f->http);
#ifdef ESP_ERR_HTTP_REDIRECT_DOWNGRADE
        // ESP-IDF's own check (v6.0.3) refuses it before following it.
        if (err == ESP_ERR_HTTP_REDIRECT_DOWNGRADE) f->left_https = true;
#endif
        if (err != ESP_OK) return err;
        if (!still_https(f)) {
            f->left_https = true;
            return ESP_FAIL;
        }
    }
}

// Opens the URL, following redirects, ready to read the body. False with
// result->message set if it can't.
static bool http_open(fetch_t *f, image_fetch_result_t *result, char *msg, size_t msg_len) {
    esp_http_client_config_t cfg = {
        .url = f->url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = FETCH_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
        .disable_auto_redirect = true,
        .event_handler = on_http_event,
        .user_data = f,
    };
    f->http = esp_http_client_init(&cfg);
    int status = 0;
    esp_err_t err = f->http ? open_following_redirects(f, &status) : ESP_ERR_NO_MEM;
    log_memory("image download connected");
    if (f->left_https) {
        result->message = "redirect left https";
    } else if (f->timed_out) {
        result->message = "download timed out";
    } else if (err != ESP_OK) {
        snprintf(msg, msg_len, "could not connect: %s", esp_err_to_name(err));
        result->message = msg;
    } else if (status != 200) {
        snprintf(msg, msg_len, "server answered HTTP %d", status);
        result->message = msg;
    } else {
        return true;
    }
    return false;
}
#endif  // IMAGE_FETCH_HTTP

static void fetch_task(void *arg) {
    fetch_t *f = arg;
    int64_t start = esp_timer_get_time();
    f->deadline_us = start + FETCH_DEADLINE_MS * 1000LL;
    image_fetch_result_t result = { .code = "download_failed" };
    log_memory("image download start");

    char msg[64];
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
    bool reserved = epd420_begin_image();
    if (!reserved) {
        result.code = "busy";
        result.message = "the e-paper is refreshing; retry when it finishes";
    }
#endif
#if IMAGE_FETCH_HTTP
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
    bool opened = reserved && (f->vm ? vm_open(f, &result, msg, sizeof(msg)) :
                                       http_open(f, &result, msg, sizeof(msg)));
#else
    bool opened = f->vm ? vm_open(f, &result, msg, sizeof(msg)) : http_open(f, &result, msg, sizeof(msg));
#endif
#else
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
    bool opened = reserved && vm_open(f, &result, msg, sizeof(msg));
#else
    bool opened = vm_open(f, &result, msg, sizeof(msg));   // start() refuses a URL
#endif
#endif
    if (opened) {
        int n = fetch_read(f, f->peek, sizeof(f->peek));
        f->peek_len = n > 0 ? (size_t)n : 0;
        const char *fail;
        if (f->peek_len == 2 && f->peek[0] == 0xFF && f->peek[1] == 0xD8) {
            result.format = "jpeg";
            fail = draw_jpeg(f, &result.width, &result.height, &result.scale);
        } else {
            int rows = 0;
            result.format = "rgb565";
            result.width = f->width;
            result.scale = 1;
            fail = draw_raw(f, &rows);
            result.height = rows;
        }
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
        if (f->gray_levels) {
            if (fail) {
                if (f->gray_started) led_status_show_animation();
            } else if (!led_status_draw_gray_done(f->gray_levels)) {
                led_status_show_animation();
                result.code = "display_failed";
                fail = "grayscale refresh failed";
            }
        } else
#endif
        {
#if !CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
            // Show what arrived, even if the download broke off. A refresh that
            // fails (e-paper) brings the status back, and says so if nothing
            // else failed first.
            if (!led_status_draw_done()) {
                led_status_show_animation();
                if (!fail) {
                    result.code = "display_failed";
                    fail = "refresh failed";
                }
            }
#endif
        }
#if CONFIG_HOMEHUB_DAILY_WAKE
        // Only a whole image the panel really shows ends the daily wake's
        // wait: rows from a download that broke off don't (Muse retries). A
        // failed refresh is reported above; one the status screen took over
        // is reported here, so Muse retries that too.
        int shown = led_status_take_shown(!fail);   // marks a whole image's draw itself (daily_wake_drawn)
        if (shown > 0 && fail) {
            // A download that broke off, its rows now on the panel over the
            // last image: that image is gone, so the wake waits for another.
            daily_wake_image_gone();
        } else if (shown == 0 && !fail && result.height > 0) {
            // Rows were drawn but the image didn't stay: the status screen
            // took the panel during the download or the refresh.
            result.code = "display_failed";
            fail = "image replaced before it showed";
        }
#endif
        if (fail && f->timed_out) fail = "download timed out";
        if (fail) {
            result.message = fail;
            if (f->low_memory) result.code = "out_of_memory";
            else if (!f->timed_out && strcmp(result.code, "download_failed") == 0
                     && strcmp(fail, "download failed") != 0) {
                result.code = "invalid_image";
            }
        } else {
            result.ok = true;
            result.code = NULL;
        }
    }
#if IMAGE_FETCH_HTTP
    if (f->http) esp_http_client_cleanup(f->http);
#endif
    free(f->body);
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
    if (reserved && !epd420_finish_image(result.ok) && result.ok) {
        result.ok = false;
        result.code = "display_failed";
        result.message = "e-paper refresh failed";
    }
#endif

    result.bytes = f->bytes;
    result.ms = (int)((esp_timer_get_time() - start) / 1000);
    ESP_LOGI(TAG, "image download %s: %s %dx%d (1/%d) %u bytes in %d ms, stack %u free",
             result.ok ? "done" : "failed", result.ok ? result.format : result.message,
             result.width, result.height, result.scale, (unsigned)result.bytes, result.ms,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    log_memory("image download end");
#if CONFIG_HOMEHUB_DAILY_WAKE
    // A draw can outlast its command's minute: restart the daily wake's
    // after-command minute before the slot opens to its sleep, so the board
    // stays up to send the result.
    daily_wake_command();
#endif
    f->done(&result, f->user);
    free(f->url);
    free(f);
    atomic_store(&s_busy, false);
    vTaskDelete(NULL);
}

// GET /fs/raw/ and the path, without its leading slashes, percent-encoded
// but for its slashes. NULL if out of memory.
static char *vm_request_path(const char *path) { return vm_file_request_path(path); }

// Allocate the largest safe range once. Future allocations must leave Noise's
// TX margin: the task stack, either decoder or raw rows, and the queued GET.
static bool vm_allocate_body(fetch_t *f, size_t stack, int width, const char **why) {
    size_t draw_bytes = (size_t)width * RAW_ROWS * sizeof(uint16_t);
#if JPEG_PERIPHERAL
    size_t jpeg_bytes = (size_t)width * JPEG_BAND_ROWS * sizeof(uint16_t);
#else
    size_t jpeg_bytes = JPEG_POOL_BYTES;
#endif
    if (draw_bytes < jpeg_bytes) draw_bytes = jpeg_bytes;
    size_t request_bytes = strlen(f->url) + VM_REQUEST_BYTES;
    // The session's send reserve only when its sends need one: a Wi-Fi (TLS) session sends from internal DMA RAM;
    // the device session over BLE doesn't, and with it kept the reserve alone left no image room on a BLE gadget.
    size_t reserve = noise_ctrl_tx_needs_dma_reserve() ? NOISE_TX_DMA_RESERVE_BYTES : 0;
    size_t keep = reserve + stack + draw_bytes + request_bytes + FETCH_RESERVE_BYTES;
    size_t available = internal_free();
    size_t dma_free = heap_caps_get_free_size(MALLOC_CAP_DMA);
    if (available > dma_free) available = dma_free;
    *why = "not enough internal RAM to start the download";
    if (available < keep) return false;
    *why = "failed to allocate";

    size_t chunk = noise_ctrl_req_max_body();
#if !CONFIG_SPIRAM
    if (available - keep < VM_CHUNK_ALLOC_BYTES) return false;
    size_t room = available - keep - VM_CHUNK_ALLOC_BYTES;
    if (chunk > room) chunk = room;
    size_t block = heap_caps_get_largest_free_block(VM_CAPS);
    if (chunk > block) chunk = block;
    if (chunk < VM_MIN_CHUNK) return false;
#endif
    f->body = heap_caps_malloc(chunk, VM_CAPS);
    if (!f->body) return false;
    f->chunk = chunk;

    // Recheck after the actual allocations, including their heap overhead.
    // A concurrent allocation may also have consumed the sampled headroom.
    size_t block_need = stack > draw_bytes ? stack : draw_bytes;
    if (block_need < request_bytes) block_need = request_bytes;
    return internal_free() >= keep
        && heap_caps_get_free_size(MALLOC_CAP_DMA) >= keep
        && heap_caps_get_largest_free_block(BYTE_CAPS) >= block_need;
}

static bool start(const char *target, bool vm, int row, int gray_levels,
                  image_fetch_done_cb done,
                  void *user, const char **code, const char **message) {
    int width, height;
    if (!led_status_display_info(&width, &height)) {
        *code = "unsupported";
        *message = "no display";
        return false;
    }
    if (vm) {
        const char *name = target + strspn(target, "/");
        if (!*name) {
            *code = "invalid_params";
            *message = "path names no file";
            return false;
        }
    } else if (!IMAGE_FETCH_HTTP) {
        *code = "unsupported";
        *message = "no network on a BLE-only gadget: draw_file takes a file from the VM";
        return false;
    } else if (strncasecmp(target, "https://", 8) != 0) {
        *code = "invalid_params";
        *message = "url must be https://";
        return false;
    }
    if (row < MIN_ROW || row >= height) {
        *code = "invalid_params";
        *message = "row is off the screen";
        return false;
    }
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_busy, &expected, true)) {
        *code = "busy";
        *message = "another image is still downloading";
        return false;
    }
    if (vm && !s_vm.lock && !(s_vm.lock = xSemaphoreCreateMutex())) {
        atomic_store(&s_busy, false);
        *code = "out_of_memory";
        *message = "failed to allocate";
        return false;
    }

    size_t stack = vm ? FETCH_STACK_BYTES : FETCH_TLS_STACK;
    size_t need = stack + FETCH_RESERVE_BYTES + FETCH_TLS_BYTES;
    size_t block = heap_caps_get_largest_free_block(BYTE_CAPS);
    if (!vm && (internal_free() < need || block < stack || block < FETCH_TLS_BLOCK)) {
        log_memory("image download refused");
        atomic_store(&s_busy, false);
        *code = "out_of_memory";
        *message = "not enough free memory for an HTTPS download: draw_file takes a file from the VM";
        return false;
    }

    fetch_t *f = calloc(1, sizeof(*f));
    if (f) f->url = vm ? vm_request_path(target) : strdup(target);
    bool allocated = f && f->url;
    const char *why = "failed to allocate";
    if (allocated && vm) allocated = vm_allocate_body(f, stack, width, &why);
    if (!allocated) {
        if (f) {
            free(f->body);
            free(f->url);
        }
        free(f);
        atomic_store(&s_busy, false);
        *code = "out_of_memory";
        *message = why;
        return false;
    }
    f->vm = vm;
    f->row = row;
    f->gray_levels = gray_levels;
    f->done = done;
    f->user = user;
    f->width = width;
    f->height = height;
    if (xTaskCreate(fetch_task, "image", stack, f, 4, NULL) != pdPASS) {
        free(f->body);
        free(f->url);
        free(f);
        atomic_store(&s_busy, false);
        *code = "out_of_memory";
        *message = "failed to start the download task";
        return false;
    }
    return true;
}

bool image_fetch_start(const char *url, int row, image_fetch_done_cb done,
                       void *user, const char **code, const char **message) {
    return start(url, false, row, 0, done, user, code, message);
}

#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
bool image_fetch_start_gray(const char *url, int row, int levels, image_fetch_done_cb done,
                            void *user, const char **code, const char **message) {
    return start(url, false, row, levels, done, user, code, message);
}
#endif

bool image_fetch_start_vm(const char *path, int row, image_fetch_done_cb done,
                          void *user, const char **code, const char **message) {
    return start(path, true, row, 0, done, user, code, message);
}

bool image_fetch_claim(void) {
    bool expected = false;
    return atomic_compare_exchange_strong(&s_busy, &expected, true);
}

void image_fetch_release(void) {
    atomic_store(&s_busy, false);
}

unsigned image_fetch_drawn(void) {
    return atomic_load(&s_bands_drawn);
}

#else

bool image_fetch_start(const char *url, int row, image_fetch_done_cb done,
                       void *user, const char **code, const char **message) {
    (void)url;
    (void)row;
    (void)done;
    (void)user;
    *code = "unsupported";
    *message = "no display";
    return false;
}

bool image_fetch_start_vm(const char *path, int row, image_fetch_done_cb done,
                          void *user, const char **code, const char **message) {
    (void)path;
    (void)row;
    (void)done;
    (void)user;
    *code = "unsupported";
    *message = "no display";
    return false;
}

bool image_fetch_claim(void) { return true; }
void image_fetch_release(void) {}
unsigned image_fetch_drawn(void) { return 0; }

#endif
