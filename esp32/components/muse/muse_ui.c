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

#include "muse_theme_lvgl.h"
#include "muse_ui.h"
#include "muse_home.h"
#include "muse_swipe.h"
#include "muse_mic_ring.h"
#include "muse_touch.h"
#include "muse_turn_dot.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_GADGET_BLE_AUDIO
#include "mg_ble.h"
#include "muse_local_press.h"   /* the update prompt's Confirm */
#include "mg_voice.h"
#endif
#if CONFIG_MUSE_LATEST_REPLY
#include "muse_latest_reply.h"
#endif

#include <stdatomic.h>
#include "muse_options_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "mbedtls/base64.h"
#include "src/image/lv_image_decoder_private.h"  /* custom decoder */
#include "src/misc/lv_area_private.h"            /* lv_area_intersect, for the ring */

#include "muse_ble.h"
#include "muse_audio.h"
#include "muse_board.h"
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
#include "muse_call.h"
#include "muse_subs.h"
#endif
#include "muse_icons.h"
#include "muse_input.h"
#include "muse_chat.h"
#include "muse_console.h"
#include "muse_lang.h"
#include "muse_link.h"
#include "muse_mem.h"
#include "muse_menu.h"
#if CONFIG_MUSE_MIRROR
#include "muse_mirror.h"
#endif
#include "muse_perf.h"
#define MUSE_PIXEL_OPTIONAL_CELLS
#include "muse_pixel.h"
#undef MUSE_PIXEL_OPTIONAL_CELLS
/* Optional: existing custom avatars only implement the strip-scaling API. */
#if defined(__APPLE__)
extern uint16_t muse_pixel_cell_rgb565(int x, int y) __attribute__((weak_import));
#else
extern uint16_t muse_pixel_cell_rgb565(int x, int y) __attribute__((weak));
#endif
#include "muse_passcode.h"
#include "muse_passcode_ui.h"
#if CONFIG_MUSE_AVATAR_SYNC
#include "muse_avatar.h"
#if CONFIG_MUSE_UI_THEME
#include "muse_avatar_theme.h"
#include "muse_theme_lvgl.h"
#endif
#if CONFIG_MUSE_PIXEL_AVATAR
#include "muse_pixel_avatar.h"
#endif
#if CONFIG_MUSE_AVATAR_ANIMATIONS
#include "muse_avatar_motion.h"
#endif
#elif CONFIG_MUSE_PIXEL_AVATAR
/* The avatar face's pixel pack, without avatar sync: drawn where Pixel Muse is. */
#include "muse_pixel_avatar.h"
#if CONFIG_MUSE_UI_THEME
#include "muse_theme_policy.h"
#endif
#endif
#include "muse_settings.h"
#include "muse_settings_ui.h"
#include "muse_vol_show.h"
#include "muse_ring_clip.h"
#include "muse_state.h"
#include "muse_text.h"
#include "muse_wifi.h"
#include "muse_voice.h"
#include "muse_volume_swipe.h"
#if CONFIG_MUSE_VIDEO
#include "muse_video.h"
#endif
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#include "muse_review.h"
#endif
#if CONFIG_MUSE_APP_VIEW
#include "muse_app_view.h"
#endif
#if CONFIG_MUSE_WATCHER_CAMERA
#include "boards/watcher_camera.h"
#endif
#if CONFIG_MUSE_BOARD_WXM_WG1200
#include "esp_attr.h"
#endif

static const char *TAG = "muse_ui";

#define METER_SEGS 14
#define METER_SEG_PX 9
#define METER_GAP_PX 4
#define RING_RANGE 1000
#if CONFIG_MUSE_CJK_FONT_24
#define CAPTION_W 384           /* 16 columns of the 24 px caption font, and the width replies wrap to */
#define CAPTION_LINE_SPACE 4    /* 24 px glyphs on 28 px lines, 32 px line pitch */
#define CAPTION_BOTTOM 193      /* 24 px two-line band's bottom, clear of the bottom key hint */
#else
#define CAPTION_W 256           /* 16 columns of unscii_16, the width reply captions wrap to */
#define CAPTION_LINE_SPACE 2
#define CAPTION_BOTTOM 179      /* a 466 px circle's; fine for rectangles */
#endif
#define LATIN_BAND_MARGIN 26    /* a small screen's accented captions clear its button icons */
#define LONG_MUSE_TOP 44        /* long layout: Muse's top, under the state and name rows, while a reply shows */
#define LONG_HINTS_H 135        /* long layout: the bottom strip, for the key hints, speaker and page dots */
#define LONG_LINE_SPACE 4
#define ART_BLANK_ROWS 3        /* Muse's art never reaches the grid's bottom rows */
#define MINI_CELL_PX 2          /* Muse's grid cells over a reply that's read */
#define ANSWER_MS 300           /* Muse making room for a reply, and back */
#define SPEAKER_PX 64
#define SPEAKER_GROW_PX 8       /* how much the speaker button swells while held */
#define SPEAKER_HOLD_MS 400     /* LVGL's long press */
#define VOLUME_HINT_HOLD_MS 450
#define VOLUME_HINT_FADE_MS 250

#define COLOR_DIM 0x8b84a8
#define COLOR_CAPTION 0xd8d2ff
#define COLOR_RING_BG 0x140f22
#define COLOR_METER_OFF 0x1d1733
#define COLOR_ACCENT 0xa77dff
#define COLOR_DOT_OFF 0x464646   /* white on, #464646 off */
#define COLOR_DOT_ON 0xffffff
#define COLOR_LIT 0xf2efff
#define COLOR_APPROVAL 0x3fe0d0     /* Muse waits for the owner's OK: unlike busy's amber working accent */
#define COLOR_NO_CREDITS 0xff6e6e
#define SETTINGS_TICK_S 0.25f
#define MENU_IDLE_CLOSE_MS 30000   /* an idle menu closes after 30 s */
#define STUCK_PRESS_MS 60000       /* a touch held this long stops counting as activity */

/* Text on 128 px screens, as in the button menu (muse_menu.c). */
#if LV_FONT_MONTSERRAT_12
#define FONT_COMPACT (&lv_font_montserrat_12)
#else
#define FONT_COMPACT (&lv_font_montserrat_14)
#endif

/*
 * Two layouts: the full one (round 466 px or similar) with a progress ring,
 * level meter and settings tile, and a compact one for tiny screens (128 px)
 * where Muse fills the screen and text overlays it.
 */
static int s_w, s_h;
static bool s_small;
static bool s_tall;         /* compact, with room above and below Muse (StickS3) */
static bool s_long;         /* tall enough for a page of the reply under Muse */
static int s_canvas_px;     /* Muse's size on screen */
static int s_dy;            /* full layout: offset from a 466 px tall screen */
static lv_indev_t *s_indev;
static lv_obj_t *s_tv;
static bool s_swipe_enabled = true;
static bool s_touch_talk_down;
static volatile bool s_volume_swiping;   /* input task: suppress screen-hold PTT */
static muse_volume_swipe_t s_volume_swipe;
static lv_obj_t *s_volume_hint;
static lv_obj_t *s_volume_percent, *s_volume_bar;
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
static bool s_note_listening;   /* a toggled note is recording: keep its face up */
#endif
/* True while the face tile is the visible tile. Updated in the LVGL task;
 * read from any task (single word, benign if briefly stale). */
static volatile bool s_face_active = true;
static lv_obj_t *s_face;

static void update_tileview_swipe(void)
{
    if (!s_tv) return;
    bool enabled = s_swipe_enabled && !s_touch_talk_down && !s_volume_swiping;
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
    enabled = enabled && !s_note_listening;
#endif
    if (enabled != lv_obj_has_flag(s_tv, LV_OBJ_FLAG_SCROLLABLE)) {
        lv_obj_set_flag(s_tv, LV_OBJ_FLAG_SCROLLABLE, enabled);
    }
}

static void tile_changed_cb(lv_event_t *e)
{
    lv_obj_t *tv = lv_event_get_target(e);
    s_face_active = (lv_tileview_get_tile_active(tv) == s_face);
#if CONFIG_MUSE_LATEST_REPLY
    muse_latest_reply_set_visible(lv_tileview_get_tile_active(tv) == muse_latest_reply_tile());
#endif
}

/* From any task: the face tile is the currently visible tile. */
static bool face_shown(void)
{
#if CONFIG_MUSE_APP_VIEW
    if (muse_app_view_tick()) {
        return false;   /* an app covers it: a held touch is the app's, not push-to-talk */
    }
#endif
    return s_face_active;
}

bool muse_ui_face_active(void)
{
    /* The option picker covers it too: a held touch chooses, it doesn't talk. */
    return !muse_options_ui_open() && face_shown();
}

static bool image_held_off(void);   /* whether a shown image is held off the face right now */

/* A phone's app may have the touch (muse_touch_set_shareable): the face, nothing over it. Never Settings, its
 * keyboard, the passcode or the menu. From LVGL's read. */
static bool touch_shareable(void)
{
    return muse_ui_face_active() && !muse_menu_is_open() && !muse_passcode_ui_covering()
           && !muse_passcode_ui_locked_face();
}

bool muse_ui_volume_swiping(void)
{
    return s_volume_swiping;
}
static lv_obj_t *s_settings;
static lv_obj_t *s_status;     /* the Status page, one swipe right of the home */
/* Page dots, at most: the latest reply (CONFIG_MUSE_LATEST_REPLY), Status
 * (the v1.0 home), the face or home, Settings; s_ndots of them are made. */
#define PAGE_DOTS 4
static lv_obj_t *s_dots[PAGE_DOTS];
static int s_ndots;
/* The v1.0 home: the reference layout on every full-layout touch
 * panel (muse_home.c). Compact and keys-only boards keep their faces. */
#if MUSE_HOME_UI
static bool s_home;
#else
static const bool s_home = false;   /* the v1.0 home: builds with BLE gadget audio (muse_home_ui.h) */
#endif
static muse_home_geom_t s_hg;
static lv_obj_t *s_wifi_icon;
static lv_obj_t *s_ble_icon;
static lv_obj_t *s_mute_icon;   /* the compact faces' top row says a muted speaker too */
static lv_obj_t *s_cover;
#if CONFIG_MUSE_REPLY_NOTIFY
static lv_obj_t *s_flash;   /* white veil that blinks when a reply arrives */
#endif
static bool s_mic_ring_ready;   /* muse_mic_ring.h: painted at flush (on_flush_start) */

/*
 * The mic ring, the fast way: its
 * per-row spans (muse_mic_ring_row, the same rows the pictures drawn straight
 * to the panel get) are painted into each area LVGL renders, just before it
 * goes to the panel (LV_EVENT_FLUSH_START), so it costs the ring's own pixels
 * and nothing else: no draw tasks, no layer, nothing redrawn under it. It is
 * over everything LVGL draws (the top layer's cover and pairing card too)
 * and takes no touches.
 */
static void ring_fill(uint8_t *row, int x, int w, int a, int b, bool swapped)
{
    if (a < x) a = x;
    if (b > x + w) b = x + w;
    uint16_t px = swapped ? (uint16_t)(MUSE_MIC_RING_RGB565 >> 8 | (MUSE_MIC_RING_RGB565 & 0xFF) << 8)
                          : MUSE_MIC_RING_RGB565;
    uint16_t *p = (uint16_t *)(void *)row + (a - x), *e = (uint16_t *)(void *)row + (b - x);
    while (p < e) *p++ = px;   /* exactly 0xE1C7 on the panel */
}

static void on_flush_start(lv_event_t *e)
{
    bool ring = muse_mic_ring_on();
    bool dot = muse_turn_dot_shown() != MUSE_TURN_DOT_OFF;   /* the turn dot: the same way, after the ring */
    if (!ring && !dot) {
        return;
    }
    lv_display_t *disp = lv_event_get_target(e);
    const lv_area_t *a = lv_event_get_param(e);
    lv_draw_buf_t *buf = lv_display_get_buf_active(disp);
    lv_color_format_t cf = lv_display_get_color_format(disp);
    if (!a || !buf || !buf->data || (cf != LV_COLOR_FORMAT_RGB565 && cf != LV_COLOR_FORMAT_RGB565_SWAPPED)) {
        return;
    }
    uint32_t stride = buf->header.stride;
    uint8_t *base = buf->data;
    int w = lv_area_get_width(a);
    if (lv_display_get_render_mode(disp) == LV_DISPLAY_RENDER_MODE_PARTIAL) {
        /* the buffer holds just this area */
    } else {
        base += (size_t)a->y1 * stride + (size_t)a->x1 * 2;   /* a frame-sized buffer */
    }
    if (dot) {
        muse_turn_dot_paint(base, (int)stride, a->x1, a->y1, w, a->y2 - a->y1 + 1, cf == LV_COLOR_FORMAT_RGB565_SWAPPED);
    }
    for (int y = a->y1; ring && y <= a->y2; y++) {
        int o0, o1, i0, i1;
        if (!muse_mic_ring_row(y, &o0, &o1, &i0, &i1)) {
            continue;
        }
        uint8_t *row = base + (size_t)(y - a->y1) * stride;
        if (i0 >= i1) {
            ring_fill(row, a->x1, w, o0, o1, cf == LV_COLOR_FORMAT_RGB565_SWAPPED);
        } else {
            ring_fill(row, a->x1, w, o0, i0, cf == LV_COLOR_FORMAT_RGB565_SWAPPED);
            ring_fill(row, a->x1, w, i1, o1, cf == LV_COLOR_FORMAT_RGB565_SWAPPED);
        }
    }
}

/* Redraws only the ring's own band when it turns on or off: slabs of rows,
 * each as wide as the ring reaches into them on either side. */
#define RING_SLABS 12

static void invalidate_ring(void)
{
    lv_obj_t *scr = lv_layer_sys();
    for (int k = 0; k < RING_SLABS; k++) {
        int y0 = s_h * k / RING_SLABS, y1 = s_h * (k + 1) / RING_SLABS - 1;
        int left = 0, right = s_w;   /* the inside to leave alone: the narrowest hole in the slab */
        bool any = false;
        for (int y = y0; y <= y1; y++) {
            int o0, o1, i0, i1;
            if (!muse_mic_ring_row(y, &o0, &o1, &i0, &i1)) continue;
            any = true;
            if (i0 >= i1) { left = s_w; right = 0; break; }   /* a solid row: the whole slab */
            if (i0 > left) left = i0;
            if (i1 < right) right = i1;
        }
        if (!any) continue;
        if (left >= right) {
            lv_area_t all = { 0, y0, s_w - 1, y1 };
            lv_obj_invalidate_area(scr, &all);
        } else {
            lv_area_t l = { 0, y0, left - 1, y1 }, r = { right, y0, s_w - 1, y1 };
            lv_obj_invalidate_area(scr, &l);
            lv_obj_invalidate_area(scr, &r);
        }
    }
}
/*
 * The turn's status dot (muse_turn_dot.h): shown during a turn's
 * thinking and responding wherever the avatar isn't on the screen showing
 * them itself. s_avatar_up: this frame drew the face with Muse on it (the
 * face tile still, nothing over it); s_avatar_std: the avatar's own thinking
 * and speaking accents are the standard ones (a custom avatar's may not be: the dot
 * then shows over it too).
 */
static bool s_avatar_up;
static bool s_avatar_std = true;

static void invalidate_dot(void)
{
    int x0, y0, x1, y1;
    muse_turn_dot_box(&x0, &y0, &x1, &y1);
    lv_area_t box = { x0, y0, x1 - 1, y1 - 1 };
    lv_obj_invalidate_area(lv_layer_sys(), &box);   /* its box only, not the screen */
}

/* LVGL's task, every mode watch and frame: what the dot shows now; its box
 * drawn again only when its look changes (at most 12.5 times a second). */
static void turn_dot_sync(void)
{
    if (!s_mic_ring_ready) {
        return;   /* nothing painted at flush yet */
    }
    muse_turn_dot_kind_t kind = muse_turn_dot_kind(muse_state_mode(NULL));
    if (s_avatar_up && s_avatar_std) {
        kind = MUSE_TURN_DOT_OFF;   /* Muse's own thinking and speaking show it */
    }
    /* No dot in a realtime voice call: its screens stay as the call has them. */
    bool in_call = muse_voice_in_call();
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    in_call = in_call || muse_call_active();
#endif
    muse_turn_dot_set_in_call(in_call);
    if (muse_turn_dot_update(kind, esp_timer_get_time())) {
        invalidate_dot();
    }
}

static lv_obj_t *s_pair;
/* "Updating N%"'s dim second line, on every board: the card's
 * one-line hint, sized to fit each update screen's card. */
#define MUSE_UPDATE_HINT_WRITING "Don't touch it until it's done"
static lv_obj_t *s_pair_code;
static lv_obj_t *s_pair_title;
static lv_obj_t *s_pair_hint;
#if CONFIG_MUSE_BOARD_WXM_WG1200
static lv_obj_t *s_notify_card;
static lv_obj_t *s_notify_title;
static lv_obj_t *s_notify_msg;
static lv_obj_t *s_notify_footer;
EXT_RAM_BSS_ATTR static char s_notify_title_buf[96];
EXT_RAM_BSS_ATTR static char s_notify_msg_buf[768];
static int64_t s_notify_expire_us;
static bool s_notify_pending_show;
static bool s_notify_pending_hide;
static bool s_notify_active;
#endif
/* Setting a set-up gadget up again on a touch board: the code line becomes
 * the prompt's Confirm control (a tap elsewhere does nothing; the back gesture
 * or the phone dismisses the prompt). An update's confirm prompt takes the same
 * control. One card shows at a time, and the control acts only on the card
 * that shows it: the update's Confirm never confirms a re-setup waiting under
 * it, nor the reverse. */
typedef enum {
    PAIR_OK_NONE = 0,
    PAIR_OK_SETUP,    /* a re-setup's Confirm (on_pair_ok) */
    PAIR_OK_UPDATE,   /* the update's Confirm (on_pair_ok; on_any_press passes it only a real touch) */
} pair_ok_t;
static pair_ok_t s_pair_ok;

#if CONFIG_MUSE_MIRROR
static lv_indev_t *s_mirror_pointer;   /* the cable mirror's pointer (muse_mirror_start): every touch on it is injected */
#endif

/* The touch LVGL is processing (lv_indev_active(): an event's, on the LVGL task) is a finger on this panel: the panel's
 * indev, its last read not a bench press (muse_touch_real()). The cable mirror's pointer is another indev, whatever
 * the panel read last: its touches are injected, made now (muse_input_touch_now), never the panel's. */
static bool touch_real(void)
{
#if CONFIG_MUSE_MIRROR
    lv_indev_t *indev = lv_indev_active();
    if (indev != NULL && indev == s_mirror_pointer) {
        return false;
    }
#endif
    return muse_touch_real();
}

/* A touch that may confirm a prompt, a setup's, a re-setup's or the update's: a finger on the panel in a release
 * build, never a bench press (the console's press= or a Nordic UART line's) or the cable mirror's, whatever link it
 * came over; with no person in the loop (test and automation images, muse_input.h MUSE_NO_PERSON) those too. */
static bool touch_confirms(void)
{
#if MUSE_NO_PERSON
    return true;
#else
    return touch_real();
#endif
}

static atomic_bool s_card_shown;   /* sync_card's last answer, for other tasks (muse_ui_card_shown) */

static void drop_held_touch(void);
/* This touch went down on Confirm (its PRESSED), as a real touch where one is needed; a PRESS_LOST clears it. The
 * card it went down on (s_ok_card), and the prompts' showing at the touch's last read with no finger
 * (muse_input_touch_press_seq): a touch seen up only before its card armed, or down on another card, never confirms
 * it. */
static bool s_ok_down;
static uint32_t s_ok_seq;
static pair_ok_t s_ok_card;

/* A card that asks for a press or a code is up: the pairing confirm, the update prompt, the re-setup prompt (all on
 * s_pair) or a passcode keypad. Nothing of a Live call's subtitles or its controls draws over one, so no caption
 * can lie over a Confirm (muse_subs_card, muse_call_card). LVGL's task: every frame, and as s_pair changes. */
static void sync_card(void)
{
    bool pair = s_pair && !lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN), keypad = muse_passcode_ui_covering();
    bool card = pair || keypad;
    /* Which card shows, and what its Confirm does: any change, one card for another too, ends a touch already down
     * with no click, so its lift presses nothing on a card it didn't start on. */
    static int shown;
    int now_shown = (pair ? 1 | (int)s_pair_ok << 2 : 0) | (keypad ? 2 : 0);
    if (now_shown != shown) {
        shown = now_shown;
        drop_held_touch();
        s_ok_down = false;
    }
    atomic_store(&s_card_shown, card);
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    muse_subs_card(card);
    muse_call_card(card);
#else
    (void)card;
#endif
}

void muse_ui_cards_changed(void)
{
    sync_card();
}

static atomic_bool s_ask_shown;   /* the update card asks and is on show: armed, no video over it, the screen lit */

/* A prompt (the setup's, or the update's card) arms only once a frame that shows it is on the panel, not when
 * update_chrome() unhides it: the next refresh renders that frame and hands all of it to the panel (RENDER_READY); a
 * second one, asked for at its end, first waits for those transfers to finish (FLUSH_WAIT_FINISH), and the prompt
 * arms as that refresh ends (REFR_READY), unless the panel's adapter gave a transfer up meanwhile
 * (muse_display_faults): then it asks for the frame again. On a panel that scans its frame buffer itself (direct RGB),
 * it also waits for two VSYNCs since the frame was rendered (muse_display_scans), so a whole scan showed it. Covered or hidden on the way, it starts over. As it arms,
 * the keys and the touch are read once (muse_input_prompt_armed, arm_touch_read); it takes a key's press once the keys
 * have been, then or at their next poll, and a touch once the touch has been, then or at its next read (the keys never
 * wait for the touch). A panel that never shows the frame never arms it. LVGL's task only. */
typedef enum {
    PROMPT_FRAME_NONE,
    PROMPT_FRAME_ASKED,
    PROMPT_FRAME_SENT,
    PROMPT_FRAME_SENDING_NEXT,
    PROMPT_FRAME_ON_PANEL,
} prompt_frame_t;
typedef enum { PROMPT_SETUP, PROMPT_UPDATE } prompt_kind_t;
static prompt_frame_t s_prompt_frame;
static prompt_kind_t s_prompt_kind;
static uint32_t s_prompt_faults;   /* muse_display_faults() as the frame was asked for */
static uint32_t s_prompt_scans;    /* muse_display_scans() once the frame was rendered */
/* The update card is armed, for prompt s_ask_gen (muse_local_press_prompt_gen). */
static bool s_ask_armed;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
static uint32_t s_ask_gen;
#endif

static void prompt_frame_ask(prompt_kind_t kind)
{
    s_prompt_kind = kind;
    s_prompt_frame = PROMPT_FRAME_ASKED;
    s_prompt_faults = muse_display_faults();
    lv_obj_invalidate(s_pair);   /* a frame with the card in it */
}

static void prompt_hidden(void)
{
    if (s_prompt_kind == PROMPT_SETUP) {
        s_prompt_frame = PROMPT_FRAME_NONE;
    }
    muse_link_prompt_hidden();
}

/* The update card isn't on show (covered, dark, gone): disarmed, so its next showing arms it anew. */
static void ask_hidden(void)
{
    if (s_prompt_kind == PROMPT_UPDATE) {
        s_prompt_frame = PROMPT_FRAME_NONE;
    }
    s_ask_armed = false;
    atomic_store(&s_ask_shown, false);
}

/* The touch as a prompt arms (muse_input_set_arm_touch_read: inside its arming, before it takes a press): one read
 * now, under its new showing, so a finger not on the panel counts as up for it and its first tap confirms even where
 * nothing reads the panel between touches (an interrupt-driven touch); a finger already down stays a touch from
 * before. LVGL's task (the prompts arm from on_prompt_frame); not from inside another read, when the arming takes the
 * panel's next read instead. False with no touch panel (no read reaches muse_input_touch_sample). */
static bool arm_touch_read(void)
{
    if (!s_indev || !lv_indev_get_read_cb(s_indev)) {
        return false;
    }
    if (!lv_indev_active()) {
        lv_indev_read(s_indev);
    }
    return true;
}

static void on_prompt_frame(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RENDER_READY && s_prompt_frame == PROMPT_FRAME_ASKED) {
        s_prompt_frame = PROMPT_FRAME_SENT;
        (void)muse_display_scans(&s_prompt_scans);
    } else if (code == LV_EVENT_REFR_READY && s_prompt_frame == PROMPT_FRAME_SENT) {
        s_prompt_frame = PROMPT_FRAME_SENDING_NEXT;
        lv_obj_invalidate(s_pair);   /* the next refresh, which draws only once the panel has the last */
    } else if (code == LV_EVENT_FLUSH_WAIT_FINISH && s_prompt_frame == PROMPT_FRAME_SENDING_NEXT) {
        s_prompt_frame = PROMPT_FRAME_ON_PANEL;   /* the last frame's transfers are over */
    } else if (code == LV_EVENT_REFR_READY && s_prompt_frame == PROMPT_FRAME_ON_PANEL) {
        if (muse_display_faults() != s_prompt_faults) {
            prompt_frame_ask(s_prompt_kind);   /* a transfer was given up: maybe not on the panel, so again */
            return;
        }
        uint32_t scans;
        if (muse_display_scans(&scans) && scans - s_prompt_scans < 2) {
            lv_obj_invalidate(s_pair);   /* a scanned frame buffer: not yet a whole scan since; look again next refresh */
            return;
        }
        s_prompt_frame = PROMPT_FRAME_NONE;
        if (s_prompt_kind == PROMPT_SETUP) {
            muse_link_prompt_shown();   /* on the panel: it arms (a press from now on may confirm it) */
        } else {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
            /* The update's showing, counted with the setup prompt's: its presses count from here. */
            muse_local_press_shown(s_ask_gen, muse_link_showing_new());
            s_ask_armed = true;
            atomic_store(&s_ask_shown, true);
#endif
        }
    }
}

/* Confirm takes a tap, on either card: a press on the control and its release on it too (its hit area). A press
 * that slides off before it lifts, a swipe that starts on it, confirms nothing. */
static void on_pair_ok(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_ok_down = s_pair_ok != PAIR_OK_NONE && touch_confirms();
        if (s_pair_ok != PAIR_OK_NONE && !s_ok_down) {
            ESP_LOGW(TAG, "setup prompt: a real press is needed");
        }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        if (s_pair_ok == PAIR_OK_UPDATE && !atomic_load(&s_ask_shown)) {
            s_ok_down = false;   /* down while the update card wasn't on show: its tap isn't the update's */
        }
#endif
        /* A finger's: where it was last read lifted. A bench press (only where injected touches confirm) is made
         * now, so it counts from the showing now once the touch has been read under it, never from the finger's
         * order. */
        s_ok_seq = touch_real() ? muse_input_touch_press_seq() : muse_input_touch_now();
        s_ok_card = s_pair_ok;
        return;
    }
    bool down = s_ok_down;
    s_ok_down = false;
    if (code != LV_EVENT_CLICKED || !down || !touch_confirms()) {
        return;   /* PRESS_LOST, or not a real touch's tap */
    }
    lv_point_t pt;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) {
        return;
    }
    lv_indev_get_point(indev, &pt);
    if (!lv_obj_hit_test(s_pair_code, &pt)) {
        return;   /* let go off the control: no tap */
    }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    if (s_pair_ok == PAIR_OK_UPDATE) {
        if (s_ok_card == PAIR_OK_UPDATE && muse_local_press_prompting() && atomic_load(&s_ask_shown)) {
            (void)muse_local_press_note("a tap on the update card's Confirm", s_ok_seq);
            muse_state_poke();
        }
        return;
    }
    if (muse_local_press_prompting()) {
        return;   /* the update holds the card (drawn at the next chrome tick): no re-setup confirms under it */
    }
#endif
    if (s_pair_ok == PAIR_OK_SETUP && s_ok_card == PAIR_OK_SETUP && s_ok_seq == muse_link_prompt_seq()) {
        (void)muse_link_touch_press(false, s_ok_seq);   /* one tap on Confirm pairs, a first setup or a re-setup */
    }
}

static void set_pair_ok(pair_ok_t card)
{
    if (card == s_pair_ok) {
        return;
    }
    s_pair_ok = card;
    bool on = card != PAIR_OK_NONE;
    lv_obj_set_flag(s_pair_code, LV_OBJ_FLAG_CLICKABLE, on);
    /* A generous hit area: the control and its ring, and a margin of a tenth of the screen's shorter side. */
    lv_obj_set_ext_click_area(s_pair_code, on ? (s_w < s_h ? s_w : s_h) / 10 : 0);
    lv_obj_set_style_border_width(s_pair_code, on ? 2 : 0, 0);
    lv_obj_set_style_pad_hor(s_pair_code, on ? 14 : 0, 0);
    lv_obj_set_style_pad_ver(s_pair_code, on ? 4 : 0, 0);
}
static lv_obj_t *s_upd_bar;   /* the update's bar, made at the first update (none before) */
static lv_obj_t *s_canvas;
static lv_obj_t *s_mic_icon;
static lv_obj_t *s_ptt_hint, *s_spk_hint, *s_pwr_hint;
/* The rim hints' glyph size: the standard icon set's masks generated at 32 px
 * (muse_icons_gen.h), in a 36 px black box as the old symbol labels had. */
#define RIM_ICON_PX 32
#define RIM_ICON_BOX 36
#define RIM_CLEAR 4   /* px kept between a rim icon and what it mustn't cover */
static muse_button_hint_t s_rim[3];   /* rim_controls: talk, speaker, power, where drawn (place_rim_hints) */
static int s_rotation;                /* the Rotation row the screen runs (muse_ui_rotation) */

int muse_ui_rotation(void)
{
    return s_rotation;
}
#if LV_USE_SNAPSHOT
static volatile bool s_bench_demo;
void muse_ui_bench_demo(bool enabled)
{
    s_bench_demo = enabled;   /* display-only: never changes BLE identity/setup */
}
#endif
static lv_obj_t *s_ring;
static lv_obj_t *s_bar;     /* compact layout's stand-in for the ring */
#if CONFIG_MUSE_SMALL_FULL_REPLY
#define FULL_REPLY_TOP 18   /* under the compact status line */
static const lv_font_t *s_full_font;   /* the reply's font, from the Text size setting */
static int s_full_size = -1;           /* the setting s_full_font was picked for */
static int s_full_reply_h;  /* the caption's height while it fills the screen */
static bool s_full_reply;
static bool s_caption_shown;
#endif
static lv_obj_t *s_state_lbl;
static lv_obj_t *s_name_lbl;    /* this gadget's own name, to tell it from the next one */
static lv_obj_t *s_power_lbl;
static lv_obj_t *s_caption_lbl;
static lv_obj_t *s_reply_lbl;   /* full layout: the reply's page while answering */
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
static lv_obj_t *s_review_position;
#endif
static lv_obj_t *s_meter[METER_SEGS];
static lv_obj_t *s_speaker;
static lv_obj_t *s_speaker_icon;
static lv_obj_t *s_aux_icon;
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH_FAMILY && CONFIG_MUSE_REALTIME_VOICE
static lv_obj_t *s_talk_hint_lbl, *s_end_hint_lbl;
static bool s_call_hint_on;        /* a push-to-talk call has a hint to show (update_status) */
static bool s_call_hint_fits[2];   /* talk's and End call's placed where they fit (place_call_hint) */
#define CALL_HINT_OUT 26   /* px outwards from the rim icon's x: the 320 px avatar's sparkles reach ~125 */
#endif
static lv_obj_t *s_image;   /* display.draw_url, over the face */
#if CONFIG_MUSE_WATCHER_CAMERA
static lv_obj_t *s_camera_hint;
#endif
static lv_image_dsc_t s_image_dsc;  /* its data is set once the image is shown */
/* The download writes the pixels without the display lock, so a big JPEG isn't
 * held up by each frame; this guards the buffer and what changed in it. */
static SemaphoreHandle_t s_image_mutex;
static uint16_t *s_image_buf;
/* muse_ui_image_hide_after()'s deadline: esp_timer milliseconds, wrapping
 * (compared as a signed difference), 0: none. */
static atomic_uint s_image_hide_ms;
static lv_area_t s_image_area;
static bool s_image_dirty;
static bool s_ready;
/* The avatar face (muse_ui_face_bg_set): the picture under the home's
 * chrome in Pixel Muse's place. s_face_bg_buf is what LVGL draws (LVGL task
 * only); the next one waits in s_face_bg_next until the frame tick takes it. */
static lv_obj_t *s_face_bg;
/* PSRAM where the build allows it (the face holds no internal RAM, mg_face.c). */
#if defined(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY) && CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY && __has_include("esp_attr.h")
#include "esp_attr.h"
#define FACE_BG_PSRAM EXT_RAM_BSS_ATTR
#else
#define FACE_BG_PSRAM
#endif
static lv_image_dsc_t s_face_bg_dsc FACE_BG_PSRAM;
static uint16_t *s_face_bg_buf;
/* The next picture: 0 nothing new, FACE_BG_NONE back to Pixel Muse, else
 * the pixels (muse_ui_face_bg_set, any task; taken by the frame tick). */
#define FACE_BG_NONE ((uintptr_t)1)
static atomic_uintptr_t s_face_bg_next;
static bool s_face_bg_reply;   /* a reply's page holds the face: Pixel Muse and plain black for it */

/* The avatar face is drawn now (LVGL task). */
static bool face_bg_up(void)
{
    return s_face_bg_buf && !s_face_bg_reply;
}

static void face_bg_visibility(void)
{
    if (!s_face_bg || !s_canvas) {
        return;
    }
    bool up = face_bg_up();
    lv_obj_set_flag(s_face_bg, LV_OBJ_FLAG_HIDDEN, !up);
    lv_obj_set_flag(s_canvas, LV_OBJ_FLAG_HIDDEN, up);   /* the avatar is the face: no Pixel Muse */
}

static float s_level;
static int s_shown_state = -1;
static const char *s_shown_name;
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
static const char *s_idle_name = "Open Muse app";   /* idle's label: set by the BLE client's state */
#else
static const char *s_idle_name = "Ready";   /* idle's label: set by the Wi-Fi and Muse connection states */
#endif
static int s_shown_lit = -1;
static uint32_t s_shown_accent;
static uint32_t s_shown_status_accent;   /* the label and ring: WORKING recolours within THINKING */
static muse_presence_t s_presence;   /* Muse's own status (muse_state_presence) */
static char s_presence_text[MUSE_PRESENCE_TEXT_MAX];
static uint32_t s_presence_version, s_shown_presence_version;
static bool s_meter_visible = true;
static int s_ring_value = -1;
static uint32_t s_caption_version;
static float s_next_power_update;
static float s_next_settings_tick;
static bool s_dark;
static int s_brightness = -1;       /* last applied */
static int s_preview_brightness = -1;
static int s_shown_page = -1;
static int s_shown_speaker = -1;
static muse_mode_t s_last_mode = MUSE_MODE_COUNT;
static muse_mode_t s_last_epaper_pose = MUSE_MODE_COUNT;

/*
 * While Muse is thinking or speaking it shrinks to make room for the reply:
 * a little when the reply is heard, over a few lines to follow along, and
 * to the top when it's only read, over a page.
 */
typedef struct {
    const lv_font_t *font;
    int scale;               /* integer magnification keeps the caption typeface */
    int px, y;                /* Muse's size and centre */
    int cols, lines;          /* the reply's page */
    int w, h, top;            /* and where it goes */
    lv_text_align_t align;
    bool own_font;            /* font draws the reply's letters itself, not caption_font_for()'s */
    lv_obj_t *hides[4];       /* what it covers */
} answer_layout_t;

enum { ANSWER_HEARD, ANSWER_READ };
static answer_layout_t s_answers[2];
static int s_answer = -1;       /* the layout showing, or -1 */
static int s_page_for = -1;     /* the layout the reply's page is sized for */
static int s_read_size = -1;    /* the Text size the read layout is built for */
static int s_read_top, s_ring_in;   /* where a read page may start, and the ring's inner edge */
static int s_big_y;             /* Muse's centre at full size */
static int s_muse_y;            /* and now */
static bool s_muse_up;          /* long layout: up out of the reply's way */
static int s_from_px, s_from_y, s_to_px, s_to_y;

static const char *const MODE_NAMES[MUSE_MODE_COUNT] = {
    [MUSE_MODE_BOOT] = "Waking up",
    [MUSE_MODE_IDLE] = "Ready",
    [MUSE_MODE_LISTENING] = "",   /* no "Listening" text: the ring says it */
    [MUSE_MODE_THINKING] = "",    /* no text for these either: Muse or the turn dot */
    [MUSE_MODE_SPEAKING] = "",
    [MUSE_MODE_ERROR] = "Error",
    [MUSE_MODE_OFF] = "Goodbye",
};

/*
 * Muse reaches LVGL as an image whose pixels are made on demand: a decoder
 * scales the 64 px grid up one strip of rows at a time, so the full-size frame
 * never sits in RAM and LVGL never runs its (slow) image transform.
 *
 * LVGL splits each refresh into a tile per draw unit and draws them at once,
 * each with its own open decoder, so each one takes its own strip: with one
 * shared strip, a tile blended rows the other had just scaled into it.
 */
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_18 && CONFIG_MUSE_AVATAR_SYNC && CONFIG_MUSE_AVATAR_WHITE_MATTE \
    && !MUSE_HOME_UI && !CONFIG_MUSE_UI_THEME
/* A personal pose can extend past the progress arc. Put the ring behind
 * that image only. Ten RGB565+A8 rows fit the old 16-row RGB565 budget. */
#define MUSE_RING_BACKDROP 1
#define STRIP_FORMAT LV_COLOR_FORMAT_RGB565A8
#define STRIP_ROWS 10
#else
#define MUSE_RING_BACKDROP 0
#define STRIP_FORMAT LV_COLOR_FORMAT_RGB565
#define STRIP_ROWS 16
#endif
#define STRIPS LV_DRAW_SW_DRAW_UNIT_CNT

#define DIRTY_RECTS_MAX 8       /* with the meter and labels, well inside LVGL's 32 areas */
#define DIRTY_MERGE_PX 2048     /* pixels that cost about one walk of the widget tree */

static lv_image_dsc_t s_muse_src;
static lv_draw_buf_t *s_strips[STRIPS];
static bool s_strip_busy[STRIPS];
#if CONFIG_MUSE_PIXEL_AVATAR
/* Without avatar sync (the avatar face's pixel pack) in PSRAM, as the face's own state. */
#if CONFIG_MUSE_AVATAR_SYNC
#define PIXEL_UI_PSRAM
#else
#define PIXEL_UI_PSRAM FACE_BG_PSRAM
#endif
static const muse_pixel_avatar_t *s_strip_pixels[STRIPS] PIXEL_UI_PSRAM;
static muse_pixel_pose_t s_strip_pixel_pose[STRIPS] PIXEL_UI_PSRAM,s_pixel_pose PIXEL_UI_PSRAM;
static muse_pixel_geometry_t s_pixel_geometry PIXEL_UI_PSRAM;
static muse_pixel_playback_t s_pixel_playback PIXEL_UI_PSRAM;
static uint32_t s_pixel_revision PIXEL_UI_PSRAM;
static uint32_t s_pixel_happy_seq PIXEL_UI_PSRAM,s_pixel_reaction_start_ms PIXEL_UI_PSRAM;
/* When the pose's own mode last changed (a reply waiting shows idle under speaking): its clock, not the turn's. */
static uint32_t s_pixel_mode_since_ms PIXEL_UI_PSRAM;
static uint8_t s_pixel_mode_plus1 PIXEL_UI_PSRAM;
static float s_pixel_last_happy PIXEL_UI_PSRAM;
static bool s_pixel_visible PIXEL_UI_PSRAM;
#endif
#if CONFIG_MUSE_AVATAR_SYNC
static uint16_t s_strip_background[STRIPS];
#elif CONFIG_MUSE_PIXEL_AVATAR
static uint16_t s_strip_background[STRIPS] PIXEL_UI_PSRAM;
#endif
#if CONFIG_MUSE_AVATAR_SYNC
static const muse_avatar_image_t *s_strip_images[STRIPS];
static muse_avatar_transform_t s_strip_transform[STRIPS];
#if MUSE_RING_BACKDROP
static bool ring_behind_avatar(const muse_avatar_image_t *image);
static bool s_strip_behind[STRIPS];   /* once per open: the check walks the frame's edges */
#endif
static muse_avatar_transform_t s_avatar_transform={1000,1000,0,MUSE_AVATAR_BILINEAR};
static float s_avatar_reaction_start=-10.0f,s_avatar_last_happy;
static uint32_t s_avatar_happy_seq;
static uint32_t s_avatar_revision;
static bool s_avatar_visible;
#endif
static uint16_t *s_cells;       /* each cell's colour as last invalidated */
static uint16_t *s_cell_row;    /* one screen row of Muse */
static bool s_cells_valid;

static lv_result_t muse_dec_info(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc, lv_image_header_t *header)
{
    (void)dec;
    if (dsc->src != &s_muse_src) {
        return LV_RESULT_INVALID;
    }
    *header = s_muse_src.header;
    return LV_RESULT_OK;
}

/* LVGL holds its decoder lock around open and close. */
static lv_result_t muse_dec_open(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc)
{
    (void)dec;
    for (int i = 0; i < STRIPS; i++) {
        if (!s_strip_busy[i]) {
            s_strip_busy[i] = true;
#if CONFIG_MUSE_AVATAR_SYNC
#if CONFIG_MUSE_PIXEL_AVATAR
            s_strip_pixels[i] = muse_pixel_avatar_acquire();
            s_strip_pixel_pose[i] = s_pixel_pose;
#endif
#if CONFIG_MUSE_AVATAR_ANIMATIONS
            s_strip_images[i] = muse_avatar_motion_acquire();
            if (!s_strip_images[i])
#endif
                s_strip_images[i] = muse_avatar_acquire();
            s_strip_transform[i] = s_avatar_transform;
#if MUSE_RING_BACKDROP
            s_strip_behind[i] = s_strip_images[i] && ring_behind_avatar(s_strip_images[i]);
#endif
            s_strip_background[i] = 0;
#if CONFIG_MUSE_UI_THEME
            /* Keep the image's own backdrop steady while its character bops,
             * including when the user explicitly selected the other UI mode. */
            uint32_t hint=muse_theme_hint();
#if CONFIG_MUSE_PIXEL_AVATAR
            /* A pack's transparent cells show the selected background, not the still's backdrop. */
            if (s_strip_pixels[i]) hint = 0;
#endif
            s_strip_background[i] = muse_theme_rgb565(hint&0x1000000u?hint:muse_theme_background());
#endif
#elif CONFIG_MUSE_PIXEL_AVATAR
            s_strip_pixels[i] = muse_pixel_avatar_acquire();
            s_strip_pixel_pose[i] = s_pixel_pose;
            s_strip_background[i] = 0;
#if CONFIG_MUSE_UI_THEME
            s_strip_background[i] = muse_theme_rgb565(muse_theme_background());
#endif
#endif
            dsc->user_data = s_strips[i];
            return LV_RESULT_OK;   /* the rest of the work is in get_area */
        }
    }
    return LV_RESULT_INVALID;
}

#if MUSE_RING_BACKDROP
/* A still has an explicit foreground mask. Video is opaque RGB565, with
 * small encoding errors on a black surround. Only clear the background
 * contiguous with a row's outside edges, never an enclosed dark detail. */
static bool ring_background(const uint16_t *pixels, const uint8_t *alpha, int x)
{
    return alpha ? !alpha[x] : (pixels[x] & 0xf79eu) == 0;
}

/* Background pixels from `at` on, `step` apart, at most `count`. */
static int ring_run(const uint16_t *pixels, int at, int step, int count)
{
    int n = 0;
    while (n < count && ring_background(pixels, NULL, at + n * step)) ++n;
    return n;
}

/* avatar_clips.py pads a clip that isn't square with black bars on two
 * opposite edges `a` and `b`, so the frame's corners are those bars. Walk
 * from each corner along the side to the picture: its corner there is dark
 * when the black reaches the far edge, or runs over a 16 px macroblock (as
 * far as the codec's noise in a bar reaches) past the shortest walk.
 * Returns the dark corners, or -1 when either edge isn't black end to end. */
static int ring_letterbox(const uint16_t *pixels, int a, int b, int along, int length, int across, int depth)
{
    if (ring_run(pixels, a, along, length) < length || ring_run(pixels, b, along, length) < length) return -1;
    int end = along * (length - 1), dark = 0;
    int run[4] = {ring_run(pixels, a, across, depth), ring_run(pixels, a + end, across, depth),
                  ring_run(pixels, b, -across, depth), ring_run(pixels, b + end, -across, depth)};
    int shortest = LV_MIN(LV_MIN(run[0], run[1]), LV_MIN(run[2], run[3]));
    for (int i = 0; i < 4; ++i) dark += run[i] == depth || run[i] > shortest + 16;
    return dark;
}

/* Keep the original stacking for opaque images with a coloured backdrop.
 * A waving hand may occupy one of the four corners. */
static bool ring_behind_avatar(const muse_avatar_image_t *image)
{
    if (muse_avatar_image_alpha(image)) return true;
    const muse_avatar_pixels_t *src = &image->data;
    if (!src->pixels || !src->width || !src->height) return false;
    int last = src->width - 1, bottom = src->width * (src->height - 1);
    int dark = ring_letterbox(src->pixels, 0, bottom, 1, src->width, src->width, src->height);
    if (dark < 0) dark = ring_letterbox(src->pixels, 0, last, src->width, src->height, 1, src->width);
    /* A bust on a dark backdrop clear of the sides has black side columns
     * too, so a letterboxed picture needs three coloured corners. */
    if (dark >= 0) return dark >= 2;
    return ring_background(src->pixels, NULL, 0) + ring_background(src->pixels, NULL, last) +
           ring_background(src->pixels, NULL, bottom) + ring_background(src->pixels, NULL, bottom + last) >= 3;
}

/* The source samples the renderer reads for canvas pixel `at` of a span `size` pixels long scaled from `source`
 * (muse_avatar_blit_alpha_transform): the nearest one, or the two it blends, as *from..*to. */
static void ring_samples(muse_avatar_filter_t filter, int at, int size, int source, int *from, int *to)
{
    if (filter == MUSE_AVATAR_NEAREST) {
        *from = *to = at * source / size;
        return;
    }
    int step = (source << 16) / size;
    int f = LV_CLAMP(0, at * step + step / 2 - 32768, (source - 1) << 16);
    int s = f >> 16, next = s + 1 < source ? s + 1 : s;
    unsigned weight = ((unsigned)f >> 11) & 31u;
    if (filter == MUSE_AVATAR_FAST_SMOOTH && weight >= 24) s = next;
    else if (filter == MUSE_AVATAR_FAST_SMOOTH ? weight < 8 : weight == 0) next = s;
    *from = s;
    *to = next;
}

static void ring_mask(lv_draw_buf_t *buf, const muse_avatar_pixels_t *src, const uint8_t *alpha,
                      const muse_avatar_transform_t *t, int size, int x0, int y0)
{
    /* Same contain fit and the same samples as muse_avatar_blit_alpha_transform: a canvas pixel is in front of
     * the ring when any source pixel the renderer reads for it lies within its source rows' silhouette. Derive
     * the silhouette from the entire source row even on a partial redraw. */
    int edge = LV_MAX(src->width, src->height);
    int w = LV_MAX(1, src->width * (size * t->zoom_x / 1000) / edge);
    int h = LV_MAX(1, src->height * (size * t->zoom_y / 1000) / edge);
    int left = (size - w) / 2;
    int top = LV_CLAMP(0, (size - h) / 2 + t->offset_y, size - h);
    uint8_t *mask = buf->data + buf->header.stride * buf->header.h;
    for (int y = 0; y < (int)buf->header.h; ++y, mask += buf->header.stride / 2) {
        int row = y0 + y - top;
        memset(mask, 0, buf->header.w);
        if (row < 0 || row >= h) continue;
        int upper, lower, first = src->width, end = 0;
        ring_samples(t->filter, row, h, src->height, &upper, &lower);
        for (int sy = upper; sy <= lower; ++sy) {
            int offset = sy * src->width;
            const uint8_t *a = alpha ? alpha + offset : NULL;
            const uint16_t *rgb = src->pixels + offset;
            int f = 0, e = src->width;
            while (f < e && ring_background(rgb, a, f)) ++f;
            while (e > f && ring_background(rgb, a, e - 1)) --e;
            if (f == e) continue;
            first = LV_MIN(first, f);
            end = LV_MAX(end, e);
        }
        if (first >= end) continue;
        int start = LV_MAX(0, left - x0), stop = LV_MIN((int)buf->header.w, left + w - x0);
        for (int x = start; x < stop; ++x) {
            int from, to;
            ring_samples(t->filter, x + x0 - left, w, src->width, &from, &to);
            if (to >= first && from < end) mask[x] = LV_OPA_COVER;
        }
    }
}
#endif

static lv_result_t muse_dec_get_area(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc,
                                     const lv_area_t *full, lv_area_t *area)
{
    (void)dec;
    int32_t y1 = area->y1 == LV_COORD_MIN ? full->y1 : area->y2 + 1;
    if (y1 > full->y2) {
        return LV_RESULT_INVALID;
    }
    int32_t y2 = LV_MIN(y1 + STRIP_ROWS - 1, full->y2);
    int32_t w = lv_area_get_width(full);
    lv_draw_buf_t *buf = lv_draw_buf_reshape(dsc->user_data, STRIP_FORMAT, w, y2 - y1 + 1, LV_STRIDE_AUTO);
    if (!buf) {
        return LV_RESULT_INVALID;
    }
#if CONFIG_MUSE_AVATAR_SYNC || CONFIG_MUSE_PIXEL_AVATAR
#if MUSE_RING_BACKDROP
    /* Pixel and built-in faces retain their original opaque strips. */
    memset(buf->data + buf->header.stride * buf->header.h, LV_OPA_COVER,
           buf->header.stride / 2 * buf->header.h);
#endif
    bool personal = false;
    for (int i = 0; i < STRIPS; i++) {
#if CONFIG_MUSE_PIXEL_AVATAR
        if (s_strips[i] == dsc->user_data && s_strip_pixels[i]) {
            personal = muse_pixel_art_blit(&s_strip_pixels[i]->pack,dsc->header.w,
                &s_strip_pixel_pose[i],s_strip_background[i],(uint16_t *)buf->data,
                buf->header.stride / sizeof(uint16_t),full->x1,full->x2,y1,y2);
            break;
        }
#endif
#if CONFIG_MUSE_AVATAR_SYNC
        if (s_strips[i] == dsc->user_data && s_strip_images[i]) {
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
            const uint8_t *alpha = muse_avatar_image_alpha(s_strip_images[i]);
            personal = muse_avatar_blit_alpha_transform(&s_strip_images[i]->data,alpha,dsc->header.w,
                                        &s_strip_transform[i],s_strip_background[i],(uint16_t *)buf->data,
                                        buf->header.stride / sizeof(uint16_t),full->x1,full->x2,y1,y2);
#if MUSE_RING_BACKDROP
            if (personal && s_strip_behind[i]) {
                ring_mask(buf, &s_strip_images[i]->data, alpha, &s_strip_transform[i],
                          dsc->header.w, full->x1, y1);
            }
#endif
#else
            personal = muse_avatar_blit_transform(&s_strip_images[i]->data,dsc->header.w,
                                        &s_strip_transform[i],s_strip_background[i],(uint16_t *)buf->data,
                                        buf->header.stride / sizeof(uint16_t),full->x1,full->x2,y1,y2);
#endif
            break;
        }
#endif
    }
    if (!personal)
#endif
        muse_pixel_scale((uint16_t *)buf->data, buf->header.stride / sizeof(uint16_t), full->x1, full->x2, y1, y2);
    area->x1 = full->x1;
    area->x2 = full->x2;
    area->y1 = y1;
    area->y2 = y2;
    dsc->decoded = buf;
    return LV_RESULT_OK;
}

static void muse_dec_close(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc)
{
    (void)dec;
    for (int i = 0; i < STRIPS; i++) {
        if (s_strips[i] == dsc->user_data) {
#if CONFIG_MUSE_PIXEL_AVATAR
            muse_pixel_avatar_release(s_strip_pixels[i]);
            s_strip_pixels[i] = NULL;
#endif
#if CONFIG_MUSE_AVATAR_SYNC
            muse_avatar_release(s_strip_images[i]);
            s_strip_images[i] = NULL;
#endif
            s_strip_busy[i] = false;   /* kept for the next open */
        }
    }
}

static void muse_image_init(void)
{
    s_muse_src.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_muse_src.header.cf = STRIP_FORMAT;
    s_muse_src.header.w = s_canvas_px;
    s_muse_src.header.h = s_canvas_px;
    s_muse_src.header.stride = s_canvas_px * sizeof(uint16_t);
    s_muse_src.data = (const uint8_t *)&s_muse_src;   /* LVGL skips sources without data */
    muse_pixel_set_size(s_canvas_px);

    for (int i = 0; i < STRIPS; i++) {
        s_strips[i] = lv_draw_buf_create(s_canvas_px, STRIP_ROWS, STRIP_FORMAT, LV_STRIDE_AUTO);
        assert(s_strips[i]);
    }
    lv_image_decoder_t *dec = lv_image_decoder_create();
    assert(dec);
    lv_image_decoder_set_info_cb(dec, muse_dec_info);
    lv_image_decoder_set_open_cb(dec, muse_dec_open);
    lv_image_decoder_set_get_area_cb(dec, muse_dec_get_area);
    lv_image_decoder_set_close_cb(dec, muse_dec_close);
    dec->name = "muse";

    s_cells = heap_caps_malloc(MUSE_PX_W * MUSE_PX_H * sizeof(uint16_t), MUSE_BIG_CAPS);
    bool direct = muse_pixel_cell_rgb565 && s_canvas_px >= MUSE_PX_W;
    if (!direct) {
        s_cell_row = heap_caps_malloc(MUSE_PIXEL_MAX_PX * sizeof(uint16_t), MUSE_BIG_CAPS);
    }
    if (!s_cells || (!direct && !s_cell_row)) {
        free(s_cells);
        free(s_cell_row);
        s_cells = s_cell_row = NULL;   /* redraw all of Muse every frame */
    }
}

/*
 * Most frames change only a few of Muse's cells, so only those are redrawn.
 * Each frame reads each cell's undimmed RGB565 color and compares it with the
 * last frame's. Custom avatars can omit that accessor: read back the cell's
 * first screen pixel instead (the faint grid never dims it). A row's
 * changed cells make one span, and neighbouring spans merge while the pixels
 * drawn for nothing cost less than LVGL's walk of the widget tree for one more
 * area.
 */
static int32_t cell_px(int cell, int size)
{
    return (cell * size + MUSE_PX_W - 1) / MUSE_PX_W;   /* a cell's first screen pixel */
}

static int32_t rect_cells(const lv_area_t *r)
{
    return lv_area_get_width(r) * lv_area_get_height(r);
}

static void invalidate_muse(void)
{
    int size = (int)s_muse_src.header.w;
    bool direct = muse_pixel_cell_rgb565 && size >= MUSE_PX_W;
    if (!s_cells || size < MUSE_PX_W || (!direct && !s_cell_row)) {
        /* A sub-64 px canvas skips grid cells, so representative sampling is
         * not meaningful (and a rounded-up sample can lie past the row). */
        lv_obj_invalidate(s_canvas);
        return;
    }
    lv_area_t r[MUSE_PX_H];   /* in cells */
    int n = 0;
    for (int cy = 0; cy < MUSE_PX_H; cy++) {
        if (!direct) {
            int32_t y = cell_px(cy, size);
            muse_pixel_scale(s_cell_row, size, 0, size - 1, y, y);
        }
        uint16_t *last = &s_cells[cy * MUSE_PX_W];
        int x1 = -1, x2 = -1;
        for (int cx = 0; cx < MUSE_PX_W; cx++) {
            uint16_t c = direct ? muse_pixel_cell_rgb565(cx, cy) : s_cell_row[cell_px(cx, size)];
            if (c != last[cx] || !s_cells_valid) {
                last[cx] = c;
                x1 = x1 < 0 ? cx : x1;
                x2 = cx;
            }
        }
        if (x2 >= 0) {
            r[n++] = (lv_area_t){x1, cy, x2, cy};
        }
    }
    s_cells_valid = true;

    int64_t merge_cells = (int64_t)DIRTY_MERGE_PX * MUSE_PX_W * MUSE_PX_H / (size * size);
    while (n > 1) {
        int best = 0;
        int32_t best_cost = INT32_MAX;
        for (int i = 0; i + 1 < n; i++) {
            lv_area_t j = {LV_MIN(r[i].x1, r[i + 1].x1), r[i].y1, LV_MAX(r[i].x2, r[i + 1].x2), r[i + 1].y2};
            int32_t cost = rect_cells(&j) - rect_cells(&r[i]) - rect_cells(&r[i + 1]);
            if (cost < best_cost) {
                best = i;
                best_cost = cost;
            }
        }
        if (n <= DIRTY_RECTS_MAX && best_cost > merge_cells) {
            break;
        }
        r[best].x1 = LV_MIN(r[best].x1, r[best + 1].x1);
        r[best].x2 = LV_MAX(r[best].x2, r[best + 1].x2);
        r[best].y2 = r[best + 1].y2;
        memmove(&r[best + 1], &r[best + 2], (n - best - 2) * sizeof(r[0]));
        n--;
    }

    lv_area_t at;
    lv_obj_get_coords(s_canvas, &at);
    for (int i = 0; i < n; i++) {
        lv_area_t a = {
            at.x1 + cell_px(r[i].x1, size),
            at.y1 + cell_px(r[i].y1, size),
            at.x1 + cell_px(r[i].x2 + 1, size) - 1,
            at.y1 + cell_px(r[i].y2 + 1, size) - 1,
        };
        lv_obj_invalidate_area(s_canvas, &a);
    }
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color);

/* A microphone from primitives: LVGL's symbol font has none. */
static lv_obj_t *make_mic(lv_obj_t *parent, int size)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, size, size);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    int stroke = size / 10 > 1 ? size / 10 : 1;

    lv_obj_t *head = lv_obj_create(box);
    lv_obj_remove_style_all(head);
    lv_obj_set_size(head, size * 3 / 8, size * 9 / 16);
    lv_obj_set_style_radius(head, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
    lv_obj_align(head, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *cradle = lv_arc_create(box);
    lv_obj_set_size(cradle, size * 5 / 8 + stroke, size * 5 / 8 + stroke);
    lv_arc_set_bg_angles(cradle, 0, 180);
    lv_obj_remove_style(cradle, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(cradle, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(cradle, 0, 0);
    lv_obj_set_style_arc_opa(cradle, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(cradle, stroke, LV_PART_MAIN);
    lv_obj_align(cradle, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *stem = lv_obj_create(box);
    lv_obj_remove_style_all(stem);
    lv_obj_set_size(stem, stroke, size * 7 / 8 - size * 5 / 8);
    lv_obj_set_style_bg_opa(stem, LV_OPA_COVER, 0);
    lv_obj_align(stem, LV_ALIGN_TOP_MID, 0, size * 5 / 8);

    lv_obj_t *base = lv_obj_create(box);
    lv_obj_remove_style_all(base);
    lv_obj_set_size(base, size * 3 / 8, stroke);
    lv_obj_set_style_bg_opa(base, LV_OPA_COVER, 0);
    lv_obj_align(base, LV_ALIGN_TOP_MID, 0, size * 7 / 8);
    return box;
}

static void color_mic(lv_obj_t *icon, uint32_t color)
{
    if (!icon) return;
    for (uint32_t i = 0; i < lv_obj_get_child_count(icon); i++) {
        lv_obj_t *part = lv_obj_get_child(icon, i);
        muse_theme_set_style_bg_color(part, lv_color_hex(color), 0);
        muse_theme_set_style_arc_color(part, lv_color_hex(color), LV_PART_MAIN);
    }
}

static void set_mic_color(uint32_t color)
{
    color_mic(s_mic_icon, color);   /* legacy face icon only */
}

static void on_touch_mic(lv_event_t *e)
{
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        if (!muse_input_talk_ok(touch_real())) {
            ESP_LOGW(TAG, "talk button: a bench press: real press needed");   /* an injected one, on a release image */
            break;
        }
        s_touch_talk_down = true;
        update_tileview_swipe();
        if (touch_real()) {
            muse_input_press(MUSE_PRESS_PANEL);   /* a finger's press (a bench press counts for nothing) */
        }
        muse_input_touch_talk(true);
        break;
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        muse_input_touch_talk(false);
        s_touch_talk_down = false;
        update_tileview_swipe();
        break;
    default:
        break;
    }
}

/* Icons beside the physical buttons, in place of an instruction caption. */
static void build_button_icons(lv_obj_t *face)
{
    if (muse_board->rim_controls) return;   /* dedicated rim hints below */
    const muse_button_hint_t *t = &muse_board->talk_hint, *a = &muse_board->aux_hint;
    s_mic_icon = make_mic(face, s_tall ? 24 : s_small ? 12 : 26);
    lv_obj_align(s_mic_icon, t->align, t->x, t->y);
    set_mic_color(COLOR_DIM);
    if (muse_board->touch_talk) {
        lv_obj_add_flag(s_mic_icon, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(s_mic_icon, 12);
        for (uint32_t i = 0; i < lv_obj_get_child_count(s_mic_icon); i++) {
            lv_obj_remove_flag(lv_obj_get_child(s_mic_icon, i), LV_OBJ_FLAG_CLICKABLE);
        }
        lv_obj_add_event_cb(s_mic_icon, on_touch_mic, LV_EVENT_ALL, NULL);
    }

    /* Without touch the aux button opens the menu rather than sleeping. A board
     * that leaves aux_hint out has no button to put an icon beside. */
    if (a->align == LV_ALIGN_DEFAULT) {
        return;
    }
    s_aux_icon = make_label(face, s_small ? &lv_font_montserrat_14 : &lv_font_montserrat_28, COLOR_DIM);
    lv_label_set_text(s_aux_icon, muse_board->touch ? LV_SYMBOL_POWER : LV_SYMBOL_LIST);
    lv_obj_align(s_aux_icon, a->align, a->x, a->y);
}

static void on_canvas_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_volume_swipe.claimed) {
        muse_state_make_happy();
#if CONFIG_MUSE_AVATAR_SYNC
        s_avatar_reaction_start=(float)esp_timer_get_time()/1e6f;
#endif
    }
}

static const lv_font_t *font_pick(const lv_font_t *full, const lv_font_t *compact)
{
    return s_small ? compact : full;
}

#if CONFIG_MUSE_CJK_FONT_NOTO
LV_FONT_DECLARE(muse_font_cjk_noto_16)
#define CJK_FONT muse_font_cjk_noto_16
#elif CONFIG_MUSE_CJK_FONT_24
LV_FONT_DECLARE(muse_font_cjk_24)
#define CJK_FONT muse_font_cjk_24
#elif CONFIG_MUSE_CJK_FONT
LV_FONT_DECLARE(muse_font_cjk_16)
#define CJK_FONT muse_font_cjk_16
#endif
#if CONFIG_MUSE_LATIN_FONT
LV_FONT_DECLARE(muse_font_latin_16)
#endif
#if CONFIG_MUSE_EMOJI
LV_FONT_DECLARE(muse_font_emoji_16)
#endif

#if CONFIG_MUSE_LATIN_FONT
/* Unifont's 8x16 for a caption with accented letters; with CONFIG_MUSE_EMOJI,
 * a copy that falls back to the emoji. */
static const lv_font_t *latin_caption_font(void)
{
#if CONFIG_MUSE_EMOJI
    static lv_font_t font;
    if (!font.get_glyph_dsc) {
        font = muse_font_latin_16;
        font.fallback = &muse_font_emoji_16;
    }
    return &font;
#else
    return &muse_font_latin_16;
#endif
}
#endif

/* unscii-16 for captions and replies; with CONFIG_MUSE_CJK_FONT, a copy that
 * falls back to Unifont's 16x16 CJK, the same cell, for what unscii lacks.
 * With CONFIG_MUSE_CJK_FONT_24, Noto Sans KR at 24 px is the caption font
 * itself (it has ASCII and punctuation too, at a matching height).
 * With CONFIG_MUSE_EMOJI, the last fallback is the emoji, 16 px images two
 * cells wide. */
static const lv_font_t *caption_font(void)
{
#if CONFIG_MUSE_CJK_FONT_24
    static lv_font_t font;
    if (!font.get_glyph_dsc) {
        font = muse_font_cjk_24;
#if CONFIG_MUSE_LATIN_FONT
        static lv_font_t cjk;   /* accented letters among the 24 px caption font */
        cjk = muse_font_cjk_24;
        cjk.fallback = latin_caption_font();
        font.fallback = &cjk;
#elif CONFIG_MUSE_EMOJI
        font.fallback = &muse_font_emoji_16;
#endif
    }
    return &font;
#elif CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_EMOJI
    static lv_font_t font;
    if (!font.get_glyph_dsc) {
        font = lv_font_unscii_16;
#if CONFIG_MUSE_EMOJI
        font.fallback = &muse_font_emoji_16;
#endif
#if CONFIG_MUSE_CJK_FONT
        font.fallback = &CJK_FONT;
#if CONFIG_MUSE_LATIN_FONT || CONFIG_MUSE_EMOJI
        static lv_font_t cjk;   /* and a copy of that for accented letters and emoji among CJK */
        cjk = CJK_FONT;
#if CONFIG_MUSE_LATIN_FONT
        cjk.fallback = latin_caption_font();
#else
        cjk.fallback = &muse_font_emoji_16;
#endif
        font.fallback = &cjk;
#endif
#endif
    }
    return &font;
#else
    return &lv_font_unscii_16;
#endif
}

/* The small screen's caption band: two lines of unscii-8, as replies are paged
 * there, 2 px apart with 2 px above and below. */
static int caption_band_h(void)
{
    return 2 * lv_font_get_line_height(&lv_font_unscii_8) + 2 + 2 * 2;
}

/* Where the small screen's band sits: full width along the bottom, above the
 * navigation dots on touch screens. The SpotPear's band sits higher, under
 * its avatar, and narrower, so every corner stays inside its 240 px circle. */
#if CONFIG_MUSE_BOARD_SPOTPEAR_ESP32_AI_128
#define SMALL_BAND_W 160
#define SMALL_BAND_Y (-34)
#else
/* On a round panel the band keeps every corner inside the circle, as the
 * SpotPear's hand-set numbers do for its 240 px circle: two thirds of the
 * width, raised so the band's bottom edge sits on that chord. */
#define SMALL_BAND_W (muse_board->round ? 2 * (s_w / 3) : s_w)
#define SMALL_BAND_Y (muse_board->round ? -(s_h - (int)(1.745f * (s_w / 2.0f))) \
                                        : ((s_tall || s_tv) ? -30 : -3))
#endif

#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT || CONFIG_MUSE_LATEST_REPLY
/* A caption's font off a small screen's band: caption_font(), or with
 * CONFIG_MUSE_LATIN_FONT, Unifont's 8x16 for the whole of a caption with
 * accented letters and no CJK. */
static const lv_font_t *caption_font_for(const char *text)
{
#if CONFIG_MUSE_LATIN_FONT
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(text)) {
        return caption_font();   /* its CJK falls back to the accented letters */
    }
#endif
    if (muse_text_has_latin(text)) {
        return latin_caption_font();
    }
#endif
    (void)text;
    return caption_font();
}
#endif

#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
#if CONFIG_MUSE_CJK_FONT
#define CJK_BAND_PAD 6          /* px each side of a CJK caption on a small screen */
#define CJK_LINE_SPACE 4
static int s_cjk_lines;         /* lines of CJK the small screen's caption band holds */
#endif

/* The small screen's band: two lines of unscii-8, or s_cjk_lines of the 16 px
 * caption font with room between them for CJK, or for accented letters one
 * line of Unifont's 8x16 in the same band as unscii-8's two. */
static void set_caption_font(const char *caption)
{
#if CONFIG_MUSE_SMALL_FULL_REPLY
    if (s_full_reply) {
        return;   /* the reply keeps the screen: set_full_font() once its text is in */
    }
#endif
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(caption)) {
        int lines = s_cjk_lines;
        int line_h = lv_font_get_line_height(caption_font());
        int space = lines > 1 ? CJK_LINE_SPACE : 2;
        lv_obj_set_style_text_font(s_caption_lbl, caption_font(), 0);
        lv_obj_set_style_text_line_space(s_caption_lbl, space, 0);
        lv_obj_set_style_pad_hor(s_caption_lbl, CJK_BAND_PAD, 0);
        lv_obj_set_height(s_caption_lbl, lines * line_h + (lines - 1) * space + 6);
        lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_DOTS);
        return;
    }
#endif
    const lv_font_t *font = &lv_font_unscii_8;
#if CONFIG_MUSE_LATIN_FONT
    if (muse_text_has_latin(caption)) {
        font = &muse_font_latin_16;
    }
#endif
    lv_obj_set_style_text_font(s_caption_lbl, font, 0);
    lv_obj_set_style_text_line_space(s_caption_lbl, 2, 0);
    lv_obj_set_style_pad_hor(s_caption_lbl, 0, 0);
    lv_obj_set_height(s_caption_lbl, caption_band_h());
    /* Replies are paged to fit; the firmware's own captions are whole, so an
     * accented one longer than the line rolls by rather than ending in dots. */
    lv_label_set_long_mode(s_caption_lbl, font == &lv_font_unscii_8 ? LV_LABEL_LONG_MODE_DOTS
                                                                    : LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
}
#endif

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    muse_theme_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    return l;
}

static void show_speaker(bool on)
{
    /* Off is the one that stands out, like a lit flashlight button. */
    /* Muted: #8E2426, darker than the mic ring's red. */
    muse_theme_set_style_bg_color(s_speaker, lv_color_hex(on ? COLOR_METER_OFF : 0x8e2426), 0);
    muse_theme_set_style_text_color(s_speaker_icon, lv_color_hex(on ? COLOR_DIM : 0xffffff), 0);
    lv_label_set_text(s_speaker_icon, on ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_MUTE);
    s_shown_speaker = on;
}

static void set_speaker_size(void *obj, int32_t px)
{
    lv_obj_set_size(obj, px, px);
}

/* Swells over the long press, so the toggle lands as it reaches full size. */
static void speaker_grow(bool grow)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_speaker);
    lv_anim_set_exec_cb(&a, set_speaker_size);
    lv_anim_set_values(&a, lv_obj_get_width(s_speaker), SPEAKER_PX + (grow ? SPEAKER_GROW_PX : 0));
    lv_anim_set_duration(&a, grow ? SPEAKER_HOLD_MS : 150);
    lv_anim_start(&a);
}

/* Touch and hold to toggle, like the lock screen's flashlight; a tap only says so. */
static void on_speaker_event(lv_event_t *e)
{
    bool on = muse_settings_speaker_on();
    bool idle = muse_state_mode(NULL) == MUSE_MODE_IDLE;   /* don't cover a reply's captions */
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        speaker_grow(true);
        break;
    case LV_EVENT_LONG_PRESSED:
        muse_settings_set_speaker_on(!on);
        show_speaker(!on);
        if (idle) {
            muse_state_set_hint(on ? "Speaker off" : "Speaker on");
        }
        break;
    case LV_EVENT_SHORT_CLICKED:
        if (idle) {
            muse_state_set_hint(on ? "Hold to mute" : "Hold to unmute");
        }
        break;
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        speaker_grow(false);
        break;
    default:
        break;
    }
}

/* Upper left by the status icons, where a thumb finds it without covering the reply. */
static void build_speaker(lv_obj_t *face, int x, int y)
{
    s_speaker = lv_obj_create(face);
    lv_obj_remove_style_all(s_speaker);
    lv_obj_set_size(s_speaker, SPEAKER_PX, SPEAKER_PX);
    lv_obj_set_style_radius(s_speaker, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_speaker, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_speaker, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(s_speaker, 12);   /* a fingertip is bigger than the circle */
    static const lv_event_code_t EVENTS[] = { LV_EVENT_PRESSED, LV_EVENT_LONG_PRESSED, LV_EVENT_SHORT_CLICKED,
                                              LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST };
    for (size_t i = 0; i < sizeof(EVENTS) / sizeof(EVENTS[0]); i++) {
        lv_obj_add_event_cb(s_speaker, on_speaker_event, EVENTS[i], NULL);
    }
    s_speaker_icon = make_label(s_speaker, &lv_font_montserrat_28, COLOR_DIM);
    lv_obj_center(s_speaker_icon);
    lv_obj_align(s_speaker, LV_ALIGN_CENTER, x, y);
    show_speaker(muse_settings_speaker_on());
}

static void set_canvas_px(int px)
{
    if ((int)s_muse_src.header.w == px) {
        return;
    }
    s_muse_src.header.w = px;
    s_muse_src.header.h = px;
    s_muse_src.header.stride = px * sizeof(uint16_t);
    muse_pixel_set_size(px);
    lv_image_set_src(s_canvas, &s_muse_src);   /* picks up the new size */
}

static void move_muse_t(void *obj, int32_t t)
{
    (void)obj;
    set_canvas_px(s_from_px + (s_to_px - s_from_px) * t / 256);
    s_muse_y = s_from_y + (s_to_y - s_from_y) * t / 256;
    lv_obj_align(s_canvas, LV_ALIGN_CENTER, 0, s_muse_y);
}

/* Eases Muse to `px` centred at `y`, from wherever it is now. */
static void move_muse(int px, int y)
{
    s_from_px = s_muse_src.header.w;
    s_from_y = s_muse_y;
    s_to_px = px;
    s_to_y = y;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_canvas);
    lv_anim_set_exec_cb(&a, move_muse_t);
    lv_anim_set_values(&a, 0, 256);
    lv_anim_set_duration(&a, ANSWER_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static int reply_glyph_px(uint32_t letter, uint32_t next)
{
    int layout = s_page_for >= 0 ? s_page_for : ANSWER_HEARD;
    return lv_font_get_glyph_width(s_answers[layout].font, letter, next) * s_answers[layout].scale;
}

/* Live captions are a rolling tail, not paged voice-note replies. Keep the
 * latest whole words visible when the larger reading font fills its box. */
static const char *live_caption_tail(const char *text, const answer_layout_t *layout, const lv_font_t *font)
{
    lv_point_t size;
    for (;;) {
        lv_text_get_size(&size, text, font, 0, CAPTION_LINE_SPACE,
                         layout->w / layout->scale, LV_TEXT_FLAG_NONE);
        if (size.y * layout->scale <= layout->h || !*text) return text;
        const char *next = text;
        while (*next && *next != ' ' && *next != '\n') next++;
        if (!*next) {   /* a long word: discard one complete UTF-8 character */
            next = text + 1;
            while ((*next & 0xc0) == 0x80) next++;
        }
        while (*next == ' ' || *next == '\n') next++;
        text = next;
    }
}

static void update_control_hints(muse_mode_t mode);

/* Switches to answer layout `which`, or back to the usual one for -1. */
static void set_answer(int which)
{
    const answer_layout_t *was = s_answer >= 0 ? &s_answers[s_answer] : NULL;
    const answer_layout_t *l = which >= 0 ? &s_answers[which] : NULL;
    s_answer = which;
    const size_t n = sizeof(s_answers[0].hides) / sizeof(s_answers[0].hides[0]);
    for (size_t i = 0; was && i < n; i++) {
        if (was->hides[i]) {
            lv_obj_remove_flag(was->hides[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    for (size_t i = 0; l && i < n; i++) {
        if (l->hides[i]) {
            lv_obj_add_flag(l->hides[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (!muse_board->round && s_ring) {
        lv_obj_set_flag(s_ring, LV_OBJ_FLAG_HIDDEN, l != NULL);   /* the reply runs past a rectangle's ring */
    }
    if (s_home) {
        muse_home_set_hidden(l != NULL);
    }
    s_face_bg_reply = l != NULL;   /* a reply's text reads on black, not over the picture */
    face_bg_visibility();
    if (l) {
        lv_obj_set_style_transform_scale_x(s_reply_lbl, l->scale * 256, 0);
        lv_obj_set_style_transform_scale_y(s_reply_lbl, l->scale * 256, 0);
        lv_obj_set_size(s_reply_lbl, l->w / l->scale, l->h / l->scale);
        lv_obj_set_style_transform_pivot_x(s_reply_lbl, l->w / l->scale / 2, 0);
        lv_obj_set_style_transform_pivot_y(s_reply_lbl, l->h / l->scale / 2, 0);
        lv_obj_align(s_reply_lbl, LV_ALIGN_CENTER, 0, l->top + l->h / 2);
        lv_obj_set_style_text_align(s_reply_lbl, l->align, 0);
    }
    move_muse(l ? l->px : s_canvas_px, l ? l->y : s_big_y);
    update_control_hints(muse_state_mode(NULL));
}

/* Rim hint i's box on the screen; empty unless rim_controls placed it centred (place_rim_hints). */
static lv_area_t rim_box(int i)
{
    const muse_button_hint_t *h = &s_rim[i];
    lv_area_t a = { 1, 1, 0, 0 };
    if (h->align == LV_ALIGN_CENTER) {
        a.x1 = (s_w - RIM_ICON_BOX) / 2 + h->x;
        a.y1 = (s_h - RIM_ICON_BOX) / 2 + h->y;
        a.x2 = a.x1 + RIM_ICON_BOX - 1;
        a.y2 = a.y1 + RIM_ICON_BOX - 1;
    }
    return a;
}

/* Whether a and b come closer than `gap` px apart (0: overlap). */
static bool areas_near(const lv_area_t *a, const lv_area_t *b, int gap)
{
    return a->x1 <= a->x2 && b->x1 <= b->x2 && a->x1 <= b->x2 + gap && b->x1 <= a->x2 + gap &&
           a->y1 <= b->y2 + gap && b->y1 <= a->y2 + gap;
}

/* How wide a line centred across rows y1-y2 can be, up to w, RIM_CLEAR from any rim icon on those rows. */
static int rim_line_w(int w, int y1, int y2)
{
    for (int i = 0; i < 3; i++) {
        lv_area_t a = rim_box(i);
        if (a.x1 > a.x2 || a.y1 > y2 || a.y2 < y1) {
            continue;
        }
        int half = a.x1 >= s_w / 2 ? a.x1 - RIM_CLEAR - s_w / 2 : s_w / 2 - 1 - RIM_CLEAR - a.x2;
        w = 2 * half < w ? 2 * half : w;
    }
    return w > 0 ? w : 0;
}

/* Whether rim icon i comes within RIM_CLEAR of the home's Speaker or Call button, or Call's hold ring (both alike). */
static bool rim_cuts_button(int i)
{
    lv_area_t a = rim_box(i);
    int r = (s_hg.call_ring_d > s_hg.button_d ? s_hg.call_ring_d : s_hg.button_d) / 2 + RIM_CLEAR;
    for (int side = -1; side <= 1; side += 2) {
        int cx = s_w / 2 + side * s_hg.button_x, cy = s_h / 2 + s_hg.button_y;
        int dx = cx < a.x1 ? a.x1 - cx : cx > a.x2 ? cx - a.x2 : 0;
        int dy = cy < a.y1 ? a.y1 - cy : cy > a.y2 ? cy - a.y2 : 0;
        if (dx * dx + dy * dy < r * r) {
            return true;
        }
    }
    return false;
}

/* The rim hints beside their keys; on the home, one a turned screen puts in Speaker or Call moves off it along y. */
static void place_rim_hints(void)
{
    if (!muse_board->rim_controls) {
        return;
    }
    s_rim[0] = muse_board->talk_hint;
    s_rim[1] = muse_board->speaker_hint;
    s_rim[2] = muse_board->power_hint;
    for (int i = 0; i < 3; i++) {
        while (s_home && s_rim[i].align == LV_ALIGN_CENTER && rim_cuts_button(i)) {
            s_rim[i].y += s_rim[i].y > s_hg.button_y ? 1 : -1;
        }
    }
}

/* Whether a reply `w` px wide fits across the screen `y` px from the centre. */
static bool fits_across(int w, int y, int ring_in)
{
    if (!muse_board->round) {
        return w <= s_w - 16;
    }
    int r = ring_in - 6;
    return w * w / 4 + y * y <= r * r;
}

/* How far down a reply `w` px wide can reach: inside the ring, above the page dots. */
static int reply_bottom(int w, int ring_in)
{
    int bottom = s_h / 2 - 28;
    if (muse_board->round) {
        int r = ring_in - 6;
        int chord = w / 2 < r ? (int)sqrtf((float)(r * r - w * w / 4)) : 0;
        bottom = chord < bottom ? chord : bottom;
    }
    return bottom;
}

/* How far down a read page `w` px wide from `top` can reach: as reply_bottom, and clear of the rim icons. */
static int read_bottom(int w, int top, int ring_in)
{
    int bottom = reply_bottom(w, ring_in);
    for (int i = 0; i < 3; i++) {
        lv_area_t a = rim_box(i);
        lv_area_t page = { s_w / 2 - w / 2, s_h / 2 + top, s_w / 2 + w / 2 - 1, s_h / 2 + bottom - 1 };
        if (areas_near(&a, &page, RIM_CLEAR)) {
            bottom = a.y1 - RIM_CLEAR - s_h / 2;
        }
    }
    return bottom;
}

static void set_reply_box(answer_layout_t *l, int cols, int lines, int top, int cw, int pitch)
{
    l->cols = cols;
    l->lines = lines;
    l->w = cols * cw;
    l->h = lines * pitch - CAPTION_LINE_SPACE * l->scale;
    l->top = top;
}

static lv_area_t reply_area(const answer_layout_t *l)
{
    lv_area_t box = {
        .x1 = s_w / 2 - l->w / 2, .y1 = s_h / 2 + l->top,
        .x2 = s_w / 2 + l->w / 2 - 1, .y2 = s_h / 2 + l->top + l->h - 1,
    };
    return box;
}

/* A reply page comes within RIM_CLEAR of a rim icon. */
static bool reply_meets_rim(const answer_layout_t *l)
{
    lv_area_t page = reply_area(l);
    for (int i = 0; i < 3; i++) {
        lv_area_t a = rim_box(i);
        if (areas_near(&a, &page, RIM_CLEAR)) {
            return true;
        }
    }
    return false;
}

/* Rim icon i is under the reply page showing: read pages keep clear of the rim icons, the heard band mostly can't. */
static bool rim_under_reply(int i)
{
    if (s_answer < 0) {
        return false;
    }
    lv_area_t page = reply_area(&s_answers[s_answer]), a = rim_box(i);
    return areas_near(&a, &page, 0);
}

#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH_FAMILY && CONFIG_MUSE_REALTIME_VOICE
#define CALL_HINT_FONT (&lv_font_montserrat_14)

/* A label's text as drawn: its widest line, from the capitals' top to the last line's bottom. */
static lv_area_t text_area(lv_obj_t *l)
{
    lv_area_t c;
    lv_obj_get_content_coords(l, &c);
    const lv_font_t *f = lv_obj_get_style_text_font(l, 0);
    lv_point_t sz;
    lv_text_get_size(&sz, lv_label_get_text(l), f, lv_obj_get_style_text_letter_space(l, 0),
                     lv_obj_get_style_text_line_space(l, 0), lv_area_get_width(&c), LV_TEXT_FLAG_NONE);
    lv_font_glyph_dsc_t g;
    int cap = lv_font_get_glyph_dsc(f, &g, 'H', 0) ? f->line_height - f->base_line - (g.ofs_y + g.box_h) : 0;
    int w = sz.x < lv_area_get_width(&c) ? sz.x : lv_area_get_width(&c);
    lv_text_align_t align = lv_obj_get_style_text_align(l, 0);
    lv_area_t t = c;
    t.x1 = align == LV_TEXT_ALIGN_CENTER ? c.x1 + (lv_area_get_width(&c) - w) / 2
           : align == LV_TEXT_ALIGN_RIGHT ? c.x2 + 1 - w : c.x1;
    t.x2 = t.x1 + w - 1;
    t.y1 = c.y1 + cap;
    t.y2 = c.y1 + sz.y - 1;
    return t;
}

/* A label showing under o, but skip, whose text comes within RIM_CLEAR of a. */
static bool label_near(lv_obj_t *o, lv_obj_t *skip, const lv_area_t *a)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (c == skip || lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) {
            continue;
        }
        if (lv_obj_check_type(c, &lv_label_class) && lv_label_get_text(c)[0]) {
            lv_area_t box;
            lv_obj_get_coords(c, &box);
            if (areas_near(&box, a, RIM_CLEAR) && lv_obj_is_visible(c)) {
                box = text_area(c);
                if (areas_near(&box, a, RIM_CLEAR)) {
                    return true;
                }
            }
        }
        if (label_near(c, skip, a)) {
            return true;
        }
    }
    return false;
}

/* Where a call hint's text goes, its label centred on (x, y) from the screen's centre: its widest line, from the
 * capitals' top to the last line's bottom. *inside: every line's letters (capitals' top to the baseline; none
 * descends) inside the ring. *box_y1: the label's top, over its first line's ascenders. */
static lv_area_t call_hint_area(const char *text, int x, int y, bool *inside, int *box_y1)
{
    const lv_font_t *f = CALL_HINT_FONT;
    const int lh = lv_font_get_line_height(f), base = lh - f->base_line;
    lv_font_glyph_dsc_t g;
    const int cap = lv_font_get_glyph_dsc(f, &g, 'H', 0) ? base - (g.ofs_y + g.box_h) : 0;
    int n = 1, widest = 0;
    for (const char *p = text; *p; p++) {
        n += *p == '\n';
    }
    const int top = (s_h - n * lh) / 2 + y - s_h / 2;
    const char *line = text;
    *inside = true;
    for (int i = 0; i < n; i++) {
        const char *end = strchr(line, '\n');
        int len = end ? (int)(end - line) : (int)strlen(line);
        char one[40];
        snprintf(one, sizeof(one), "%.*s", len, line);
        lv_point_t sz;
        lv_text_get_size(&sz, one, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int y1 = top + i * lh + cap, y2 = top + i * lh + base;
        int fx = abs(x) + (sz.x + 1) / 2, fy = abs(y1) > abs(y2) ? abs(y1) : abs(y2);   /* its far corner */
        *inside = *inside && fx * fx + fy * fy <= s_ring_in * s_ring_in;
        widest = sz.x > widest ? sz.x : widest;
        line = end ? end + 1 : line + len;
    }
    lv_area_t a;
    a.x1 = (s_w - widest) / 2 + x;
    a.x2 = a.x1 + widest - 1;
    a.y1 = s_h / 2 + top + cap;
    a.y2 = s_h / 2 + top + n * lh - 1;
    *box_y1 = s_h / 2 + top;
    return a;
}

/* A call hint's text centred on (x, y) has room: inside the ring; RIM_CLEAR from every rim icon, its own too, from
 * every other label showing and, on the home, from Speaker and Call's hold ring; and under no reply page. */
static bool call_hint_fits(lv_obj_t *self, const char *text, int x, int y)
{
    bool inside;
    int box_y1;
    lv_area_t a = call_hint_area(text, x, y, &inside, &box_y1);
    if (!inside) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        lv_area_t b = rim_box(i);
        if (areas_near(&a, &b, RIM_CLEAR)) {
            return false;
        }
    }
    int r = (s_hg.call_ring_d > s_hg.button_d ? s_hg.call_ring_d : s_hg.button_d) / 2 + RIM_CLEAR;
    for (int side = -1; s_home && side <= 1; side += 2) {
        int cx = s_w / 2 + side * s_hg.button_x, cy = s_h / 2 + s_hg.button_y;
        int dx = cx < a.x1 ? a.x1 - cx : cx > a.x2 ? cx - a.x2 : 0;
        int dy = cy < box_y1 ? box_y1 - cy : cy > a.y2 ? cy - a.y2 : 0;   /* the whole label: ascenders too */
        if (dx * dx + dy * dy < r * r) {
            return false;
        }
    }
    lv_area_t page = s_answer >= 0 ? reply_area(&s_answers[s_answer]) : (lv_area_t){ 1, 1, 0, 0 };
    return !areas_near(&a, &page, 0) && !label_near(lv_screen_active(), self, &a) &&
           !label_near(lv_layer_top(), self, &a);
}

static lv_point_t s_call_hint_at[2];   /* where each sits, as call_hint_fits takes it (place_call_hint) */

/* The first place beside rim icon i where its hint fits: on the screen's centre side, pushed out towards the rim
 * clear of the avatar's sparkles (CALL_HINT_OUT), then less and in past the icon for a wide line; the same on the
 * rim side; then level with the icon on the centre side. False where none fits: it stays hidden. */
static bool place_call_hint(int i)
{
    lv_obj_t *lbl = i ? s_end_hint_lbl : s_talk_hint_lbl;
    const muse_button_hint_t *t = &s_rim[i];
    const char *text = lv_label_get_text(lbl);
    if (t->align != LV_ALIGN_CENTER || !text[0]) {
        return false;
    }
    lv_point_t sz;
    lv_text_get_size(&sz, text, CALL_HINT_FONT, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const int out = t->x < 0 ? -1 : 1, centre = t->y < 0 ? 1 : -1;
    static const int SHIFT[] = { CALL_HINT_OUT, CALL_HINT_OUT / 2, 0, -CALL_HINT_OUT / 2, -CALL_HINT_OUT };
    static const int APART[] = { 36, 44 };   /* the icon's centre to the hint's */
    lv_point_t spots[2 * 2 * 5 + 1];
    int n = 0;
    for (int side = 0; side < 2; side++) {
        for (int k = 0; k < 2; k++) {
            for (int s = 0; s < 5; s++) {
                spots[n++] = (lv_point_t){ t->x + out * SHIFT[s], t->y + (side ? -centre : centre) * APART[k] };
            }
        }
    }
    spots[n++] = (lv_point_t){ t->x - out * (18 + RIM_CLEAR + (sz.x + 1) / 2 + 1), t->y };
    for (int k = 0; k < n; k++) {
        if (call_hint_fits(lbl, text, spots[k].x, spots[k].y)) {
            s_call_hint_at[i] = spots[k];
            lv_obj_align(lbl, LV_ALIGN_CENTER, spots[k].x, spots[k].y);
            return true;
        }
    }
    return false;
}

/* A call hint shows with its rim icon where it has room: where it is while that still fits (a label can come or
 * grow), else the next place that does. Each frame of a push-to-talk call; nothing else outside one. */
static void show_call_hints(void)
{
    if (!s_talk_hint_lbl) {
        return;
    }
    lv_obj_t *const lbls[2] = { s_talk_hint_lbl, s_end_hint_lbl }, *const icons[2] = { s_ptt_hint, s_spk_hint };
    for (int i = 0; i < 2; i++) {
        bool show = s_call_hint_on && !lv_obj_has_flag(icons[i], LV_OBJ_FLAG_HIDDEN);
        if (show && !(s_call_hint_fits[i] &&
                      call_hint_fits(lbls[i], lv_label_get_text(lbls[i]), s_call_hint_at[i].x, s_call_hint_at[i].y))) {
            show = s_call_hint_fits[i] = place_call_hint(i);
        }
        lv_obj_set_flag(lbls[i], LV_OBJ_FLAG_HIDDEN, !show);
    }
}
#endif

/* The hint icons a layout's reply would cover go while it's up. */
static void add_hides(answer_layout_t *l, int n)
{
    lv_area_t box = reply_area(l);
    lv_obj_t *const hints[] = { s_mic_icon, s_aux_icon };
    for (size_t i = 0; i < 2; i++) {
        if (!hints[i]) {
            continue;   /* no aux icon on this board */
        }
        lv_area_t a;
        lv_obj_get_coords(hints[i], &a);
        if (a.x1 <= box.x2 && a.x2 >= box.x1 && a.y1 <= box.y2 && a.y2 >= box.y1) {
            l->hides[n++] = hints[i];
        }
    }
}

/* Montserrat `base` for a reply page, falling back to what draws the letters
 * it lacks: the screen language's, or the caption's CJK, accented ones or emoji.
 * `copy` holds the font when it needs one of its own. */
static const lv_font_t *reply_font(const lv_font_t *base, lv_font_t *copy)
{
    const lv_font_t *font = muse_lang_montserrat(base);
    if (font != base) {
        return font;
    }
#if CONFIG_MUSE_CJK_FONT
    *copy = *base;
    copy->fallback = caption_font();
#if CONFIG_MUSE_CJK_FONT_24
    /* The 24 px fallback needs its 28 px line box (and 6 px below the
     * baseline) under the smaller Montserrat bases too; otherwise Korean
     * lines would overlap their neighbours. */
    const lv_font_t *cjk = caption_font();
    if (copy->line_height < cjk->line_height) {
        copy->line_height = cjk->line_height;
    }
    if (copy->base_line < cjk->base_line) {
        copy->base_line = cjk->base_line;
    }
#endif
    return copy;
#elif CONFIG_MUSE_LATIN_FONT
    *copy = *base;
    copy->fallback = latin_caption_font();
    return copy;
#elif CONFIG_MUSE_EMOJI
    *copy = *base;
    copy->fallback = &muse_font_emoji_16;
    return copy;
#else
    (void)copy;
    return base;
#endif
}

/*
 * The read layout for Text size `size`: the biggest page of reply text that
 * fits inside the ring under Muse and the speaker button. Extra large is
 * unscii-16 (or the 24 px caption font with CONFIG_MUSE_CJK_FONT_24),
 * doubled on screens 400 px and wider, as replies were before the setting;
 * the others are Montserrat 14, 16, 20 and 28.
 */
static void layout_read(int size)
{
    static lv_font_t copies[4];
    static const lv_font_t *const SIZES[] = {
        [MUSE_TEXT_XSMALL] = &lv_font_montserrat_14,
        [MUSE_TEXT_SMALL] = &lv_font_montserrat_16,
        [MUSE_TEXT_MEDIUM] = &lv_font_montserrat_20,
        [MUSE_TEXT_LARGE] = &lv_font_montserrat_28,
    };
    answer_layout_t *l = &s_answers[ANSWER_READ];
    s_read_size = size;
    l->own_font = size < MUSE_TEXT_XLARGE;
    if (l->own_font) {
        l->font = reply_font(SIZES[size], &copies[size]);
        l->scale = 1;
    } else {
        l->font = caption_font();
#if CONFIG_MUSE_CJK_FONT_24
        /* The 24 px caption font is already large; doubling it would leave
         * only a line or two on the panel. */
        l->scale = 1;
#else
        /* Rim hints fix a narrow reading column; doubled letters wouldn't fit it. */
        l->scale = s_w >= 400 && !muse_board->rim_controls ? 2 : 1;
#endif
    }
    int ring_in = s_ring_in, top = s_read_top;
    int cw = lv_font_get_glyph_width(l->font, 'M', ' ') * l->scale;
    int pitch = (lv_font_get_line_height(l->font) + CAPTION_LINE_SPACE) * l->scale;
    set_reply_box(l, 4, 1, top, cw, pitch);
    /* The widest page isn't the biggest: a round screen narrows towards the bottom. */
    /* Keep read replies in a central column clear of dedicated rim hints:
     * 13 of unscii-16's cells wide, at every size. */
#if CONFIG_MUSE_CJK_FONT_24
    int max_cols = muse_board->rim_controls ? 13 * 16 / cw : (s_w - 32) / cw;
#else
    int max_cols = muse_board->rim_controls ? 13 * 16 / cw : 24;
#endif
#if CONFIG_MUSE_BOARD_WXM_WG1200
    max_cols = s_w / cw;   /* columns of its widest letter: the page fills the screen's width */
#endif
#if CONFIG_MUSE_CJK_FONT_24
    int hangul_w = lv_font_get_glyph_width(caption_font(), 0xAC00, 0) * l->scale;
#endif
    for (int c = 4; c <= max_cols && fits_across(c * cw, top, ring_in); c++) {
        int n = (read_bottom(c * cw, top, ring_in) - top + CAPTION_LINE_SPACE) / pitch;
        /* A third of the caption spare for characters wider than a byte. */
        while ((c + 1) * n > MUSE_CAPTION_MAX * 2 / 3) {
            n--;
        }
#if CONFIG_MUSE_CJK_FONT_24
        /* Hangul is three bytes a character; keep a whole page inside the
         * caption buffer (and its newlines) so no line is cut off. */
        int hangul_per_line = hangul_w > 0 ? c * cw / hangul_w : 0;
        while (n > 1 && (3 * hangul_per_line + 1) * n > MUSE_CAPTION_MAX) {
            n--;
        }
#endif
        if (c * n > l->cols * l->lines) {
            set_reply_box(l, c, n, top, cw, pitch);
        }
    }
    /* Centre the reading area between the avatar and the round bezel. */
    int available = read_bottom(l->w, top, ring_in) - top;
    l->top = top + (available - l->h) / 2;
    ESP_LOGI(TAG, "read pages at text size %d: %d x %d", size, l->cols, l->lines);
}

/*
 * The answer layouts, both with Muse centred. Heard: Muse a size smaller,
 * where it was if there's room, over three lines at the bottom. Read: Muse
 * small under the status line, and under it and the speaker button the
 * biggest page of reply text that fits inside the ring.
 */
static void build_answer(lv_obj_t *face, int ring_in)
{
    int spk_r = (SPEAKER_PX + SPEAKER_GROW_PX) / 2;
    int spk_x = -s_w / 2 + 8 + spk_r, spk_y = -s_h / 2 + 8 + spk_r;
    if (muse_board->round) {
        spk_y = -ring_in * 5 / 8;
        int d = ring_in - spk_r - 4;   /* just inside the ring, even when swollen */
        spk_x = -(int)sqrtf((float)(d * d - spk_y * spk_y));
    }
    const lv_font_t *font = caption_font();
    int cw = lv_font_get_glyph_width(font, 'M', ' ');
    int pitch = lv_font_get_line_height(font) + CAPTION_LINE_SPACE;

    answer_layout_t *l = &s_answers[ANSWER_HEARD];
    int cell = s_canvas_px / MUSE_PX_W - 1;
    cell = cell > MINI_CELL_PX ? cell : MINI_CELL_PX;
    l->font = font;
    l->scale = 1;
    l->px = MUSE_PX_W * cell;
    l->y = s_big_y;
    l->align = LV_TEXT_ALIGN_CENTER;
    int h = 3 * pitch - CAPTION_LINE_SPACE;
    int art_bottom = l->y + l->px / 2 - ART_BLANK_ROWS * cell;
    set_reply_box(l, CAPTION_W / cw, 3, reply_bottom(CAPTION_W, ring_in) - h, cw, pitch);
#if CONFIG_MUSE_CJK_FONT_24
    for (int c = CAPTION_W / cw; c > l->cols; c--) {   /* CAPTION_W already spans 16 Hangul cells */
#else
    for (int c = 24; c > l->cols; c--) {   /* wider if it still clears Muse */
#endif
        int top = reply_bottom(c * cw, ring_in) - h;
        if (top >= art_bottom + 6 && fits_across(c * cw, top, ring_in)) {
            set_reply_box(l, c, 3, top, cw, pitch);
            break;
        }
    }
    /* Up to a column narrower than the caption width where that clears the rim icons (the StopWatch upside down);
     * else an icon under it hides while it's up (update_control_hints). */
    const answer_layout_t wide = *l;
    for (int c = l->cols - 1; c >= CAPTION_W / cw - 1 && reply_meets_rim(l); c--) {
        set_reply_box(l, c, 3, reply_bottom(c * cw, ring_in) - h, cw, pitch);
    }
    if (reply_meets_rim(l)) {
        *l = wide;
    }
    if (l->top < art_bottom + 6) {
        l->y -= art_bottom + 6 - l->top;   /* no room under Muse: it moves up */
    }

    s_ring_in = ring_in;
    l = &s_answers[ANSWER_READ];
    int status_bottom = (muse_board->rim_controls ? 40 : 20 + s_dy) + 16 - s_h / 2;
    l->px = MUSE_PX_W * MINI_CELL_PX;
    l->y = status_bottom + 2 + l->px / 2;   /* its sparkles clear of the status line */
    l->align = LV_TEXT_ALIGN_CENTER;
    art_bottom = l->y + l->px / 2 - ART_BLANK_ROWS * MINI_CELL_PX;
    s_read_top = (art_bottom > spk_y + spk_r ? art_bottom : spk_y + spk_r) + 8;
    layout_read(muse_settings_text_size());
    ESP_LOGI(TAG, "reply pages: %d x %d heard", s_answers[ANSWER_HEARD].cols, s_answers[ANSWER_HEARD].lines);

    s_reply_lbl = make_label(face, font, COLOR_CAPTION);
    lv_obj_set_style_text_line_space(s_reply_lbl, CAPTION_LINE_SPACE, 0);
    /* Pages come wrapped to fit; the transcript while thinking doesn't. */
    lv_label_set_long_mode(s_reply_lbl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_remove_flag(s_reply_lbl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_reply_lbl, LV_OBJ_FLAG_HIDDEN);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    s_review_position = make_label(face, &lv_font_unscii_8, COLOR_DIM);
    lv_obj_align(s_review_position, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_add_flag(s_review_position, LV_OBJ_FLAG_HIDDEN);
#endif

    if (muse_board->touch && !muse_board->rim_controls && !s_home) {
        build_speaker(face, spk_x, spk_y);
    }

    /* Out of the way while a page is up: the mode name, where Muse was. On
     * the home those stay hidden; set_answer() hides its chrome instead. */
    lv_obj_update_layout(face);
    if (!s_home) {
        s_answers[ANSWER_READ].hides[0] = s_state_lbl;
        s_answers[ANSWER_READ].hides[1] = s_name_lbl;   /* the reply takes the top too */
    }
    add_hides(&s_answers[ANSWER_READ], 2);
    add_hides(&s_answers[ANSWER_HEARD], 0);
}

/*
 * A full circle's arc masks every pixel of every row it's asked to draw, hole
 * and corners included, which costs a full-screen redraw (a swipe) several ms.
 * So the ring is drawn a slab of rows at a time, each only as wide as the ring
 * is there: where a slab crosses the hole, a left piece and a right one.
 */
#define RING_SLAB_ROWS 52

static void on_ring_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    const lv_area_t clip = layer->_clip_area;
    lv_area_t c;
    lv_obj_get_coords(s_ring, &c);
    int32_t cx = (c.x1 + c.x2) / 2;
    int32_t cy = (c.y1 + c.y2) / 2;
    int32_t out = lv_area_get_width(&c) / 2 + 1;                                     /* with antialiasing */
    int32_t hole = out - 1 - lv_obj_get_style_arc_width(s_ring, LV_PART_MAIN) - 2;   /* without */
    lv_event_stop_processing(e);
    for (int32_t y = LV_MAX(clip.y1, cy - out); y <= LV_MIN(clip.y2, cy + out); y += RING_SLAB_ROWS) {
        int32_t y2 = LV_MIN(y + RING_SLAB_ROWS - 1, clip.y2);
        int32_t near = y <= cy && cy <= y2 ? 0 : LV_MIN(LV_ABS(y - cy), LV_ABS(y2 - cy));
        int32_t far = LV_MAX(LV_ABS(y - cy), LV_ABS(y2 - cy));
        int32_t ow = muse_ring_outer_width(out, near);
        int32_t iw = muse_ring_inner_width(hole, far);
        lv_area_t pieces[2] = {
            { cx - ow, y, iw ? cx - iw : cx + ow, y2 },
            { cx + iw, y, cx + ow, y2 },
        };
        for (int i = 0; i < (iw ? 2 : 1); i++) {
            if (lv_area_intersect(&layer->_clip_area, &clip, &pieces[i])) {
                lv_obj_event_base(NULL, e);   /* the arc's own drawing */
            }
        }
    }
    layer->_clip_area = clip;
}

/* The long layout's caption font, for the pager (muse_chat_set_caption_px):
 * LVGL measures a label's lines the same way, and its built-in fonts are
 * read-only, so this is safe off the LVGL task. */
static int long_glyph_px(uint32_t letter, uint32_t next)
{
    return lv_font_get_glyph_width(&lv_font_montserrat_16, letter, next);
}

#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
/* The long layout's font for a caption: Montserrat, or as caption_font_for()
 * picks for one with CJK or accented letters, which are paged by characters. */
static const lv_font_t *long_caption_font(const char *text)
{
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(text)) {
        return caption_font();
    }
#endif
#if CONFIG_MUSE_LATIN_FONT
    if (muse_text_has_latin(text)) {
        return &muse_font_latin_16;
    }
#endif
    return &lv_font_montserrat_16;
}
#endif

#if CONFIG_MUSE_SMALL_FULL_REPLY
/* The full-screen reply's font for the page the caption has now: the Text size
 * setting's, or as on the band, the caption font for a page with CJK and
 * Unifont's 8x16 for one with accented letters, the fonts that draw them. */
static void set_full_font(void)
{
#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
    const char *text = lv_label_get_text(s_caption_lbl);
#endif
#if CONFIG_MUSE_CJK_FONT
    if (muse_text_has_cjk(text)) {
        lv_obj_set_style_text_font(s_caption_lbl, caption_font(), 0);
        lv_obj_set_style_text_line_space(s_caption_lbl, CJK_LINE_SPACE, 0);
        return;
    }
#endif
    const lv_font_t *font = s_full_font;
#if CONFIG_MUSE_LATIN_FONT
    if (muse_text_has_latin(text)) {
        font = &muse_font_latin_16;
    }
#endif
    lv_obj_set_style_text_font(s_caption_lbl, font, 0);
    lv_obj_set_style_text_line_space(s_caption_lbl, CAPTION_LINE_SPACE, 0);
}

/* The full-screen reply's font, for the pager (muse_chat_set_caption_px), as
 * long_glyph_px() is for the long layout. */
static int full_glyph_px(uint32_t letter, uint32_t next)
{
    return lv_font_get_glyph_width(s_full_font, letter, next);
}

/* Lines of `font` with `space` between them in the full-screen caption. */
static int full_rows(const lv_font_t *font, int space)
{
    return (s_full_reply_h - 4 + space) / (lv_font_get_line_height(font) + space);
}

/* Picks the reply font for the Text size setting and pages replies to fit it:
 * unscii-8's fixed cell (the band's font), or Montserrat 14, 16, 20 or 28. The pager
 * wraps each line to the label's width in pixels as the label measures it
 * (set up in build_screen): a line never wraps again on screen, and every page
 * fits at any size, capitals included. */
static void apply_text_size(void)
{
    static const lv_font_t *const SIZES[] = {
        [MUSE_TEXT_XSMALL] = &lv_font_unscii_8,
        [MUSE_TEXT_SMALL] = &lv_font_montserrat_14,
        [MUSE_TEXT_MEDIUM] = &lv_font_montserrat_16,
        [MUSE_TEXT_LARGE] = &lv_font_montserrat_20,
        [MUSE_TEXT_XLARGE] = &lv_font_montserrat_28,
    };
    int size = muse_settings_text_size();
    if (size == s_full_size) {
        return;
    }
    s_full_size = size;
    s_full_font = SIZES[size];
    int lines = full_rows(s_full_font, CAPTION_LINE_SPACE);
    if (lines < 1) {
        lines = 1;   /* the columns below divide by it */
    }
    int cols;
    if (s_full_font == &lv_font_unscii_8) {
        cols = (s_w - 6) / 8;
        /* A third of the caption spare for characters wider than a byte. */
        while (lines > 1 && (cols + 1) * lines > MUSE_CAPTION_MAX * 2 / 3) {
            lines--;
        }
    } else {
        /* The same spare: this caps a line of narrow letters. */
        cols = MUSE_CAPTION_MAX * 2 / 3 / lines - 1;
    }
    muse_state_set_page(cols, lines);
    /* A reply with CJK or accented letters takes their font's columns, three
     * bytes of the caption a character at most, but its pages without any
     * show in the Text size font, so no more of its rows than that has. */
#if CONFIG_MUSE_CJK_FONT
    int cjk_cols = (s_w - 6) / lv_font_get_glyph_width(caption_font(), 'M', ' ');
    int cjk_lines = full_rows(caption_font(), CJK_LINE_SPACE);
    cjk_lines = cjk_lines < lines ? cjk_lines : lines;
    while (cjk_lines > 1 && (3 * cjk_cols + 1) * cjk_lines > MUSE_CAPTION_MAX - 1) {
        cjk_lines--;
    }
    muse_state_set_cjk_page(cjk_cols, cjk_lines);
#endif
#if CONFIG_MUSE_LATIN_FONT
    int latin_cols = (s_w - 6) / lv_font_get_glyph_width(&muse_font_latin_16, 'M', ' ');
    int latin_lines = full_rows(&muse_font_latin_16, CAPTION_LINE_SPACE);
    latin_lines = latin_lines < lines ? latin_lines : lines;
    while (latin_lines > 1 && (3 * latin_cols + 1) * latin_lines > MUSE_CAPTION_MAX - 1) {
        latin_lines--;
    }
    muse_state_set_latin_page(latin_cols, latin_lines);
#endif
    if (s_full_reply) {
        set_full_font();
    }
    ESP_LOGI(TAG, "full-screen reply pages: %d x %d", cols, lines);
}
#endif

/* Only the face background and avatar register this callback. Buttons, reply
 * paging, Settings, images and the wake cover keep their own touch handling. */
static bool volume_swipe_allowed(void)
{
    if (!muse_board->audio_init || !s_face_active || !s_swipe_enabled ||
        s_touch_talk_down || muse_state_asleep() || muse_menu_is_open() ||
        s_image_dsc.data || !lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) ||
        !lv_obj_has_flag(s_cover, LV_OBJ_FLAG_HIDDEN) ||
        (s_tv && lv_obj_get_scroll_x(s_tv) != lv_obj_get_x(s_face))) return false;
#if CONFIG_MUSE_SMALL_FULL_REPLY
    if (s_full_reply) return false;
#endif
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
    if (s_note_listening) return false;
#endif
#if CONFIG_MUSE_VIDEO
    if (muse_video_is_open()) return false;
#endif
    return true;
}

static void volume_hint_opacity(void *obj, int32_t opacity)
{
    lv_obj_set_style_opa(obj, opacity, 0);
}

static void volume_hint_faded(lv_anim_t *animation)
{
    lv_obj_add_flag(animation->var, LV_OBJ_FLAG_HIDDEN);
}

static void show_volume_hint(int volume)
{
    /* A fresh drag immediately restores the indicator, even midway through
     * the previous drag's fade. Children inherit the panel's opacity. */
    lv_anim_delete(s_volume_hint, volume_hint_opacity);
    lv_obj_set_style_opa(s_volume_hint, LV_OPA_COVER, 0);
    lv_label_set_text_fmt(s_volume_percent, "%d%%", volume);
    lv_bar_set_value(s_volume_bar, volume, LV_ANIM_OFF);
    lv_obj_remove_flag(s_volume_hint, LV_OBJ_FLAG_HIDDEN);
}

static void finish_volume_swipe(void)
{
    if (s_volume_swiping) {
        /* Preview uses the codec only; persist once, rather than writing flash
         * on every touch sample. Reaching zero mutes separately below. */
        if (s_volume_swipe.value != muse_settings_volume()) {
            muse_settings_set_volume(s_volume_swipe.value);
        }
        lv_anim_t fade;
        lv_anim_init(&fade);
        lv_anim_set_var(&fade, s_volume_hint);
        lv_anim_set_exec_cb(&fade, volume_hint_opacity);
        lv_anim_set_values(&fade, LV_OPA_COVER, LV_OPA_TRANSP);
        lv_anim_set_delay(&fade, VOLUME_HINT_HOLD_MS);
        lv_anim_set_duration(&fade, VOLUME_HINT_FADE_MS);
        lv_anim_set_completed_cb(&fade, volume_hint_faded);
        lv_anim_start(&fade);
    }
    s_volume_swipe.tracking = false;
    s_volume_swiping = false;
    update_tileview_swipe();
}

/* A board's own volume control (a crown): the level waits here, plus one
 * (0: none), for the frame tick, so the caller never waits for LVGL. */
static atomic_int s_volume_hint_next;

void muse_ui_show_volume_hint(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    atomic_store(&s_volume_hint_next, volume + 1);
}

/* LVGL's task, every frame: shows that level, then holds and fades as after a swipe. */
static void volume_hint_sync(void)
{
    int next = atomic_exchange(&s_volume_hint_next, 0);
    if (!next || !s_volume_hint) {
        return;
    }
    show_volume_hint(next - 1);
    lv_anim_t fade;
    lv_anim_init(&fade);
    lv_anim_set_var(&fade, s_volume_hint);
    lv_anim_set_exec_cb(&fade, volume_hint_opacity);
    lv_anim_set_values(&fade, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_delay(&fade, VOLUME_HINT_HOLD_MS);
    lv_anim_set_duration(&fade, VOLUME_HINT_FADE_MS);
    lv_anim_set_completed_cb(&fade, volume_hint_faded);
    lv_anim_start(&fade);
}

static void on_volume_swipe(lv_event_t *e)
{
    /* Do not treat bubbled events from a child control as background drags. */
    if (lv_event_get_target(e) != lv_event_get_current_target(e)) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_point_t point;
    switch (code) {
    case LV_EVENT_PRESSED:
        s_volume_swipe = (muse_volume_swipe_t){0};
        if (volume_swipe_allowed()) {
            lv_indev_get_point(lv_indev_active(), &point);
            muse_volume_swipe_begin(&s_volume_swipe, point.x, point.y, s_h, muse_settings_volume());
        }
        break;
    case LV_EVENT_PRESSING:
        if (!s_volume_swipe.tracking) break;
        if (!volume_swipe_allowed()) {
            finish_volume_swipe();
            break;
        }
        lv_indev_get_point(lv_indev_active(), &point);
        int old_value = s_volume_swipe.value;
        if (muse_volume_swipe_move(&s_volume_swipe, point.x, point.y)) {
            s_volume_swiping = true;
            update_tileview_swipe();
            if (old_value != s_volume_swipe.value) muse_audio_set_volume(s_volume_swipe.value);
            bool speaker_on = muse_settings_speaker_on();
            if ((s_volume_swipe.value == 0 && speaker_on) ||
                (s_volume_swipe.value > old_value && !speaker_on)) {
                speaker_on = s_volume_swipe.value > 0;
                muse_settings_set_speaker_on(speaker_on);
                if (s_speaker) show_speaker(speaker_on);
            }
            show_volume_hint(s_volume_swipe.value);
        }
        break;
    case LV_EVENT_LONG_PRESSED:
        /* A stationary hold belongs to push-to-talk on some round boards. */
        if (!s_volume_swipe.claimed) s_volume_swipe.tracking = false;
        break;
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        finish_volume_swipe();
        break;
    default:
        break;
    }
}

#if CONFIG_MUSE_WAKEWORD_ENABLE
/* Here rather than at the top, after the last assert: builds without the
 * wake word then compile this file exactly as before (assert() records its
 * line number). */
#include "muse_wakeword_glue.h"
static lv_obj_t *s_listen_icon;   /* status line: "Hey Muse" listening is on */
static int s_shown_listen = -1;   /* 0 hidden, 1 on but paused, 2 listening */
#endif

static void build_screen(void)
{
#if CONFIG_MUSE_LATIN_FONT
    muse_text_keep_latin();   /* as muse_app_run() has: the fonts picked below depend on it */
#endif
    lv_obj_t *scr = lv_screen_active();
    muse_theme_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *face = scr;
    if (muse_board->touch) {
        /* Swipe left from Muse for settings. */
        s_tv = lv_tileview_create(scr);
        muse_theme_set_style_bg_color(s_tv, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_tv, LV_OPA_COVER, 0);
        lv_obj_set_scrollbar_mode(s_tv, LV_SCROLLBAR_MODE_OFF);
        bool left_pages = s_home;   /* pages left of the face or home */
#if CONFIG_MUSE_LATEST_REPLY
        /* The latest reply first (column 0, muse_latest_reply.c); on the v1.0
         * home, Status between it and the home. */
        muse_latest_reply_build(s_tv, caption_font_for);
        left_pages = true;
        if (s_home) {
            s_status = lv_tileview_add_tile(s_tv, 1, 0, LV_DIR_HOR);
        }
        s_face = lv_tileview_add_tile(s_tv, s_home ? 2 : 1, 0, LV_DIR_HOR);
#else
        if (s_home) {
            /* Status <- swipe right - home - swipe left -> Settings. */
            s_status = lv_tileview_add_tile(s_tv, 0, 0, LV_DIR_RIGHT);
        }
        s_face = lv_tileview_add_tile(s_tv, s_home ? 1 : 0, 0, s_home ? LV_DIR_HOR : LV_DIR_RIGHT);
#endif
        if (s_status) {
            lv_obj_set_scrollbar_mode(s_status, LV_SCROLLBAR_MODE_OFF);
            lv_obj_set_style_bg_color(s_status, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(s_status, LV_OPA_COVER, 0);
        }
        /* It never scrolls, but LVGL would size its scrollbars from all its
         * children every time it draws any part of it. */
        lv_obj_set_scrollbar_mode(s_face, LV_SCROLLBAR_MODE_OFF);
        /* Match the avatar's black canvas; the tile's theme background otherwise
         * shows as a different-coloured square around the character. */
        muse_theme_set_style_bg_color(s_face, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_face, LV_OPA_COVER, 0);
#if CONFIG_MUSE_LATEST_REPLY
        s_settings = lv_tileview_add_tile(s_tv, s_home ? 3 : 2, 0, LV_DIR_LEFT);
#else
        s_settings = lv_tileview_add_tile(s_tv, s_home ? 2 : 1, 0, LV_DIR_LEFT);
#endif
        lv_obj_add_event_cb(s_tv, tile_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
        face = s_face;
        if (left_pages) {
            lv_obj_update_layout(s_tv);
            lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF);   /* the face or home, between the pages left of it and Settings */
        }
        if (muse_board->audio_init && !s_home) {
            /* Horizontal drags chain to the tileview; vertical drags belong
             * to volume rather than scrolling the avatar's children. The v1.0
             * home keeps its own touch contract (its holds and swipes): no
             * volume swipe there. */
            lv_obj_remove_flag(face, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(face, on_volume_swipe, LV_EVENT_ALL, NULL);
        }
    }

    if (s_home) {
        /* No progress ring or bar: the avatar shows the turn, and nothing at
         * the edge competes with the red mic ring. */
    } else if (!s_small && muse_board->no_ring) {
        /* A square panel: progress along the bottom edge, as the compact
         * layout has it, rather than a circle around Muse. */
        s_bar = lv_obj_create(face);
        lv_obj_remove_style_all(s_bar);
        lv_obj_set_size(s_bar, 0, 6);
        lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
        lv_obj_align(s_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    } else if (!s_small) {
        /* Progress ring around the bezel. */
        int d = (s_w < s_h ? s_w : s_h) - 8;
        s_ring = lv_arc_create(face);
        lv_obj_set_size(s_ring, d, d);
        lv_obj_center(s_ring);
        lv_arc_set_bg_angles(s_ring, 0, 360);
        lv_arc_set_rotation(s_ring, 270);
        lv_arc_set_range(s_ring, 0, RING_RANGE);
        lv_arc_set_value(s_ring, 0);
        lv_obj_remove_style(s_ring, NULL, LV_PART_KNOB);
        lv_obj_remove_flag(s_ring, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(s_ring, 6, LV_PART_MAIN);
        muse_theme_set_style_arc_color(s_ring, lv_color_hex(COLOR_RING_BG), LV_PART_MAIN);
        lv_obj_set_style_arc_width(s_ring, 6, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(s_ring, false, LV_PART_INDICATOR);
        lv_obj_add_event_cb(s_ring, on_ring_draw, LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS, NULL);
    }

    /*
     * Full layout, from the bottom up (offsets from the centre): two caption
     * lines as low as the ring leaves them room, the level meter, then Muse,
     * whose blank bottom rows can tuck in behind the meter.
     */
    int ring_in = (s_w < s_h ? s_w : s_h) / 2 - 10;   /* the ring's inner edge */
    int cap_h = 2 * lv_font_get_line_height(caption_font()) + CAPTION_LINE_SPACE;
    int cap_bottom = CAPTION_BOTTOM;
    if (muse_board->round) {
        cap_bottom = (int)sqrtf((float)(ring_in * ring_in - CAPTION_W * CAPTION_W / 4)) - 3;
    }
    int cap_top = cap_bottom - cap_h;
    int meter_y = cap_top - 6 - METER_SEG_PX / 2;
    int art_bottom = meter_y - METER_SEG_PX / 2 - 4;
    s_big_y = s_small ? 0 : art_bottom - (s_canvas_px / 2 - ART_BLANK_ROWS * (s_canvas_px / MUSE_PX_W));
    if (s_home) {
        s_big_y = s_hg.muse_y;
    }
#if CONFIG_MUSE_BOARD_SPOTPEAR_ESP32_AI_128
    /* The 128 px avatar ends at y=159; Japanese captions start at y=164. */
    s_big_y = -25;
#endif

    /* The avatar face's picture: under everything on the face,
     * hidden until there is one. Not clickable: taps and swipes reach the
     * face as on the plain one. */
    s_face_bg = lv_image_create(face);
    lv_obj_remove_flag(s_face_bg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_face_bg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(s_face_bg, LV_ALIGN_CENTER, 0, 0);

    /* The character. */
    muse_image_init();
    s_canvas = lv_image_create(face);
    lv_image_set_src(s_canvas, &s_muse_src);
    lv_obj_align(s_canvas, LV_ALIGN_CENTER, 0, s_big_y);
    s_muse_y = s_big_y;
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_canvas, on_canvas_clicked, LV_EVENT_CLICKED, NULL);
    if (muse_board->touch && muse_board->audio_init && !s_home) {   /* not on the v1.0 home: see build_screen's face */
        lv_obj_add_event_cb(s_canvas, on_volume_swipe, LV_EVENT_ALL, NULL);
    }
    if (s_ring) {
        /* The canvas's black corners reach the bezel; keep the ring on top. */
        lv_obj_move_foreground(s_ring);
    }
    if (!s_home) {
        build_button_icons(face);   /* the home has its own buttons; rim hints stay (build_overlays) */
    }

    /* Status line: connectivity icons + power. */
    lv_obj_t *status = lv_obj_create(face);
    lv_obj_remove_style_all(status);
    lv_obj_remove_flag(status, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(status, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(status, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(status, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(status, s_small ? 4 : 8, 0);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, muse_board->rim_controls ? 40 : s_small ? 1 : 20 + s_dy);
    s_mute_icon = muse_board->audio_init && !s_home ? make_label(status, &lv_font_montserrat_14, COLOR_DIM) : NULL;
    s_wifi_icon = make_label(status, &lv_font_montserrat_14, COLOR_DIM);
    s_ble_icon = make_label(status, &lv_font_montserrat_14, COLOR_DIM);
#if CONFIG_MUSE_WAKEWORD_ENABLE
    /* Whenever the wake word is on, so it's never listening unseen. */
    s_listen_icon = make_mic(status, s_small ? 10 : 14);
    lv_obj_add_flag(s_listen_icon, LV_OBJ_FLAG_HIDDEN);
#endif
    s_power_lbl = make_label(status, &lv_font_unscii_8, COLOR_DIM);
    lv_obj_set_flag(status, LV_OBJ_FLAG_HIDDEN, s_home);   /* the home's battery stands in */

    /* The compact layout leaves the state to the avatar and the caption,
     * unless the screen is tall enough to fit it in small type above Muse. */
    /* Sentence case in the UI font; the compact layout keeps its 8 px cell. */
    s_state_lbl = make_label(face, s_small ? &lv_font_unscii_8 : &lv_font_montserrat_20, 0xffffff);
    lv_obj_set_style_text_letter_space(s_state_lbl, s_small ? 1 : 0, 0);
    lv_obj_align(s_state_lbl, LV_ALIGN_TOP_MID, 0, muse_board->rim_controls ? 64 : s_small ? 22 : 40 + s_dy);
    lv_obj_set_flag(s_state_lbl, LV_OBJ_FLAG_HIDDEN, s_small && !s_tall && s_h < 200);

    /* This gadget's own name, dim under the state while it's unpaired: with
     * more than one on the bench, the screen says which one to pick in the
     * Muse app. update_chrome() fills it in, shortens it to the hex tail on a
     * screen too narrow for the whole thing, and empties it once paired. */
    s_name_lbl = make_label(face, s_small ? &lv_font_unscii_8 : &lv_font_unscii_16, COLOR_DIM);
    /* Under the state, which a small screen draws in unscii-8 or, with accented
     * letters, the caption font's 16 px (update_status). */
    int state_h = lv_font_get_line_height(muse_lang_label_font(muse_lang_status("READY"), &lv_font_unscii_8));
    int name_y = muse_board->rim_controls ? 88 : s_small ? 24 + state_h : 60 + s_dy;
#if CONFIG_MUSE_CJK_FONT_24
    if (!muse_board->rim_controls && !s_small) {
        /* The state label may be in the 24 px CJK font (28 px line box): start the name below it. */
        name_y = 40 + s_dy + lv_font_get_line_height(&muse_font_cjk_24);
    }
#endif
    lv_obj_align(s_name_lbl, LV_ALIGN_TOP_MID, 0, name_y);
    if (muse_board->rim_controls) {
        /* Safe chord below the round panel's top, not the full 466 px width, and clear of the rim icons on the rows
         * each line's text takes (the state's Montserrat 20 runs below its box). */
        int line_h = lv_font_get_line_height(&lv_font_unscii_16);
        int text_h = lv_font_get_line_height(lv_obj_get_style_text_font(s_state_lbl, 0));
        lv_obj_set_size(s_state_lbl, rim_line_w(280, 64, 64 + (text_h > line_h ? text_h : line_h) - 1), line_h);
        lv_obj_set_size(s_name_lbl, rim_line_w(280, 88, 88 + line_h - 1), line_h);
        lv_label_set_long_mode(s_state_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_label_set_long_mode(s_name_lbl, LV_LABEL_LONG_MODE_DOTS);
    }
    /* Same rule as the state label: a square 128 px screen centres Muse over
     * these rows, so there's nowhere to put this without covering the face. */
    lv_obj_set_flag(s_name_lbl, LV_OBJ_FLAG_HIDDEN, s_small && !s_tall && s_h < 200);
    if (s_home) {
        /* The home's date / state line says these (muse_home.c). */
        lv_obj_add_flag(s_state_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_name_lbl, LV_OBJ_FLAG_HIDDEN);
        muse_home_build(face, &s_hg);
    }
    /* Muse's status shows only in the state label (update_status): a face
     * without it doesn't wake for an approval. */
    muse_state_show_presence(!s_home && !(s_small && !s_tall && s_h < 200));
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    /* A live call shows in the name's place (the name's gone once a client is
     * connected); on the home, over its state line. */
    muse_call_build(face, s_home ? s_h / 2 + muse_home_line_y() - 16
                          : muse_board->rim_controls ? 84 : s_small ? 30 : 56 + s_dy, s_small);
#endif

    s_caption_lbl = make_label(face, font_pick(caption_font(), &lv_font_unscii_8), COLOR_CAPTION);
#if CONFIG_MUSE_EMOJI
    if (!s_small) {
        /* Captions and replies here are in caption_font(), which draws the
         * emoji it has. A small screen's band and pages don't: they drop them. */
        muse_text_keep_emoji();
    }
#endif
    if (s_small) {
        /* Two lines over the bottom of the face, on a dark band so they stay
         * legible. A tall screen has room to keep them above the mic icon. */
        lv_obj_set_size(s_caption_lbl, SMALL_BAND_W, caption_band_h());
        lv_obj_set_style_pad_ver(s_caption_lbl, 2, 0);
        lv_obj_set_style_text_line_space(s_caption_lbl, 2, 0);
        muse_theme_set_style_bg_color(s_caption_lbl, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_caption_lbl, LV_OPA_70, 0);
        lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_DOTS);
        /* Touch screens need the caption above the navigation dots too. */
        lv_obj_align(s_caption_lbl, LV_ALIGN_BOTTOM_MID, 0, SMALL_BAND_Y);
#if CONFIG_MUSE_CJK_FONT
        /* CJK doesn't fit unscii-8's cell, so a reply with CJK in it fills the
         * band in the 16 px caption font instead: one line at a time, or two
         * on a landscape screen with the height for them, such as the
         * BOX-3's 320x240 (set_caption_font). */
        s_cjk_lines = !s_tall && s_h >= 200 ? 2 : 1;
        muse_state_set_cjk_page((SMALL_BAND_W - 2 * CJK_BAND_PAD) / lv_font_get_glyph_width(caption_font(), 'M', ' '),
                                s_cjk_lines);
#endif
#if CONFIG_MUSE_LATIN_FONT
        /* Accented letters take one line of Unifont's 8x16, clear of the
         * button icons in the band's corners (8 px in, up to 14 px wide) and
         * of a case's bezel. Bigger screens page them as their other replies,
         * Unifont being the narrower. So those pages fill half their width; a
         * page of their own there needs MUSE_CAPTION_MAX to allow for 3-byte
         * letters. */
        muse_state_set_latin_page((SMALL_BAND_W - 2 * LATIN_BAND_MARGIN) / lv_font_get_glyph_width(&muse_font_latin_16, 'M', ' '), 1);
#endif
#if CONFIG_MUSE_SMALL_FULL_REPLY
        if (!s_long) {   /* the long layout has its own page of the reply */
            s_full_reply_h = s_h - FULL_REPLY_TOP - 6;
            muse_chat_set_caption_px(s_w - 6, full_glyph_px);
            apply_text_size();
        }
#endif
        if (s_long) {
            /* Not a band over Muse but a page of the reply under it. Montserrat's
             * letters differ in width, so the pager wraps each line to the
             * label's width in pixels as the label measures it: a line never
             * wraps again on screen, and every page fits. */
            const lv_font_t *font = &lv_font_montserrat_16;
            int top = LONG_MUSE_TOP + s_canvas_px - ART_BLANK_ROWS * (s_canvas_px / MUSE_PX_W) + 14;
            int pitch = lv_font_get_line_height(font) + LONG_LINE_SPACE;
            int lines = (s_h - LONG_HINTS_H - top + LONG_LINE_SPACE) / pitch;
            if (lines < 1) {
                lines = 1;   /* the columns below divide by it */
            }
            int w = s_w - 24;
            /* A third of the caption spare for characters wider than a byte:
             * this caps a line of narrow letters. */
            int cols = MUSE_CAPTION_MAX * 2 / 3 / lines - 1;
            muse_chat_set_caption_px(w, long_glyph_px);
            lv_obj_set_style_text_font(s_caption_lbl, font, 0);
            lv_obj_set_style_text_line_space(s_caption_lbl, LONG_LINE_SPACE, 0);
            lv_obj_set_style_pad_all(s_caption_lbl, 0, 0);
            lv_obj_set_style_bg_opa(s_caption_lbl, LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_align(s_caption_lbl, LV_TEXT_ALIGN_LEFT, 0);
            lv_obj_set_size(s_caption_lbl, w, lines * pitch - LONG_LINE_SPACE);
            lv_obj_align(s_caption_lbl, LV_ALIGN_TOP_MID, 0, top);
            muse_state_set_page(cols, lines);
            /* A reply with CJK or accented letters takes their font's columns,
             * but its pages without any show in Montserrat, so every page keeps
             * Montserrat's rows, and the pager its pixel widths too. */
#if CONFIG_MUSE_CJK_FONT
            muse_state_set_cjk_page(w / lv_font_get_glyph_width(caption_font(), 'M', ' '), lines);
#endif
#if CONFIG_MUSE_LATIN_FONT
            muse_state_set_latin_page(w / lv_font_get_glyph_width(&muse_font_latin_16, 'M', ' '), lines);
#endif
            if (muse_board->touch) {
                build_speaker(face, s_w / 2 - 96, s_h / 2 - 75);   /* in the bottom strip, left of the key hints */
            }
        }

        s_bar = lv_obj_create(face);
        lv_obj_remove_style_all(s_bar);
        lv_obj_set_size(s_bar, 0, 3);
        lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
        lv_obj_align(s_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        return;
    }
    if (s_home) {
        /* Captions go to the home's state line; replies still get a page. */
        lv_obj_add_flag(s_caption_lbl, LV_OBJ_FLAG_HIDDEN);
        build_answer(face, ring_in);
        return;
    }
    /* Fixed height: a longer caption ends in dots rather than growing into the ring. */
    lv_obj_set_size(s_caption_lbl, rim_line_w(CAPTION_W, s_h / 2 + cap_top, s_h / 2 + cap_top + cap_h - 1), cap_h);
    lv_obj_set_style_text_line_space(s_caption_lbl, CAPTION_LINE_SPACE, 0);
    lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(s_caption_lbl, LV_ALIGN_CENTER, 0, cap_top + cap_h / 2);

    /* Chunky level meter. */
    int span = METER_SEGS * (METER_SEG_PX + METER_GAP_PX) - METER_GAP_PX;
    for (int i = 0; i < METER_SEGS; i++) {
        lv_obj_t *seg = lv_obj_create(face);
        lv_obj_remove_style_all(seg);
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(seg, METER_SEG_PX, METER_SEG_PX);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
        muse_theme_set_style_bg_color(seg, lv_color_hex(COLOR_METER_OFF), 0);
        int x = -span / 2 + i * (METER_SEG_PX + METER_GAP_PX) + METER_SEG_PX / 2;
        lv_obj_align(seg, LV_ALIGN_CENTER, x, meter_y);
        s_meter[i] = seg;
    }

    build_answer(face, ring_in);
}


static void on_cover_event(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        /* Wake on touch; keep the (now clear) cover until release so the tap
         * doesn't land on whatever is underneath. */
        muse_state_set_asleep(false);
        lv_obj_set_style_bg_opa(s_cover, LV_OPA_TRANSP, 0);
    } else if (!muse_state_asleep()) {
        lv_obj_add_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
    }
}

/* With the display lock held. */
static void image_hide_locked(void)
{
    atomic_store(&s_image_hide_ms, 0);
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    if (s_image_buf) {
        lv_obj_add_flag(s_image, LV_OBJ_FLAG_HIDDEN);
        lv_image_set_src(s_image, NULL);
        heap_caps_free(s_image_buf);
        s_image_buf = NULL;
        s_image_dsc.data = NULL;
        s_image_dirty = false;
    }
    xSemaphoreGive(s_image_mutex);
}

/* Each frame: takes the image down when its time on screen is up
 * (muse_ui_image_hide_after), shows a new one and redraws
 * what the download changed. */
static void image_sync(void)
{
    unsigned hide_ms = atomic_load(&s_image_hide_ms);
    if (hide_ms && (int32_t)((uint32_t)(esp_timer_get_time() / 1000) - hide_ms) >= 0) {
        image_hide_locked();   /* display.show_image's showing is over */
        ESP_LOGI("mg.image", "picture hidden (its time on screen is up)");
    }
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    if (s_image_dsc.data && muse_call_active()) {
        image_hide_locked();   /* a call takes the screen at once */
        ESP_LOGI("mg.image", "picture hidden: a Live call started");
    }
#endif
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    if (s_image_buf && !s_image_dsc.data) {
        s_image_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_image_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_image_dsc.header.w = s_w;
        s_image_dsc.header.h = s_h;
        s_image_dsc.header.stride = s_w * sizeof(uint16_t);
        s_image_dsc.data_size = (size_t)s_w * s_h * sizeof(uint16_t);
        s_image_dsc.data = (const uint8_t *)s_image_buf;
        muse_menu_close();
        lv_image_set_src(s_image, &s_image_dsc);
        lv_obj_remove_flag(s_image, LV_OBJ_FLAG_HIDDEN);
        if (!muse_passcode_ui_locked_face()) {
            muse_state_set_asleep(false);
        }
    }
    /* Drawn files are held off the locked screen; one still up shows
     * once it's unlocked. */
    if (s_image_dsc.data && lv_obj_has_flag(s_image, LV_OBJ_FLAG_HIDDEN) != muse_passcode_ui_locked_face()) {
        lv_obj_set_flag(s_image, LV_OBJ_FLAG_HIDDEN, muse_passcode_ui_locked_face());
    }
    if (s_image_dirty) {
        lv_obj_invalidate_area(s_image, &s_image_area);
        s_image_dirty = false;
    }
    xSemaphoreGive(s_image_mutex);
}

/* LVGL's task, every frame: a new avatar face picture (or none) takes its
 * place; the old one is freed once LVGL no longer points at it. */
static void face_bg_sync(void)
{
    if (!s_face_bg) {
        return;
    }
    uintptr_t v = atomic_exchange(&s_face_bg_next, (uintptr_t)0);
    if (!v) {
        return;
    }
    uint16_t *next = v == FACE_BG_NONE ? NULL : (uint16_t *)v;
    uint16_t *old = s_face_bg_buf;
    if (next) {
        s_face_bg_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_face_bg_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_face_bg_dsc.header.w = s_w;
        s_face_bg_dsc.header.h = s_h;
        s_face_bg_dsc.header.stride = s_w * sizeof(uint16_t);
        s_face_bg_dsc.data_size = (size_t)s_w * s_h * sizeof(uint16_t);
        s_face_bg_dsc.data = (const uint8_t *)next;
        lv_image_set_src(s_face_bg, NULL);
        lv_image_cache_drop(&s_face_bg_dsc);   /* the same descriptor, new pixels: nothing cached of the old */
        lv_image_set_src(s_face_bg, &s_face_bg_dsc);
        s_face_bg_buf = next;
    } else {
        lv_image_set_src(s_face_bg, NULL);
        s_face_bg_buf = NULL;
    }
    face_bg_visibility();
    lv_obj_invalidate(lv_obj_get_parent(s_face_bg));   /* the face (s_face exists only on touch boards) */
    if (old && old != next) {
        heap_caps_free(old);
    }
}

/* The plain picture (muse_ui_face_plain_set): what the calling screen shows
 * behind "Calling…", no scrim, no Size. Same hand-over as the face's;
 * the descriptor and the pixels are PSRAM. LVGL task only past the hand-over. */
static lv_image_dsc_t s_face_plain_dsc FACE_BG_PSRAM;
static uint16_t *s_face_plain_buf;
static atomic_uintptr_t s_face_plain_next;
static uint32_t s_face_plain_ver;

const void *muse_ui_face_image(uint32_t *ver)
{
    uintptr_t v = atomic_exchange(&s_face_plain_next, (uintptr_t)0);
    if (v) {
        uint16_t *next = v == FACE_BG_NONE ? NULL : (uint16_t *)v;
        uint16_t *old = s_face_plain_buf;
        lv_image_cache_drop(&s_face_plain_dsc);   /* the same descriptor, new pixels */
        memset(&s_face_plain_dsc, 0, sizeof(s_face_plain_dsc));
        if (next) {
            s_face_plain_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            s_face_plain_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
            s_face_plain_dsc.header.w = s_w;
            s_face_plain_dsc.header.h = s_h;
            s_face_plain_dsc.header.stride = s_w * sizeof(uint16_t);
            s_face_plain_dsc.data_size = (size_t)s_w * s_h * sizeof(uint16_t);
            s_face_plain_dsc.data = (const uint8_t *)next;
        }
        s_face_plain_buf = next;
        s_face_plain_ver++;   /* the caller sets its image's source again in this same LVGL pass */
        if (old && old != next) {
            heap_caps_free(old);   /* nothing draws between here and the caller's new source (one task) */
        }
    }
    if (ver) {
        *ver = s_face_plain_ver;
    }
    return s_face_plain_buf ? &s_face_plain_dsc : NULL;
}

void muse_ui_face_plain_set(uint16_t *px)
{
    uintptr_t old = atomic_exchange(&s_face_plain_next, px ? (uintptr_t)px : FACE_BG_NONE);
    if (old > FACE_BG_NONE && old != (uintptr_t)px) {
        heap_caps_free((void *)old);   /* never shown */
    }
}

void muse_ui_face_bg_set(uint16_t *px)
{
    uintptr_t old = atomic_exchange(&s_face_bg_next, px ? (uintptr_t)px : FACE_BG_NONE);
    if (old > FACE_BG_NONE && old != (uintptr_t)px) {
        heap_caps_free((void *)old);   /* never shown */
    }
}

static void on_image_clicked(lv_event_t *e)
{
    (void)e;
#if CONFIG_MUSE_WATCHER_CAMERA
    if (watcher_camera_preview_active()) {
        watcher_camera_preview_toggle();
        return;
    }
#endif
    image_hide_locked();
}

#if CONFIG_MUSE_BOARD_WXM_WG1200
static void on_notify_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_image_mutex) return;
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    s_notify_active = false;
    s_notify_expire_us = 0;
    s_notify_pending_show = false;
    s_notify_pending_hide = false;
    if (s_notify_card) {
        lv_obj_add_flag(s_notify_card, LV_OBJ_FLAG_HIDDEN);
    }
    xSemaphoreGive(s_image_mutex);
}

static void notify_sync(void)
{
    if (!s_image_mutex || !s_notify_card) return;
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    if (s_notify_pending_hide) {
        s_notify_pending_hide = false;
        s_notify_active = false;
        s_notify_expire_us = 0;
        lv_obj_add_flag(s_notify_card, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_notify_pending_show) {
        s_notify_pending_show = false;
        s_notify_active = true;
        if (s_notify_title) lv_label_set_text(s_notify_title, s_notify_title_buf);
        if (s_notify_msg) lv_label_set_text(s_notify_msg, s_notify_msg_buf);
        /* Never raised: made before the pairing card, the cover and the
         * passcode screens on the top layer, it stays under them. */
        lv_obj_remove_flag(s_notify_card, LV_OBJ_FLAG_HIDDEN);
        muse_state_set_asleep(false);
        muse_state_poke();
    }
    if (s_notify_active && s_notify_expire_us > 0 && esp_timer_get_time() >= s_notify_expire_us) {
        s_notify_active = false;
        s_notify_expire_us = 0;
        lv_obj_add_flag(s_notify_card, LV_OBJ_FLAG_HIDDEN);
    }
    xSemaphoreGive(s_image_mutex);
}
#endif

#if CONFIG_MUSE_WATCHER_CAMERA
static void on_camera_hint_clicked(lv_event_t *e)
{
    (void)e;
    if (watcher_camera_preview_active()) watcher_camera_preview_toggle();
}
#endif

#if CONFIG_MUSE_BOARD_WXM_WG1200
static lv_point_t s_swipe_start_pt;
static int64_t s_swipe_start_us;
static int64_t s_last_swipe_trigger_us;
static bool s_swipe_eligible;
static void wg1200_swipe_release(void);
#endif

/* When the current touch went down (0: none), for telling a stuck
 * panel from a finger: LVGL counts a held touch as activity for as long as
 * it lasts, which would keep the menu open forever. */
static int64_t s_press_us;

static void swipe_sample(void);
static void swipe_lift(void);
static muse_swipe_t s_swipe;
static lv_indev_t *s_swipe_indev;   /* the pointer this touch is on: the panel's (s_indev) or the cable mirror's */

static void on_any_release(lv_event_t *e)
{
    (void)e;
    s_press_us = 0;
    swipe_lift();   /* the lift's own point, then up (its swiped stays for the click events after it) */
#if CONFIG_MUSE_BOARD_WXM_WG1200
    wg1200_swipe_release();
#endif
}

/* Every pointer that's down, the panel's or the mirror's, ends its press with no click when it lifts (LVGL holds a
 * press on what it touched first, whatever came over it since). LVGL sends that lift no RELEASED, so the touch's
 * own tracking ends here (on_any_release's), all but its contact time: a stuck panel stays stuck (ui_inactive_ms
 * sees the lift). A fresh touch isn't affected. */
static void drop_held_touch(void)
{
    bool any = false;
    for (lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i)) {
        if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER && lv_indev_get_state(i) == LV_INDEV_STATE_PRESSED) {
            lv_indev_wait_release(i);
            any = true;
        }
    }
    if (any) {
        s_swipe.down = false;
        muse_home_touch_lost();
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
        muse_call_touch_lost();
#endif
#if CONFIG_MUSE_BOARD_WXM_WG1200
        s_swipe_eligible = false;   /* no weather card from a swipe that never lifted */
#endif
    }
}

/* ---- a swipe that starts on a control is a swipe (muse_swipe.h) ---- */

static bool s_swipe_told;   /* this touch's "a swipe" line went */
/* The touch now down is a swipe (muse_ui_touch_swiped's, at its last sample): read from any task (muse_ui_swiping). */
static volatile bool s_swiping;
/* The prompts' showing as this touch went down (as s_ok_seq: a finger's where it was last read lifted, an injected
 * touch's made then): the back gesture dismisses only a prompt on show before its finger went down. */
static uint32_t s_swipe_seq;

/* The pointer's sample now (LVGL's last read of the panel) into the swipe
 * tracker: at its touch-down and lift (the indev's events), on a timer at
 * LVGL's read period while it's down, and whenever a control asks. LVGL task. */
static void swipe_sample(void)
{
    if (!s_swipe_indev || !s_swipe.down) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(s_swipe_indev, &p);
    muse_swipe_sample(&s_swipe, true, p.x, p.y);
    s_swiping = s_swipe.swiped || lv_indev_get_scroll_obj(s_swipe_indev);
}

static void swipe_down(lv_indev_t *indev)
{
    lv_point_t p = { 0 };
    s_swipe_indev = indev;
    if (indev) {
        lv_indev_get_point(indev, &p);
    }
    s_swipe.down = false;   /* a new touch, whatever the last lift's sample was */
    muse_swipe_sample(&s_swipe, true, p.x, p.y);
    s_swiping = false;
    s_swipe_told = false;
    s_swipe_seq = touch_real() ? muse_input_touch_press_seq() : muse_input_touch_now();
}

/* The touch lifts (its indev's RELEASED; a press ended as lost never gets here): the lift's own point, then up. The
 * pairing prompt: a swipe is the back gesture, at its lift (never while its finger is still down), if its finger went
 * down after the prompt was on show (its showing read as it went down, s_swipe_seq). LVGL task. */
static void swipe_lift(void)
{
    bool swiped = muse_ui_touch_swiped();
    s_swipe.down = false;
    s_swiping = false;
    bool dismissed = false;
    if (swiped && muse_link_state() == MUSE_LINK_CONFIRM && muse_link_confirm_dismiss_touch(s_swipe_seq, &dismissed)
        && dismissed) {
        muse_state_set_caption("Not now");
    }
}

static void swipe_tick(lv_timer_t *t)
{
    (void)t;
    if (s_swipe_indev && lv_indev_get_state(s_swipe_indev) == LV_INDEV_STATE_PRESSED) {
        swipe_sample();
    }
}

bool muse_ui_touch_swiped(void)
{
    swipe_sample();
    return s_swipe.swiped || (s_swipe_indev && s_swipe.down && lv_indev_get_scroll_obj(s_swipe_indev));
}

bool muse_ui_swiping(void)
{
    return s_swiping;
}

/* Before a click, short click or long press reaches the control under a
 * touch's start: none for a swipe (LVGL stops its own once a page or list
 * scrolls; this covers a drag nothing scrolls with, as a vertical one on the
 * home). LVGL task. */
static void on_swipe_click(lv_event_t *e)
{
    if (!muse_ui_touch_swiped()) {
        return;
    }
    (void)e;   /* an indev event's param is the object, not the indev */
    lv_indev_stop_processing(s_swipe_indev);
    if (!s_swipe_told) {
        s_swipe_told = true;
        ESP_LOGI(TAG, "touch: a swipe (%d px), the control under its start gets no tap or hold", s_swipe.max);
        /* The pairing prompt: the back gesture, at the swipe's lift (swipe_lift). */
    }
}

/* How long the UI has been idle for the menu's close: LVGL's own count, or
 * for a touch held past STUCK_PRESS_MS, the time since it stopped counting. */
static uint32_t ui_inactive_ms(void)
{
    uint32_t idle = lv_display_get_inactive_time(NULL);
    bool down = false;
    for (lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i)) {
        down |= lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER && lv_indev_get_state(i) == LV_INDEV_STATE_PRESSED;
    }
    if (!down) {
        s_press_us = 0;   /* a dropped touch lifted (LVGL sends that lift no RELEASED) */
    }
    int64_t since = s_press_us;
    if (since) {
        int64_t held = (esp_timer_get_time() - since) / 1000;
        static int64_t logged;
        if (held > STUCK_PRESS_MS) {
            if (logged != since) {
                logged = since;
                ESP_LOGW(TAG, "touch held %d s: no longer counted as activity", STUCK_PRESS_MS / 1000);
            }
            uint32_t stuck_idle = (uint32_t)(held - STUCK_PRESS_MS);
            if (stuck_idle > idle) idle = stuck_idle;
        }
    }
    return idle;
}

static void swipe_down(lv_indev_t *indev);

static void on_any_press(lv_event_t *e)
{
    s_press_us = esp_timer_get_time();
    /* Every touch starts the swipe tracker on its own pointer (this callback's user data: the panel's or the mirror's),
     * the update card's too: a swipe before the card was on show is that touch's, never this one's (its swiped stays
     * readable only until the next touch-down). */
    swipe_down(lv_event_get_user_data(e));
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    if (s_pair_ok == PAIR_OK_UPDATE && muse_local_press_prompting() && atomic_load(&s_ask_shown)) {
        /* The update card's Confirm, a real tap on it, confirms the update (on_pair_ok, at the tap's release on the
         * control); a real touch elsewhere cancels it (rc 11 next); injected touches do neither. A touch on Confirm
         * goes on to the control; any other goes no further. */
        lv_point_t pt;
        lv_area_t ok;
        /* The indev this callback is registered on (its user data: the panel's, or the mirror's), never a guess
         * from the event: an indev event's param is the pressed object. None, and nothing confirms or cancels. */
        lv_indev_t *indev = lv_event_get_user_data(e);
        if (!indev) {
            ESP_LOGW(TAG, "update prompt: a press with no input device: ignored");
            return;
        }
        lv_indev_get_point(indev, &pt);
        lv_obj_get_coords(s_pair_code, &ok);
        bool on = !lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN) && lv_area_is_point_on(&ok, &pt, 0);
        if (!touch_confirms()) {
            ESP_LOGW(TAG, "update prompt: a real press is needed");
        } else if (on) {
            muse_state_poke();
            return;   /* to Confirm: its tap confirms (on_pair_ok) */
        } else {
            /* The next change: rc 11, if this touch went down after the card was on show. */
            muse_local_press_cancel("a touch elsewhere on the update card",
                                    touch_real() ? muse_input_touch_press_seq() : muse_input_touch_now());
        }
        lv_indev_stop_processing(indev);   /* not to the control under the finger */
        lv_indev_wait_release(indev);      /* ...nor the rest of this touch (its CLICKED) */
        muse_state_poke();
        return;
    }
#endif
    (void)e;
    /* The pairing prompt: a tap anywhere but its Confirm does nothing (the back gesture or the phone dismisses it). */
#if CONFIG_MUSE_BOARD_WXM_WG1200
    if (s_indev) {
        lv_indev_get_point(s_indev, &s_swipe_start_pt);
        s_swipe_start_us = esp_timer_get_time();
        s_swipe_eligible = s_face_active && !s_dark &&
                           (!s_cover || lv_obj_has_flag(s_cover, LV_OBJ_FLAG_HIDDEN)) &&
                           (!s_pair || lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN)) &&
                           (!s_notify_card || lv_obj_has_flag(s_notify_card, LV_OBJ_FLAG_HIDDEN));
    }
#endif
    muse_state_poke();
}

#if CONFIG_MUSE_BOARD_WXM_WG1200
/* A swipe down on Muse's face asks for the weather card (on_any_release). */
static void wg1200_swipe_release(void)
{
    if (!s_swipe_eligible || !s_indev) {
        s_swipe_eligible = false;
        return;
    }
    s_swipe_eligible = false;
    lv_point_t end_pt = {0, 0};
    lv_indev_get_point(s_indev, &end_pt);
    int32_t dx = end_pt.x - s_swipe_start_pt.x;
    int32_t dy = end_pt.y - s_swipe_start_pt.y;
    int64_t now_us = esp_timer_get_time();
    int64_t dt_ms = (now_us - s_swipe_start_us) / 1000;
    if (dy >= 70 && LV_ABS(dy) > LV_ABS(dx) * 2 &&
        dt_ms >= 50 && dt_ms <= 1500 &&
        (now_us - s_last_swipe_trigger_us) > 4000000LL) {
        s_last_swipe_trigger_us = now_us;
        image_hide_locked();
        muse_settings_ui_trigger_wg1200_weather_card();
    }
}
#endif

/* A standard icon beside a physical key, in the key's color. */
static lv_obj_t *make_control_icon(lv_obj_t *scr, const muse_button_hint_t *pos, muse_icon_t glyph, uint32_t color)
{
    lv_obj_t *box = lv_obj_create(scr);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, RIM_ICON_BOX, RIM_ICON_BOX);
    muse_theme_set_style_bg_color(box, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 6, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    muse_icon_create(box, glyph, RIM_ICON_PX, color);
    lv_obj_align(box, pos->align, pos->x, pos->y);
    return box;
}

static void set_control_icon(lv_obj_t *box, muse_icon_t glyph, uint32_t color)
{
    muse_icon_set(lv_obj_get_child(box, 0), glyph, RIM_ICON_PX, color);
}

/* Icons only beside the physical controls, including before pairing. */
static void update_control_hints(muse_mode_t mode)
{
    if (!s_ptt_hint) return;
    /* Don't obscure settings rows/keyboards with floating physical icons. */
    bool settings = s_tv && lv_tileview_get_tile_active(s_tv) != s_face;   /* Settings or Status */
    settings = settings || muse_passcode_ui_locked_face() || muse_passcode_ui_covering();   /* locked: no key hints */
    lv_obj_t *const icons[3] = { s_ptt_hint, s_spk_hint, s_pwr_hint };
    for (int i = 0; i < 3; i++) {
        lv_obj_set_flag(icons[i], LV_OBJ_FLAG_HIDDEN, settings || rim_under_reply(i));
    }
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH_FAMILY && CONFIG_MUSE_REALTIME_VOICE
    show_call_hints();
#endif
    static int last_mode = -1;
    if ((int)mode != last_mode) {
        /* Each rim icon in its key's color: yellow talks and blue is the speaker, or
         * the other way round (rim_talk_blue). */
        bool listening = mode == MUSE_MODE_LISTENING;
        set_control_icon(s_ptt_hint, MUSE_ICON_MIC, muse_board->rim_talk_blue ? (listening ? 0x64d4ff : 0x80bfff)
                                                                              : (listening ? 0xffe680 : 0xffd060));
        last_mode = (int)mode;
    }
    static int last_speaker = -1;
    int speaker_on = muse_settings_speaker_on();
    if (speaker_on != last_speaker) {
        last_speaker = speaker_on;
        set_control_icon(s_spk_hint, speaker_on ? MUSE_ICON_VOLUME_UP : MUSE_ICON_VOLUME_OFF,
                         muse_board->rim_talk_blue ? (speaker_on ? 0xffd060 : 0x8b7845)
                                                   : (speaker_on ? 0x80bfff : 0x8e2426));   /* off: muted */
    }
}

/* The volume swipe's fading vertical indicator (#401), on the top layer;
 * not on the v1.0 home (build_screen). */
static void build_volume_hint(void)
{
    if (!muse_board->touch || !muse_board->audio_init || s_home) {
        return;
    }
    int bar_height = s_h / 3;
    if (bar_height > 160) bar_height = 160;
    int pad = s_small ? 6 : 10;
    const lv_font_t *font = font_pick(&lv_font_montserrat_20, FONT_COMPACT);
    s_volume_hint = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_volume_hint);
    lv_obj_set_size(s_volume_hint, s_small ? 48 : 64,
                    bar_height + lv_font_get_line_height(font) + pad * 3);
    muse_theme_set_style_bg_color(s_volume_hint, lv_color_hex(0x201a35), 0);
    lv_obj_set_style_bg_opa(s_volume_hint, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_volume_hint, pad, 0);
    lv_obj_set_style_radius(s_volume_hint, 16, 0);
    lv_obj_align(s_volume_hint, LV_ALIGN_CENTER, s_w / 4, 0);
    lv_obj_remove_flag(s_volume_hint, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_volume_percent = make_label(s_volume_hint, font, COLOR_LIT);
    lv_obj_align(s_volume_percent, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_remove_flag(s_volume_percent, LV_OBJ_FLAG_CLICKABLE);
    s_volume_bar = lv_bar_create(s_volume_hint);
    lv_obj_set_size(s_volume_bar, s_small ? 12 : 20, bar_height);
    lv_obj_align(s_volume_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_bar_set_orientation(s_volume_bar, LV_BAR_ORIENTATION_VERTICAL);
    lv_bar_set_range(s_volume_bar, 0, 100);
    muse_theme_set_style_bg_color(s_volume_bar, lv_color_hex(0x3a3052), LV_PART_MAIN);
    muse_theme_set_style_bg_color(s_volume_bar, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_volume_bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_radius(s_volume_bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_volume_bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_volume_hint, LV_OBJ_FLAG_HIDDEN);
}

#if CONFIG_MUSE_WIFI_PORTAL
static void on_settings_prompt_frame(lv_event_t *e);   /* a Settings page's prompt: below */
#endif

static void build_overlays(void)
{
    lv_obj_t *scr = lv_screen_active();

    build_volume_hint();

    /* Page dots: Status, home, Settings on the v1.0 home; else face, Settings;
     * the latest reply's first (CONFIG_MUSE_LATEST_REPLY). Sized and placed
     * 8 px on a 20 px pitch at 466. */
#if CONFIG_MUSE_LATEST_REPLY
    const int latest = 1;
#else
    const int latest = 0;
#endif
    s_ndots = s_tv ? latest + (s_home ? 3 : 2) : 0;
    muse_home_geom_t dg;
    muse_home_geom(s_w, s_h, muse_board->round, muse_board->corner_px, &dg);
    for (int i = 0; i < s_ndots; i++) {
        lv_obj_t *d = lv_obj_create(scr);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, dg.dot_d, dg.dot_d);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        muse_theme_set_style_bg_color(d, lv_color_hex(COLOR_DOT_OFF), 0);
        lv_obj_remove_flag(d, LV_OBJ_FLAG_CLICKABLE);
        int dx = (int)lroundf((i - (s_ndots - 1) / 2.0f) * dg.dot_pitch);
        lv_obj_set_pos(d, s_w / 2 + dx - dg.dot_d / 2, dg.dot_cy - dg.dot_d / 2);
        s_dots[i] = d;
    }

    /* A downloaded image: over everything on the screen (and in snapshots),
     * under the pairing code and sleep cover on the top layer. */
    s_image = lv_image_create(scr);
    lv_obj_set_pos(s_image, 0, 0);
    lv_obj_add_flag(s_image, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_image, on_image_clicked, LV_EVENT_CLICKED, NULL);
#if CONFIG_MUSE_WATCHER_CAMERA
    s_camera_hint = lv_btn_create(scr);
    lv_obj_set_size(s_camera_hint, 244, 46);
    lv_obj_align(s_camera_hint, LV_ALIGN_BOTTOM_MID, 0, -20);
    muse_theme_set_style_bg_color(s_camera_hint, lv_color_hex(0x201a35), 0);
    lv_obj_set_style_bg_opa(s_camera_hint, LV_OPA_90, 0);
    muse_theme_set_style_border_color(s_camera_hint, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(s_camera_hint, 2, 0);
    lv_obj_set_style_radius(s_camera_hint, 18, 0);
    lv_obj_add_flag(s_camera_hint, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *hint_text = lv_label_create(s_camera_hint);
    lv_label_set_text(hint_text, "Tap to take a photo");
    lv_obj_center(hint_text);
    lv_obj_add_event_cb(s_camera_hint, on_camera_hint_clicked, LV_EVENT_CLICKED, NULL);
#endif

    if (muse_board->rim_controls) {
        /* Dedicated ownership: legacy chrome/reply hides must never claim it. */
        /* The standard glyphs: mic by the talk key, the speaker by its
         * key (muted: volume_off), power by the power key. */
        s_ptt_hint = make_control_icon(scr, &s_rim[0], MUSE_ICON_MIC, 0xffd060);
        s_spk_hint = make_control_icon(scr, &s_rim[1], MUSE_ICON_VOLUME_UP, 0x80bfff);
        s_pwr_hint = make_control_icon(scr, &s_rim[2], MUSE_ICON_POWER, 0xff8080);
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH_FAMILY && CONFIG_MUSE_REALTIME_VOICE
        /* During a push-to-talk call: what yellow does now, and that blue
         * hangs up, each beside its rim icon (place_call_hint). */
        s_talk_hint_lbl = make_label(scr, &lv_font_montserrat_14, 0xffdc55);
        s_end_hint_lbl = make_label(scr, &lv_font_montserrat_14, 0x70baff);
        lv_obj_set_style_text_align(s_talk_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_align(s_end_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(s_end_hint_lbl, "End call");
        lv_obj_add_flag(s_talk_hint_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_end_hint_lbl, LV_OBJ_FLAG_HIDDEN);
#endif
        update_control_hints(MUSE_MODE_BOOT);
    }

#if CONFIG_MUSE_BOARD_WXM_WG1200
    /* Notification card overlay (wg1200.notify): shows title, wrapped message,
     * and "Tap to dismiss" footer on the top layer. */
    s_notify_card = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_notify_card);
    lv_obj_set_size(s_notify_card, s_small ? s_w - 8 : 420, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(s_notify_card, s_h - 32, 0);
    lv_obj_center(s_notify_card);
    lv_obj_set_flex_flow(s_notify_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_notify_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(s_notify_card, s_small ? 10 : 22, 0);
    lv_obj_set_style_pad_hor(s_notify_card, s_small ? 8 : 22, 0);
    lv_obj_set_style_pad_row(s_notify_card, s_small ? 6 : 14, 0);
    lv_obj_set_style_radius(s_notify_card, s_small ? 10 : 24, 0);
    lv_obj_set_style_bg_opa(s_notify_card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_notify_card, lv_color_hex(0x1a1530), 0);
    lv_obj_set_style_border_color(s_notify_card, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(s_notify_card, 2, 0);
    lv_obj_add_flag(s_notify_card, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_notify_card, on_notify_clicked, LV_EVENT_CLICKED, NULL);

    s_notify_title = make_label(s_notify_card, font_pick(&lv_font_montserrat_20, FONT_COMPACT), COLOR_ACCENT);
    lv_obj_set_width(s_notify_title, lv_pct(100));
    lv_label_set_long_mode(s_notify_title, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_remove_flag(s_notify_title, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(s_notify_title, "MUSE NOTIFICATION");

    s_notify_msg = make_label(s_notify_card, font_pick(&lv_font_montserrat_20, FONT_COMPACT), COLOR_LIT);
    lv_obj_set_width(s_notify_msg, lv_pct(100));
    lv_obj_set_style_text_line_space(s_notify_msg, 4, 0);
    lv_label_set_long_mode(s_notify_msg, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_remove_flag(s_notify_msg, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(s_notify_msg, "");

    s_notify_footer = make_label(s_notify_card, font_pick(&lv_font_montserrat_14, FONT_COMPACT), COLOR_DIM);
    lv_obj_remove_flag(s_notify_footer, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(s_notify_footer, "Tap to dismiss");
#endif

#if CONFIG_MUSE_VOICE_SESSION
    /* Answers go out through the voice task, which display-only boards don't run. */
    if (muse_board->touch && (muse_board->audio_init || muse_board->mic_init))
        muse_options_ui_start(s_w, s_h, muse_board->round, caption_font());
#endif

    /* The passcode lock's screens on the v1.0 home: on the top layer
     * under the pairing card (the Link setup prompt shows over the lock) and
     * the sleep cover. */
    if (s_home) {
        muse_passcode_ui_build();
    }

    /* BLE pairing code, or the Muse app's ask for the talk button: a centred
     * column in one typeface, the code large. The small card grows with the hint. */
    s_pair = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_pair);
    lv_obj_set_size(s_pair, s_small ? s_w - 8 : 300, s_small ? LV_SIZE_CONTENT : 150);
    lv_obj_center(s_pair);
    lv_obj_set_flex_flow(s_pair, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_pair, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(s_pair, s_small ? 10 : 18, 0);
    lv_obj_set_style_pad_hor(s_pair, s_small ? 6 : 16, 0);
    lv_obj_set_style_pad_row(s_pair, s_small ? 4 : 10, 0);
    lv_obj_set_style_radius(s_pair, s_small ? 10 : 24, 0);
    lv_obj_set_style_bg_opa(s_pair, LV_OPA_COVER, 0);
    muse_theme_set_style_bg_color(s_pair, lv_color_hex(0x1a1530), 0);
    muse_theme_set_style_border_color(s_pair, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(s_pair, 2, 0);
    lv_obj_remove_flag(s_pair, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pair, LV_OBJ_FLAG_HIDDEN);
    s_pair_title = make_label(s_pair, muse_lang_montserrat(font_pick(&lv_font_montserrat_20, FONT_COMPACT)), COLOR_LIT);
    lv_label_set_text(s_pair_title, muse_lang_menu("Pairing code"));
    s_pair_code = make_label(s_pair, muse_lang_montserrat(font_pick(&lv_font_montserrat_28, &lv_font_montserrat_20)),
                             COLOR_ACCENT);
    lv_obj_set_style_text_letter_space(s_pair_code, s_small ? 2 : 6, 0);
    lv_obj_set_style_radius(s_pair_code, 8, 0);
    muse_theme_set_style_border_color(s_pair_code, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(s_pair_code, 0, 0);
    lv_obj_remove_flag(s_pair_code, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_pair_code, on_pair_ok, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_pair_code, on_pair_ok, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_pair_code, on_pair_ok, LV_EVENT_PRESS_LOST, NULL);
    s_pair_hint = make_label(s_pair, font_pick(&lv_font_montserrat_14, FONT_COMPACT), COLOR_DIM);
    lv_obj_set_style_text_font(s_pair_hint, muse_lang_montserrat(lv_obj_get_style_text_font(s_pair_hint, 0)), 0);   /* and the UI language's letters */
    lv_label_set_text(s_pair_hint, muse_lang_menu(s_small ? "Enter on phone" : "Enter it on your phone"));
    /* Wraps: "bottom right button" is wider than the AIPI's card. */
    lv_obj_set_width(s_pair_hint, lv_pct(100));
    lv_label_set_long_mode(s_pair_hint, LV_LABEL_LONG_MODE_WRAP);

#if CONFIG_MUSE_REPLY_NOTIFY
    /* Reply flash: drawn over everything, never takes a touch. */
    s_flash = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_flash);
    lv_obj_set_size(s_flash, lv_pct(100), lv_pct(100));
    muse_theme_set_style_bg_color(s_flash, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_flash, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(s_flash, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_flash, LV_OBJ_FLAG_HIDDEN);
#endif

    /* Sleep cover: swallows the waking touch. */
    s_cover = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_cover);
    lv_obj_set_size(s_cover, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_cover, lv_color_black(), 0);
    lv_obj_add_flag(s_cover, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_cover, on_cover_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_cover, on_cover_event, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_cover, on_cover_event, LV_EVENT_PRESS_LOST, NULL);

    if (s_indev) {
        lv_indev_add_event_cb(s_indev, on_any_press, LV_EVENT_PRESSED, s_indev);   /* its own indev: the point's */
        lv_indev_add_event_cb(s_indev, on_any_release, LV_EVENT_RELEASED, NULL);
        static const lv_event_code_t TAPS[] = { LV_EVENT_SHORT_CLICKED, LV_EVENT_CLICKED, LV_EVENT_LONG_PRESSED,
                                                LV_EVENT_LONG_PRESSED_REPEAT };
        for (size_t i = 0; i < sizeof(TAPS) / sizeof(TAPS[0]); i++) {
            lv_indev_add_event_cb(s_indev, on_swipe_click, TAPS[i], NULL);
        }
        lv_timer_create(swipe_tick, LV_DEF_REFR_PERIOD, NULL);   /* a sample per LVGL read while down */
    }

    /* The mic ring (muse_mic_ring.h): painted into every area on its way to
     * the panel, over everything LVGL draws (on_flush_start). */
    lv_display_add_event_cb(lv_display_get_default(), on_flush_start, LV_EVENT_FLUSH_START, NULL);
    s_mic_ring_ready = true;
    lv_display_add_event_cb(lv_display_get_default(), on_prompt_frame, LV_EVENT_RENDER_READY, NULL);
    lv_display_add_event_cb(lv_display_get_default(), on_prompt_frame, LV_EVENT_REFR_READY, NULL);
    lv_display_add_event_cb(lv_display_get_default(), on_prompt_frame, LV_EVENT_FLUSH_WAIT_FINISH, NULL);
#if CONFIG_MUSE_WIFI_PORTAL
    lv_display_add_event_cb(lv_display_get_default(), on_settings_prompt_frame, LV_EVENT_RENDER_READY, NULL);
    lv_display_add_event_cb(lv_display_get_default(), on_settings_prompt_frame, LV_EVENT_REFR_READY, NULL);
    lv_display_add_event_cb(lv_display_get_default(), on_settings_prompt_frame, LV_EVENT_FLUSH_WAIT_FINISH, NULL);
#endif
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    muse_subs_ui_init();   /* Live call subtitles: their band, below the ring */
#endif
}

/* Shows or hides the mic ring when capture starts or stops, and draws it
 * again when its shape changes (the console's >ring.corner=N). LVGL's task. */
static void mic_ring_sync(void)
{
    static uint32_t gen;
    uint32_t g = muse_mic_ring_generation();
    if (s_mic_ring_ready && g != gen) {
        gen = g;
        invalidate_ring();   /* its band only, not the screen */
    }
}

#if CONFIG_MUSE_APP_VIEW
static atomic_int s_app_brightness;   /* an app's own, 0 for the person's setting */
#endif

static void apply_brightness(int pct)
{
    if (pct != s_brightness) {
        muse_board->set_brightness(pct);
        s_brightness = pct;
    }
}

bool muse_ui_dark(void)
{
    return s_dark;
}

/* A Live call or the gadget's own talk turn is on: no passcode lock until
 * the first screen-off after it ends. */
static bool passcode_busy(void)
{
    muse_mode_t m = muse_state_mode(NULL);
    bool turn = (m == MUSE_MODE_LISTENING || m == MUSE_MODE_THINKING || m == MUSE_MODE_SPEAKING) && muse_state_own_turn();
    bool call = muse_voice_in_call();
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    call = call || muse_call_owner_active();   /* an unproven one never does */
#endif
    return turn || call;
}

/* Returns true while asleep (skip rendering). */
static bool update_sleep(void)
{
    bool asleep = muse_state_asleep();
    if (asleep && !s_dark) {
        if (s_home) {
            muse_passcode_screen_off(passcode_busy());   /* the lock at screen-off */
            muse_passcode_ui_screen_off();               /* an open keypad goes: a wake shows the locked face */
        }
        muse_menu_close();
#if CONFIG_MUSE_LATEST_REPLY
        if (s_tv) lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF);
#endif
        apply_brightness(0);
        if (muse_board->panel_sleep) {
            muse_board->panel_sleep(true);
        }
        lv_obj_set_style_bg_opa(s_cover, LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
        drop_held_touch();   /* nor does one held while it goes dark */
        s_dark = true;
        prompt_hidden();   /* a setup prompt on a dark screen isn't on show: it arms again once lit */
    } else if (!asleep && s_dark) {
        s_dark = false;
        if (s_home) {
            muse_passcode_screen_on();   /* "After 5 min": locks here once they passed, before a frame shows */
        }
        if (muse_board->panel_sleep) {
            muse_board->panel_sleep(false);
        }
        /* Woken by a button: drop the cover now. Woken by touch: on release. */
        if (lv_obj_get_style_bg_opa(s_cover, 0) == LV_OPA_COVER) {
            lv_obj_add_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (!s_dark) {
        int target = muse_settings_brightness();
#if CONFIG_MUSE_APP_VIEW
        int app = atomic_load(&s_app_brightness);
        if (app > 0) {
            target = app;
        }
#endif
        if (s_preview_brightness >= 0) {
            if (s_preview_brightness == target) {
                s_preview_brightness = -1;
            } else {
                target = s_preview_brightness;
            }
        }
        apply_brightness(target);
    }
    return s_dark;
}

/* Idle's label: whether a press reaches Muse now or waits for Wi-Fi. */
static const char *idle_name(muse_wifi_state_t wifi)
{
    static bool joined;   /* since boot: from then on, a drop is reconnecting */
    switch (wifi) {
    case MUSE_WIFI_CONNECTED:
        joined = true;
        return MODE_NAMES[MUSE_MODE_IDLE];
    case MUSE_WIFI_OFF:
        return "Wi-Fi off";
    case MUSE_WIFI_NO_NETWORK:
        return "Set up Wi-Fi";
    case MUSE_WIFI_NOT_NEARBY:
        return "No Wi-Fi";   /* none of the saved networks is in range */
    default:
        return joined ? "Reconnecting" : "Connecting";
    }
}

/* An update shows itself, whether or not the display sleeps: asked before the dark screen's early return
 * (update_sleep), so an update that starts while it's dark wakes it. */
static void update_card_wake(void)
{
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    uint8_t pct;
    if (mg_ble_update_ui(&pct)) {
        if (muse_state_asleep()) muse_state_set_asleep(false);
        muse_state_poke();
    }
#endif
}

static void update_chrome(float now)
{
    muse_options_ui_tick(face_shown() && !muse_voice_in_call() && !s_image_dsc.data &&
                         muse_state_mode(NULL) != MUSE_MODE_LISTENING &&
                         lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN));
    if (now < s_next_settings_tick) {
        return;
    }
    s_next_settings_tick = now + SETTINGS_TICK_S;

    if (s_tv) {
        lv_obj_t *active = lv_tileview_get_tile_active(s_tv);
        int page = active == s_settings;
        bool subpage = muse_settings_ui_in_subpage();
        bool call = false;
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
        call = muse_call_active();   /* in a call the face stays */
#endif
        /* A sub-page goes back with its own swipe; a hold that's talking
         * keeps the face still until release. */
        bool locked = muse_passcode_ui_locked_face();   /* locked: no Status, Settings or menus */
        s_swipe_enabled = (!page || !subpage) && !muse_home_holding() && !call && !locked;
        update_tileview_swipe();   /* nor while the screen mic, a volume swipe or a toggled note holds it */
        int dot = page ? s_ndots - 1 : active == s_face ? s_ndots - 2 : active == s_status ? s_ndots - 3 : 0;
        bool bench = muse_home_bench_shown();   /* the "Bench" mark takes their place */
        int shown = dot * 2 + (page && subpage) + (locked ? 8 : 0) + (bench ? 16 : 0);
        if (shown != s_shown_page) {
            for (int i = 0; i < s_ndots; i++) {
                muse_theme_set_style_bg_color(s_dots[i], lv_color_hex(i == dot ? COLOR_DOT_ON : COLOR_DOT_OFF), 0);
                /* None on the Settings list either (the cards
                 * run to the bottom), nor on the locked face (its lock glyph
                 * takes their place, muse_home.c), nor while "Bench" shows. */
                lv_obj_set_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN, (page && (subpage || s_home)) || locked || bench);
            }
            s_shown_page = shown;
        }
        int face_x = lv_obj_get_x(s_face), scroll_x = lv_obj_get_scroll_x(s_tv);
        muse_settings_ui_tick(scroll_x > face_x);
        if (s_home && s_status && scroll_x < face_x && scroll_x > lv_obj_get_x(s_status) - s_w) {
            muse_status_tick();
        }
        /* The menu (and Status) close to the home after 30 s untouched;
         * the latest reply is a page to read, not a menu: it stays. */
        bool reading = false;
#if CONFIG_MUSE_LATEST_REPLY
        reading = active == muse_latest_reply_tile();
#endif
        if (active != s_face && !reading && ui_inactive_ms() > MENU_IDLE_CLOSE_MS) {
            muse_settings_ui_go_home();
            muse_ui_show_face();
        }
    }

    /* Joining, the icon blinks: the compact layout has no state label. */
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    bool joining = w.state == MUSE_WIFI_CONNECTING || w.state == MUSE_WIFI_FAILED;
    const char *wifi = w.state == MUSE_WIFI_CONNECTED ||
                       (joining && (muse_board->epaper || (int)(now * 2) % 2 == 0)) ? LV_SYMBOL_WIFI : "";
    if (strcmp(wifi, lv_label_get_text(s_wifi_icon)) != 0) {
        lv_label_set_text(s_wifi_icon, wifi);
    }
    if (s_mute_icon) {   /* speaker_volume 0, for as long as it lasts (the home has its own row) */
        const char *mute = muse_vol_muted(muse_settings_speaker_on(), muse_settings_volume()) ? LV_SYMBOL_MUTE : "";
        if (strcmp(mute, lv_label_get_text(s_mute_icon)) != 0) {
            lv_label_set_text(s_mute_icon, mute);
            ESP_LOGI(TAG, "top row: muted icon %s", mute[0] ? "on" : "off");
        }
    }
    s_idle_name = idle_name(w.state);
    muse_chat_status_t h;
    muse_chat_status(&h);
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    /*
     * On Wi-Fi, Ready also needs Muse: a VM the gateway can't reach (a 502
     * from a sleeping VM, say) says so instead. The retries' Connecting keeps
     * the last failure, so the label doesn't flicker back to Ready between them.
     */
    static bool s_vm_unreachable;
    if (w.state == MUSE_WIFI_CONNECTED) {
        if (h.state == MUSE_CHAT_UNREACHABLE) {
            s_vm_unreachable = true;
        } else if (h.state != MUSE_CHAT_TESTING) {
            s_vm_unreachable = false;
        }
        if (s_vm_unreachable) s_idle_name = "Can't reach Muse";
    } else {
        s_vm_unreachable = false;
    }
#endif
    muse_ble_status_t b;
    muse_ble_status(&b);
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
    /*
     * A BLE-only gadget: the musegadgets client is the connection that
     * matters. READY only with a client connected, subscribed (and
     * authenticated) and push-to-talk on; the icons follow the same state.
     */
    mg_link_t link = mg_ble_link();
    static const char *const LINK_LABEL[] = {
        [MG_LINK_NEVER] = "Open Muse app",       /* nobody has set it up */
        [MG_LINK_DISCONNECTED] = "Disconnected",
        [MG_LINK_CONNECTING] = "Connecting",     /* a link, but no client session yet */
        [MG_LINK_SESSION] = "App connected",     /* push-to-talk off */
        [MG_LINK_READY] = "Ready",
    };
    s_idle_name = link == MG_LINK_READY ? MODE_NAMES[MUSE_MODE_IDLE] : LINK_LABEL[link];
    static mg_link_t s_shown_link = MG_LINK_NEVER;
    if (link != s_shown_link) {
        s_shown_link = link;
        char what[40];
        snprintf(what, sizeof(what), "label %s", LINK_LABEL[link]);
        mg_voice_face(what);
    }
    b.state = link >= MG_LINK_SESSION ? MUSE_BLE_CONNECTED : MUSE_BLE_ADVERTISING;
#endif
    const char *ble = b.state != MUSE_BLE_OFF ? LV_SYMBOL_BLUETOOTH : "";
    if (strcmp(ble, lv_label_get_text(s_ble_icon)) != 0) {
        lv_label_set_text(s_ble_icon, ble);
        muse_theme_set_style_text_color(s_ble_icon, lv_color_hex(b.state == MUSE_BLE_CONNECTED ? COLOR_ACCENT : COLOR_DIM), 0);
    }

#if CONFIG_MUSE_WAKEWORD_ENABLE
    /* Lit while the wake word is listening, dim while it's on but paused
     * (Muse talking, a button turn, the runner stopped). */
    int listen = !muse_wakeword_enabled() ? 0 : muse_wakeword_listening() ? 2 : 1;
    if (listen != s_shown_listen) {
        lv_obj_set_flag(s_listen_icon, LV_OBJ_FLAG_HIDDEN, listen == 0);
        color_mic(s_listen_icon, listen == 2 ? COLOR_ACCENT : COLOR_DIM);
        s_shown_listen = listen;
    }
#endif

    /* Paired, the name has done its job (picking this one out in the Muse
     * app) and the speaker button has replies to mute. */
    bool paired = h.state != MUSE_CHAT_NOT_SET;
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
    /* A BLE-only gadget never pairs with Muse itself: a client's session stands in. */
    paired = link >= MG_LINK_SESSION;
#endif

    /* The gadget's name, until it's paired. Emptied rather than hidden: the
     * read layout unhides it on the way out. A narrow screen gets the hex tail
     * on its own, which is the part that differs between two of them, rather
     * than a head that ends in dots before it gets there. */
    const lv_font_t *name_font = s_small ? &lv_font_unscii_8 : &lv_font_unscii_16;
    int name_cw = lv_font_get_glyph_width(name_font, 'M', ' ');
    const char *shown = paired ? "" : b.name;
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    if (muse_call_active()) shown = "";   /* the call's pill has its place */
#endif
#if LV_USE_SNAPSHOT
    if (!paired && s_bench_demo) shown = "MuseGadget-DEMO";
#endif
    int name_w = muse_board->rim_controls ? lv_obj_get_style_width(s_name_lbl, 0) : s_w;
    if (name_cw > 0 && (int)strlen(shown) * name_cw > name_w) {
        const char *tail = strrchr(shown, '-');
        if (tail && tail[1]) {
            shown = tail + 1;
        }
    }
    if (strcmp(shown, lv_label_get_text(s_name_lbl)) != 0) {
        lv_label_set_text(s_name_lbl, shown);
    }

    /* The same card asks for the talk button when the Muse app pairs. */
    bool confirm = !b.passkey && muse_link_state() == MUSE_LINK_CONFIRM;
    /* A firmware update says so on the screen, on the same card:
     * "Updating N%" with a neutral bar (never the red mic ring) and the dim
     * "Don't touch it until it's done", "Installing, don't remove"
     * once checked, "Update stopped" for 4 s on an abort, a refused file or
     * the link gone, with what that left: "Nothing was installed" before the
     * commit, else the image's state ("Installed; restart to finish").
     * Drawn here, at the chrome's 4 Hz, only when it changes. */
    uint8_t upd_pct = 0, upd = 0;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    upd = mg_ble_update_ui(&upd_pct);
    static float stopped_since;
    if (upd == 3) {
        if (!stopped_since) stopped_since = now;
        if (now - stopped_since > 4.0f) {
            mg_ble_update_ui_clear();
            upd = 0;
            stopped_since = 0;
        }
    } else {
        stopped_since = 0;
    }
#endif
    /* The power key still held from the press that switched the board
     * on: tell the user to let go (the StopWatch's power chip enters ROM
     * download mode at a 4 s hold, its physical recovery tier). */
    bool let_go = muse_board->power_held_from_boot && muse_board->power_held_from_boot();
    if (upd && !s_upd_bar) {
        s_upd_bar = lv_bar_create(s_pair);
        lv_obj_set_size(s_upd_bar, lv_pct(80), s_small ? 6 : 10);
        lv_bar_set_range(s_upd_bar, 0, 100);
        lv_obj_set_style_bg_color(s_upd_bar, lv_color_hex(COLOR_METER_OFF), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s_upd_bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_upd_bar, lv_color_hex(COLOR_CAPTION), LV_PART_INDICATOR);   /* neutral, never red */
        lv_obj_set_style_radius(s_upd_bar, LV_RADIUS_CIRCLE, 0);
        lv_obj_move_to_index(s_upd_bar, 2);   /* under the percent, above the hint */
    }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    bool ask = upd == MG_BLE_UPDATE_UI_ASK;   /* an update asks for its confirm press */
#else
    bool ask = false;
#endif
    if (s_upd_bar) {
        bool bar = upd == 1;
        lv_obj_set_flag(s_upd_bar, LV_OBJ_FLAG_HIDDEN, !bar);
        if (bar && lv_bar_get_value(s_upd_bar) != upd_pct) lv_bar_set_value(s_upd_bar, upd_pct, LV_ANIM_OFF);
    }
    if (upd) {
        char code[24];
        const char *title = ask ? "Confirm update" : upd == 1 ? "Updating" : upd == 2 ? "Installing" : "Update stopped";
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        const char *stopped = mg_ble_update_stop_text();
#else
        const char *stopped = "Nothing was installed";
#endif
        char ask_hint[40];
        if (ask) {
            /* One press confirms it (a touch board's Confirm, else the board's own key); nothing else does. */
            if (muse_board->touch) {
                strlcpy(ask_hint, s_small ? "Tap Confirm" : "Tap Confirm to update", sizeof(ask_hint));
            } else {
                strlcpy(ask_hint, s_small ? "Press to confirm" : "Press to confirm update", sizeof(ask_hint));
            }
        }
        const char *hint = ask ? ask_hint
                         : upd == 1 ? MUSE_UPDATE_HINT_WRITING
                         : upd == 2 ? (s_small ? "Don't remove" : "Don't remove power")
                                    : stopped;
        set_pair_ok(ask && muse_board->touch ? PAIR_OK_UPDATE : PAIR_OK_NONE);   /* the update's Confirm, on a touch board */
        if (upd == 1) {
            snprintf(code, sizeof(code), "%u%%", (unsigned)upd_pct);
        } else if (ask && muse_board->touch) {
            strlcpy(code, "Confirm", sizeof(code));
        } else {
            code[0] = 0;
        }
        if (strcmp(code, lv_label_get_text(s_pair_code)) != 0 || strcmp(title, lv_label_get_text(s_pair_title)) != 0 ||
            strcmp(hint, lv_label_get_text(s_pair_hint)) != 0 || lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN)) {
            lv_label_set_text(s_pair_code, code);
            lv_label_set_text(s_pair_title, title);
            lv_label_set_text(s_pair_hint, hint);
            if (upd == 2) {
                /* "Installing": drawn now (the restart is waiting on it). */
                lv_obj_remove_flag(s_pair, LV_OBJ_FLAG_HIDDEN);
                if (s_upd_bar) lv_obj_add_flag(s_upd_bar, LV_OBJ_FLAG_HIDDEN);
                lv_refr_now(NULL);
            }
        }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        mg_ble_update_ui_shown(upd);
#endif
    } else if (let_go) {
        /* What happens if it isn't: the power chip's long press is ROM
         * download mode (the physical recovery tier, kept as it is). */
        const char *hint = s_small ? "Power on" : "4 s starts update mode";
        if (strcmp("Let go", lv_label_get_text(s_pair_code)) != 0 || strcmp(hint, lv_label_get_text(s_pair_hint)) != 0) {
            lv_label_set_text(s_pair_code, "Let go");
            lv_label_set_text(s_pair_title, "Power");
            lv_label_set_text(s_pair_hint, hint);
        }
    } else if (b.passkey || confirm) {
        char code[24], hint[40];
        bool ok = false;
        if (confirm) {
            /* A first setup or a re-setup: one tap on the Confirm control on a
             * touch board; else one press of the second key on a set-up
             * gadget (the talk key never confirms a re-setup), or of the talk
             * key. */
            if (muse_board->touch) {
                strlcpy(code, "Confirm", sizeof(code));
                strlcpy(hint, "Tap Confirm to pair", sizeof(hint));
                ok = true;
            } else if (muse_link_token_stored() && muse_board->aux_button) {
                strlcpy(code, s_small ? "Press" : "Press button", sizeof(code));
                snprintf(hint, sizeof(hint), muse_lang_menu(s_small ? "%s button" : "Press the %s button"),
                         muse_board->aux_button);
            } else {
                strlcpy(code, s_small ? "Press" : "Press button", sizeof(code));
                snprintf(hint, sizeof(hint), muse_lang_menu(s_small ? "%s button" : "Press the %s button"),
                         muse_board->talk_button);
            }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
            if (mg_ble_pair_auto_armed()) {
                strlcpy(hint, "Auto-confirm on", sizeof(hint));   /* the bench auto-confirm */
            }
#endif
        } else {
            snprintf(code, sizeof(code), "%06lu", (unsigned long)b.passkey);
            strlcpy(hint, s_small ? "Enter on phone" : "Enter it on your phone", sizeof(hint));
        }
        set_pair_ok(ok ? PAIR_OK_SETUP : PAIR_OK_NONE);
        const char *title = confirm ? (s_small ? "Muse app" : "Pair with Muse") : "Pairing code";
        const char *shown = muse_lang_menu(code), *shown_hint = muse_lang_menu(hint);
        if (strcmp(shown, lv_label_get_text(s_pair_code)) != 0 || strcmp(shown_hint, lv_label_get_text(s_pair_hint)) != 0) {
            lv_label_set_text(s_pair_code, shown);
            lv_label_set_text(s_pair_title, muse_lang_menu(title));
            lv_label_set_text(s_pair_hint, shown_hint);
        }
    }
    if (upd ? !ask : (let_go || (!b.passkey && !confirm))) {
        set_pair_ok(PAIR_OK_NONE);   /* (an update that isn't asking, or a passkey on the card) */
    }
    lv_obj_set_flag(s_pair, LV_OBJ_FLAG_HIDDEN, !b.passkey && !confirm && !let_go && !upd);
    sync_card();   /* the subtitle band and the call's controls go at once */
    /* The confirm press counts only while the card is on show: drawn, not under the video view
     * (it writes the panel past LVGL) or a subtitle band, the screen lit. */
    bool covered = muse_state_asleep();
#if CONFIG_MUSE_VIDEO
    covered |= muse_video_is_open();
#endif
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    covered |= muse_subs_band_drawn();
#endif
    if (confirm && !upd && !let_go && !covered && !lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN)) {
        /* The setup prompt is up and uncovered: it arms once a frame that shows it is on the panel
         * (on_prompt_frame; a press from then on may confirm it). */
        if (!muse_link_prompt_current() && s_prompt_frame == PROMPT_FRAME_NONE) {
            prompt_frame_ask(PROMPT_SETUP);
        }
    } else if (muse_link_state() == MUSE_LINK_CONFIRM) {
        prompt_hidden();   /* up but replaced or covered (the passkey, an update, the video): disarmed */
    } else if (s_prompt_kind == PROMPT_SETUP) {
        s_prompt_frame = PROMPT_FRAME_NONE;
    }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    if (ask && !covered && !lv_obj_has_flag(s_pair, LV_OBJ_FLAG_HIDDEN)) {
        /* The update card asks and is uncovered: it arms the same way, for the prompt asking now (a new one, though
         * the card never left the screen, arms anew), and its presses count from then (muse_local_press_shown). */
        uint32_t gen = muse_local_press_prompt_gen();
        bool asked = s_prompt_frame != PROMPT_FRAME_NONE && s_prompt_kind == PROMPT_UPDATE;
        if ((!s_ask_armed || s_ask_gen != gen) && !(asked && s_ask_gen == gen)) {
            ask_hidden();
            s_ask_gen = gen;
            prompt_frame_ask(PROMPT_UPDATE);
        }
        atomic_store(&s_ask_shown, s_ask_armed);
    } else {
        ask_hidden();
    }
#else
    ask_hidden();
#endif

    bool speaker = muse_settings_speaker_on();   /* also set from settings, the phone and serial */
    if (s_speaker && (int)speaker != s_shown_speaker) {
        show_speaker(speaker);
    }
    /* A musegadgets client that takes push-to-talk (and plays replies) counts too. */
    bool talks = paired;
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
    talks = link == MG_LINK_READY;   /* a press goes nowhere else */
#elif CONFIG_MUSE_GADGET_BLE_AUDIO
    talks = talks || mg_ble_ptt_ready();
#endif
    bool spk = talks && muse_board->audio_init;
    if (s_speaker && spk == lv_obj_has_flag(s_speaker, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_set_flag(s_speaker, LV_OBJ_FLAG_HIDDEN, !spk);
    }
    /* Unpaired, a press only says "SET UP MUSE FIRST", so the mic goes too.
     * While a reply's layout is up it decides; that's only ever paired. A
     * microphone without a speaker (mic_init) still talks. */
    bool mic = talks && (muse_board->audio_init || muse_board->mic_init);
    if (s_mic_icon && !muse_board->rim_controls && s_answer < 0 && mic == lv_obj_has_flag(s_mic_icon, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_set_flag(s_mic_icon, LV_OBJ_FLAG_HIDDEN, !mic);
    }

    if (s_home) {
        muse_home_state_t hs = {
            .paired = paired,
            .token = muse_link_token_stored(),
            .talks = mic,
            .on_show = (!s_tv || lv_obj_get_scroll_x(s_tv) == lv_obj_get_x(s_face)) &&
                       !muse_passcode_ui_covering() && !muse_options_ui_open() &&
#if CONFIG_MUSE_APP_VIEW
                       !muse_app_view_is_open() &&
#endif
                       !(s_image_dsc.data && !image_held_off()),
            .name = b.name,
        };
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
        static const char *const HOME_LINK[] = {
            [MG_LINK_NEVER] = "Open Muse app",
            [MG_LINK_DISCONNECTED] = "Disconnected",
            [MG_LINK_CONNECTING] = "Connecting",
            [MG_LINK_SESSION] = "App connected",
            [MG_LINK_READY] = NULL,
        };
        hs.link = HOME_LINK[link];
#else
        hs.link = w.state == MUSE_WIFI_CONNECTED ? (paired ? NULL : "Set up Muse") : s_idle_name;
#endif
#if LV_USE_SNAPSHOT
        if (!paired && s_bench_demo) hs.name = "MuseGadget-DEMO";
#endif
        muse_home_tick(&hs);
    }
}

/* One area for the whole meter before its segments change: LVGL won't join
 * squares with gaps between them, and each area it keeps costs a walk of the
 * widget tree. The segments' own areas then fall inside this one. */
static void invalidate_meter(void)
{
    lv_area_t a, last;
    lv_obj_get_coords(s_meter[0], &a);
    lv_obj_get_coords(s_meter[METER_SEGS - 1], &last);
    a.x2 = last.x2;
    lv_obj_invalidate_area(lv_obj_get_parent(s_meter[0]), &a);
}

static void set_meter_visible(bool visible)
{
    if (s_small || s_home || visible == s_meter_visible) {
        return;
    }
    invalidate_meter();
    for (int i = 0; i < METER_SEGS; i++) {
        if (visible) {
            lv_obj_remove_flag(s_meter[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_meter[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    s_meter_visible = visible;
    s_shown_lit = -1;
}

static void update_power(float now)
{
    if (now < s_next_power_update) {
        return;
    }
    s_next_power_update = now + 1.0f;

    muse_power_t p = muse_state_power();
    char buf[32];
    if (p.battery_pct < 0) {
        strlcpy(buf, p.usb ? (s_small ? "USB" : muse_lang_status("USB power")) : "", sizeof(buf));
    } else if (s_small) {
        snprintf(buf, sizeof(buf), "%s%d%%", p.charging ? "+" : "", p.battery_pct);
    } else if (p.charging) {
        snprintf(buf, sizeof(buf), muse_lang_status("Charging %d%%"), p.battery_pct);
    } else {
        snprintf(buf, sizeof(buf), muse_lang_status("Battery %d%%"), p.battery_pct);
    }
    if (strcmp(buf, lv_label_get_text(s_power_lbl)) != 0) {
        lv_obj_set_style_text_font(s_power_lbl, muse_lang_label_font(buf, &lv_font_unscii_8), 0);
        lv_label_set_text(s_power_lbl, buf);
    }
}

/* An avatar without a working pose keeps THINKING's accent. */
__attribute__((weak)) uint32_t muse_pixel_working_accent(void)
{
    return 0;
}

#if CONFIG_MUSE_SMALL_FULL_REPLY
/* While Muse thinks or answers, the caption takes the screen and Muse steps
 * aside; otherwise it's the usual two-line band over the bottom of the face. */
static void set_full_reply(bool on)
{
    if (on == s_full_reply) {
        return;
    }
    s_full_reply = on;
    lv_obj_set_flag(s_canvas, LV_OBJ_FLAG_HIDDEN, on);
    if (on) {
        lv_obj_set_size(s_caption_lbl, s_w, s_full_reply_h);
        lv_obj_set_style_pad_hor(s_caption_lbl, 3, 0);
        lv_obj_set_style_bg_opa(s_caption_lbl, LV_OPA_COVER, 0);
        lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_align(s_caption_lbl, LV_ALIGN_TOP_MID, 0, FULL_REPLY_TOP);
        set_full_font();
    } else {
        lv_obj_set_size(s_caption_lbl, SMALL_BAND_W, caption_band_h());
        lv_obj_set_style_bg_opa(s_caption_lbl, LV_OPA_70, 0);
        lv_label_set_long_mode(s_caption_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(s_caption_lbl, LV_ALIGN_BOTTOM_MID, 0, SMALL_BAND_Y);
#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
        set_caption_font(lv_label_get_text(s_caption_lbl));   /* the band's font, padding, height and long mode */
#else
        lv_obj_set_style_text_font(s_caption_lbl, &lv_font_unscii_8, 0);
        lv_obj_set_style_pad_hor(s_caption_lbl, 0, 0);
#endif
    }
}
#endif

static void update_status(muse_mode_t mode, float now)
{
    uint32_t accent = muse_pixel_accent(mode);
    const char *name = mode == MUSE_MODE_IDLE ? s_idle_name : MODE_NAMES[mode];
    if (mode == MUSE_MODE_THINKING && muse_voice_call_view() == MUSE_VOICE_VIEW_WORKING) {
        name = "Working";   /* sentence case, as MODE_NAMES */
        uint32_t working = muse_pixel_working_accent();
        if (working) accent = working;   /* the ring and label match the working avatar */
    }
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH_FAMILY && CONFIG_MUSE_REALTIME_VOICE
    const char *call_name = muse_voice_call_label();
    const char *hint = muse_voice_call_hint();
    if (call_name) name = call_name;
    if (s_talk_hint_lbl) {
        /* Hidden over the settings rows, as the rim icons are, and once the
         * call is ending (an empty hint). */
        s_call_hint_on = hint && hint[0] && !(s_tv && lv_tileview_get_tile_active(s_tv) == s_settings);
        if (s_call_hint_on && strcmp(lv_label_get_text(s_talk_hint_lbl), hint)) {
            lv_label_set_text(s_talk_hint_lbl, hint);
            s_call_hint_fits[0] = false;   /* placed again for its new lines (show_call_hints) */
        }
        show_call_hints();
    }
#endif
    /* Muse's own status in place of Ready while no turn (or call) runs, so a
     * request from the phone or a scheduled task shows here too: the
     * server's label when it sent one, in the owner's language. */
    bool presence_changed = muse_state_presence(&s_presence, s_presence_text, sizeof(s_presence_text), &s_presence_version);
    muse_presence_t presence = mode == MUSE_MODE_IDLE && name == MODE_NAMES[MUSE_MODE_IDLE]
                                   ? s_presence : MUSE_PRESENCE_UNKNOWN;
    if (presence == MUSE_PRESENCE_BUSY) {
        name = "Working";
        uint32_t working = muse_pixel_working_accent();
        accent = working ? working : muse_pixel_accent(MUSE_MODE_THINKING);
    } else if (presence == MUSE_PRESENCE_APPROVAL) {
        name = "Needs approval";
        accent = COLOR_APPROVAL;
    } else if (presence == MUSE_PRESENCE_NO_CREDITS) {
        name = "Out of credits";
        accent = COLOR_NO_CREDITS;
    }
    bool server_text = presence > MUSE_PRESENCE_IDLE && presence != MUSE_PRESENCE_BUSY && s_presence_text[0];
    if (server_text) name = s_presence_text;

    if (name != s_shown_name || (server_text && s_presence_version != s_shown_presence_version)) {
        const char *shown = server_text ? name : muse_lang_status(name);   /* the server's is translated already */
        /* The state in the UI font (Montserrat 20), the compact layout in its 8 px cell. */
        const lv_font_t *font = muse_lang_label_font(shown, s_small ? &lv_font_unscii_8 : &lv_font_montserrat_20);
        lv_obj_set_style_text_font(s_state_lbl, font, 0);
        static bool s_label_cut;   /* sized for a server label: one line, cut with dots */
        if ((server_text || s_label_cut) && !muse_board->rim_controls) {
            /* The server's label can be long: one line inside the ring (the
             * screen's width on a compact one), cut with dots, as tall as
             * this label's font, which follows its script. The round
             * StopWatch's label is cut to its safe chord already. */
            int line = lv_font_get_line_height(font), w = s_small ? s_w : s_w * 3 / 5;
            if (server_text && muse_board->round) {
                /* No wider than the circle where the line sits (a compact
                 * round face's label is near the top). */
                lv_area_t at;
                lv_obj_get_coords(s_state_lbl, &at);
                int r = (s_w < s_h ? s_w : s_h) / 2, d = s_h / 2 - (at.y1 + line / 2);
                int chord = d > -r && d < r ? 2 * (int)sqrtf((float)(r * r - d * d)) : 0;
                w = chord < w ? chord : w;
            }
            lv_label_set_long_mode(s_state_lbl, server_text ? LV_LABEL_LONG_MODE_DOTS : LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_size(s_state_lbl, server_text ? w : LV_SIZE_CONTENT, server_text ? line : LV_SIZE_CONTENT);
            lv_obj_set_style_text_align(s_state_lbl, LV_TEXT_ALIGN_CENTER, 0);
            s_label_cut = server_text;
        }
        if (s_small) {
            /* The compact cell's 1 px letter gap, unless it would make the
             * label wider than the screen ("Can't reach Muse" on 135 px). */
            lv_point_t sz;
            lv_text_get_size(&sz, shown, font, 1, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            lv_obj_set_style_text_letter_space(s_state_lbl, sz.x <= s_w ? 1 : 0, 0);
        }
        lv_label_set_text(s_state_lbl, shown);
        s_shown_name = name;
        s_shown_presence_version = s_presence_version;
    }
    if ((int)mode != s_shown_state || accent != s_shown_status_accent) {
        muse_theme_set_style_text_color(s_state_lbl, lv_color_hex(accent), 0);
        if (s_ring) {
            muse_theme_set_style_arc_color(s_ring, lv_color_hex(accent), LV_PART_INDICATOR);
        } else if (s_bar) {
            muse_theme_set_style_bg_color(s_bar, lv_color_hex(accent), 0);
        }
        set_mic_color(mode == MUSE_MODE_LISTENING ? accent : COLOR_DIM);   /* legacy face icon */
        s_shown_state = (int)mode;
        s_shown_status_accent = accent;
        s_shown_lit = -1;
    }

    /* Ring: phase progress while listening/speaking, a spinner while thinking
     * or while Muse is busy, and all of it while it waits for an approval. */
    bool spin = mode == MUSE_MODE_THINKING || (presence == MUSE_PRESENCE_BUSY && !muse_board->epaper);
    int ring = 0;
    if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
        ring = (int)(muse_state_progress() * RING_RANGE);
    } else if (spin) {
        ring = RING_RANGE / 6;
    } else if (presence == MUSE_PRESENCE_APPROVAL) {
        ring = RING_RANGE;
    }
    if (s_ring && spin) {
        /* Move the indicator rather than rotate the arc: a rotation redraws
         * the whole ring, and with it the whole screen. */
        int start = (int)(now * 300.0f) % 360;
        lv_arc_set_angles(s_ring, start, start + ring * 360 / RING_RANGE);
        s_ring_value = -1;
    } else if (s_ring) {
        if (s_ring_value < 0) {
            lv_arc_set_bg_start_angle(s_ring, 0);   /* unchanged, but puts the value's angles back */
        }
        if (ring != s_ring_value) {
            lv_arc_set_value(s_ring, ring);
            s_ring_value = ring;
        }
    } else if (s_bar) {
        /* Bar along the bottom edge; a sliding segment while thinking. */
        int x = spin ? (int)(now * s_w) % s_w : 0;
        int w = ring * s_w / RING_RANGE;
        if (ring != s_ring_value || x) {
            lv_obj_set_width(s_bar, w);
            lv_obj_align(s_bar, LV_ALIGN_BOTTOM_LEFT, x, 0);
            s_ring_value = ring;
        }
    }

    /* The mic's meter; a reply's page has the room while answering. */
    bool meter = mode == MUSE_MODE_LISTENING;
    set_meter_visible(meter);
    if (meter && !s_small && !s_home) {
        int lit = (int)lroundf(s_level * METER_SEGS);
        if (lit != s_shown_lit || accent != s_shown_accent) {
            invalidate_meter();
            for (int i = 0; i < METER_SEGS; i++) {
                /* Outer segments light last, like a centred VU. */
                int rank = abs(2 * i - (METER_SEGS - 1)) / 2;
                bool on = rank < (lit + 1) / 2;
                muse_theme_set_style_bg_color(s_meter[i], lv_color_hex(on ? accent : COLOR_METER_OFF), 0);
            }
            s_shown_lit = lit;
            s_shown_accent = accent;
        }
    }

    MUSE_CAPTION_BSS static char caption[MUSE_CAPTION_MAX];
    bool fresh = muse_state_caption(caption, sizeof(caption), &s_caption_version);
    const char *shown = caption;
    int answer = -1;
    bool relaid = false;   /* the read page moved under the reply showing */
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    /* The review page has its own buffer, so the live caption is still there to
     * go back to when review ends, including any that arrived meanwhile. */
    static char review[MUSE_CAPTION_MAX];
    static muse_review_view_t view;
    bool reviewing = muse_review_active();
#endif
    if (s_reply_lbl) {
        /* The speaker picks the layout, even mid-reply: the voice task pages to fit. */
        int layout = muse_board->audio_init && muse_settings_speaker_on() ? ANSWER_HEARD : ANSWER_READ;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
        if (reviewing) layout = ANSWER_READ;
#endif
        if (muse_settings_text_size() != s_read_size) {
            layout_read(muse_settings_text_size());
            if (s_page_for == ANSWER_READ) {
                s_page_for = -1;   /* its pages wrap again for the new size */
            }
            relaid = s_answer == ANSWER_READ;   /* set_answer() puts the label in its new place */
        }
        if (layout != s_page_for) {
            s_page_for = layout;
            muse_chat_set_caption_px(s_answers[layout].w, reply_glyph_px);
            muse_state_set_page(MUSE_CAPTION_MAX * 2 / 3 / s_answers[layout].lines - 1,
                                s_answers[layout].lines);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
            view.stale = true;   /* a page wrapped for the old layout is wrapped again */
#endif
        }
        if ((mode == MUSE_MODE_THINKING || mode == MUSE_MODE_SPEAKING) && !muse_passcode_ui_locked_face()) {
            answer = layout;   /* no reply text on the locked face */
        }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
        bool review_changed;
        reviewing = muse_review_frame(&view, review, sizeof(review), &review_changed);
        if (reviewing) {
            answer = ANSWER_READ;
            shown = review;
        }
        if (review_changed) {
            fresh = true;
            if (reviewing) {
                char position[24];
                snprintf(position, sizeof(position), "%d / %d", view.page, view.pages);
                lv_label_set_text(s_review_position, position);
            }
            lv_obj_set_flag(s_review_position, LV_OBJ_FLAG_HIDDEN, !reviewing);
        }
#endif
    }
    if (answer != s_answer || relaid) {
        set_answer(answer);
        fresh = true;   /* the caption moves between labels */
    }
    /* Activity is a caption below Muse, rather than a long header above it.
     * It covers only what was on the line when it began (the stored reply
     * caption, which returns when Muse finishes or the subscription
     * disconnects); anything written while it shows - a board's own warning,
     * a hint, a reply, review - takes the line at once. */
    static bool was_activity;
    static bool s_covering;             /* activity covers (or covered) the line this busy phase */
    static uint32_t s_covered_writes;   /* the caption write count it covers (a repeated write is news) */
    bool busy_line = presence == MUSE_PRESENCE_BUSY && !s_home && answer < 0 &&
                     !muse_passcode_ui_locked_face() && !muse_state_hint_pending() &&
                     !muse_state_caption_is_owned();
    if (!busy_line) {
        s_covering = false;
    } else if (!s_covering) {
        s_covering = true;
        s_covered_writes = muse_state_caption_writes();
    }
    bool activity = busy_line && (!caption[0] || muse_state_caption_writes() == s_covered_writes);
    if (activity) shown = s_presence_text[0] ? s_presence_text : muse_lang_status("Working");
    if (activity != was_activity || (activity && presence_changed)) fresh = true;
    was_activity = activity;
    if (shown == caption && caption[0] && !muse_options_ui_open() && !muse_passcode_ui_covering()) {
        muse_state_caption_shown();   /* the line is the caption's (on either label): a pending hint's stay runs */
    }
    if (fresh) {
        lv_obj_t *lbl = answer >= 0 ? s_reply_lbl : s_caption_lbl;
        muse_theme_set_style_text_color(lbl, lv_color_hex(activity ? accent : COLOR_CAPTION), 0);
        if (answer >= 0) lv_obj_set_style_text_font(lbl, s_answers[answer].font, 0);
#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_LATIN_FONT
        if (s_long) {
            lv_obj_set_style_text_font(s_caption_lbl, long_caption_font(shown), 0);
        } else if (s_small) {
            set_caption_font(shown);
        }
        if (lbl == s_caption_lbl ? !s_small : !s_answers[answer].own_font) {
            lv_obj_set_style_text_font(lbl, caption_font_for(shown), 0);
        }
#endif
        if (lbl == s_caption_lbl && shown == caption) {
            muse_text_sentence_case(caption);   /* captions in sentence case; a reply's own text stays as written */
        }
        if (answer >= 0 && muse_voice_in_call()) {
            shown = live_caption_tail(shown, &s_answers[answer], lv_obj_get_style_text_font(lbl, 0));
        }
        lv_label_set_text(lbl, shown);
        if (answer == ANSWER_READ) {
            const answer_layout_t *l = &s_answers[answer];
            lv_point_t size;
            const lv_font_t *font = lv_obj_get_style_text_font(lbl, 0);
            lv_text_get_size(&size, shown, font, 0, CAPTION_LINE_SPACE,
                             l->w / l->scale, LV_TEXT_FLAG_NONE);
            int height = size.y < l->h / l->scale ? size.y : l->h / l->scale;
            if (height < 1) height = 1;
            lv_obj_set_height(lbl, height);
            lv_obj_set_style_transform_pivot_y(lbl, height / 2, 0);
            lv_obj_align(lbl, LV_ALIGN_CENTER, 0, l->top + l->h / 2);
        }
#if CONFIG_MUSE_SMALL_FULL_REPLY
        if (s_full_reply) {
            set_full_font();
        }
#endif
        if (s_long && s_muse_up != (shown[0] != '\0')) {
            s_muse_up = shown[0] != '\0';
            move_muse(s_canvas_px, s_muse_up ? LONG_MUSE_TOP + s_canvas_px / 2 - s_h / 2 : s_big_y);
        }
        /* The home shows captions in its state line (muse_home.c). */
        lv_obj_set_flag(lbl, LV_OBJ_FLAG_HIDDEN, !shown[0] || (s_home && lbl == s_caption_lbl));
        if (s_reply_lbl) {
            lv_obj_add_flag(answer >= 0 ? s_caption_lbl : s_reply_lbl, LV_OBJ_FLAG_HIDDEN);
        }
#if CONFIG_MUSE_SMALL_FULL_REPLY
        s_caption_shown = shown[0] != '\0';
#endif
    }
#if CONFIG_MUSE_SMALL_FULL_REPLY
    if (s_small && !s_long) {
        apply_text_size();
        set_full_reply(s_caption_shown && (mode == MUSE_MODE_THINKING || mode == MUSE_MODE_SPEAKING));
    }
#endif
    update_power(now);
}

static volatile bool s_snapshot;

/* muse_ui_run_in_lvgl: one function and its argument waiting for the LVGL
 * task. 0 free, 1 being written, 2 ready (any task may post; the frame tick
 * takes it). */
static atomic_int s_run_state;
static void (*s_run_fn)(const char *arg);
static char s_run_arg[48];

bool muse_ui_run_in_lvgl(void (*fn)(const char *arg), const char *arg)
{
    int expect = 0;
    if (!fn || strlen(arg) >= sizeof(s_run_arg) || !atomic_compare_exchange_strong(&s_run_state, &expect, 1)) {
        return false;
    }
    strcpy(s_run_arg, arg);
    s_run_fn = fn;
    atomic_store(&s_run_state, 2);
    return true;
}

static void run_posted(void)
{
    if (atomic_load(&s_run_state) != 2) {
        return;
    }
    char arg[sizeof(s_run_arg)];
    void (*fn)(const char *) = s_run_fn;
    strcpy(arg, s_run_arg);
    atomic_store(&s_run_state, 0);
    fn(arg);
}
bool muse_ui_update_prompt_shown(void)
{
    return atomic_load(&s_ask_shown);
}

bool muse_ui_card_shown(void)
{
    return atomic_load(&s_card_shown);
}

#if CONFIG_MUSE_WIFI_PORTAL
bool muse_ui_touch_confirms(uint32_t *up_seq)
{
    /* As on_pair_ok's touch-down: a finger's counts from where it was last read lifted, a bench press (only where
     * injected touches confirm) from the showing now once the touch has been read under it. */
    *up_seq = touch_real() ? muse_input_touch_press_seq() : muse_input_touch_now();
    return touch_confirms();
}

bool muse_ui_settings_prompt_covered(void)
{
    /* As the setup prompt's (update_chrome): the screen dark, the video view, a subtitle band, or a card over it. */
    bool covered = muse_state_asleep() || atomic_load(&s_card_shown);
#if CONFIG_MUSE_VIDEO
    covered |= muse_video_is_open();
#endif
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    covered |= muse_subs_band_drawn();
#endif
    return covered;
}

/* A Settings page's prompt (muse_ui_settings_prompt_ask): the setup prompt's frame rule (on_prompt_frame), on a frame
 * of the whole screen, kept apart here after the last assert so builds without it compile this file as before. */
static prompt_frame_t s_settings_frame;
static uint32_t s_settings_faults, s_settings_scans;
static void (*s_settings_shown)(uint32_t seq);

void muse_ui_settings_prompt_ask(void (*shown)(uint32_t seq))
{
    s_settings_shown = shown;
    s_settings_frame = shown ? PROMPT_FRAME_ASKED : PROMPT_FRAME_NONE;
    s_settings_faults = muse_display_faults();
    if (shown) {
        lv_obj_invalidate(lv_screen_active());   /* a frame with the prompt in it */
    }
}

static void on_settings_prompt_frame(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RENDER_READY && s_settings_frame == PROMPT_FRAME_ASKED) {
        s_settings_frame = PROMPT_FRAME_SENT;
        (void)muse_display_scans(&s_settings_scans);
    } else if (code == LV_EVENT_REFR_READY && s_settings_frame == PROMPT_FRAME_SENT) {
        s_settings_frame = PROMPT_FRAME_SENDING_NEXT;
        lv_obj_invalidate(lv_screen_active());   /* the next refresh, which draws only once the panel has the last */
    } else if (code == LV_EVENT_FLUSH_WAIT_FINISH && s_settings_frame == PROMPT_FRAME_SENDING_NEXT) {
        s_settings_frame = PROMPT_FRAME_ON_PANEL;
    } else if (code == LV_EVENT_REFR_READY && s_settings_frame == PROMPT_FRAME_ON_PANEL) {
        if (muse_display_faults() != s_settings_faults) {
            muse_ui_settings_prompt_ask(s_settings_shown);   /* a transfer was given up: maybe not on the panel */
            return;
        }
        uint32_t scans;
        if (muse_display_scans(&scans) && scans - s_settings_scans < 2) {
            lv_obj_invalidate(lv_screen_active());   /* a scanned frame buffer: not yet a whole scan since */
            return;
        }
        void (*shown)(uint32_t) = s_settings_shown;
        s_settings_frame = PROMPT_FRAME_NONE;
        s_settings_shown = NULL;
        if (shown && !muse_ui_settings_prompt_covered()) {
            /* On the panel: a showing counted with the setup prompt's, the keys and the touch read under it (that
             * prompt, if one waits under a card, keeps its own arming). */
            shown(muse_link_showing_add());
        }
    }
}
#endif

#if LV_USE_SNAPSHOT
static volatile int s_bench_page = -1;
void muse_ui_bench_page(bool settings)
{
    s_bench_page = settings ? 1 : 0;   /* applied in the LVGL task */
}
#endif

/* Streams the screen over the USB cable as base64 RGB565 (bench testing; needs
 * LV_USE_SNAPSHOT, which devices/sdkconfig.muse-bench turns on). */
static void send_snapshot(void)
{
#if LV_USE_SNAPSHOT
    lv_draw_buf_t *buf = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
    if (!buf) {
        return;
    }
    enum { RAW = 144 };   /* lines must fit the driver's 256-byte TX ring */
    char hdr[48];
    int n = snprintf(hdr, sizeof(hdr), "\nSNAP BEGIN %d %d %d\n", (int)buf->header.w, (int)buf->header.h, RAW);
    if (!muse_console_write(hdr, n)) {
        goto done;
    }
    static unsigned char b64[4 * RAW / 3 + 4];
    for (uint32_t y = 0; y < buf->header.h; y++) {
        const unsigned char *p = buf->data + y * buf->header.stride;
        size_t left = buf->header.w * 2;
        while (left) {
            size_t chunk = left > RAW ? RAW : left, olen;
            mbedtls_base64_encode(b64, sizeof(b64), &olen, p, chunk);
            b64[olen++] = '\n';
            if (!muse_console_write(b64, olen)) {
                goto done;
            }
            p += chunk;
            left -= chunk;
        }
    }
    muse_console_write("SNAP END\n", 9);
done:
    lv_draw_buf_destroy(buf);
#else
    muse_console_write("\nSNAP OFF\n", 10);   /* so snap.py can say why */
#endif
}

void muse_ui_request_snapshot(void)
{
    s_snapshot = true;
}

/* A legacy custom C renderer can keep its original four-function API. */
__attribute__((weak)) void muse_pixel_set_background(uint32_t rgb) {(void)rgb;}

void muse_ui_page_name(char *buf, size_t n)
{
    const char *pass = muse_passcode_ui_page_name();   /* the passcode screens: "keypad", "wait", "forgot", "locked" */
    if (pass) {
        snprintf(buf, n, "passcode/%s", pass);
    } else if (s_image_dsc.data) {
        strlcpy(buf, "image", n);
    } else if (!s_tv) {
        strlcpy(buf, muse_menu_is_open() ? "menu" : "face", n);
    } else if (s_status && lv_tileview_get_tile_active(s_tv) == s_status) {
        strlcpy(buf, "status", n);
#if CONFIG_MUSE_LATEST_REPLY
    } else if (lv_tileview_get_tile_active(s_tv) == muse_latest_reply_tile()) {
        strlcpy(buf, "latest_reply", n);
#endif
    } else if (lv_tileview_get_tile_active(s_tv) != s_settings) {
        strlcpy(buf, "face", n);
    } else if (muse_settings_ui_in_subpage()) {
        snprintf(buf, n, "settings/%s", muse_settings_ui_page_name());
    } else {
        strlcpy(buf, "settings", n);
    }
}

/* The passcode's rules, every frame, lit or dark: "After 5 min"
 * while dark, 5 minutes idle where the screen stays on (the timeout Never,
 * or Sleep when charged: Never holding it on USB). */
static void passcode_rules_tick(void)
{
    if (s_home) {
        bool stays_on = muse_input_charged_hold() || muse_settings_sleep_s() == 0;
        muse_passcode_tick((uint32_t)(muse_state_idle_secs() * 1000.0f), stays_on, passcode_busy());
    }
}

/* ...and its screens, every lit frame before anything is drawn. */
static void passcode_screens_tick(void)
{
    if (s_home) {
        muse_passcode_ui_tick(!s_tv || lv_tileview_get_tile_active(s_tv) == s_face);
    }
}

/* Drawn files are held off the locked face. */
static bool image_held_off(void)
{
    return muse_passcode_ui_locked_face();
}

/* Every speaker change the
 * gadget didn't make itself shows at once with the volume overlay its own
 * controls use, plus who made it. In a call, the call's controls (their
 * level bar, the source on their hint line); on the home layout, Speaker's
 * volume card with the source under the level; on the compact and keys-only
 * faces (no volume card), the caption line, as their speaker key's "Speaker
 * on" / "Speaker off". muse_app.c wakes a dark panel for it. LVGL task. */
static muse_vol_watch_t s_vol_watch;

static void volume_watch(void)
{
    muse_vol_by_t by_who;
    uint32_t changes = muse_settings_volume_changes(&by_who);   /* sets by_who: before it's passed */
    const char *by = muse_vol_watch(&s_vol_watch, changes, by_who);
    if (!by) {
        return;
    }
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    if (muse_call_volume_by(by)) {
        return;
    }
#endif
    /* The volume card isn't opened over a passcode screen or the locked face
     * (muse_home_volume_by says no there): the caption line says it. */
    if (s_home && !muse_passcode_ui_covering() && muse_home_volume_by(by)) {
        return;
    }
    if (muse_board->audio_init) {
        int v = muse_settings_speaker_on() ? muse_settings_volume() : 0;
        char caption[96];
        if (v) {
            snprintf(caption, sizeof(caption), muse_lang_message("%s: %d%%"), by, v);
        } else {
            snprintf(caption, sizeof(caption), muse_lang_message("%s: muted"), by);
        }
        /* A local notification takes the caption briefly, then research can resume. */
        muse_state_set_hint(caption);
        ESP_LOGI(TAG, "volume %d%% (%s): on the caption line", v, by);
    }
}

static void frame_tick_body(void)
{
#if CONFIG_MUSE_PIXEL_AVATAR
    muse_pixel_avatar_poll(); /* bounded retry; independent of cloud success */
#endif
#if CONFIG_MUSE_AVATAR_SYNC && CONFIG_MUSE_UI_THEME
    muse_avatar_theme_tick();
#endif
#if CONFIG_MUSE_UI_THEME
    if (muse_theme_lvgl_tick()) {
        muse_pixel_set_background(muse_theme_background());
        s_cells_valid = false;
        if (s_canvas) lv_obj_invalidate(s_canvas);
    }
#endif
    run_posted();   /* a bench press that reads LVGL's objects (muse_ui_run_in_lvgl) */
#if LV_USE_SNAPSHOT
    if (s_bench_page >= 0) {
        bool settings = s_bench_page != 0;
        s_bench_page = -1;
        if (s_tv) lv_tileview_set_tile(s_tv, settings ? s_settings : s_face, LV_ANIM_OFF);
    }
#endif
#if CONFIG_MUSE_LATEST_REPLY
    muse_latest_reply_tick();
#endif
    update_control_hints(muse_state_mode(NULL));
    if (s_snapshot) {
        s_snapshot = false;
        send_snapshot();
    }
    image_sync();
#if CONFIG_MUSE_BOARD_WXM_WG1200
    notify_sync();
#endif
    face_bg_sync();
    volume_hint_sync();
    s_avatar_up = false;   /* until this frame gets to drawing Muse */
    float mode_t;
    muse_mode_t mode = muse_state_mode(&mode_t);
    float now = (float)esp_timer_get_time() / 1e6f;

    if (mode != s_last_mode) {
        if (muse_voice_in_call()) s_level = 0;   /* do not smooth speaker energy into the mic meter */
        muse_perf_face();
        bool to_face = mode == MUSE_MODE_LISTENING;
#if CONFIG_MUSE_BOARD_WXM_WG1200
        /* A touchscreen turn has no listening: it starts by thinking. */
        to_face = to_face || (mode == MUSE_MODE_THINKING && s_last_mode == MUSE_MODE_IDLE);
#endif
        if (to_face) {
            image_hide_locked();
            muse_ui_show_face();
        }
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
        s_note_listening = mode == MUSE_MODE_LISTENING;
        update_tileview_swipe();
#endif
        s_last_mode = mode;
    }
    passcode_rules_tick();
    update_card_wake();
    if (update_sleep()) {
        ask_hidden();   /* dark: the update card isn't on show, and its presses don't count */
        return;
    }
#if CONFIG_MUSE_REPLY_NOTIFY
    {
        float flash = muse_state_flash_level();
        if (flash > 0) {
            lv_obj_set_style_bg_opa(s_flash, (lv_opa_t)(flash * 170), 0);
            lv_obj_remove_flag(s_flash, LV_OBJ_FLAG_HIDDEN);
        } else if (!lv_obj_has_flag(s_flash, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(s_flash, LV_OBJ_FLAG_HIDDEN);
        }
    }
#endif
    passcode_screens_tick();
    muse_home_bench_tick();   /* the "Bench" mark, over whatever LVGL shows (over video: muse_call.c) */
    volume_watch();   /* before video, so a call's video shows it too */
#if CONFIG_MUSE_VIDEO
    if (muse_video_tick()) {
        muse_menu_close();
        ask_hidden();   /* the update card under it isn't on show: its presses don't count */
        prompt_hidden();   /* nor is a setup prompt: disarmed, it arms again once back on show */
        return;   /* video covers everything */
    }
#endif
#if CONFIG_MUSE_APP_VIEW
    if (muse_app_view_tick()) {
        muse_menu_close();
        update_chrome(now);   /* the pairing card stays above the app */
        return;   /* an app covers everything else */
    }
#endif
    update_chrome(now);
    sync_card();   /* a keypad opened since: a touch held from before it presses nothing on it */
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    muse_call_tick();
    muse_subs_tick();   /* a Live call's subtitles without video */
#endif
    if (muse_menu_tick(now)) {
        image_hide_locked();
        return;   /* the menu covers the face */
    }
    if (s_image_dsc.data && !image_held_off()) {
        return;   /* the image covers the face */
    }
    if (s_tv && lv_obj_get_scroll_x(s_tv) != lv_obj_get_x(s_face)) {
        /* Off screen, or sliding to or from settings: hold still so the
         * slide gets the whole frame time. */
        return;
    }

    /* Fast attack, slow release keeps the mouth and meter lively but readable. */
    float level = muse_state_level();
    /* The voice task can switch sources after this frame read its mode. */
    if (muse_voice_in_call() &&
        ((mode == MUSE_MODE_LISTENING) != (muse_voice_call_view() == MUSE_VOICE_VIEW_LISTENING))) level = 0;
    s_level += (level - s_level) * (level > s_level ? 0.6f : 0.2f);

    if (face_bg_up()) {
        /* The avatar face: no Pixel Muse to draw, so the turn shows
         * on the turn dot (s_avatar_up stays false). */
        update_status(mode, now);
        return;
    }
    s_avatar_up = true;
    muse_pose_t pose = {
        /* A pending reply keeps its green progress ring, but isn't speech. */
        .mode = mode == MUSE_MODE_SPEAKING && muse_voice_reply_waiting() ? MUSE_MODE_IDLE : mode,
        .t = now,
        .mode_t = mode_t,
        .level = s_level,
        .happy = muse_state_happiness(),
        .working = muse_voice_call_view() == MUSE_VOICE_VIEW_WORKING ? 1.0f : 0,
    };
    bool render_builtin = true;
#if MUSE_RING_BACKDROP
    bool behind = false;
#endif
#if CONFIG_MUSE_PIXEL_AVATAR
    bool pixel_drawn=false;
    const muse_pixel_avatar_t *pixel=muse_pixel_avatar_acquire();
    if(pixel) {
        uint32_t pixel_now=(uint32_t)(esp_timer_get_time()/1000);
        uint32_t happy_seq=muse_state_happy_seq();
        if(happy_seq!=s_pixel_happy_seq || pose.happy>s_pixel_last_happy+0.1f) {
            s_pixel_happy_seq=happy_seq;s_pixel_reaction_start_ms=pixel_now;
        }
        s_pixel_last_happy=pose.happy;
        if(s_pixel_mode_plus1!=(uint8_t)pose.mode+1) {s_pixel_mode_plus1=(uint8_t)pose.mode+1;s_pixel_mode_since_ms=pixel_now;}
        uint32_t mode_ms=(uint32_t)(pose.mode_t<0?0:(uint64_t)(pose.mode_t*1000.0f));
        if(mode_ms>pixel_now-s_pixel_mode_since_ms)mode_ms=pixel_now-s_pixel_mode_since_ms;
        muse_pixel_pose_t p={
            .time_ms=pixel_now,
            .happy=(uint16_t)(pose.happy<0?0:pose.happy>1?1000:pose.happy*1000),
            .level=(uint16_t)(pose.level<0?0:pose.level>1?1000:pose.level*1000),
            .mode=(uint8_t)pose.mode,
            .working=pose.working>0,
            .reply_has_audio=muse_voice_in_call(),
            .tap=pose.happy>0.01f && pixel_now-s_pixel_reaction_start_ms<850,
            .mode_ms=mode_ms,   /* a clip that resumes after a gap (speaking) starts again, not at its end */
            .reaction_ms=pixel_now-s_pixel_reaction_start_ms,
            .reaction_seq=happy_seq,
        };
        bool animation_changed=false;
        if(pixel->pack.format==2) {
            if(!s_pixel_visible)s_pixel_playback.initialized=false;
            animation_changed=muse_pixel_playback_update(&pixel->pack,pixel->revision,&p,pixel_now,&s_pixel_playback);
            p.action=s_pixel_playback.action;p.frame=s_pixel_playback.frame;
        } else {
            s_pixel_playback.initialized=false;
        }
        muse_pixel_geometry_t g;
        if(muse_pixel_geometry(&pixel->pack,s_muse_src.header.w,&p,&g)) {
            if(animation_changed || !s_pixel_visible || pixel->revision!=s_pixel_revision ||
               g.width!=s_pixel_geometry.width || g.height!=s_pixel_geometry.height ||
               g.left!=s_pixel_geometry.left || g.top!=s_pixel_geometry.top ||
               g.tint!=s_pixel_geometry.tint || g.tint_amount!=s_pixel_geometry.tint_amount) {
                s_pixel_pose=p;s_pixel_geometry=g;s_pixel_revision=pixel->revision;
                lv_obj_invalidate(s_canvas);
            }
            s_pixel_visible=true;pixel_drawn=true;render_builtin=false;
        }
        muse_pixel_avatar_release(pixel);
    } else if(s_pixel_visible) {
        s_pixel_visible=false;s_pixel_playback.initialized=false;s_cells_valid=false;lv_obj_invalidate(s_canvas);
#if CONFIG_MUSE_AVATAR_SYNC
        s_avatar_visible=false;
#endif
    }
    if(!pixel_drawn) {
#endif
#if CONFIG_MUSE_AVATAR_SYNC
#if CONFIG_MUSE_AVATAR_ANIMATIONS
    muse_avatar_motion_tick(&pose);
    const muse_avatar_image_t *personal = muse_avatar_motion_acquire();
    if (!personal) personal = muse_avatar_acquire();
#else
    const muse_avatar_image_t *personal = muse_avatar_acquire();
#endif
    if (personal) {
#if CONFIG_MUSE_AVATAR_ANIMATIONS
        /* End the procedural speaking state when personal idle resumes, so
         * the next fallback turn starts its normal mouth/hand controller. */
        if (!s_avatar_visible) muse_pixel_render(&pose);
        if (personal->release) muse_avatar_motion_seen(personal->revision);
#endif
        uint32_t happy_seq=muse_state_happy_seq();
        if(pose.happy>s_avatar_last_happy+0.1f || (happy_seq!=s_avatar_happy_seq && pose.happy>0))s_avatar_reaction_start=now;
        s_avatar_happy_seq=happy_seq;
        s_avatar_last_happy=pose.happy;
        float age=now-s_avatar_reaction_start,bounce=0;
        if(age>=0 && age<0.85f)bounce=fabsf(sinf(age*7.3919827f))*(1.0f-age/0.85f);
        int voice=pose.mode==MUSE_MODE_SPEAKING?(int)(pose.level*15):0;
        muse_avatar_filter_t filter=MUSE_AVATAR_BILINEAR;
        bool video_frame=false;
#if CONFIG_MUSE_AVATAR_ANIMATIONS
        if(personal->release) {filter=MUSE_AVATAR_FAST_SMOOTH;video_frame=true;}
#endif
        int breath=!video_frame && pose.mode==MUSE_MODE_IDLE?(int)((sinf(now*1.9634954f)+1.0f)*6):0;
        muse_avatar_transform_t transform={1000-(int)(bounce*30)-voice,1000-(int)(bounce*100)-voice-breath,-(int)(bounce*5),filter};
        if(transform.zoom_y<900)transform.zoom_y=900;
        if (!s_avatar_visible || personal->revision != s_avatar_revision ||
            s_canvas_px*transform.zoom_x/1000!=s_canvas_px*s_avatar_transform.zoom_x/1000 ||
            s_canvas_px*transform.zoom_y/1000!=s_canvas_px*s_avatar_transform.zoom_y/1000 ||
            transform.offset_y!=s_avatar_transform.offset_y || transform.filter!=s_avatar_transform.filter) {
            s_avatar_transform=transform;
            s_avatar_revision = personal->revision;
            lv_obj_invalidate(s_canvas);
        }
#if MUSE_RING_BACKDROP
        behind = ring_behind_avatar(personal);
#endif
        s_avatar_visible = true;
        render_builtin = false;
        muse_avatar_release(personal);
    } else if (s_avatar_visible) {
        s_avatar_visible = false;
        s_cells_valid = false;
        lv_obj_invalidate(s_canvas);
    }
#endif
#if CONFIG_MUSE_PIXEL_AVATAR
    }
#endif
#if MUSE_RING_BACKDROP
    if (s_ring && behind != (lv_obj_get_index(s_ring) < lv_obj_get_index(s_canvas))) {
        /* Swap only these two siblings. Controls stay above both. */
        lv_obj_swap(s_ring, s_canvas);
    }
#endif
    if (render_builtin && (!muse_board->epaper || mode != s_last_epaper_pose)) {
        muse_pixel_render(&pose);
        invalidate_muse();
        s_last_epaper_pose = mode;
    }

    update_status(mode, now);
}

#define MODE_WATCH_MS 15   /* how soon the face answers a mode change: about one refresh */

static lv_timer_t *s_frame_timer;

/* The face's frame tick runs every frame_ms; a mode change (a talk press
 * starting to listen) shouldn't wait up to a whole frame for it. */
static void mode_watch(lv_timer_t *timer)
{
    (void)timer;
    if (muse_state_mode(NULL) != s_last_mode) {
        lv_timer_ready(s_frame_timer);
    }
    mic_ring_sync();
    turn_dot_sync();   /* within a refresh of the change, like the ring */
}

static void frame_tick(lv_timer_t *timer)
{
    (void)timer;
#if CONFIG_MUSE_PERF
    int64_t t0 = esp_timer_get_time();
    frame_tick_body();
    turn_dot_sync();
    muse_perf_ui_tick(esp_timer_get_time() - t0);
#else
    frame_tick_body();
    turn_dot_sync();
#endif
}

/* Every picture here is pixels this firmware decoded (the face, display.draw_file and draw_url, the camera, an
 * app's images and canvases), never a file for LVGL. LVGL's own PNG and JPEG decoders (LV_USE_LODEPNG, which the
 * apps overlay turns on for decode_png in muse_apps_ui.c, and LV_USE_TJPGD) take any image whose data starts with
 * a PNG or JPEG signature for a file, whatever its colour format says, and decode those bytes unchecked: a picture
 * whose first pixels spell one would be decoded as a file. Taken out once LVGL is up, before anything is drawn. */
static void lvgl_file_decoders_out(void)
{
    lv_image_decoder_t *d = lv_image_decoder_get_next(NULL);
    while (d) {
        lv_image_decoder_t *next = lv_image_decoder_get_next(d);
        if (d->name && (!strcmp(d->name, "LODEPNG") || !strcmp(d->name, "TJPGD"))) {
            ESP_LOGI(TAG, "LVGL's %s decoder is off: pictures are pixels, never files", d->name);
            lv_image_decoder_delete(d);
        }
        d = next;
    }
}

esp_err_t muse_ui_start(void)
{
    muse_link_set_prompt_ui();   /* the pairing card draws Link's prompt: each one arms once a frame shows it */
    muse_input_set_arm_touch_read(arm_touch_read);
    s_w = muse_board->width;
    s_h = muse_board->height;
    /* The full layout assumes room for the 466 px board's header and bottom
     * captions. Short landscape panels (BOX-3, and 480x320, where the full
     * layout's status line would sit above the screen) need the compact
     * layout too, as does anything narrower than its fixed 256 px captions. */
    bool short_landscape = s_w > s_h && s_h <= 320;
    s_small = s_h < 200 || s_w < 200 || short_landscape || s_w < 300;
    s_tall = s_small && s_h >= s_w + 64;
    s_long = s_tall && s_h >= 3 * s_w;
    /* Small screens keep room for the status line and button icons. A narrow
     * one is as wide as Muse gets, in whole pixels. */
    s_canvas_px = s_small ? s_h * 3 / 4 : MUSE_PX_W * 5;
    if (short_landscape) {
        /* Leave the header's first 40 rows and bottom captions clear. */
        s_canvas_px = s_h * 2 / 3;
    }
    if (muse_board->avatar_px > 0) {
        s_canvas_px = muse_board->avatar_px;
    }
    if (s_canvas_px > s_w) {
        s_canvas_px = s_w / MUSE_PX_W * MUSE_PX_W;
    }
    if (s_canvas_px > MUSE_PIXEL_MAX_PX) {
        s_canvas_px = MUSE_PIXEL_MAX_PX;   /* the largest the renderer draws (muse_pixel.h) */
    }
    s_dy = (s_h - 466) / 2;
    if (!s_small && muse_board->round && s_dy < 0) {
        /* A shorter screen moves the labels out towards its edges, but a
         * smaller circle's edges curve away from them. Keep them where they
         * are and shrink Muse to whole pixels that fit between them. */
        s_canvas_px = (MUSE_PX_W * 5 + 2 * s_dy) / MUSE_PX_W * MUSE_PX_W;
        s_dy = 0;
    }

#if MUSE_HOME_UI
    s_home = muse_board->touch && !s_small && !muse_board->epaper;
#endif
    muse_passcode_set_supported(s_home);   /* the passcode lock on the v1.0 home's panels (Settings > Passcode) */
    if (s_home) {
        muse_home_geom(s_w, s_h, muse_board->round, muse_board->corner_px, &s_hg);
        s_canvas_px = s_hg.muse_px;
        s_dy = 0;
    }

    muse_mic_ring_init(s_w, s_h, muse_board->round, muse_board->corner_px);
    muse_turn_dot_init(s_w, s_h, muse_board->round, muse_board->corner_px);
    muse_turn_dot_set_static(muse_board->epaper);
    s_avatar_std = muse_turn_dot_avatar_ok(muse_pixel_accent(MUSE_MODE_THINKING), muse_pixel_accent(MUSE_MODE_SPEAKING));
    if (!s_avatar_std) {
        ESP_LOGI(TAG, "avatar accents aren't the standard ones: the turn dot shows over the face too");
    }
    lv_display_t *disp = muse_board->display_start(&s_indev);
    muse_touch_attach(s_indev);   /* touches for a phone's app too (muse_touch.h) */
    muse_touch_set_shareable(touch_shareable);   /* only the face's */
    if (!disp) {
        ESP_LOGE(TAG, "display init failed");
        return ESP_FAIL;
    }

    s_image_mutex = xSemaphoreCreateMutex();
    muse_board->display_lock(-1);
    lvgl_file_decoders_out();
    /* Under the lock: LVGL's task already reads touch. */
    if (muse_board->set_rotation && muse_board->set_rotation(muse_settings_rotation())) {
        s_rotation = muse_settings_rotation();
    }
    place_rim_hints();
    /* Until someone picks a Text size, replies keep the size they had before
     * there was one: Montserrat 14 on a small screen's full-screen page,
     * unscii-16 (doubled from 400 px) on a bigger screen's. Brazilian
     * Portuguese has accented letters on most pages, which unscii lacks, so
     * there a bigger screen starts at Large, Montserrat 28 with the letters. */
#if CONFIG_MUSE_BOARD_WXM_WG1200
    /* No speaker, so every caption is read, the long "SENT:" prompt of a
     * swipe-down card included: Montserrat 14 puts it on a page or two. */
    muse_settings_set_text_size_default(MUSE_TEXT_XSMALL);
#elif CONFIG_MUSE_UI_LANG_PT_BR
    muse_settings_set_text_size_default(s_small ? MUSE_TEXT_SMALL : MUSE_TEXT_LARGE);
#else
    muse_settings_set_text_size_default(s_small ? MUSE_TEXT_SMALL : MUSE_TEXT_XLARGE);
#endif
    muse_theme_lvgl_init();
    muse_pixel_set_background(muse_theme_background());
    build_screen();
    if (s_home && s_status) {   /* the Status page is the home's */
        muse_status_build(s_status);
    }
    if (s_settings) {
        muse_settings_ui_build(s_settings);
    } else {
        muse_menu_build(lv_screen_active(), s_w, s_h);
    }
    build_overlays();
    s_frame_timer = lv_timer_create(frame_tick, muse_board->frame_ms, NULL);
    lv_timer_create(mode_watch, MODE_WATCH_MS, NULL);
    muse_perf_start(disp, s_indev);
#if CONFIG_MUSE_MIRROR
    lv_indev_t *mirror_pointer = muse_mirror_start(disp);
    s_mirror_pointer = mirror_pointer;
    if (mirror_pointer) {
        /* The mirror's pointer swipes as the panel's does: the same tracker, lift and taps (a drag on the prompt is
         * its back gesture, never a tap on Confirm). */
        lv_indev_add_event_cb(mirror_pointer, on_any_press, LV_EVENT_PRESSED, mirror_pointer);
        lv_indev_add_event_cb(mirror_pointer, on_any_release, LV_EVENT_RELEASED, NULL);
        static const lv_event_code_t MIRROR_TAPS[] = { LV_EVENT_SHORT_CLICKED, LV_EVENT_CLICKED, LV_EVENT_LONG_PRESSED,
                                                       LV_EVENT_LONG_PRESSED_REPEAT };
        for (size_t i = 0; i < sizeof(MIRROR_TAPS) / sizeof(MIRROR_TAPS[0]); i++) {
            lv_indev_add_event_cb(mirror_pointer, on_swipe_click, MIRROR_TAPS[i], NULL);
        }
    }
#endif
    s_ready = true;
    muse_board->display_unlock();

    ESP_LOGI(TAG, "UI up: %dx%d, %d px Muse, %d ms frames", s_w, s_h, s_canvas_px, muse_board->frame_ms);
    return ESP_OK;
}

void muse_ui_goto(const char *page)
{
    if (!s_tv || !page) {
        return;
    }
    lv_display_trigger_activity(NULL);   /* counts as a touch for the menu's 30 s close */
    if (!strcmp(page, "status") && s_status) {
        lv_tileview_set_tile(s_tv, s_status, LV_ANIM_OFF);
    } else if (!strncmp(page, "settings", 8)) {
        lv_tileview_set_tile(s_tv, s_settings, LV_ANIM_OFF);
        muse_settings_ui_go_home();
        if (page[8] == '/') {
            muse_settings_ui_open(page + 9);
        }
    } else {
        lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF);
    }
    s_shown_page = -1;
    s_next_settings_tick = 0;
}

bool muse_ui_has_hold_region(void)
{
    return s_home;
}

void muse_ui_show_face(void)
{
    if (!s_tv) {
        return;
    }
    s_swipe_enabled = true;
    update_tileview_swipe();   /* still locked while the screen mic is held */
    lv_tileview_set_tile(s_tv, s_face, muse_board->epaper ? LV_ANIM_OFF : LV_ANIM_ON);
}

void muse_ui_set_swipe_enabled(bool enabled)
{
    if (!s_tv) {
        return;
    }
    s_swipe_enabled = enabled;
    update_tileview_swipe();
    s_shown_page = -1;
    s_next_settings_tick = 0;
}

#if CONFIG_MUSE_APP_VIEW
void muse_ui_app_brightness(int pct)
{
    atomic_store(&s_app_brightness, pct > 100 ? 100 : pct);
}
#endif

bool muse_ui_text_size_applies(void)
{
#if CONFIG_MUSE_SMALL_FULL_REPLY
    if (s_small && !s_long) {
        return true;
    }
#endif
    return !s_small;
}

void muse_ui_preview_brightness(int pct)
{
    s_preview_brightness = pct < 0 ? -1 : pct;
    if (pct >= 0) {
        apply_brightness(pct);
    }
}

bool muse_ui_image_size(int *w, int *h)
{
    if (!heap_caps_get_total_size(MALLOC_CAP_SPIRAM)) {
        return false;
    }
    if (s_ready) {
        *w = s_w;
        *h = s_h;
        return true;
    }
    if (muse_board && muse_board->width > 0 && muse_board->height > 0) {
        *w = muse_board->width;
        *h = muse_board->height;
        return true;
    }
    return false;
}

bool muse_ui_image_round(void)
{
    return muse_board && muse_board->round;
}

int muse_ui_image_bits(void)
{
    return (muse_board && muse_board->epaper) ? 2 : 16;
}

/* Floyd-Steinberg to four grays, in place: each pixel becomes black, 85, 170
 * or white, so a panel that rounds every pixel to its nearest gray (the
 * Sticky's) shows shading instead of bands. err holds 2 * (w + 2) values. */
static void dither_gray4_565(uint16_t *px, int w, int h, int16_t *err)
{
    static const uint16_t grays[4] = { 0x0000, 0x52AA, 0xAD55, 0xFFFF };
    int16_t *cur = err, *next = err + w + 2;
    memset(err, 0, 2 * (size_t)(w + 2) * sizeof(*err));
    for (int y = 0; y < h; y++) {
        memset(next, 0, (size_t)(w + 2) * sizeof(*next));
        for (int x = 0; x < w; x++) {
            uint16_t p = px[(size_t)y * w + x];
            int r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
            int v = ((77 * (r * 255 / 31) + 150 * (g * 255 / 63) + 29 * (b * 255 / 31)) >> 8) + cur[x + 1];
            int level = (v * 3 + 127) / 255;
            level = level < 0 ? 0 : level > 3 ? 3 : level;
            int e = v - level * 85;
            cur[x + 2] += (int16_t)(e * 7 / 16);
            next[x] += (int16_t)(e * 3 / 16);
            next[x + 1] += (int16_t)(e * 5 / 16);
            next[x + 2] += (int16_t)(e / 16);
            px[(size_t)y * w + x] = grays[level];
        }
        int16_t *t = cur;
        cur = next;
        next = t;
    }
}

void muse_ui_image_done(void)
{
    if (!s_ready) {
        return;
    }
    muse_state_poke();
    if (muse_ui_image_bits() != 2) {
        return;   /* a colour panel shows each rectangle as it comes */
    }
    int16_t *err = malloc(2 * (size_t)(s_w + 2) * sizeof(int16_t));
    if (!err) {
        return;   /* shown undithered: banded, but whole */
    }
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    if (s_image_buf) {
        dither_gray4_565(s_image_buf, s_w, s_h, err);
        s_image_area = (lv_area_t){ 0, 0, s_w - 1, s_h - 1 };
        s_image_dirty = true;
    }
    xSemaphoreGive(s_image_mutex);
    free(err);
}

bool muse_ui_image_draw(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (!s_ready || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > s_w || y + h > s_h) {
        return false;
    }
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    bool wake = false;
    if (!s_image_buf) {
        /* The first rectangle of an image: a black screen to draw onto. */
        s_image_buf = heap_caps_calloc((size_t)s_w * s_h, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (!s_image_buf) {
            xSemaphoreGive(s_image_mutex);
            return false;
        }
        wake = true;
    }
#if CONFIG_MUSE_WATCHER_CAMERA
    else if (!watcher_camera_preview_active()) {
        wake = true;
    }
#else
    else {
        wake = true;
    }
#endif
    if (wake) {
        /* Now, not when it's shown: asleep, the display may be paused (muse_input.c). */
        muse_state_set_asleep(false);
        atomic_store(&s_image_hide_ms, 0);   /* a new image: an earlier one's timed hide isn't its own */
    }
    const uint8_t *src = (const uint8_t *)pixels;
    for (int row = 0; row < h; row++) {
        uint16_t *dst = s_image_buf + (size_t)(y + row) * s_w + x;
        for (int i = 0; i < w; i++, src += 2) {
            dst[i] = (uint16_t)(src[0] << 8 | src[1]);
        }
    }
    lv_area_t *a = &s_image_area;
    if (!s_image_dirty) {
        *a = (lv_area_t){ x, y, x + w - 1, y + h - 1 };
        s_image_dirty = true;
    } else {
        a->x1 = LV_MIN(a->x1, x);
        a->y1 = LV_MIN(a->y1, y);
        a->x2 = LV_MAX(a->x2, x + w - 1);
        a->y2 = LV_MAX(a->y2, y + h - 1);
    }
    xSemaphoreGive(s_image_mutex);
    return true;
}

void muse_ui_image_hide_after(int ms)
{
    unsigned at = (uint32_t)(esp_timer_get_time() / 1000) + (uint32_t)ms;
    atomic_store(&s_image_hide_ms, ms > 0 ? (at ? at : 1) : 0);
}

void muse_ui_image_hide(void)
{
    if (!s_ready) {
        return;
    }
    muse_board->display_lock(-1);
    image_hide_locked();
#if CONFIG_MUSE_WATCHER_CAMERA
    if (s_camera_hint) lv_obj_add_flag(s_camera_hint, LV_OBJ_FLAG_HIDDEN);
#endif
    muse_board->display_unlock();
}

#if CONFIG_MUSE_BOARD_WXM_WG1200
static void clean_notify_text(char *dst, size_t cap, const char *src, const char *fallback)
{
    if (!dst || cap == 0) return;
    snprintf(dst, cap, "%s", (src && src[0]) ? src : (fallback ? fallback : ""));
    muse_text_to_ascii(dst, cap);
    char *p = dst;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (p != dst) {
        memmove(dst, p, strlen(p) + 1);
    }
    if (!dst[0] && fallback && fallback[0]) {
        snprintf(dst, cap, "%s", fallback);
    }
}

bool muse_ui_notify_show(const char *title, const char *message, int duration_s)
{
    if (!s_ready || !s_image_mutex || !message || !message[0]) {
        return false;
    }
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    clean_notify_text(s_notify_title_buf, sizeof(s_notify_title_buf), title, "MUSE NOTIFICATION");
    clean_notify_text(s_notify_msg_buf, sizeof(s_notify_msg_buf), message, "");
    if (!s_notify_msg_buf[0]) {
        xSemaphoreGive(s_image_mutex);
        return false;
    }
    s_notify_expire_us = duration_s > 0
        ? esp_timer_get_time() + (int64_t)duration_s * 1000000LL
        : 0;
    s_notify_pending_show = true;
    s_notify_pending_hide = false;
    muse_state_set_asleep(false);
    muse_state_poke();
    xSemaphoreGive(s_image_mutex);
    return true;
}

void muse_ui_notify_hide(void)
{
    if (!s_ready || !s_image_mutex) {
        return;
    }
    xSemaphoreTake(s_image_mutex, portMAX_DELAY);
    s_notify_pending_hide = true;
    s_notify_pending_show = false;
    xSemaphoreGive(s_image_mutex);
}
#endif

#if CONFIG_MUSE_WATCHER_CAMERA
void muse_ui_camera_hint(bool visible)
{
    if (!s_ready || !s_camera_hint) return;
    muse_board->display_lock(-1);
    if (visible) lv_obj_remove_flag(s_camera_hint, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_camera_hint, LV_OBJ_FLAG_HIDDEN);
    muse_board->display_unlock();
}
#endif

void muse_ui_redraw_cost(int n, uint32_t *min_us, uint32_t *avg_us, uint32_t *max_us)
{
    /* Bench (ui.redraw=N), on the LVGL task (muse_ui_run_in_lvgl: a render on the console task's stack
     * overflows it): N full redraws of the screen on show, every layer invalidated, rendered and sent to
     * the panel now (lv_refr_now; its last piece may still be on the bus), timed: what a full redraw costs, the
     * baseline for the ring's share. One unmeasured warm-up first. */
    uint64_t sum = 0;
    uint32_t lo = UINT32_MAX, hi = 0;
    if (n < 1) n = 1;
    for (int i = -1; i < n; i++) {
        lv_obj_invalidate(lv_screen_active());
        lv_obj_invalidate(lv_layer_top());
        lv_obj_invalidate(lv_layer_sys());
        int64_t t0 = esp_timer_get_time();
        lv_refr_now(NULL);
        uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
        if (i >= 0) {
            sum += us;
            lo = us < lo ? us : lo;
            hi = us > hi ? us : hi;
        }
    }
    *min_us = lo;
    *max_us = hi;
    *avg_us = (uint32_t)(sum / (uint64_t)n);
}
