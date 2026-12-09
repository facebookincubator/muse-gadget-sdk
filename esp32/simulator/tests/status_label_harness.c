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

/* Muse's status in the face's state label, with the production UI. */
#undef NDEBUG
#include <assert.h>
#include "sim_board.h"
#include "sim_platform.h"
#include "sim_services.h"
#include "../../components/muse/muse_ui.c"

/* The server's label is one line, as tall as the font its script takes. */
static const lv_font_t *check_fits(const char *text)
{
    muse_state_set_presence(MUSE_PRESENCE_BUSY, text);
    update_status(MUSE_MODE_IDLE, 1.0f);
    lv_obj_update_layout(lv_screen_active());
    assert(strcmp(lv_label_get_text(s_state_lbl), text) == 0);
    const lv_font_t *font = lv_obj_get_style_text_font(s_state_lbl, 0);
    assert(lv_obj_get_height(s_state_lbl) >= lv_font_get_line_height(font));
    return font;
}

int main(void)
{
    sim_time_reset();
    sim_services_reset();
    lv_init();
    muse_state_init();
    /* The face with the state label: without touch, a board draws it, not the v1.0 home. */
    static muse_board_t board;
    board = *sim_board_get();
    board.touch = false;
    board.touch_talk = false;
    muse_board = &board;
    assert(muse_ui_start() == ESP_OK);
    assert(!s_home && !s_small);
    s_idle_name = MODE_NAMES[MUSE_MODE_IDLE];   /* on Wi-Fi with Muse reachable (update_chrome) */

    const lv_font_t *accented = check_fits("Đang tìm");   /* the Latin font */
    const lv_font_t *plain = check_fits("Checking forecast");   /* then Montserrat 20, a taller line */
    assert(accented != plain && lv_font_get_line_height(plain) > lv_font_get_line_height(accented));
    check_fits("Đang tìm");

    /* An approval wakes this face to say so. */
    muse_state_set_asleep(true);
    muse_state_set_presence(MUSE_PRESENCE_APPROVAL, "Needs approval");
    assert(!muse_state_asleep());

    /* Back to Ready when Muse is idle. */
    muse_state_set_presence(MUSE_PRESENCE_IDLE, "online");
    update_status(MUSE_MODE_IDLE, 2.0f);
    assert(strcmp(lv_label_get_text(s_state_lbl), muse_lang_status("Ready")) == 0);
    return 0;
}
