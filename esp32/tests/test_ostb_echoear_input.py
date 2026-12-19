# Copyright (c) 2026 Mihir Jadhav. SPDX-License-Identifier: Apache-2.0
"""Compile the actual touch decoder and input-edge path with host C checks."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, name):
    match = re.search(r'(?:static )?(?:void|bool) ' + name + r'\([^)]*\)\s*\{', source)
    start, pos, depth = match.start(), match.end(), 1
    while depth:
        depth += (source[pos] == '{') - (source[pos] == '}')
        pos += 1
    return source[start:pos]


class EchoEarInputTest(unittest.TestCase):
    def test_packet_bounds_and_touch_edges(self):
        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not cc or not shutil.which(cc[0]):
            self.skipTest('C compiler unavailable')
        source = (ROOT / 'components/muse/muse_input.c').read_text()
        code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include "ostb_echoear_touch.h"
#define MUSE_BTN_TALK_PRESS 1u
#define MUSE_BTN_TALK_RELEASE 2u
#define MUSE_BTN_TALK_HELD (1u << 17)
#define MUSE_PTT_DOWN 1
#define MUSE_PTT_UP 2
#define MUSE_MENU_SELECT 1
static atomic_uint s_touch_talk_events;
static bool s_talk_down, pending_pair;
static int down, up, confirmed;
static int fake_audio(void) { return 0; }
static struct {
    const char *talk_button;
    bool keyboard, touch_talk;
    int (*audio_init)(void), (*mic_init)(void);
    bool pairing_on_screen, app_touch_exit;
} board = {.talk_button = "screen", .touch_talk = true, .audio_init = fake_audio};
typedef int lv_event_t;
#define LV_EVENT_PRESSED 1
#define LV_EVENT_RELEASED 2
#define LV_EVENT_PRESS_LOST 3
#define MUSE_LINK_CONFIRM 1
static int link_state;
static int lv_event_get_code(lv_event_t *e) { return *e; }
__attribute__((unused)) static int muse_link_state(void) { return link_state; }
#define muse_board (&board)
static bool link_press(void) { if (pending_pair) { confirmed++; return true; } return false; }
/* The press-before-the-prompt rule: test_pairing_fresh_press. */
static bool muse_link_confirm_press(uint32_t up_seq) { (void)up_seq; return link_press(); }
static bool muse_link_touch_press(bool talk_key, uint32_t up_seq) { (void)talk_key; (void)up_seq; return link_press(); }
__attribute__((unused)) static uint32_t muse_link_prompt_seq(void) { return 0; }
static uint32_t muse_input_touch_press_seq(void) { return 0; }
static uint32_t muse_input_touch_now(void) { return 0; }
static atomic_uint s_touch_down_seq;
static uint32_t s_up_seq;
static bool s_up_touch;
static bool muse_state_asleep(void) { return false; }
static bool muse_menu_is_open(void) { return false; }
#define MUSE_PASS_WHY_TALK 2
static bool muse_passcode_locked_at_press(void) { return false; }   /* test_muse_passcode covers the lock */
static void muse_passcode_request_keypad(int why) { (void)why; }
static void muse_voice_clip_pressed(void) {}
static void muse_state_poke(void) {}
static int64_t s_press_us;   /* when the touch went down (muse_ui.c) */
typedef struct lv_indev lv_indev_t;
static void swipe_down(lv_indev_t *indev) { (void)indev; }   /* the swipe tracker (muse_ui.c) */
static void *lv_event_get_user_data(lv_event_t *e) { (void)e; return 0; }   /* the pointer's (muse_ui.c) */
static int64_t esp_timer_get_time(void) { return 1; }
static void muse_menu_key(int key) { (void)key; }
static void set_asleep(bool sleep, const char *why) { (void)sleep; (void)why; }
static void post(int type, bool wake) { (void)wake; if (type==MUSE_PTT_DOWN) down++; else up++; }
static bool s_touch_talk_down;
static int swipe_updates;
static void update_tileview_swipe(void) { swipe_updates++; }
typedef enum { PAIR_OK_NONE, PAIR_OK_SETUP, PAIR_OK_UPDATE } pair_ok_t;   /* whose Confirm (muse_ui.c) */
static pair_ok_t s_pair_ok;
/* The press sources (test_mg_ble, test_touch_privacy cover them): a finger on the panel here. */
#define TAG "muse_ui"
#define ESP_LOGW(tag, ...) ((void)(tag))
#define MUSE_PRESS_PANEL 2
static bool muse_touch_real(void) { return true; }
static bool touch_real(void) { return muse_touch_real(); }   /* the panel's indev (muse_ui.c) */
static bool touch_confirms(void) { return muse_touch_real(); }   /* a release image (muse_ui.c) */
/* Confirm's tap (muse_ui.c on_pair_ok): down on the control, lifted on it. */
typedef int lv_event_code_t;
#define LV_EVENT_CLICKED 4
typedef struct { int x, y; } lv_point_t;
static int s_pair_code_obj, indev_obj;
static void *s_pair_code = &s_pair_code_obj;
static bool s_ok_down;
static uint32_t s_ok_seq;   /* the setup prompt's showing at the tap's down (muse_link_prompt_seq) */
static pair_ok_t s_ok_card;   /* the card the tap went down on */
static lv_indev_t *lv_indev_active(void) { return (lv_indev_t *)&indev_obj; }
static void lv_indev_get_point(lv_indev_t *indev, lv_point_t *pt) { (void)indev; pt->x = pt->y = 0; }
static bool lv_obj_hit_test(void *obj, const lv_point_t *pt) { (void)obj; (void)pt; return true; }
static void muse_input_press(int src) { (void)src; }
static bool muse_input_talk_ok(bool real) { return real; }   /* a release image: the finger here is real */
'''
        code += '#define TOUCH_TALK_UP (1u << 31)\n' + function(source, 'touch_talk_events') + '\n'
        code += function(source, 'muse_input_touch_down') + '\n' + function(source, 'muse_input_touch_talk') + '\n' + function(source, 'talk_confirm_press') + '\n' + function(source, 'talk_input') + '\n' + function(source, 'talk_button')
        ui = (ROOT / 'components/muse/muse_ui.c').read_text()
        code += '\n' + function(ui, 'on_touch_mic') + '\n' + function(ui, 'on_pair_ok') + '\n' + function(ui, 'on_any_press')
        code += r'''
int main(void) {
    uint16_t x=9,y=8;
    uint8_t packet[6]={1,1,103,1,103,0};
    assert(ostb_echoear_touch_decode(packet,&x,&y) && x==359 && y==359);
    packet[2]=104; assert(!ostb_echoear_touch_decode(packet,&x,&y) && x==359);
    packet[2]=103;packet[4]=104;assert(!ostb_echoear_touch_decode(packet,&x,&y));
    packet[0]=0;assert(!ostb_echoear_touch_decode(packet,&x,&y) && y==359);
    packet[0]=2;assert(!ostb_echoear_touch_decode(packet,&x,&y));
    muse_input_touch_talk(true);talk_button(atomic_exchange(&s_touch_talk_events,0));
    assert(down==1 && up==0 && s_talk_down);
    muse_input_touch_talk(false);talk_button(atomic_exchange(&s_touch_talk_events,0));
    assert(up==1 && !s_talk_down);
    muse_input_touch_talk(true);muse_input_touch_talk(false);
    talk_button(atomic_exchange(&s_touch_talk_events,0));
    assert(down==2 && up==2 && atomic_load(&s_touch_talk_events)==0);
    pending_pair=true;muse_input_touch_talk(true);muse_input_touch_talk(false);
    talk_button(atomic_exchange(&s_touch_talk_events,0));
    assert(confirmed==1 && down==2 && up==2 && !s_talk_down);
    pending_pair=false;
    lv_event_t event=LV_EVENT_PRESSED;on_touch_mic(&event);
    assert(s_touch_talk_down && swipe_updates==1);   /* no tile swipe while held */
    talk_button(atomic_exchange(&s_touch_talk_events,0));assert(down==3 && s_talk_down);
    event=LV_EVENT_PRESS_LOST;on_touch_mic(&event);
    assert(!s_touch_talk_down && swipe_updates==2);
    talk_button(atomic_exchange(&s_touch_talk_events,0));assert(up==3 && !s_talk_down);
    event=LV_EVENT_PRESSED;on_touch_mic(&event);
    event=LV_EVENT_RELEASED;on_touch_mic(&event);
    talk_button(atomic_exchange(&s_touch_talk_events,0));assert(down==4 && up==4);
    on_any_press(&event);assert(atomic_load(&s_touch_talk_events)==0);
    /* The pairing prompt: one tap on the card's Confirm pairs (a first setup or a re-setup, as a confirm key, never
     * the talk key); a tap elsewhere does nothing: no talk press, no confirm, no dismiss. */
    pending_pair=true;link_state=MUSE_LINK_CONFIRM;on_any_press(&event);
    talk_button(atomic_exchange(&s_touch_talk_events,0));
    assert(confirmed==1 && down==4 && up==4 && !s_talk_down);
    s_pair_ok=true;event=LV_EVENT_PRESSED;on_pair_ok(&event);assert(confirmed==1);   /* at the tap's release */
    event=LV_EVENT_CLICKED;on_pair_ok(&event);
    assert(confirmed==2 && down==4 && up==4 && !s_talk_down);
    board.touch_talk=false;on_any_press(&event);assert(atomic_load(&s_touch_talk_events)==0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)
            (path / 'check.c').write_text(code)
            subprocess.run(cc + ['-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT / 'components/muse/boards'),
                            str(path / 'check.c'), '-o', str(path / 'check')], check=True)
            subprocess.run([str(path / 'check')], check=True)

    def test_vocat_touch_retries_and_cancels_on_i2c_errors(self):
        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not cc or not shutil.which(cc[0]):
            self.skipTest('C compiler unavailable')
        board = (ROOT / 'components/muse/boards/board_echoear.c').read_text()
        code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#define CONFIG_MUSE_BOARD_ESP_VOCAT_1_2 1
#define LCD_RES 360
#define ESP_OK 0
enum { LV_INDEV_STATE_RELEASED, LV_INDEV_STATE_PRESSED };
typedef int lv_indev_t;
typedef struct { uint16_t x, y; } esp_lcd_touch_point_data_t;
typedef struct { int state; esp_lcd_touch_point_data_t point; } lv_indev_data_t;
static atomic_bool s_touch_irq;
static lv_indev_t device;
static lv_indev_t *active = &device;
static int s_touch, reads, cancellations;
static bool fail, touching = true;
static int64_t clock_us;
static uint16_t x_sample = 100;
static int64_t esp_timer_get_time(void) { return clock_us; }
/* Pairing's order (test_pairing_fresh_press covers it): no prompt showing here. */
static bool s_touch_lifted;
static uint32_t muse_link_prompt_seq(void) { return 0; }
static void muse_input_touch_unread(void) {}
static lv_indev_t *lv_indev_active(void) { return active; }
static void lv_indev_wait_release(lv_indev_t *indev) { assert(indev == active); cancellations++; }
static int esp_lcd_touch_read_data(int touch) { (void)touch; reads++; return fail ? -1 : ESP_OK; }
static int esp_lcd_touch_get_data(int touch, esp_lcd_touch_point_data_t *point, uint8_t *count, int max)
{
    (void)touch;
    assert(max == 1);
    *count = touching ? 1 : 0;
    *point = (esp_lcd_touch_point_data_t){x_sample, 170};
    return ESP_OK;
}
/* muse_lcd_touch_report.h's read over these (test_pairing_fresh_press's touch_reports runs the real one's frames). */
typedef enum { MUSE_LCD_REPORT_NEW, MUSE_LCD_REPORT_SAME, MUSE_LCD_REPORT_FAILED } muse_lcd_report_t;
static muse_lcd_report_t muse_lcd_touch_fetch(int tp, esp_lcd_touch_point_data_t *p, uint8_t *count, int max) {
    *count = 0;
    if (esp_lcd_touch_read_data(tp) != ESP_OK) return MUSE_LCD_REPORT_FAILED;
    esp_lcd_touch_get_data(tp, p, count, max);
    return MUSE_LCD_REPORT_NEW;
}
''' + function(board, 'touch_read') + r'''
int main(void)
{
    lv_indev_data_t data;
    touch_read(&device, &data);
    assert(reads == 0 && data.state == LV_INDEV_STATE_RELEASED);

    /* Retry an IRQ whose first read fails, even without another IRQ. */
    fail = s_touch_irq = true;
    touch_read(&device, &data);
    assert(reads == 1 && data.state == LV_INDEV_STATE_RELEASED);
    fail = false;
    clock_us = 10000;
    touch_read(&device, &data);
    assert(reads == 2 && data.state == LV_INDEV_STATE_PRESSED && data.point.x == 100);

    /* A failed read while held keeps the point until a successful sample. */
    fail = true;
    touch_read(&device, &data);
    assert(data.state == LV_INDEV_STATE_PRESSED && data.point.x == 100 && cancellations == 0);
    fail = false;
    x_sample = 200;
    clock_us = 40000;
    touch_read(&device, &data);
    assert(data.state == LV_INDEV_STATE_PRESSED && data.point.x == 200);
    touching = false;
    touch_read(&device, &data);
    assert(data.state == LV_INDEV_STATE_RELEASED && cancellations == 0);

    /* Sustained failure cancels the gesture, then waits for a new IRQ. */
    touching = s_touch_irq = true;
    touch_read(&device, &data);
    fail = true;
    touch_read(&device, &data);
    clock_us += 100000;
    touch_read(&device, &data);
    assert(data.state == LV_INDEV_STATE_RELEASED && cancellations == 1);
    const int reads_at_timeout = reads;
    touch_read(&device, &data);
    assert(reads == reads_at_timeout && cancellations == 1);
    fail = false;
    s_touch_irq = true;
    touch_read(&device, &data);   /* the finger still down at its next IRQ: that lost press, no new one */
    assert(data.state == LV_INDEV_STATE_RELEASED && reads == reads_at_timeout + 1);
    touching = false;
    touch_read(&device, &data);   /* read on without an IRQ until it lifts */
    assert(data.state == LV_INDEV_STATE_RELEASED && reads == reads_at_timeout + 2);
    touching = s_touch_irq = true;
    touch_read(&device, &data);
    assert(data.state == LV_INDEV_STATE_PRESSED && reads == reads_at_timeout + 3);

    /* Polling on the video task does not change LVGL's state. */
    active = 0;
    fail = true;
    touch_read(&device, &data);
    clock_us += 100000;
    touch_read(&device, &data);
    assert(data.state == LV_INDEV_STATE_RELEASED && cancellations == 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)
            (path / 'check.c').write_text(code)
            subprocess.run(cc + ['-std=c11', '-Wall', '-Wextra', '-Werror',
                            str(path / 'check.c'), '-o', str(path / 'check')], check=True)
            subprocess.run([str(path / 'check')], check=True)


if __name__ == '__main__':
    unittest.main()
