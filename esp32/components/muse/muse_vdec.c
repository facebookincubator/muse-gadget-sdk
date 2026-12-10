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
#include "muse_vdec.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "muse_vstream.h"
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#if CONFIG_SPIRAM
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "muse_mem.h"   /* MUSE_SIMD_CAPS: main SRAM for what the SIMD code touches */
#endif
#endif
#include "h264bsd_byte_stream.h"
#include "h264bsd_decoder.h"
#include "h264bsd_macroblock_layer.h"
#include "h264bsd_nal_unit.h"
#include "h264bsd_seq_param_set.h"
#include "h264bsd_util.h"
#include "muse_vdec_same.h"
#if CONFIG_MUSE_VIDEO_VP8
#include "vpx/vp8dx.h"
#include "vpx/vpx_decoder.h"
#endif

struct muse_vdec {
    uint8_t codec;
    int max_w, max_h;
    muse_vdec_progress_t cb;
    void *cb_ctx;
    storage_t *h264;
    /* The macroblocks that are the previous picture's (muse_vdec_same.h),
     * two maps in turn: the picture on show keeps its own while the next
     * one decodes (the caller holds at most two pictures). */
    uint8_t *same[2];
    size_t same_cap;
    int same_next;
    const u8 *prev_out;   /* the previous picture h264bsdDecode returned */
    uint32_t prev_seq;
    bool no_mem;          /* the last decode failed for memory */
    size_t reserve;       /* PSRAM its H.264 decoder's blocks leave free (muse_vdec_open_reserve; 0: no limit) */
#if CONFIG_MUSE_VIDEO_VP8
    vpx_codec_ctx_t vp8;
    bool vp8_open;
#endif
    bool malloced;        /* its own block from malloc() (vdec_new) */
};

/* ---- tinyh264's memory (TINYH264_CUSTOM_ALLOC, h264bsd_util.h) ---------- */

/* The PSRAM the calling task's tinyh264 work leaves free: a block that would
 * leave less isn't allocated (NULL, which tinyh264 answers with
 * MEMORY_ALLOCATION_ERROR). A video decoder's own reserve around each call
 * into it (muse_vdec_open_reserve), and muse_vdec_sps_needs' caller's around
 * its parse; 0 otherwise: no limit (an avatar clip's decoder). */
static _Thread_local size_t t_reserve;

static size_t reserve_set(size_t reserve)
{
    size_t was = t_reserve;
    t_reserve = reserve;
    return was;
}

/* The firmware builds tinyh264 with this file as its allocator (its
 * component's CMakeLists.txt); host tests that count the decoder's memory
 * build it with MUSE_VDEC_HOST_HEAP and their own heap. */
#if defined(ESP_PLATFORM) || MUSE_VDEC_HOST_HEAP
#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#else
#include <pthread.h>
#endif
#define MUSE_VDEC_ALLOCATES 1
#if !TINYH264_CUSTOM_ALLOC
#error "muse_vdec.c is tinyh264's allocator: build tinyh264 with TINYH264_CUSTOM_ALLOC=1"
#endif
#if defined(ESP_PLATFORM) && CONFIG_SPIRAM
#define HEAP_BIG(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define HEAP_BIG_FREE() heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define HEAP_RELEASE(p) heap_caps_free(p)
#elif defined(ESP_PLATFORM)
#define HEAP_BIG(n) malloc(n)
#define HEAP_BIG_FREE() SIZE_MAX   /* no PSRAM, no reserve to keep */
#define HEAP_RELEASE(p) free(p)
#else
void *muse_vdec_heap_alloc(size_t n);
void muse_vdec_heap_free(void *p);
size_t muse_vdec_heap_free_bytes(void);
#define HEAP_BIG(n) muse_vdec_heap_alloc(n)
#define HEAP_BIG_FREE() muse_vdec_heap_free_bytes()
#define HEAP_RELEASE(p) muse_vdec_heap_free(p)
#endif

/* One block past a floor at a time across the decoders (the two bands' on
 * two tasks, an avatar's on another): each sees what the others took. Other
 * allocators can take memory at the same moment; a block that then leaves
 * less than its floor is given back. A lock that takes no memory: ESP-IDF
 * creates a statically initialised pthread mutex from the heap at its first
 * lock, which could itself cross a floor. */
#if defined(ESP_PLATFORM)
static StaticSemaphore_t s_floor_buf;
static SemaphoreHandle_t s_floor;
static portMUX_TYPE s_floor_mux = portMUX_INITIALIZER_UNLOCKED;

static void floor_lock(void)
{
    portENTER_CRITICAL(&s_floor_mux);
    if (!s_floor) {
        s_floor = xSemaphoreCreateMutexStatic(&s_floor_buf);
    }
    portEXIT_CRITICAL(&s_floor_mux);
    xSemaphoreTake(s_floor, portMAX_DELAY);
}

static void floor_unlock(void)
{
    xSemaphoreGive(s_floor);
}
#else
static pthread_mutex_t s_floor_mutex = PTHREAD_MUTEX_INITIALIZER;

static void floor_lock(void)
{
    pthread_mutex_lock(&s_floor_mutex);
}

static void floor_unlock(void)
{
    pthread_mutex_unlock(&s_floor_mutex);
}
#endif

/* Room for a block of n bytes past a floor, the heap's charge for it
 * (MUSE_VDEC_HEAP_CHARGE) included. */
static bool room(size_t free_now, size_t floor, size_t n)
{
    return free_now >= floor && free_now - floor >= n && free_now - floor - n >= MUSE_VDEC_HEAP_CHARGE;
}

/* A diagnostic build's heap task tracking (CONFIG_HEAP_TASK_TRACKING) keeps a
 * record of each block, and of a task's first ones on a heap more, in the
 * largest heap: PSRAM on a board with it, whichever memory the block takes.
 * Room for them past the reserve too. */
#if CONFIG_HEAP_TASK_TRACKING
#define TRACK_CHARGE 256
#else
#define TRACK_CHARGE 0
#endif

/* A block from PSRAM that leaves t_reserve free. */
static void *big_block(size_t n)
{
    size_t reserve = t_reserve;
    if (!reserve) {
        return HEAP_BIG(n);
    }
    floor_lock();
    void *p = room(HEAP_BIG_FREE(), reserve, n > SIZE_MAX - TRACK_CHARGE ? SIZE_MAX : n + TRACK_CHARGE) ? HEAP_BIG(n)
                                                                                                    : NULL;
    if (p && HEAP_BIG_FREE() < reserve) {
        HEAP_RELEASE(p);
        p = NULL;
    }
    floor_unlock();
    return p;
}

#if defined(ESP_PLATFORM) && CONFIG_SPIRAM
/* Every block goes to PSRAM (behind the data cache). Through plain malloc the
 * small ones would go to internal RAM (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL)
 * and, once main SRAM runs low, to LP RAM, which the heap also hands out
 * (CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP) and which is several times
 * slower: on the ESP32-S31 a 480 px stream with three such blocks in LP RAM
 * took 170 ms a frame instead of 30. Falls back to main SRAM (MALLOC_CAP_DMA,
 * which LP RAM lacks) when PSRAM can't give it (or not above the reserve)
 * only while MUSE_VDEC_HOT_FLOOR stays free past the block: a mid-size block
 * parked there eats the room the hot blocks are careful to keep, and a
 * picture-sized one was never going to fit anyway. Each memory keeps its own
 * floor. */
/* Main SRAM as LVGL counts its floor (muse_lv_mem.c): malloc()'s DMA-capable
 * heaps, not the DMA reserve (main.c: no MALLOC_CAP_DEFAULT) or LP RAM. */
#define SRAM_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT | MALLOC_CAP_DMA)
#define SRAM_FREE() heap_caps_get_free_size(SRAM_CAPS)

/* What a block of n bytes there takes before the heap's own charge: ESP-IDF
 * rounds a DMA-capable block up to internal memory's data cache line where
 * it's cached (the P4's 64 bytes, 0 elsewhere: esp_heap_adjust_alignment_to_hw);
 * asked of a static here, which lives in internal memory. */
static size_t sram_size(size_t n)
{
    size_t a = esp_cache_get_line_size_by_addr(&s_floor_buf);
    if (a < 2) {
        return n;
    }
    return n > SIZE_MAX - a ? SIZE_MAX : (n + a - 1) & ~(a - 1);
}

/* A block from main SRAM that leaves MUSE_VDEC_HOT_FLOOR free (and, with
 * heap task tracking, t_reserve of PSRAM past the block's records). */
static void *sram_block(size_t n)
{
    size_t reserve = t_reserve;
    (void)reserve;
    floor_lock();
    bool fits = room(SRAM_FREE(), MUSE_VDEC_HOT_FLOOR, sram_size(n));
#if CONFIG_HEAP_TASK_TRACKING
    fits = fits && (!reserve || room(HEAP_BIG_FREE(), reserve, TRACK_CHARGE));
#endif
    void *p = fits ? heap_caps_malloc(n, SRAM_CAPS | MALLOC_CAP_8BIT) : NULL;
    bool left = p && SRAM_FREE() >= MUSE_VDEC_HOT_FLOOR;
#if CONFIG_HEAP_TASK_TRACKING
    left = left && (!reserve || HEAP_BIG_FREE() >= reserve);
#endif
    if (p && !left) {
        heap_caps_free(p);
        p = NULL;
    }
    floor_unlock();
    return p;
}

void *tinyh264_alloc(size_t n)
{
    void *p = big_block(n);
    return p ? p : sram_block(n);
}

/* The two small blocks used for every macroblock (the macroblock layer and
 * the slice group map): main SRAM when it stays well stocked, which is a
 * little faster than PSRAM (on the S3, with BLE, the UI and video, a few KB
 * there is the difference between headroom and a failed BLE or task
 * allocation), else PSRAM; never LP RAM. */
void *tinyh264_alloc_hot(size_t n)
{
    void *p = sram_block(n);
    return p ? p : big_block(n);
}
#else
void *tinyh264_alloc(size_t n)
{
    return big_block(n);
}

void *tinyh264_alloc_hot(size_t n)
{
    return tinyh264_alloc(n);
}
#endif

void tinyh264_free(void *p)
{
    HEAP_RELEASE(p);
}
#endif

bool muse_vdec_has(uint8_t codec)
{
#if CONFIG_MUSE_VIDEO_VP8
    if (codec == MUSE_VIDEO_CODEC_VP8) {
        return true;
    }
#endif
    return codec == MUSE_VIDEO_CODEC_H264;   /* tinyh264, or its low-memory copy without PSRAM */
}

/* Pictures numbered across every decoder: a number is never reused, also with two decoders on two cores (the
 * band decoder beside the main one, muse_video.c). */
static atomic_uint_fast32_t s_seq;

static uint32_t next_seq(void)
{
    return (uint32_t)atomic_fetch_add_explicit(&s_seq, 1, memory_order_relaxed) + 1;
}

/* ---- H.264 (tinyh264): packed planes, macroblock-aligned ---------------- */

bool muse_h264_crop_window(int coded_w, int coded_h, unsigned chroma_format_idc, bool frame_mbs_only,
                           uint32_t left, uint32_t right, uint32_t top, uint32_t bottom, muse_vcrop_t *win)
{
    *win = (muse_vcrop_t){ 0, 0, coded_w, coded_h };
    /* SubWidthC, SubHeightC (table 6-1); monochrome: 1 x 1 */
    static const uint8_t sub_w[4] = { 1, 2, 2, 1 }, sub_h[4] = { 1, 2, 1, 1 };
    if (chroma_format_idc > 3 || coded_w <= 0 || coded_h <= 0) {
        return false;
    }
    uint64_t ux = sub_w[chroma_format_idc], uy = (uint64_t)sub_h[chroma_format_idc] * (frame_mbs_only ? 1 : 2);
    uint64_t cx = ux * ((uint64_t)left + right), cy = uy * ((uint64_t)top + bottom);
    if (cx >= (uint64_t)coded_w || cy >= (uint64_t)coded_h) {
        return false;   /* nothing left (7.4.2.1.1 forbids it) */
    }
    *win = (muse_vcrop_t){ (int)(ux * left), (int)(uy * top), coded_w - (int)cx, coded_h - (int)cy };
    return true;
}

/* tinyh264's picture: packed planes, macroblock aligned (w x h coded), shown
 * as its sequence parameter set's frame cropping window (4:2:0 frames: the
 * offsets are even, so the chroma window starts on a whole sample). */
static muse_vcrop_t h264_window(const muse_vdec_t *d, int w, int h)
{
    u32 l, r, t, b;
    muse_vcrop_t c;
    h264bsdCroppingOffsets(d->h264, &l, &r, &t, &b);
    muse_h264_crop_window(w, h, 1, true, l, r, t, b, &c);
    return c;
}

static void h264_pic(muse_pic_t *p, const u8 *pic, int w, int h, const muse_vcrop_t *c)
{
    *p = (muse_pic_t){ 0 };
    const u8 *u = pic + (size_t)w * h;
    const u8 *v = u + (size_t)(w / 2) * (h / 2);
    p->y = pic + (size_t)c->y * w + c->x;
    p->u = u + (size_t)(c->y / 2) * (w / 2) + c->x / 2;
    p->v = v + (size_t)(c->y / 2) * (w / 2) + c->x / 2;
    p->y_stride = w;
    p->c_stride = w / 2;
    p->w = c->w;
    p->h = c->h;
}

static void h264_progress(void *ctx, const u8 *pic, u32 width_mbs, u32 height_mbs, u32 rows)
{
    muse_vdec_t *d = ctx;
    muse_pic_t p;
    int w = (int)width_mbs * 16, h = (int)height_mbs * 16;
    muse_vcrop_t c = h264_window(d, w, h);
    h264_pic(&p, pic, w, h, &c);
    /* The window's rows that are final (the coded ones above it aren't shown). */
    int r = (int)rows - c.y;
    d->cb(d->cb_ctx, &p, r < 0 ? 0 : r > c.h ? c.h : r);
}

/* ---- VP8 (libvpx_vp8): its frame buffers have borders ------------------- */

#if CONFIG_MUSE_VIDEO_VP8
static void vp8_progress(void *ctx, const unsigned char *y, const unsigned char *u, const unsigned char *v, int ys,
                         int cs, int w, int h, int rows)
{
    muse_vdec_t *d = ctx;
    muse_pic_t p = { y, u, v, ys, cs, (w + 15) & ~15, (h + 15) & ~15, 0, NULL, 0, 0 };
    d->cb(d->cb_ctx, &p, rows);
}
#endif

/* The decoder itself: in PSRAM where there is some, like its own memory, and
 * within its reserve (tinyh264_alloc). */
/* The decoder's own block, in PSRAM where there is some, like its memory. A
 * stream's H.264 decoder's within its reserve (tinyh264_alloc: main SRAM only
 * above its floor); one without a reserve (VP8's, an avatar's) from malloc()
 * when PSRAM can't give it, as before: nothing to keep, and libvpx's own
 * memory comes from there too. */
static muse_vdec_t *vdec_new(size_t reserve)
{
#if MUSE_VDEC_ALLOCATES
    muse_vdec_t *d = reserve ? tinyh264_alloc(sizeof(*d)) : HEAP_BIG(sizeof(*d));
    bool malloced = false;
    if (!d && !reserve) {
        d = malloc(sizeof(*d));
        malloced = true;
    }
    if (d) {
        memset(d, 0, sizeof(*d));
        d->malloced = malloced;
    }
    return d;
#else
    (void)reserve;
    return calloc(1, sizeof(struct muse_vdec));
#endif
}

static void vdec_delete(muse_vdec_t *d)
{
#if MUSE_VDEC_ALLOCATES
    if (d->malloced) {
        free(d);
    } else {
        tinyh264_free(d);
    }
#else
    free(d);
#endif
}

/* A map of unchanged macroblocks (muse_vdec_same.h), read once per macroblock
 * per picture: main SRAM while it has room, else PSRAM within the reserve, as
 * the decoder's hot blocks. Optional: NULL, and pictures come without one. */
static uint8_t *map_new(size_t mbs)
{
#if MUSE_VDEC_ALLOCATES
    return tinyh264_alloc_hot(mbs);
#else
    return malloc(mbs);
#endif
}

static void map_delete(uint8_t *map)
{
#if MUSE_VDEC_ALLOCATES
    tinyh264_free(map);
#else
    free(map);
#endif
}

static muse_vdec_t *vdec_open(uint8_t codec, int max_w, int max_h, size_t reserve)
{
    muse_vdec_t *d = vdec_new(reserve);
    if (!d) {
        return NULL;
    }
    d->codec = codec;
    d->max_w = max_w;
    d->max_h = max_h;
    d->reserve = reserve;
#if CONFIG_MUSE_VIDEO_VP8
    if (codec == MUSE_VIDEO_CODEC_VP8) {
        vpx_codec_dec_cfg_t cfg = { .threads = 1 };
        if (vpx_codec_dec_init(&d->vp8, vpx_codec_vp8_dx(), &cfg, 0) != VPX_CODEC_OK) {
            vdec_delete(d);
            return NULL;
        }
        d->vp8_open = true;
        return d;
    }
#endif
    d->h264 = h264bsdAlloc();
    if (!d->h264 || h264bsdInit(d->h264, 1) != 0) {
        if (d->h264) {
            h264bsdFree(d->h264);
        }
        vdec_delete(d);
        return NULL;
    }
    /* The picture after cropping: at most the stream's size in whole
     * macroblocks. The coded one: that plus 2 macroblocks a side for the
     * cropping, and at least the iPhone encoder's 192 x 96 floor. */
    u32 mw = (u32)(max_w + 15) / 16, mh = (u32)(max_h + 15) / 16;
    h264bsdSetMaxSize(d->h264, mw + 2 > 12 ? mw + 2 : 12, mh + 2 > 6 ? mh + 2 : 6);
    h264bsdSetMaxCropped(d->h264, mw * 16, mh * 16);
    return d;
}

muse_vdec_t *muse_vdec_open_reserve(uint8_t codec, int max_w, int max_h, size_t reserve)
{
    if (!muse_vdec_has(codec)) {
        return NULL;
    }
    if (codec != MUSE_VIDEO_CODEC_H264) {
        reserve = 0;   /* VP8's frame buffers are libvpx's: no reserve to keep for its wrapper alone */
    }
    size_t was = reserve_set(reserve);
    muse_vdec_t *d = vdec_open(codec, max_w, max_h, reserve);
    reserve_set(was);
    return d;
}

muse_vdec_t *muse_vdec_open(uint8_t codec, int max_w, int max_h)
{
    return muse_vdec_open_reserve(codec, max_w, max_h, 0);
}

void muse_vdec_limit_refs(muse_vdec_t *d, unsigned max_refs)
{
    if (d && d->h264) h264bsdSetMaxReferences(d->h264, (u32)max_refs);
}

/* The most of a sequence parameter set read once its trailing zero bytes go
 * (tinyh264 drops them too): real ones are tens of bytes. tinyh264 reads the
 * fields from the front and ignores what follows them, so a longer one can't
 * be measured and its access unit is refused (muse_video_admit.h). */
#define SPS_MAX 2048

/* What a decoder takes: h264bsdInitDpb's pictures of mbs macroblocks,
 * h264bsdActivateParamSets' entry and slice group map word for each of
 * entries macroblocks, the decoder itself, and under 4 KB besides (the
 * parameter sets and their kept copies, the DPB's lists, the macroblock
 * layer). muse_video_admit's estimate of a set's pictures before they're
 * taken, without the maps of unchanged macroblocks (a picture comes without
 * them when they don't fit); whatever the decoder allocates, never past its
 * reserve (tinyh264_alloc). */
static size_t dec_bytes(size_t pics, size_t mbs, size_t entries)
{
    return pics * (mbs * 384 + 32 + TINYH264_PIC_ALIGN - 1) + entries * (sizeof(mbStorage_t) + sizeof(u32)) +
           sizeof(storage_t) + sizeof(struct muse_vdec) + 4096;
}

/* ... for a sequence parameter set: no output reordering, so the references
 * and the one decoding. */
static size_t sps_bytes(const seqParamSet_t *sps)
{
    size_t mbs = (size_t)sps->picWidthInMbs * sps->picHeightInMbs;
    return dec_bytes((sps->numRefFrames > 1 ? sps->numRefFrames : 1) + 1, mbs, mbs);
}

/* No parameter sets active (a new decoder, or one whose activation failed):
 * its next slice, IDR or not, activates them and allocates (tinyh264's first
 * activation, h264bsdActivateParamSets). A replaced active set (tinyh264's
 * MAX_NUM_PIC_PARAM_SETS + 1) is no such decoder: outside a keyframe its next
 * slice keeps the pictures or is refused (h264bsdActivateParamSets), and a
 * keyframe is checked anyway. */
static bool h264_idle(const storage_t *s)
{
    return s->activePpsId == MAX_NUM_PIC_PARAM_SETS || s->pendingActivation;
}

static muse_vdec_sps_t sps_needs(const uint8_t *nal, uint32_t len, muse_vdec_needs_t *out)
{
    while (len && !nal[len - 1]) {
        len--;
    }
    if (!len || len > SPS_MAX) {
        return MUSE_VDEC_SPS_UNREAD;
    }
    u8 *copy = h264bsdMalloc(len);   /* the parse takes emulation prevention bytes out in place */
    if (!copy) {
        return MUSE_VDEC_SPS_NO_MEMORY;
    }
    memcpy(copy, nal, len);
    strmData_t strm;
    nalUnit_t unit;
    seqParamSet_t sps;
    u32 read, rc = HANTRO_NOK;
    memset(&sps, 0, sizeof(sps));
    bool ok = h264bsdExtractNalUnit(copy, len, &strm, &read) == HANTRO_OK &&
              h264bsdDecodeNalUnit(&strm, &unit) == HANTRO_OK && unit.nalUnitType == NAL_SEQ_PARAM_SET &&
              (rc = h264bsdDecodeSeqParamSet(&strm, &sps)) == HANTRO_OK;
    FREE(sps.offsetForRefFrame);
    FREE(sps.vuiParameters);
    FREE(copy);
    if (rc == MEMORY_ALLOCATION_ERROR) {
        return MUSE_VDEC_SPS_NO_MEMORY;
    }
    if (!ok) {
        return MUSE_VDEC_SPS_UNREAD;
    }
    *out = (muse_vdec_needs_t){ sps.numRefFrames, sps_bytes(&sps) };
    return MUSE_VDEC_SPS_READ;
}

/* Folds one set into what the access unit asks: the most of each, and one
 * that can't be read (or not within the reserve) wins. */
static muse_vdec_sps_t needs_max(muse_vdec_sps_t got, muse_vdec_needs_t *acc, const uint8_t *nal, uint32_t len)
{
    muse_vdec_needs_t n;
    muse_vdec_sps_t one;
    if (got == MUSE_VDEC_SPS_UNREAD || got == MUSE_VDEC_SPS_NO_MEMORY) {
        return got;
    }
    if ((one = sps_needs(nal, len, &n)) != MUSE_VDEC_SPS_READ) {
        return one;
    }
    acc->refs = got == MUSE_VDEC_SPS_READ && acc->refs > n.refs ? acc->refs : n.refs;
    acc->bytes = got == MUSE_VDEC_SPS_READ && acc->bytes > n.bytes ? acc->bytes : n.bytes;
    return MUSE_VDEC_SPS_READ;
}

static muse_vdec_sps_t sets_needs(const uint8_t *au, uint32_t len, muse_vdec_needs_t *out)
{
    muse_vdec_sps_t got = MUSE_VDEC_SPS_NONE;
    /* No start code first: one NAL unit to tinyh264 (muse_vdec_may_realloc). */
    if (len && (len <= 3 || au[0] || au[1] || (au[2] & 0xfe))) {
        return (au[0] & 0x1f) == NAL_SEQ_PARAM_SET ? needs_max(got, out, au, len) : got;
    }
    for (uint32_t i = 0; i + 3 < len; i++) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
            if ((au[i + 3] & 0x1f) == NAL_SEQ_PARAM_SET) {
                uint32_t end = i + 4;
                while (end + 2 < len && !(au[end] == 0 && au[end + 1] == 0 && au[end + 2] == 1)) {
                    end++;
                }
                if (end + 2 >= len) {
                    end = len;
                }
                got = needs_max(got, out, au + i, end - i);
            }
            i += 2;
        }
    }
    return got;
}

muse_vdec_sps_t muse_vdec_sps_needs(const uint8_t *au, uint32_t len, size_t reserve, muse_vdec_needs_t *out)
{
    size_t was = reserve_set(reserve);
    muse_vdec_sps_t got = sets_needs(au, len, out);
    reserve_set(was);
    return got;
}

muse_vdec_mem_t muse_vdec_memory(const muse_vdec_t *d)
{
    muse_vdec_mem_t m = { 0, 0, false };
    const storage_t *s = d ? d->h264 : NULL;
    if (!s) {
        return m;
    }
    m.idle = h264_idle(s);
    /* What the DPB and the macroblock entries hold, whichever set they were
     * allocated for (one replaced since keeps them until the next IDR
     * picture). A pending activation has changed picSizeInMbs but not yet
     * the pictures: 0 then. */
    size_t mbs = s->picSizeInMbs, pics = 0;
    for (u32 i = 0; s->dpb->buffer && !s->pendingActivation && i <= s->dpb->dpbSize && i <= MAX_NUM_REF_PICS; i++) {
        pics += s->dpb->buffer[i].pAllocatedData != NULL;
    }
    if (pics) {
        m.held = dec_bytes(pics, mbs, s->mb ? mbs : 0);
    }
    /* Any set it stored may be activated by an IDR picture naming it, except
     * one of another size or profile once the stream's is locked
     * (h264bsdActivateParamSets). */
    for (u32 i = 0; i < MAX_NUM_SEQ_PARAM_SETS; i++) {
        const seqParamSet_t *sps = s->sps[i];
        if (sps && !(s->lockWidthMbs && (sps->picWidthInMbs != s->lockWidthMbs ||
                                         sps->picHeightInMbs != s->lockHeightMbs ||
                                         sps->profileIdc != s->lockProfileIdc))) {
            size_t b = sps_bytes(sps);
            m.most = b > m.most ? b : m.most;
        }
    }
    return m;
}

void muse_vdec_close(muse_vdec_t *d)
{
    if (!d) {
        return;
    }
#if CONFIG_MUSE_VIDEO_VP8
    if (d->vp8_open) {
        vpx_codec_destroy(&d->vp8);
    }
#endif
    if (d->h264) {
        h264bsdShutdown(d->h264);
        h264bsdFree(d->h264);
    }
    map_delete(d->same[0]);
    map_delete(d->same[1]);
    vdec_delete(d);
}

void muse_vdec_set_progress(muse_vdec_t *d, muse_vdec_progress_t cb, void *ctx)
{
    d->cb = cb;
    d->cb_ctx = ctx;
#if CONFIG_MUSE_VIDEO_VP8
    if (d->vp8_open) {
        vp8dx_mgx_set_progress(&d->vp8, cb ? vp8_progress : NULL, d);
        return;
    }
#endif
    if (d->h264) {
        h264bsdSetProgress(d->h264, cb ? h264_progress : NULL, d);
    }
}

/* A VP8 keyframe's size: its 3-byte tag, the start code, then 14-bit width and height. */
__attribute__((unused)) static bool vp8_key_size(const uint8_t *buf, uint32_t len, int *w, int *h)
{
    if (len < 10 || (buf[0] & 1) || buf[3] != 0x9d || buf[4] != 0x01 || buf[5] != 0x2a) {
        return false;
    }
    *w = (buf[6] | buf[7] << 8) & 0x3fff;
    *h = (buf[8] | buf[9] << 8) & 0x3fff;
    return true;
}

/* An H.264 NAL unit header: a parameter set or an IDR slice (types 7, 8, 5). */
static bool h264_may_realloc(uint8_t nal_header)
{
    uint8_t type = nal_header & 0x1f;
    return type == 5 || type == 7 || type == 8;
}

bool muse_vdec_may_realloc(const muse_vdec_t *d, const uint8_t *buf, uint32_t len)
{
#if CONFIG_MUSE_VIDEO_VP8
    if (d->vp8_open) {
        return len > 0 && !(buf[0] & 1);   /* a keyframe (a new size reallocates) */
    }
#endif
    /* A decoder with no parameter sets active activates them at its next
     * slice, whatever the slice: anything counts then. */
    if (d->h264 && h264_idle(d->h264)) {
        return true;
    }
    /* tinyh264 reallocates its pictures when an IDR slice activates a
     * sequence parameter set other than the active one, and that set (or the
     * picture parameter set naming it) may have come in an earlier access
     * unit: any parameter set or IDR slice (NAL types 7, 8 and 5) counts, not
     * only a sequence parameter set in this one. Keyframes carry all three.
     * A buffer that doesn't start 00 00 00 or 00 00 01 is one NAL unit to
     * tinyh264, its header the first byte (h264bsdExtractNalUnit), and
     * nothing makes a bottom band start with a start code: its first byte
     * counts, as do the start codes after it. */
    if (len && (len <= 3 || buf[0] || buf[1] || (buf[2] & 0xfe)) && h264_may_realloc(buf[0])) {
        return true;
    }
    for (uint32_t i = 0; i + 3 < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1 && h264_may_realloc(buf[i + 3])) {
            return true;
        }
    }
    return false;
}

/* Not a byte stream: tinyh264 takes such a buffer whole as one NAL unit
 * (h264bsdExtractNalUnit), whose type its first byte gives. */
static bool bare_nal(const uint8_t *buf, uint32_t len)
{
    return len && !(len > 3 && buf[0] == 0 && buf[1] == 0 && (buf[2] & 0xfe) == 0);
}

/* An IDR slice (NAL unit type 5) in the access unit. */
static bool au_has_idr(const uint8_t *buf, uint32_t len)
{
    if (bare_nal(buf, len)) {
        return (buf[0] & 0x1f) == 5;
    }
    for (uint32_t i = 0; i + 3 < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            uint8_t t = buf[i + 3] & 0x1f;
            if (t == 5) {
                return true;
            }
            if (t == 1) {
                return false;   /* a picture's first slice decides */
            }
            i += 2;
        }
    }
    return false;
}

/* Only parameter sets (SPS, PPS; access unit delimiters too), at least one:
 * an access unit that may rightly make no picture. Read before decoding (the
 * decoder edits its input in place). */
static bool au_ps_only(const uint8_t *buf, uint32_t len)
{
    if (bare_nal(buf, len)) {
        return (buf[0] & 0x1f) == 7 || (buf[0] & 0x1f) == 8;
    }
    bool ps = false;
    for (uint32_t i = 0; i + 3 < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            uint8_t t = buf[i + 3] & 0x1f;
            if (t != 7 && t != 8 && t != 9) {
                return false;
            }
            ps |= t != 9;
            i += 2;
        }
    }
    return ps;
}

static muse_vdec_result_t h264_decode(muse_vdec_t *d, const uint8_t *buf, uint32_t len, muse_pic_t *pic);

muse_vdec_result_t muse_vdec_decode(muse_vdec_t *d, const uint8_t *buf, uint32_t len, muse_pic_t *pic)
{
#if CONFIG_MUSE_VIDEO_VP8
    if (d->vp8_open) {
        int kw, kh;
        if (vp8_key_size(buf, len, &kw, &kh) && (kw > d->max_w || kh > d->max_h || !kw || !kh)) {
            return MUSE_VDEC_ERROR;   /* larger than the stream: never allocated */
        }
        if (vpx_codec_decode(&d->vp8, buf, len, NULL, 0) != VPX_CODEC_OK) {
            return MUSE_VDEC_ERROR;
        }
        vpx_codec_iter_t it = NULL;
        vpx_image_t *img = vpx_codec_get_frame(&d->vp8, &it);
        if (!img) {
            return MUSE_VDEC_NO_PICTURE;   /* a hidden (alt-ref) frame */
        }
        *pic = (muse_pic_t){ img->planes[0], img->planes[1], img->planes[2], img->stride[0], img->stride[1],
                             ((int)img->d_w + 15) & ~15, ((int)img->d_h + 15) & ~15, next_seq(), NULL, 0, 0 };
        return MUSE_VDEC_PICTURE;
    }
#endif
    size_t was = reserve_set(d->reserve);   /* its blocks, its parses, its kept copies and their restoring */
    muse_vdec_result_t rc = h264_decode(d, buf, len, pic);
    reserve_set(was);
    return rc;
}

static muse_vdec_result_t h264_decode(muse_vdec_t *d, const uint8_t *buf, uint32_t len, muse_pic_t *pic)
{
    u8 *p = NULL;
    u32 w = 0, h = 0;
    /* Each access unit decodes on its own, whatever came before it: a
     * picture an earlier one left unfinished is dropped first, never
     * concealed and returned for this one (tinyh264 would, and then skip this
     * access unit: after one damaged frame every keyframe "decoded" in 3 ms
     * into the old picture and the next frame failed, for 22 s on the Watcher). */
    if (h264bsdPictureStarted(d->h264)) {
        h264bsdAbandonPicture(d->h264);
    }
    bool idr = au_has_idr(buf, len);
    bool ps_only = au_ps_only(buf, len);
    /* Parameter sets of the stream's size and profile only, and a new picture
     * parameter set only beside a keyframe, where the app sends its own:
     * damaged bytes that parse as one never take over (VIDEO.md, Trust). */
    h264bsdAllowParamSetChange(d->h264, idr);
    u32 rc = h264bsdDecode(d->h264, (u8 *)buf, len, &p, &w, &h);
    d->no_mem = rc == H264BSD_MEMALLOC_ERROR;
    if (rc == H264BSD_PIC_RDY && p) {
        muse_vcrop_t c = h264_window(d, (int)w, (int)h);
        h264_pic(pic, p, (int)w, (int)h, &c);
        pic->seq = next_seq();
        size_t mbs = (size_t)(w / 16) * (h / 16);
        if (mbs > d->same_cap) {
            map_delete(d->same[0]);
            map_delete(d->same[1]);
            d->same[0] = map_new(mbs);
            d->same[1] = map_new(mbs);
            if (!d->same[0] || !d->same[1]) {
                map_delete(d->same[0]);
                map_delete(d->same[1]);
                d->same[0] = d->same[1] = NULL;
            }
            d->same_cap = d->same[0] ? mbs : 0;
        }
        uint8_t *same = d->same[d->same_next];
        /* Against this decoder's previous picture (prev_out is cleared by
         * anything between them that isn't a picture). */
        /* The map is per coded macroblock: it lines up with the picture only
         * when the window starts at the coded one's top left (cropping on
         * the right and bottom alone, the usual padding). */
        if (same && d->prev_out && c.x == 0 && c.y == 0 &&
            muse_h264_same_map(d->h264, d->prev_out, same, d->same_cap) >= 0) {
            d->same_next ^= 1;
            pic->same = same;
            pic->same_as = d->prev_seq;
            pic->same_cols = (int)w / 16;
        }
        d->prev_out = p;
        d->prev_seq = pic->seq;
        if (idr) {
            /* The stream's own parameter sets and format, from a keyframe
             * that made a picture: kept, to put back after damage. Without
             * memory for a changed set's copy the format still locks and
             * this keyframe's sets are still the guarded ones; an earlier
             * keyframe's copy of it goes (the next keyframe tries again). */
            h264bsdKeepParamSets(d->h264);
        }
        return MUSE_VDEC_PICTURE;
    }
    d->prev_out = NULL;   /* an error or a hidden picture: the next one starts afresh */
    if (rc == H264BSD_RDY && !h264bsdPictureStarted(d->h264) && ps_only) {
        return MUSE_VDEC_NO_PICTURE;   /* parameter sets alone */
    }
    /* An error, an access unit that ended before its picture did (slices
     * missing), or one with no picture and more than parameter sets (an SEI
     * alone, NAL units nobody decodes): nothing of it is kept, and the
     * parameter sets the last keyframe decoded with come back, in case
     * damaged bytes replaced them. */
    h264bsdAbandonPicture(d->h264);
    h264bsdRestoreParamSets(d->h264);   /* (without memory: nothing put back; the error asks for a keyframe anyway) */
    return MUSE_VDEC_ERROR;
}

bool muse_vdec_no_memory(const muse_vdec_t *d)
{
    return d && d->no_mem;
}

bool muse_vdec_fits(uint8_t codec, int w, int h)
{
    (void)codec, (void)w, (void)h;
    return true;
}

bool muse_vdec_prepare(muse_vdec_t *d, int cw, int ch)
{
    (void)d, (void)cw, (void)ch;
    return d != NULL;
}

bool muse_vdec_coded(const muse_vdec_t *d, int *cw, int *ch, int *reach)
{
    (void)d, (void)cw, (void)ch, (void)reach;
    return false;
}
