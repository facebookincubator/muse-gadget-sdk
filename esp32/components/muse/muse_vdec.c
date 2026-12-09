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
#include "h264bsd_vlc.h"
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
#if CONFIG_MUSE_VIDEO_VP8
    vpx_codec_ctx_t vp8;
    bool vp8_open;
#endif
};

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

muse_vdec_t *muse_vdec_open(uint8_t codec, int max_w, int max_h)
{
    if (!muse_vdec_has(codec)) {
        return NULL;
    }
    /* In PSRAM where there is some, like the decoders' own memory: small
     * internal blocks can land in slow LP RAM (h264bsd_util.h). */
#if defined(ESP_PLATFORM) && CONFIG_SPIRAM
    muse_vdec_t *d = heap_caps_calloc(1, sizeof(*d), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!d) {
        d = calloc(1, sizeof(*d));
    }
#else
    muse_vdec_t *d = calloc(1, sizeof(*d));
#endif
    if (!d) {
        return NULL;
    }
    d->codec = codec;
    d->max_w = max_w;
    d->max_h = max_h;
#if CONFIG_MUSE_VIDEO_VP8
    if (codec == MUSE_VIDEO_CODEC_VP8) {
        vpx_codec_dec_cfg_t cfg = { .threads = 1 };
        if (vpx_codec_dec_init(&d->vp8, vpx_codec_vp8_dx(), &cfg, 0) != VPX_CODEC_OK) {
            free(d);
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
        free(d);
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
 * kept copy's two sets, the DPB's lists, the macroblock layer). The
 * parameter sets it stores, the kept copy's arrays, and each parse or copy
 * beside the one it replaces are counted as they come (muse_vdec_sps_needs). */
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

/* No parameter sets active (a new decoder, one whose activation failed, or
 * one whose active set was replaced: tinyh264 marks those MAX_NUM_PIC_PARAM_SETS
 * and MAX_NUM_PIC_PARAM_SETS + 1): its next slice, IDR or not, activates them
 * and may allocate (h264bsdActivateParamSets; a non-IDR slice whose set
 * changed the pictures is refused there), so it's checked as a new one is. */
static bool h264_idle(const storage_t *s)
{
    return s->activePpsId >= MAX_NUM_PIC_PARAM_SETS || s->pendingActivation;
}

/* A block tinyh264 allocates, with what the heap keeps beside it. */
#define BLOCK(n) ((n) + 16)

/* A sequence parameter set's arrays: its picture order count offsets and its
 * VUI. Picture parameter sets have none (tinyh264 takes one slice group only). */
static size_t sps_arrays(const seqParamSet_t *sps)
{
    return (sps->offsetForRefFrame && sps->numRefFramesInPicOrderCntCycle
                ? BLOCK(sps->numRefFramesInPicOrderCntCycle * sizeof(i32))
                : 0) +
           (sps->vuiParameters ? BLOCK(sizeof(vuiParameters_t)) : 0);
}

/* What a decoder stores as an access unit's parameter sets are read in turn. */
typedef struct {
    muse_vdec_mem_t m;     /* the decoder's before the access unit, with the ids it adds */
    uint16_t cur[32];      /* each sequence set id's arrays as stored so far */
    size_t now;            /* what its stored sets take so far: the arrays, and the blocks of ids it adds */
    size_t most;           /* the most they took at once meanwhile, each parse beside the set it replaces */
} sets_t;

_Static_assert(MAX_NUM_SEQ_PARAM_SETS <= 32 && MAX_NUM_PIC_PARAM_SETS <= 8 * 32, "muse_vdec_mem_t's id masks");

static bool take_id(uint32_t *ids, uint32_t id)
{
    bool fresh = !(ids[id / 32] & (1u << (id % 32)));
    ids[id / 32] |= 1u << (id % 32);
    return fresh;
}

/* One sequence parameter set, as h264bsdStoreSeqParamSet stores it: a new id
 * adds the set, and its arrays replace its id's. They're parsed (allocated)
 * before the ones they replace go: both are there for a moment. */
static void sps_stored(sets_t *st, uint32_t id, size_t arrays)
{
    size_t block = take_id(&st->m.sps_ids, id) ? BLOCK(sizeof(seqParamSet_t)) : 0;
    size_t at_once = st->now + arrays + block;
    st->most = at_once > st->most ? at_once : st->most;
    st->now = at_once - st->cur[id];
    st->cur[id] = (uint16_t)arrays;
}

/* A keyframe that makes a set with these arrays active copies it
 * (h264bsdKeepParamSets), arrays and all, over the kept copy: what that copy
 * grows by. It's part of what taking that set asks for, once, whether the set
 * was stored earlier (muse_vdec_memory) or comes again (sps_needs); the copy
 * is made before the one it replaces goes (muse_vdec_needs_t.copy). */
static size_t kept_growth(size_t arrays, size_t kept_arrays)
{
    return arrays > kept_arrays ? arrays - kept_arrays : 0;
}

static muse_vdec_sps_t sps_needs(const uint8_t *nal, uint32_t len, sets_t *st, muse_vdec_needs_t *out)
{
    while (len && !nal[len - 1]) {
        len--;
    }
    if (!len || len > SPS_MAX) {
        return MUSE_VDEC_SPS_UNREAD;
    }
    u8 *copy = malloc(len);   /* the parse takes emulation prevention bytes out in place */
    if (!copy) {
        return MUSE_VDEC_SPS_UNREAD;
    }
    memcpy(copy, nal, len);
    strmData_t strm;
    nalUnit_t unit;
    seqParamSet_t sps;
    u32 read;
    memset(&sps, 0, sizeof(sps));
    bool ok = h264bsdExtractNalUnit(copy, len, &strm, &read) == HANTRO_OK &&
              h264bsdDecodeNalUnit(&strm, &unit) == HANTRO_OK && unit.nalUnitType == NAL_SEQ_PARAM_SET &&
              h264bsdDecodeSeqParamSet(&strm, &sps) == HANTRO_OK;
    size_t arrays = sps_arrays(&sps);
    FREE(sps.offsetForRefFrame);
    FREE(sps.vuiParameters);
    free(copy);
    if (!ok || sps.seqParameterSetId >= MAX_NUM_SEQ_PARAM_SETS) {
        return MUSE_VDEC_SPS_UNREAD;
    }
    sps_stored(st, sps.seqParameterSetId, arrays);
    *out = (muse_vdec_needs_t){ .refs = sps.numRefFrames,
                                .bytes = sps_bytes(&sps) + kept_growth(arrays, st->m.kept_arrays) };
    return MUSE_VDEC_SPS_READ;
}

/* One picture parameter set, as h264bsdStorePicParamSet stores it: a new id
 * adds the set. Its id, its first field, is read from its first bytes as
 * tinyh264 reads it; one that can't be read there counts as new (tinyh264,
 * seeing all of it, may store it). false: an id tinyh264 refuses (past 255,
 * h264bsdDecodePicParamSet), a damaged set. */
static bool pps_stored(const uint8_t *nal, uint32_t len, sets_t *st)
{
    u8 head[16];   /* a start code, the NAL header and an Exp-Golomb id: 9 bytes at most, emulation prevention included */
    u32 n = len < sizeof(head) ? len : sizeof(head), read, id;
    memcpy(head, nal, n);
    if (n < len && head[n - 3] == 0 && head[n - 2] == 0 && head[n - 1] == 3) {
        n--;   /* an emulation prevention byte whose next byte is past the copy */
    }
    strmData_t strm;
    nalUnit_t unit;
    if (h264bsdExtractNalUnit(head, n, &strm, &read) == HANTRO_OK && h264bsdDecodeNalUnit(&strm, &unit) == HANTRO_OK &&
        unit.nalUnitType == NAL_PIC_PARAM_SET && h264bsdDecodeExpGolombUnsigned(&strm, &id) == HANTRO_OK) {
        if (id >= MAX_NUM_PIC_PARAM_SETS) {
            return false;
        }
        if (!take_id(st->m.pps_ids, id)) {
            return true;   /* stored: the store reuses its block */
        }
    }
    st->now += BLOCK(sizeof(picParamSet_t));
    st->most = st->now > st->most ? st->now : st->most;
    return true;
}

/* Folds one parameter set (its NAL unit, from its start code if it has one; type: its header's) into what the
 * access unit asks: the most of the sequence parameter sets' refs and bytes, and an unread one wins. */
static muse_vdec_sps_t needs_add(muse_vdec_sps_t got, muse_vdec_needs_t *acc, uint8_t type, const uint8_t *nal,
                                 uint32_t len, sets_t *st)
{
    muse_vdec_needs_t n = { 0 };
    if (got == MUSE_VDEC_SPS_UNREAD) {
        return got;
    }
    if (type == NAL_SEQ_PARAM_SET) {
        if (sps_needs(nal, len, st, &n) == MUSE_VDEC_SPS_UNREAD) {
            return MUSE_VDEC_SPS_UNREAD;
        }
    } else if (!pps_stored(nal, len, st)) {
        return MUSE_VDEC_SPS_UNREAD;
    }
    acc->refs = acc->refs > n.refs ? acc->refs : n.refs;
    acc->bytes = acc->bytes > n.bytes ? acc->bytes : n.bytes;
    return MUSE_VDEC_SPS_READ;
}

static bool is_set(uint8_t type)
{
    return type == NAL_SEQ_PARAM_SET || type == NAL_PIC_PARAM_SET;
}

/* An IDR slice (NAL unit type 5) in the access unit: muse_vdec_decode keeps its sets. */
static bool au_has_idr(const uint8_t *buf, uint32_t len)
{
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

muse_vdec_sps_t muse_vdec_sps_needs(const uint8_t *au, uint32_t len, const muse_vdec_mem_t *stored,
                                    muse_vdec_needs_t *out)
{
    muse_vdec_sps_t got = MUSE_VDEC_SPS_NONE;
    sets_t st = { 0 };
    if (stored) {
        st.m = *stored;
    }
    memcpy(st.cur, st.m.sps_arrays, sizeof(st.cur));
    for (u32 i = 0; i < MAX_NUM_SEQ_PARAM_SETS; i++) {
        st.now += st.cur[i];
    }
    size_t before = st.most = st.now;
    *out = (muse_vdec_needs_t){ 0 };
    /* No start code first: one NAL unit to tinyh264 (muse_vdec_may_realloc). */
    if (len && (len <= 3 || au[0] || au[1] || (au[2] & 0xfe))) {
        got = is_set(au[0] & 0x1f) ? needs_add(got, out, au[0] & 0x1f, au, len, &st) : got;
    } else {
        for (uint32_t i = 0; i + 3 < len; i++) {
            if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
                if (is_set(au[i + 3] & 0x1f)) {
                    uint32_t end = i + 4;
                    while (end + 2 < len && !(au[end] == 0 && au[end + 1] == 0 && au[end + 2] == 1)) {
                        end++;
                    }
                    if (end + 2 >= len) {
                        end = len;
                    }
                    got = needs_add(got, out, au[i + 3] & 0x1f, au + i, end - i, &st);
                }
                i += 2;
            }
        }
    }
    if (got != MUSE_VDEC_SPS_UNREAD) {
        out->sets = st.now > before ? st.now - before : 0;
        out->at_once = st.most - before;   /* never below: most starts there */
        /* A keyframe that makes a picture copies the active sets over the kept
         * copy, the new one made before the old one goes. */
        out->copy = au_has_idr(au, len) ? st.m.kept : 0;
    }
    return got;
}

size_t muse_vdec_open_bytes(void)
{
    return dec_bytes(0, 0, 0);
}

muse_vdec_mem_t muse_vdec_memory(const muse_vdec_t *d)
{
    muse_vdec_mem_t m = { .open = d != NULL };
    const storage_t *s = d ? d->h264 : NULL;
    if (!s) {
        return m;
    }
    m.idle = h264_idle(s);
    for (u32 i = 0; i < MAX_NUM_SEQ_PARAM_SETS; i++) {
        m.sps_ids |= (uint32_t)(s->sps[i] != NULL) << i;
        m.sps_arrays[i] = s->sps[i] ? (uint16_t)sps_arrays(s->sps[i]) : 0;
    }
    m.kept_arrays = s->goodSps ? (uint16_t)sps_arrays(s->goodSps) : 0;
    m.kept = s->goodSps && s->goodPps ? BLOCK(sizeof(seqParamSet_t)) + m.kept_arrays + BLOCK(sizeof(picParamSet_t)) : 0;
    for (u32 i = 0; i < MAX_NUM_PIC_PARAM_SETS; i++) {
        m.pps_ids[i / 32] |= (uint32_t)(s->pps[i] != NULL) << (i % 32);
    }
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
     * (h264bsdActivateParamSets), and the picture's kept copy then takes its
     * arrays (h264bsdKeepParamSets). */
    for (u32 i = 0; i < MAX_NUM_SEQ_PARAM_SETS; i++) {
        const seqParamSet_t *sps = s->sps[i];
        if (sps && !(s->lockWidthMbs && (sps->picWidthInMbs != s->lockWidthMbs ||
                                         sps->picHeightInMbs != s->lockHeightMbs ||
                                         sps->profileIdc != s->lockProfileIdc))) {
            size_t b = sps_bytes(sps) + kept_growth(m.sps_arrays[i], m.kept_arrays);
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
    free(d->same[0]);
    free(d->same[1]);
    free(d);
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

/* Only parameter sets (SPS, PPS; access unit delimiters too), at least one:
 * an access unit that may rightly make no picture. Read before decoding (the
 * decoder edits its input in place). */
static bool au_ps_only(const uint8_t *buf, uint32_t len)
{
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
            free(d->same[0]);
            free(d->same[1]);
            d->same[0] = malloc(mbs);   /* internal RAM: read once per macroblock per picture */
            d->same[1] = malloc(mbs);
            if (!d->same[0] || !d->same[1]) {
                free(d->same[0]);
                free(d->same[1]);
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
             * memory for the copies the format still locks (the next
             * keyframe tries the copies again). */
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
