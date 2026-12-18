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

/* Muse's activity in the face's caption area, with the production UI.
 * Arguments: width height round (default: the simulator's board). */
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

/* Research activity uses the existing caption area, below the avatar,
 * while the header keeps the short mode label. */
static const lv_font_t *check_fits(const char *text)
{
    muse_state_set_presence(MUSE_PRESENCE_BUSY, text);
    update_status(MUSE_MODE_IDLE, 1.0f);
    lv_obj_update_layout(lv_screen_active());
    assert(!strcmp(lv_label_get_text(s_caption_lbl), text));
    assert(!lv_obj_has_flag(s_caption_lbl, LV_OBJ_FLAG_HIDDEN));
    assert(!strcmp(lv_label_get_text(s_state_lbl), muse_lang_status("Working")));
    const lv_font_t *font = lv_obj_get_style_text_font(s_caption_lbl, 0);
    assert(lv_obj_get_height(s_caption_lbl) >= lv_font_get_line_height(font));
    lv_area_t a;
    lv_obj_get_coords(s_caption_lbl, &a);
    assert(a.y1 >= s_h / 2);
    if (muse_board->round) {
        /* Every corner of the band inside the circle, as the header's check:
         * the chord at whichever edge sits further from the center. */
        double r = (s_w < s_h ? s_w : s_h) / 2.0;
        double dtop = fabs(s_h / 2.0 - a.y1), dbot = fabs((a.y2 + 1) - s_h / 2.0);
        double d = dtop > dbot ? dtop : dbot;
        assert(d < r && lv_obj_get_width(s_caption_lbl) <= 2 * sqrt(r * r - d * d) + 1);
    }
    return font;
}

/* A board's own caption (a reset warning, a volume line) keeps the line while
 * Muse researches; activity returns once it clears. */
static void show_ready(void);
static void check_local_caption_priority(void)
{
    muse_state_set_presence(MUSE_PRESENCE_BUSY, "Checking products");
    update_status(MUSE_MODE_IDLE, 3.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Checking products"));
    muse_state_set_caption("Release to reset");
    update_status(MUSE_MODE_IDLE, 3.5f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Release to reset"));
    muse_state_set_caption("%s", "");
    update_status(MUSE_MODE_IDLE, 4.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Checking products"));
    /* An owner's caption (a hold warning, muse_state_set_caption_owned) is never
     * covered, even one already on the line when research begins. */
    show_ready();
    uint32_t t = muse_state_set_caption_owned("Hold to power off");
    update_status(MUSE_MODE_IDLE, 4.5f);
    muse_state_set_presence(MUSE_PRESENCE_BUSY, "Checking products");
    update_status(MUSE_MODE_IDLE, 5.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Hold to power off"));
    assert(muse_state_replace_caption(t, ""));
    update_status(MUSE_MODE_IDLE, 5.5f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Checking products"));
    /* A caption already on the line when research began is covered, but asking
     * for it AGAIN (the same bytes: a repeated wheel turn) is news and takes
     * the line back. */
    show_ready();
    muse_state_set_caption("No reply yet");
    update_status(MUSE_MODE_IDLE, 6.0f);
    muse_state_set_presence(MUSE_PRESENCE_BUSY, "Checking products");
    update_status(MUSE_MODE_IDLE, 6.5f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Checking products"));
    muse_state_set_caption("No reply yet");
    update_status(MUSE_MODE_IDLE, 7.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "No reply yet"));
    muse_state_set_caption("%s", "");
    update_status(MUSE_MODE_IDLE, 7.5f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Checking products"));
}

static void show_ready(void)
{
    muse_state_set_presence(MUSE_PRESENCE_IDLE, "online");
    update_status(MUSE_MODE_IDLE, 2.0f);
    assert(strcmp(lv_label_get_text(s_state_lbl), muse_lang_status("Ready")) == 0);
}

/* Approval status still uses the header until approval controls are supported. */
static void check_approval_header(const char *text)
{
    muse_state_set_presence(MUSE_PRESENCE_APPROVAL, text);
    update_status(MUSE_MODE_IDLE, 6.0f);
    lv_obj_update_layout(lv_screen_active());
    assert(lv_label_get_long_mode(s_state_lbl) == LV_LABEL_LONG_MODE_DOTS);
    const lv_font_t *font = lv_obj_get_style_text_font(s_state_lbl, 0);
    assert(lv_obj_get_height(s_state_lbl) >= lv_font_get_line_height(font));
    if (muse_board->round) {
        lv_area_t a;
        lv_obj_get_coords(s_state_lbl, &a);
        double r = (s_w < s_h ? s_w : s_h) / 2.0, d = s_h / 2.0 - (a.y1 + a.y2 + 1) / 2.0;
        assert(lv_obj_get_width(s_state_lbl) <= 2 * sqrt(r * r - d * d) + 1);
    }
}

static void check_volume_caption_priority(void)
{
    muse_state_set_caption("%s", "");
    muse_state_set_presence(MUSE_PRESENCE_BUSY, "Checking products");
    update_status(MUSE_MODE_IDLE, 7.0f);
    volume_watch();   /* seed the change counter, as the frame does */
    muse_settings_set_volume_by(40, MUSE_VOL_BY_PHONE);
    volume_watch();
    update_status(MUSE_MODE_IDLE, 8.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Set by phone: 40%"));
    assert(!lv_obj_has_flag(s_caption_lbl, LV_OBJ_FLAG_HIDDEN));

    sim_time_advance_us(2000000);
    muse_settings_set_volume_by(0, MUSE_VOL_BY_PHONE);
    volume_watch();
    update_status(MUSE_MODE_IDLE, 10.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Set by phone: muted"));
    sim_time_advance_us(2000000);
    update_status(MUSE_MODE_IDLE, 12.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Set by phone: muted"));
    sim_time_advance_us(MUSE_HINT_MS * 1000LL - 2000000 + 100000);
    update_status(MUSE_MODE_IDLE, 13.1f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Checking products"));

    muse_settings_set_volume_by(55, MUSE_VOL_BY_BENCH);
    volume_watch();
    update_status(MUSE_MODE_IDLE, 14.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Set by bench: 55%"));
    muse_state_set_presence(MUSE_PRESENCE_IDLE, "online");
    update_status(MUSE_MODE_IDLE, 15.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Set by bench: 55%"));
    sim_time_advance_us(MUSE_HINT_MS * 1000LL + 100000);
    update_status(MUSE_MODE_IDLE, 18.1f);
    assert(lv_obj_has_flag(s_caption_lbl, LV_OBJ_FLAG_HIDDEN));
    muse_state_set_presence(MUSE_PRESENCE_UNKNOWN, NULL);
    update_status(MUSE_MODE_IDLE, 19.0f);
    assert(lv_obj_has_flag(s_caption_lbl, LV_OBJ_FLAG_HIDDEN));
}

int main(int argc, char **argv)
{
    sim_time_reset();
    sim_services_reset();
    lv_init();
    muse_state_init();
    test_board = *sim_board_get();
    if (argc == 4) {
        test_board.width = atoi(argv[1]);
        test_board.height = atoi(argv[2]);
        test_board.round = atoi(argv[3]) != 0;
    }
    /* Without touch, a board draws the face with the state label, not the v1.0 home. */
    test_board.touch = false;
    test_board.touch_talk = false;
    test_board.display_start = test_display_start;
    muse_board = &test_board;
    assert(muse_ui_start() == ESP_OK);
    assert(!s_home);
    s_idle_name = MODE_NAMES[MUSE_MODE_IDLE];   /* on Wi-Fi with Muse reachable (update_chrome) */

    /* Each order of a plain label and an accented one (the Latin font):
     * whichever comes first, the second still fits its own font. */
    const lv_font_t *plain = check_fits("Checking the snow forecast");
    const lv_font_t *accented = check_fits("Vérification météo");
    assert(plain != accented);
    show_ready();
    check_fits("Vérification météo");
    check_fits("Checking the snow forecast");

    /* A status-only change refreshes the caption, even without a new reply. */
    check_fits("Checking products");
    check_fits("Comparing options");
    muse_state_set_hint("Local hint");
    update_status(MUSE_MODE_IDLE, 2.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Local hint"));
    muse_state_set_caption("Previous reply");
    check_fits("Comparing options");
    show_ready();
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Previous reply"));
    muse_state_set_presence(MUSE_PRESENCE_BUSY, "Checking products");
    muse_state_set_caption("Spoken reply");
    update_status(MUSE_MODE_SPEAKING, 3.0f);
    assert(!strcmp(lv_label_get_text(s_reply_lbl ? s_reply_lbl : s_caption_lbl), "Spoken reply"));
    if (s_reply_lbl) assert(lv_obj_has_flag(s_caption_lbl, LV_OBJ_FLAG_HIDDEN));
    update_status(MUSE_MODE_IDLE, 4.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Checking products"));
    muse_state_set_presence(MUSE_PRESENCE_UNKNOWN, NULL);
    update_status(MUSE_MODE_IDLE, 5.0f);
    assert(!strcmp(lv_label_get_text(s_caption_lbl), "Spoken reply"));

    check_volume_caption_priority();
    check_local_caption_priority();

    /* An approval wakes this face to say so. */
    muse_state_set_asleep(true);
    muse_state_set_presence(MUSE_PRESENCE_APPROVAL, "Needs approval");
    assert(!muse_state_asleep());
    check_approval_header("Vérification requise");
    check_approval_header("Approval needed");
    show_ready();
    return 0;
}
