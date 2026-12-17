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

/* The UI with LVGL's PNG decoder registered, as lv_init() does in the apps firmware (CONFIG_LV_USE_LODEPNG): once
 * it starts, a picture whose first pixels are a PNG file's bytes is drawn as its pixels, never decoded as a file. */
#undef NDEBUG
#include <assert.h>
#include "sim_board.h"
#include "sim_platform.h"
#include "sim_services.h"
#include "../../components/muse/muse_ui.c"
#include "src/libs/lodepng/lodepng.h"

int main(void)
{
    sim_time_reset();
    sim_services_reset();
    lv_init();
    lv_lodepng_init();   /* as lv_init() does with CONFIG_LV_USE_LODEPNG */
    muse_state_init();
    muse_board = sim_board_get();
    assert(muse_ui_start() == ESP_OK);

    /* A PNG with 16-bit channels, as a picture's first pixels (a whole screen's RGB565, as display.draw_url's). */
    static uint16_t rgba[32 * 32 * 4];
    for (size_t i = 0; i < sizeof(rgba) / sizeof(rgba[0]); i++) {
        rgba[i] = (uint16_t)(i * 2654435761u);
    }
    unsigned char *file = NULL;
    size_t len = 0;
    assert(lodepng_encode_memory(&file, &len, (const unsigned char *)rgba, 32, 32, LCT_RGBA, 16) == 0 && file);
    size_t bytes = (size_t)s_w * s_h * sizeof(uint16_t);
    uint8_t *pixels = calloc(1, bytes);
    assert(pixels && len <= bytes);
    memcpy(pixels, file, len);
    lv_free(file);
    lv_image_dsc_t dsc = {
        .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = s_w, .h = s_h,
                   .stride = s_w * sizeof(uint16_t)},
        .data_size = bytes,
        .data = pixels,
    };
    lv_image_decoder_dsc_t d;
    assert(lv_image_decoder_open(&d, &dsc, NULL) == LV_RESULT_OK);
    assert(d.decoder && (!d.decoder->name || strcmp(d.decoder->name, "LODEPNG")));
    assert(d.decoded && d.decoded->header.cf == LV_COLOR_FORMAT_RGB565 && d.decoded->header.w == s_w);
    lv_image_decoder_close(&d);
    lv_obj_t *shown = lv_image_create(lv_screen_active());
    lv_image_set_src(shown, &dsc);
    lv_refr_now(NULL);   /* drawn as its pixels */
    lv_obj_delete(shown);
    free(pixels);
    lv_deinit();
    puts("UI pictures: pixels that spell a PNG are drawn as pixels");
}
