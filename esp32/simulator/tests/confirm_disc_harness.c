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

/*
 * The Confirm disc through LVGL's real input path: a finger's samples go to the
 * touch indev's read callback, lv_indev_read() dispatches them as on the
 * gadget, and muse_ui.c's own callbacks take them. That covers on_pair_ok for
 * the setup and re-setup prompt (an object event on the disc), and
 * on_any_press for the update card (an indev event: the point comes from
 * lv_indev_active()). A tap on the disc (a press and its release on it)
 * confirms each one, at the release; a press that slides off the disc before
 * it lifts confirms nothing; a tap elsewhere confirms nothing, and on the
 * update card it cancels the update. On a screen
 * that went dark under the setup card, the waking tap lands on the sleep
 * cover and confirms nothing; the next tap, once lit, confirms. The asking
 * update card never goes dark. An injected touch (a bench press: muse_touch_real() false) confirms nothing, a
 * setup's, a re-setup's or the update's, in a release build (this one: no test or automation image). While the
 * video view is open over the update card, the card isn't on show: neither its tap nor the board's key confirms the
 * update. Built with CONFIG_MUSE_GADGET_BLE_AUDIO, the BLE gadget's UI, and CONFIG_MUSE_VIDEO; their update, press
 * and video state are the fakes below.
 */
#undef NDEBUG
#define CONFIG_MUSE_GADGET_BLE_AUDIO 1
#define CONFIG_MUSE_VIDEO 1
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "sim_board.h"
#include "sim_platform.h"
#include "sim_services.h"

static int confirms;
static bool test_touch_press(bool talk_key, uint32_t up_seq);
/* muse_input.c's touch order, fed by each read of the panel (read_touch, as muse_touch.c's read does): a read with no
 * finger counts the touch as up under the showing then; a touch-down takes the last such read. */
static uint32_t touch_up_seq, touch_press_seq;
static bool touch_was_down;
static uint32_t test_touch_press_seq(void) { return touch_press_seq; }
static bool s_touch_real = true;   /* the touch is a finger's, not a bench press */
static bool test_touch_real(void) { return s_touch_real; }
#define muse_link_touch_press test_touch_press   /* the setup prompt's confirm, counted */
#define muse_touch_real test_touch_real
#define muse_input_touch_press_seq test_touch_press_seq
#include "../../components/muse/muse_ui.c"
#undef muse_input_touch_press_seq
#undef muse_touch_real
#undef muse_link_touch_press

static bool test_touch_press(bool talk_key, uint32_t up_seq)
{
    (void)talk_key;
    if (muse_link_state() != MUSE_LINK_CONFIRM) {
        return false;
    }
    if (muse_link_prompt_armed() && up_seq == muse_link_prompt_seq()) {   /* armed at its first showing (muse_link.c) */
        confirms++;
    }
    return true;
}

/* The update prompt: mg_ble.c's state for the card, muse_local_press.c's press. */
static uint8_t s_upd_state;
static bool s_prompting;
static int notes, cancels;
uint8_t mg_ble_update_ui(uint8_t *pct) { if (pct) *pct = 0; return s_upd_state; }
void mg_ble_update_ui_clear(void) { s_upd_state = 0; }
const char *mg_ble_update_stop_text(void) { return "Nothing was installed"; }
void mg_ble_update_ui_shown(uint8_t state) { (void)state; }
bool mg_ble_ptt_ready(void) { return false; }
/* Each prompt counted as it starts, and the showing that put it on show: a press counts only if seen up at that
 * showing or later (muse_local_press.c). */
static uint32_t s_gen, s_shown_gen, s_shown_seq;
static bool s_shown_any;
static void ask(void) { s_prompting = true; s_gen++; }
bool muse_local_press_prompting(void) { return s_prompting; }
uint32_t muse_local_press_prompt_gen(void) { return s_gen; }
void muse_local_press_shown(uint32_t gen, uint32_t seq)
{
    if (gen == s_gen) {
        s_shown_gen = gen;
        s_shown_seq = seq;
        s_shown_any = true;
    }
}
bool muse_local_press_note(const char *what, uint32_t up_seq)
{
    (void)what;
    if (!s_prompting || !s_shown_any || s_shown_gen != s_gen || (int32_t)(up_seq - s_shown_seq) < 0) return false;
    notes++;
    s_prompting = false;
    return true;
}
void muse_local_press_cancel(const char *what, uint32_t up_seq)
{
    (void)what;
    (void)up_seq;
    if (s_prompting) { cancels++; s_prompting = false; }
}

/* The video view: open, but this frame not drawn (a call's calling screen or a stall over it), so the frame goes on
 * to the chrome as on the gadget. */
static bool video_open;
bool muse_video_is_open(void) { return video_open; }
bool muse_video_tick(void) { return false; }

static lv_point_t finger;
static bool down;
static void read_touch(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = finger;
    data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (!down) {
        touch_up_seq = muse_link_prompt_seq();
    } else if (!touch_was_down) {
        touch_press_seq = touch_up_seq;
    }
    touch_was_down = down;
}

static void touch(int x, int y, bool pressed)
{
    finger = (lv_point_t){x, y};
    down = pressed;
    sim_time_advance_us(20000);
    lv_indev_read(s_indev);
    lv_obj_update_layout(lv_screen_active());
    lv_obj_update_layout(lv_layer_top());
}

static void tap(int x, int y)
{
    touch(x, y, true);
    touch(x, y, true);
    touch(x, y, false);
}

/* A finger down on the disc's center, dragged slowly (no swipe) to just past the disc's hit area, lifted there. */
static void slide_off(void)
{
    lv_area_t a, hit;
    lv_obj_get_coords(s_pair_code, &a);
    lv_obj_get_click_area(s_pair_code, &hit);
    int x = (a.x1 + a.x2) / 2, y = (a.y1 + a.y2) / 2, to = hit.y2 + 4;
    assert(to < lv_display_get_vertical_resolution(NULL));
    touch(x, y, true);
    touch(x, y, true);
    for (; y < to; y += 2) {
        touch(x, y, true);
    }
    touch(x, to, true);
    touch(x, to, false);
}

/* A tap on a dark screen, with the UI's frames running between its samples as on the gadget. */
static void tap_ticking(int x, int y)
{
    touch(x, y, true);
    frame_tick(NULL);
    touch(x, y, true);
    frame_tick(NULL);
    touch(x, y, false);
    frame_tick(NULL);
}

/* The screen goes dark under the card (the sleep timer, the power key): the next frame darkens it. */
static void go_dark(void)
{
    muse_state_set_asleep(true);
    frame_tick(NULL);
    assert(s_dark && !lv_obj_has_flag(s_cover, LV_OBJ_FLAG_HIDDEN));
}

/* The chrome's next 4 Hz pass (the card, its Confirm and whether it's on show), without the frames that follow. */
static void chrome_only(void)
{
    static float now = 1.0f;
    now += 1.0f;
    update_chrome(now);
    lv_obj_update_layout(lv_screen_active());
    lv_obj_update_layout(lv_layer_top());
}

/* ...and the refreshes after it: the prompt arms once the frame that shows it is on the panel. */
static void chrome(void)
{
    chrome_only();
    lv_refr_now(NULL);
    lv_refr_now(NULL);
}

static void disc_center(int *x, int *y)
{
    lv_area_t a;
    lv_obj_get_coords(s_pair_code, &a);
    *x = (a.x1 + a.x2) / 2;
    *y = (a.y1 + a.y2) / 2;
}

/* A point well outside the disc and on screen: a corner. */
static void elsewhere(int *x, int *y)
{
    *x = 2;
    *y = 2;
    lv_area_t a;
    lv_obj_get_coords(s_pair_code, &a);
    assert(!lv_area_is_point_on(&a, &(lv_point_t){*x, *y}, 0));
}

/* A swipe from (x, y), 60 px to the right, its finger already down there (down_first) or put down now: a finger's
 * samples a few px apart, then the lift. */
static void swipe(int x, int y, bool down_first)
{
    if (!down_first) {
        touch(x, y, true);
    }
    for (int dx = 6; dx <= 60; dx += 6) {
        touch(x + dx, y, true);
    }
    touch(x + 60, y, false);
}

/* The back gesture dismissed the prompt: "Not now" is the caption. */
static bool not_now(void)
{
    char caption[64] = "";
    uint32_t version = UINT32_MAX;   /* none read yet: the caption now */
    (void)muse_state_caption(caption, sizeof(caption), &version);
    return strcmp(caption, "Not now") == 0;
}

int main(int argc, char **argv)
{
    sim_time_reset();
    sim_services_reset();
    lv_init();
    muse_state_init();
    muse_board_t *b = (muse_board_t *)sim_board_get();
    assert(b->touch);
    if (argc == 4) {   /* a panel: width height round */
        b->width = atoi(argv[1]);
        b->height = atoi(argv[2]);
        b->round = atoi(argv[3]) != 0;
    }
    muse_board = b;
    assert(muse_ui_start() == ESP_OK);
    muse_state_set_asleep(false);
    lv_indev_set_read_cb(s_indev, read_touch);
    lv_obj_update_layout(lv_screen_active());
    int x, y;

    /* A panel read only while touched (an interrupt-driven touch: no read between touches, none since the last lift
     * before the prompt): the read as the prompt arms counts the finger as up, so the first tap confirms. */
    sim_services_set_link_state(MUSE_LINK_CONFIRM);
    chrome();
    confirms = 0;
    disc_center(&x, &y);
    touch(x, y, true);
    touch(x, y, false);
    assert(confirms == 1);
    sim_services_set_link_state(MUSE_LINK_ONLINE);
    chrome();

    /* A first setup and a re-setup alike: the prompt (link confirm) puts the disc up; a tap on it confirms once, a
     * tap elsewhere doesn't. */
    for (int set_up = 0; set_up < 2; set_up++) {
        sim_services_set_paired(set_up);
        sim_services_set_link_state(MUSE_LINK_CONFIRM);
        chrome();
        assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_SETUP);
        confirms = 0;
        elsewhere(&x, &y);
        tap(x, y);
        assert(confirms == 0);
        /* A press that slides off the disc before it lifts confirms nothing. */
        slide_off();
        assert(confirms == 0);
        /* The tap confirms at its release, not its touch-down. */
        disc_center(&x, &y);
        touch(x, y, true);
        touch(x, y, true);
        assert(confirms == 0);
        touch(x, y, false);
        assert(confirms == 1);
        /* The screen went dark under the prompt: a tap on where the disc is wakes the screen and confirms nothing
         * (a prompt you can't see isn't shown); the next tap, lit, confirms. */
        go_dark();
        disc_center(&x, &y);
        tap_ticking(x, y);
        assert(confirms == 1 && !muse_state_asleep() && !s_dark);
        chrome();
        assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_SETUP);
        tap(x, y);
        assert(confirms == 2);
        sim_services_set_link_state(MUSE_LINK_ONLINE);
        chrome();
        assert(lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_NONE);
    }

    /* A tap on the disc before the frame that shows it is on the panel (the card unhidden, its refresh not run, or
     * run but its transfer not yet waited out) confirms nothing; once it is, a tap does. */
    for (int set_up = 0; set_up < 2; set_up++) {
        sim_services_set_paired(set_up);
        sim_services_set_link_state(MUSE_LINK_CONFIRM);
        chrome_only();
        assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_SETUP);
        confirms = 0;
        disc_center(&x, &y);
        tap(x, y);
        assert(confirms == 0);
        lv_refr_now(NULL);
        tap(x, y);
        assert(confirms == 0);
        lv_refr_now(NULL);
        tap(x, y);
        assert(confirms == 1);
        sim_services_set_link_state(MUSE_LINK_ONLINE);
        chrome();
    }

    /* A finger already down when the prompt shows (on the face, where the disc comes up): its release confirms
     * nothing, a first setup or a re-setup; the next tap does. */
    for (int set_up = 0; set_up < 2; set_up++) {
        sim_services_set_paired(set_up);
        sim_services_set_link_state(MUSE_LINK_CONFIRM);
        chrome();
        disc_center(&x, &y);
        sim_services_set_link_state(MUSE_LINK_ONLINE);
        chrome();
        assert(lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN));
        confirms = 0;
        touch(x, y, true);
        touch(x, y, true);
        sim_services_set_link_state(MUSE_LINK_CONFIRM);
        chrome();
        assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_SETUP);
        touch(x, y, true);
        touch(x, y, false);
        assert(confirms == 0);
        tap(x, y);
        assert(confirms == 1);
        sim_services_set_link_state(MUSE_LINK_ONLINE);
        chrome();
    }

    /* An injected touch on the disc (a bench press, over any link) confirms neither a first setup nor a re-setup;
     * the finger's next tap does. */
    for (int set_up = 0; set_up < 2; set_up++) {
        sim_services_set_paired(set_up);
        sim_services_set_link_state(MUSE_LINK_CONFIRM);
        chrome();
        assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_SETUP);
        confirms = 0;
        disc_center(&x, &y);
        s_touch_real = false;
        tap(x, y);
        assert(confirms == 0);
        s_touch_real = true;
        tap(x, y);
        assert(confirms == 1);
        sim_services_set_link_state(MUSE_LINK_ONLINE);
        chrome();
    }

    /* The update card: the disc's tap is the update's (on_any_press, the indev's point), never a setup confirm; a
     * tap elsewhere cancels it. */
    s_upd_state = MG_BLE_UPDATE_UI_ASK;
    ask();
    chrome();
    assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_UPDATE && atomic_load(&s_ask_shown));
    confirms = 0;
    /* A press on the disc that slides off before it lifts neither confirms nor cancels it. */
    slide_off();
    assert(notes == 0 && cancels == 0 && confirms == 0 && s_prompting);
    /* A press on the disc that went down while the card wasn't on show (the video view over it, the screen dark)
     * confirms nothing, even released once it is. */
    disc_center(&x, &y);
    atomic_store(&s_ask_shown, false);
    touch(x, y, true);
    touch(x, y, true);
    chrome();
    assert(atomic_load(&s_ask_shown));
    touch(x, y, false);
    assert(notes == 0 && cancels == 0 && s_prompting);
    /* The tap confirms at its release, not its touch-down. */
    touch(x, y, true);
    touch(x, y, true);
    assert(notes == 0 && cancels == 0);
    touch(x, y, false);
    assert(notes == 1 && cancels == 0 && confirms == 0);
    ask();   /* asked again */
    chrome();
    elsewhere(&x, &y);
    tap(x, y);
    assert(notes == 1 && cancels == 1 && confirms == 0);
    /* The asking card never goes dark: the screen's sleep (the timer, the power key) is undone by the next frame
     * (update_card_wake), so the card stays on show and its disc's tap confirms. */
    ask();   /* asked again */
    chrome();
    assert(atomic_load(&s_ask_shown));
    muse_state_set_asleep(true);
    frame_tick(NULL);
    assert(!muse_state_asleep() && !s_dark && lv_obj_has_flag(s_cover, LV_OBJ_FLAG_HIDDEN));
    chrome();
    assert(atomic_load(&s_ask_shown));
    disc_center(&x, &y);
    tap(x, y);
    assert(notes == 2 && cancels == 1 && confirms == 0);
    /* A finger already down when the card shows: its release confirms nothing; the next tap does. */
    disc_center(&x, &y);
    s_upd_state = 0;
    s_prompting = false;
    chrome();
    assert(lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN));
    touch(x, y, true);
    touch(x, y, true);
    s_upd_state = MG_BLE_UPDATE_UI_ASK;
    ask();
    chrome();
    assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && atomic_load(&s_ask_shown));
    touch(x, y, true);
    touch(x, y, false);
    assert(notes == 2 && cancels == 1 && s_prompting);
    tap(x, y);
    assert(notes == 3 && cancels == 1 && !s_prompting);
    /* An injected touch neither confirms nor cancels it. */
    ask();   /* asked again */
    chrome();
    s_touch_real = false;
    disc_center(&x, &y);
    tap(x, y);
    elsewhere(&x, &y);
    tap(x, y);
    assert(notes == 3 && cancels == 1 && confirms == 0 && s_prompting);
    s_touch_real = true;
    /* The video view open over the asking card (it writes the panel past LVGL): the card is still LVGL's, but not on
     * show. A tap on its Confirm confirms nothing, and the board's key gets no on-show card to confirm
     * (muse_ui_update_prompt_shown, muse_local_press's set_shown hook). Once the view closes, the tap confirms. */
    video_open = true;
    chrome();
    assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_UPDATE);
    assert(!muse_ui_update_prompt_shown());
    disc_center(&x, &y);
    tap(x, y);
    assert(notes == 3 && cancels == 1 && confirms == 0 && s_prompting);
    video_open = false;
    chrome();
    assert(muse_ui_update_prompt_shown());
    tap(x, y);
    assert(notes == 4 && cancels == 1 && confirms == 0 && !s_prompting);
    /* A tap on the update card before the frame that shows it is on the panel confirms nothing; once it is, a tap
     * does. */
    s_upd_state = 0;
    s_prompting = false;
    chrome();
    s_upd_state = MG_BLE_UPDATE_UI_ASK;
    ask();
    chrome_only();
    assert(!lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && s_pair_ok == PAIR_OK_UPDATE && !atomic_load(&s_ask_shown));
    disc_center(&x, &y);
    tap(x, y);
    lv_refr_now(NULL);
    tap(x, y);
    assert(notes == 4 && cancels == 1 && s_prompting);
    lv_refr_now(NULL);
    assert(atomic_load(&s_ask_shown));
    tap(x, y);
    assert(notes == 5 && cancels == 1 && !s_prompting);
    /* A finger down on the setup card's Confirm when an update takes the card: its release on the update's Confirm
     * confirms neither; the next tap confirms the update. */
    s_upd_state = 0;
    sim_services_set_link_state(MUSE_LINK_CONFIRM);
    chrome();
    assert(s_pair_ok == PAIR_OK_SETUP);
    confirms = 0;
    disc_center(&x, &y);
    touch(x, y, true);
    touch(x, y, true);
    s_upd_state = MG_BLE_UPDATE_UI_ASK;
    ask();
    chrome();
    assert(s_pair_ok == PAIR_OK_UPDATE && atomic_load(&s_ask_shown));
    assert(lv_obj_hit_test(s_pair_code, &(lv_point_t){x, y}));   /* let go on the control */
    touch(x, y, false);
    assert(notes == 5 && confirms == 0 && s_prompting);
    disc_center(&x, &y);
    tap(x, y);
    assert(notes == 6 && confirms == 0 && !s_prompting);
    /* The panel's adapter gave a transfer up while the setup prompt's frame went out: that frame may not be on the
     * panel, so the prompt arms only once a later one is. */
    s_upd_state = 0;
    sim_services_set_link_state(MUSE_LINK_ONLINE);
    chrome();
    sim_services_set_link_state(MUSE_LINK_CONFIRM);
    chrome_only();
    confirms = 0;
    lv_refr_now(NULL);
    muse_display_fault();
    lv_refr_now(NULL);
    disc_center(&x, &y);
    tap(x, y);
    assert(confirms == 0);
    lv_refr_now(NULL);
    lv_refr_now(NULL);
    tap(x, y);
    assert(confirms == 1);
    /* A panel that scans its frame buffer itself (direct RGB): its refreshes say nothing about the scan, so the
     * prompt arms only once two VSYNCs have passed since its frame was rendered. */
    extern bool g_sim_scanned_fb;
    extern uint32_t g_sim_scans;
    g_sim_scanned_fb = true;
    sim_services_set_link_state(MUSE_LINK_ONLINE);
    chrome();
    sim_services_set_link_state(MUSE_LINK_CONFIRM);
    chrome();
    confirms = 0;
    g_sim_scans++;
    lv_refr_now(NULL);
    tap(x, y);
    assert(confirms == 0);
    g_sim_scans++;
    lv_refr_now(NULL);
    tap(x, y);
    assert(confirms == 1);
    g_sim_scanned_fb = false;
    /* The back gesture (a swipe) dismisses the prompt only if its finger went down once the prompt was on show: one
     * already down when its frame went out dismisses nothing, a finger's or an injected one's alike; the next swipe
     * does. */
    sim_services_set_link_state(MUSE_LINK_CONFIRM);
    chrome();
    disc_center(&x, &y);
    confirms = 0;
    for (int real = 1; real >= 0; real--) {
        s_touch_real = real;
        sim_services_set_link_state(MUSE_LINK_ONLINE);
        chrome();
        muse_state_set_caption("%s", "");
        sim_services_set_link_state(MUSE_LINK_CONFIRM);
        chrome_only();       /* the card up, its frame not on the panel yet */
        assert(!muse_link_prompt_armed());
        touch(x, y, true);   /* down on the disc */
        touch(x, y, true);
        lv_refr_now(NULL);   /* the frame goes out: the prompt is on show */
        lv_refr_now(NULL);
        assert(muse_link_prompt_armed() && !lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN));
        swipe(x, y, true);
        assert(!not_now());
        swipe(x, y, false);
        assert(not_now() && confirms == 0);
    }
    s_touch_real = true;
    puts("PASS confirm disc");
    return 0;
}
