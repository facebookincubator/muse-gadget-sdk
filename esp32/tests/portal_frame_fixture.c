// SPDX-License-Identifier: Apache-2.0
// The Muse UI's side of the phone Wi-Fi setup's Join (muse_ui.c, sliced in as settings_prompt_under_test.c): it arms
// only once a frame that shows it is on the panel and nothing covers it, with a new showing; and only a finger on the
// panel may approve it on a release build (MUSE_NO_PERSON 0), never a bench press or the cable mirror's.
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define MUSE_NO_PERSON 0   // a release image
#define CONFIG_MUSE_MIRROR 1
#define CONFIG_MUSE_VIDEO 1
#define CONFIG_MUSE_GADGET_BLE_LIVE_CALL 1
typedef int lv_obj_t;
typedef int lv_indev_t;
typedef enum { LV_EVENT_RENDER_READY = 1, LV_EVENT_REFR_READY, LV_EVENT_FLUSH_WAIT_FINISH } lv_event_code_t;
typedef struct { lv_event_code_t code; } lv_event_t;
static lv_event_code_t lv_event_get_code(lv_event_t *e) { return e->code; }
static lv_obj_t screen;
static lv_obj_t *lv_screen_active(void) { return &screen; }
static int invalidated;
static void lv_obj_invalidate(lv_obj_t *obj) { assert(obj == &screen); invalidated++; }
static uint32_t faults, scans;
static bool scanned;   // a panel that scans its frame buffer itself (direct RGB)
static uint32_t muse_display_faults(void) { return faults; }
static bool muse_display_scans(uint32_t *out) { *out = scans; return scanned; }
static uint32_t showings = 40;
static uint32_t muse_link_showing_add(void) { return ++showings; }
static bool asleep, video, band;
static bool muse_state_asleep(void) { return asleep; }
static bool muse_video_is_open(void) { return video; }
static bool muse_subs_band_drawn(void) { return band; }
static atomic_bool s_card_shown;
// The touch LVGL read last: the panel's, a bench press, or the cable mirror's pointer.
static lv_indev_t panel, mirror, *active = &panel;
static lv_indev_t *s_mirror_pointer = &mirror;
static lv_indev_t *lv_indev_active(void) { return active; }
static bool bench_press;
static bool muse_touch_real(void) { return !bench_press; }
static uint32_t muse_input_touch_press_seq(void) { return 31; }
static uint32_t muse_input_touch_now(void) { return 32; }

#include "settings_prompt_under_test.c"

static int shown_calls;
static uint32_t shown_seq;
static void shown(uint32_t seq) { shown_calls++; shown_seq = seq; }
static void frame(lv_event_code_t code) { on_settings_prompt_frame(&(lv_event_t){code}); }
// One refresh that renders and hands its frame to the panel, then the next one, which waits for those transfers.
static void two_refreshes(void) {
    frame(LV_EVENT_RENDER_READY);
    frame(LV_EVENT_REFR_READY);
    frame(LV_EVENT_RENDER_READY);
    frame(LV_EVENT_FLUSH_WAIT_FINISH);
    frame(LV_EVENT_REFR_READY);
}

int main(void) {
    // Arms only once its frame is on the panel: not at the ask, nor after one refresh.
    muse_ui_settings_prompt_ask(shown);
    assert(invalidated == 1);
    frame(LV_EVENT_REFR_READY);   // a refresh that rendered nothing new: not this frame
    frame(LV_EVENT_RENDER_READY);
    frame(LV_EVENT_REFR_READY);
    assert(shown_calls == 0 && invalidated == 2);
    frame(LV_EVENT_REFR_READY);   // the second refresh, before its transfers finished
    assert(shown_calls == 0);
    frame(LV_EVENT_FLUSH_WAIT_FINISH);
    frame(LV_EVENT_REFR_READY);
    assert(shown_calls == 1 && shown_seq == showings);
    two_refreshes();
    assert(shown_calls == 1);   // once per ask

    // A transfer given up on the way: asked again, armed only after a frame that made it.
    muse_ui_settings_prompt_ask(shown);
    frame(LV_EVENT_RENDER_READY);
    frame(LV_EVENT_REFR_READY);
    frame(LV_EVENT_FLUSH_WAIT_FINISH);
    faults++;
    frame(LV_EVENT_REFR_READY);
    assert(shown_calls == 1);
    two_refreshes();
    assert(shown_calls == 2 && shown_seq == showings);

    // A scanned frame buffer: not before two scans since the frame was rendered.
    scanned = true;
    muse_ui_settings_prompt_ask(shown);
    two_refreshes();
    assert(shown_calls == 2);
    scans += 2;
    frame(LV_EVENT_REFR_READY);
    assert(shown_calls == 3);
    scanned = false;

    // Covered as its frame lands (a card, the video, a subtitle band, a dark screen): not armed. Dropped: not armed.
    bool *covers[] = { &asleep, &video, &band, NULL };
    for (int i = 0; i < 4; i++) {
        if (covers[i]) *covers[i] = true; else atomic_store(&s_card_shown, true);
        assert(muse_ui_settings_prompt_covered());
        uint32_t before = showings;
        muse_ui_settings_prompt_ask(shown);
        two_refreshes();
        assert(shown_calls == 3 && showings == before);
        if (covers[i]) *covers[i] = false; else atomic_store(&s_card_shown, false);
    }
    assert(!muse_ui_settings_prompt_covered());
    muse_ui_settings_prompt_ask(shown);
    frame(LV_EVENT_RENDER_READY);
    muse_ui_settings_prompt_ask(NULL);
    two_refreshes();
    assert(shown_calls == 3);

    // Who may approve: a finger on the panel, from where it was last seen up; a bench press or the mirror's never.
    uint32_t seq = 0;
    assert(muse_ui_touch_confirms(&seq) && seq == 31);
    bench_press = true;
    assert(!muse_ui_touch_confirms(&seq) && seq == 32);
    bench_press = false;
    active = &mirror;
    assert(!muse_ui_touch_confirms(&seq) && seq == 32);
    active = &panel;
    puts("ok");
    return 0;
}
