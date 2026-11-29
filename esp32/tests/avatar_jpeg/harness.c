/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "avatar_jpeg.h"
#include "esp_heap_caps.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

size_t fake_psram_free = 32u * 1024 * 1024;
long fake_live_blocks;
/* avatar_webp.c's allocator, without linking libwebp. */
void *muse_webp_malloc(size_t size) { return heap_caps_malloc(size, MALLOC_CAP_SPIRAM); }
void muse_webp_free(void *p) { heap_caps_free(p); }

static uint8_t *load(const char *root, const char *name, size_t *len) {
    char path[2048];
    snprintf(path, sizeof(path), "%s/%s.jpg", root, name);
    FILE *f = fopen(path, "rb"); assert(f);
    assert(!fseek(f, 0, SEEK_END)); long n = ftell(f); assert(n > 0);
    rewind(f); uint8_t *data = malloc(n); assert(data);
    assert(fread(data, 1, n, f) == (size_t)n); fclose(f); *len = n; return data;
}
static void rgb(uint16_t px, int *r, int *g, int *b) { *r = px >> 11 << 3; *g = (px >> 5 & 63) << 2; *b = (px & 31) << 3; }
static int near(int a, int b) { return abs(a - b) <= 24; }

int main(int argc, char **argv) {
    assert(argc == 2);
    size_t len; avatar_webp_result_t r, bad;
    uint8_t *bytes = load(argv[1], "red", &len);
    assert(avatar_jpeg_decode(bytes, len, 466, &r));
    assert(r.width == 16 && r.height == 8 && r.pixels[0] == 0xf800 && r.pixels[16 * 8 - 1] == 0xf800);
    muse_webp_free(r.pixels); assert(!fake_live_blocks);
    /* Every truncation fails cleanly and frees what it took. */
    for (size_t n = 0; n < len; n++) {
        bool ok = avatar_jpeg_decode(bytes, n, 466, &bad);
        if (ok) muse_webp_free(bad.pixels);   /* stb_image may accept a JPEG missing only its EOI */
        else assert(bad.error);
        assert(!fake_live_blocks);
    }
    assert(!avatar_jpeg_decode(bytes, len, 0, &bad) && !avatar_jpeg_decode(NULL, len, 466, &bad));
    free(bytes);

    /* The stock avatars' stills: 1600x1600 progressive, scaled to the panel. */
    bytes = load(argv[1], "gradient1600-progressive", &len);
    assert(avatar_jpeg_decode(bytes, len, 466, &r));
    assert(r.width == 466 && r.height == 466);
    int cr, cg, cb;
    rgb(r.pixels[0], &cr, &cg, &cb); assert(near(cr, 0) && near(cg, 0) && near(cb, 128));
    rgb(r.pixels[466 * 466 - 1], &cr, &cg, &cb); assert(near(cr, 255) && near(cg, 255) && near(cb, 128));
    printf("1600px progressive decode: input=%zu peak=%zu\n", len, r.peak_bytes);
    assert(r.peak_bytes >= (size_t)1600 * 1600 * 6);
    muse_webp_free(r.pixels); assert(!fake_live_blocks);
    /* Not enough PSRAM for its peak: refused before decoding. */
    fake_psram_free = 8u * 1024 * 1024;
    assert(!avatar_jpeg_decode(bytes, len, 466, &bad) && !strcmp(bad.error, "no_memory"));
    assert(!fake_live_blocks);
    free(bytes);

    /* Not a JPEG. */
    static const uint8_t riff[] = "RIFF\0\0\0\0WEBPVP8 ";
    assert(!avatar_jpeg_decode(riff, sizeof riff, 466, &bad) && bad.error);
    puts("JPEG: RGB565, progressive scaled decode, memory refusal, truncated and foreign input passed");
}
