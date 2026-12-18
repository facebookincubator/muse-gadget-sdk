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

/* Muse's canvas on a screen big enough for more than the renderer draws (muse_pixel.h's MUSE_PIXEL_MAX_PX), on the
 * v1.0 home and, with argument "face", on the face with a board avatar size past it: the largest the renderer draws,
 * and drawing it reads only the renderer's map (the address sanitizer in the sanitizer build). */
#undef NDEBUG
#include <assert.h>
#include "sim_board.h"
#include "sim_platform.h"
#include "sim_services.h"
#include "../../components/muse/muse_ui.c"

static muse_board_t test_board;

static lv_display_t *test_display_start(lv_indev_t **touch_input)
{
    lv_display_t *display = sim_board_get()->display_start(touch_input);
    lv_display_set_resolution(display, test_board.width, test_board.height);
    return display;
}

int main(int argc, char **argv)
{
    bool face = argc > 1 && !strcmp(argv[1], "face");
    sim_time_reset();
    sim_services_reset();
    lv_init();
    muse_state_init();
    test_board = *sim_board_get();
    test_board.round = false;
    test_board.width = test_board.height = 3 * MUSE_PIXEL_MAX_PX;
    if (face) {
        test_board.touch = false;   /* the face, not the v1.0 home */
        test_board.touch_talk = false;
        test_board.avatar_px = 2 * MUSE_PIXEL_MAX_PX;
    }
    test_board.display_start = test_display_start;
    muse_board = &test_board;
    assert(muse_ui_start() == ESP_OK);
    assert(!s_home == face);
    assert(s_canvas_px == MUSE_PIXEL_MAX_PX);

    muse_state_set_asleep(false);
    for (int mode = MUSE_MODE_IDLE; mode <= MUSE_MODE_SPEAKING; mode++) {
        muse_state_set_mode((muse_mode_t)mode);
        frame_tick(NULL);
        lv_refr_now(NULL);   /* draws Muse through the strip decoder */
    }
    /* Every strip of the canvas, as LVGL asks for them. */
    lv_image_decoder_dsc_t decoder = {.header = s_muse_src.header};
    assert(decoder.header.w == MUSE_PIXEL_MAX_PX && decoder.header.h == MUSE_PIXEL_MAX_PX);
    assert(muse_dec_open(NULL, &decoder) == LV_RESULT_OK);
    lv_area_t full = {0, 0, s_canvas_px - 1, s_canvas_px - 1}, area = {.y1 = LV_COORD_MIN};
    int strips = 0;
    while (muse_dec_get_area(NULL, &decoder, &full, &area) == LV_RESULT_OK) {
        strips++;
    }
    assert(area.y2 == full.y2 && strips > 0);
    muse_dec_close(NULL, &decoder);
    lv_deinit();
    printf("avatar canvas (%s): the renderer's largest, drawn within its map\n", face ? "face" : "home");
}
