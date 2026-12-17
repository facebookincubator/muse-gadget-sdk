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

/* An app's pictures (components/muse_apps/muse_apps_ui.c) against this LVGL with its PNG decoder, as the apps
 * firmware builds it (CONFIG_LV_USE_LODEPNG): a PNG is decoded within its header's bounds (pictures whose image
 * data inflates past the rows the header declares are refused before more is inflated), and an image whose
 * pixels start with a PNG file's bytes is drawn as its pixels, not decoded as a file.
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../components/muse_apps/muse_apps_ui.c"
#include "src/image/lv_image_decoder_private.h"   /* a decoder's name and what it decoded */

/* With the address sanitizer, every block asked for is seen (its allocator's hook). */
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define HARNESS_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define HARNESS_ASAN 1
#endif
#ifdef HARNESS_ASAN
int __sanitizer_install_malloc_and_free_hooks(void (*malloc_hook)(const volatile void *, size_t),
                                              void (*free_hook)(const volatile void *));   /* the runtime's */
static volatile size_t s_largest;
static volatile bool s_watch;
static void on_malloc(const volatile void *p, size_t size)
{
    (void)p;
    if (s_watch && size > s_largest) {
        s_largest = size;
    }
}
static void on_free(const volatile void *p) { (void)p; }
#endif

/* ---- The runtime, the app view and ESP-IDF, as far as the object table needs them ---- */

static lv_obj_t *s_root;
void muse_app_view_lock(void) {}
void muse_app_view_unlock(void) {}
lv_obj_t *muse_app_view_root(void) { return s_root; }
void muse_app_view_size(int *w, int *h, bool *round)
{
    *w = 320;
    *h = 240;
    *round = false;
}
unsigned muse_app_view_buttons_present(void) { return 0; }
void muse_app_view_set_nav(muse_app_view_nav_fn fn) { (void)fn; }
muse_link_state_t muse_link_state(void) { return (muse_link_state_t)0; }

void muse_apps_ui_lock(void) {}
bool muse_apps_post(int type, int a, int b)
{
    (void)type;
    (void)a;
    (void)b;
    return true;
}
int32_t muse_apps_vm_path(const char *path, char *out, size_t cap)
{
    (void)path;
    (void)out;
    (void)cap;
    return GADGET_ERR_ARG;
}
bool muse_apps_vm_file_read(const char *path, size_t max_bytes, int timeout_ms, uint8_t **out, size_t *len,
                            char *err, size_t err_len)
{
    (void)path;
    (void)max_bytes;
    (void)timeout_ms;
    (void)out;
    (void)len;
    snprintf(err, err_len, "no VM here");
    return false;
}
int32_t muse_apps_store_file_load(const char *name, size_t max, uint8_t **out, size_t *len)
{
    (void)name;
    (void)max;
    (void)out;
    (void)len;
    return GADGET_ERR_ARG;
}
int32_t muse_apps_gadget_path(const char *path, char *name, size_t cap)
{
    (void)path;
    (void)name;
    (void)cap;
    return GADGET_ERR_ARG;
}
void muse_apps_lvgl_release(lv_obj_t *root) { (void)root; }
void muse_apps_lvgl_object_gone(int32_t handle) { (void)handle; }
int32_t muse_apps_canvas_size(lv_obj_t *obj, void **ext, bool width, int32_t px)
{
    (void)obj;
    (void)ext;
    (void)width;
    (void)px;
    return GADGET_ERR_ARG;
}
int32_t muse_apps_canvas_resize(lv_obj_t *obj, void **ext, int32_t w, int32_t h)
{
    (void)obj;
    (void)ext;
    (void)w;
    (void)h;
    return GADGET_ERR_ARG;
}
int32_t muse_apps_canvas_get_size(void *ext, bool width)
{
    (void)ext;
    (void)width;
    return 0;
}
void muse_apps_canvas_free(void *ext) { (void)ext; }

esp_pthread_cfg_t esp_pthread_get_default_config(void) { return (esp_pthread_cfg_t){0}; }
esp_err_t esp_pthread_get_cfg(esp_pthread_cfg_t *cfg)
{
    (void)cfg;
    return ESP_FAIL;
}
esp_err_t esp_pthread_set_cfg(const esp_pthread_cfg_t *cfg)
{
    (void)cfg;
    return ESP_OK;
}
void *heap_caps_malloc(size_t size, uint32_t caps) { (void)caps; return malloc(size); }
void *heap_caps_calloc(size_t n, size_t size, uint32_t caps) { (void)caps; return calloc(n, size); }
void *heap_caps_aligned_alloc(size_t alignment, size_t size, uint32_t caps)
{
    (void)caps;
    return aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
}
void heap_caps_free(void *p) { free(p); }
void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
{
    (void)level;
    (void)tag;
    (void)format;
}

/* The app's budget: what's charged to it, and the budget (a test lowers it). */
static size_t s_charged, s_budget = SIZE_MAX;
bool muse_apps_charge(size_t bytes)
{
    if (bytes > s_budget - s_charged) {
        return false;
    }
    s_charged += bytes;
    return true;
}
void muse_apps_uncharge(size_t bytes) { s_charged = bytes > s_charged ? 0 : s_charged - bytes; }
/* As the firmware's (muse_apps.c): what the module allocates comes from the same budget. */
#define HDR sizeof(max_align_t)
void *muse_apps_alloc(size_t bytes)
{
    if (bytes > s_budget - s_charged || bytes > SIZE_MAX - HDR) {
        return NULL;
    }
    size_t *h = malloc(HDR + bytes);
    if (!h) {
        return NULL;
    }
    *h = bytes;
    s_charged += bytes;
    return (char *)h + HDR;
}
void *muse_apps_calloc(size_t n, size_t size)
{
    void *p = size && n > SIZE_MAX / size ? NULL : muse_apps_alloc(n * size);
    return p ? memset(p, 0, n * size) : NULL;
}
void muse_apps_free(void *p)
{
    if (p) {
        size_t *h = (size_t *)((char *)p - HDR);
        muse_apps_uncharge(*h);
        free(h);
    }
}


static void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    (void)area;
    (void)px;
    lv_display_flush_ready(disp);
}

static int32_t make(int32_t type)
{
    int32_t h = gadget_ui_create(NULL, type, GADGET_UI_ROOT);
    assert(h > 0);
    return h;
}

/* A PNG of w x h pixels (colour type, `depth` bits a channel, Adam7 or not) with every pixel set. */
static unsigned char *png_of(unsigned w, unsigned h, LodePNGColorType type, unsigned depth, bool adam7, size_t *len)
{
    LodePNGColorMode mode = lodepng_color_mode_make(type, depth);
    size_t bytes = ((size_t)w * lodepng_get_bpp(&mode) + 7) / 8 * h;
    unsigned char *pixels = malloc(bytes);
    assert(pixels);
    for (size_t i = 0; i < bytes; i++) {
        pixels[i] = (unsigned char)(i * 37 + 11);
    }
    LodePNGState st;
    lodepng_state_init(&st);
    st.info_raw.colortype = st.info_png.color.colortype = type;
    st.info_raw.bitdepth = st.info_png.color.bitdepth = depth;
    st.encoder.auto_convert = 0;
    st.info_png.interlace_method = adam7 ? 1 : 0;
    unsigned char *out = NULL;
    assert(lodepng_encode(&out, len, pixels, w, h, &st) == 0 && out);
    lodepng_state_cleanup(&st);
    free(pixels);
    return out;
}

/* A PNG whose header declares w x h pixels (8-bit `type`) and whose image data inflates to `inflated` bytes, far
 * more than its scanlines. */
static unsigned char *png_inflating_to(unsigned w, unsigned h, LodePNGColorType type, size_t inflated, size_t *len)
{
    unsigned char *zeros = calloc(1, inflated), *z = NULL, *out = NULL;
    size_t zlen = 0, olen = 8;
    assert(zeros);
    LodePNGCompressSettings cs;
    lodepng_compress_settings_init(&cs);
    assert(lodepng_zlib_compress(&z, &zlen, zeros, inflated, &cs) == 0);
    free(zeros);
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    const unsigned char ihdr[13] = {w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h, 8, type, 0, 0, 0};
    out = lv_malloc(olen);
    assert(out);
    memcpy(out, sig, sizeof(sig));
    assert(!lodepng_chunk_create(&out, &olen, sizeof(ihdr), "IHDR", ihdr));
    assert(!lodepng_chunk_create(&out, &olen, zlen, "IDAT", z));
    assert(!lodepng_chunk_create(&out, &olen, 0, "IEND", NULL));
    lv_free(z);
    *len = olen;
    return out;
}

/* Sets a picture on the image: its result, and the largest block asked for while it decoded (0 without the
 * address sanitizer). */
static int32_t set_watching(int32_t img, unsigned char *png, size_t len, size_t *largest)
{
#ifdef HARNESS_ASAN
    s_largest = 0;
    s_watch = true;
#endif
    int32_t err = gadget_ui_image_set(NULL, img, png, (uint32_t)len);
#ifdef HARNESS_ASAN
    s_watch = false;
    *largest = s_largest;
#else
    *largest = 0;
#endif
    lv_free(png);
    return err;
}

static int32_t show(int32_t img, unsigned w, unsigned h, LodePNGColorType type, unsigned depth, bool adam7,
                    size_t *largest)
{
    size_t len;
    unsigned char *png = png_of(w, h, type, depth, adam7, &len);
    return set_watching(img, png, len, largest);
}

int main(void)
{
    static uint8_t buf[320 * 24 * 2];
    lv_init();
    lv_lodepng_init();   /* as lv_init() does in the apps firmware (CONFIG_LV_USE_LODEPNG) */
    lv_display_t *disp = lv_display_create(320, 240);
    lv_display_set_buffers(disp, buf, NULL, sizeof(buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush);
    s_root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_root);   /* as muse_app_view.c makes it */
    lv_obj_set_size(s_root, 320, 240);
    muse_apps_ui_start();

#ifdef HARNESS_ASAN
    assert(__sanitizer_install_malloc_and_free_hooks(on_malloc, on_free));
#else
    puts("(no address sanitizer: the largest block isn't checked)");
#endif
    const size_t limit = (size_t)s_ui->pixel_limit * 4;   /* the most any picture of the app's may take, as RGBA */
    size_t len, largest;

    /* Pictures an app sets show: at odd sizes, plain and Adam7, in colour and in grey, a byte or a bit a channel,
     * and one as tall and narrow as the app's pixels allow. */
    int32_t img = make(GADGET_W_IMAGE);
    assert(show(img, 37, 23, LCT_RGBA, 8, false, &largest) == 0);
    assert(show(img, 37, 23, LCT_RGBA, 8, true, &largest) == 0);
    assert(show(img, 13, 7, LCT_GREY, 1, true, &largest) == 0);
    unsigned tall = s_ui->pixel_limit * 3 / 4;
    assert(show(img, 1, tall, LCT_GREY, 8, false, &largest) == 0);
#ifdef HARNESS_ASAN
    assert(largest > 0);
#endif

    /* Ones whose image data inflates past their scanlines are refused, and their decode never asks for a block
     * bigger than any picture of the app's may take: a 1x1 colour one, and the tall grey one. */
    size_t inflated[2] = {(size_t)8 << 20, (size_t)tall * 2 * 8};
    unsigned heights[2] = {1, tall};
    LodePNGColorType types[2] = {LCT_RGBA, LCT_GREY};
    for (int i = 0; i < 2; i++) {
        unsigned char *png = png_inflating_to(1, heights[i], types[i], inflated[i], &len);
        assert(set_watching(img, png, len, &largest) == GADGET_ERR_ARG);
        assert(largest <= limit);
    }

    /* An image whose first pixels are a PNG file's bytes (one with 16-bit channels) is its pixels: no decoder
     * takes it for a file. */
    unsigned char *file = png_of(32, 32, LCT_RGBA, 16, false, &len);
    static uint16_t pixels[64 * 64];
    assert(len <= sizeof(pixels));
    memcpy(pixels, file, len);
    lv_free(file);
    lv_image_dsc_t dsc = {
        .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = 64, .h = 64, .stride = 128},
        .data_size = sizeof(pixels),
        .data = (const uint8_t *)pixels,
    };
    lv_image_decoder_dsc_t d;
    assert(lv_image_decoder_open(&d, &dsc, NULL) == LV_RESULT_OK);
    assert(d.decoder && (!d.decoder->name || strcmp(d.decoder->name, "LODEPNG")));
    assert(d.decoded && d.decoded->header.cf == LV_COLOR_FORMAT_RGB565 && d.decoded->header.w == 64);
    lv_image_decoder_close(&d);
    lv_obj_t *shown = lv_image_create(s_root);
    lv_image_set_src(shown, &dsc);
    lv_refr_now(NULL);

    assert(gadget_ui_delete(NULL, img) == 0);
    puts("apps pictures: decoded within their header's bounds; pixels are never decoded as a file");
    return 0;
}
