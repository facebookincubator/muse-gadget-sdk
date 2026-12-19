// SPDX-License-Identifier: Apache-2.0
// Fast-forward the firmware's portal and UI against a single simulated clock.
// Check idle expiry, then exercise confirmation, Back and a missed deadline,
// and which taps on Join approve a proposal: only a finger on the panel that
// went down after that proposal's Join was on show, while nothing covers it.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "muse_wifi_portal.h"
#include "portal_server.h"

static int64_t now_us, last_activity, expires;
static bool s_phone_started = true;
static muse_portal_view_t view;
static muse_portal_state_t s_phone_state;
static unsigned s_phone_left;
static int codes;
typedef int lv_obj_t;
static lv_obj_t list, *s_phone_list = &list, *s_phone_timer;
static bool menu_closed, cancelled, submitted, saw_ssid;
typedef struct { int code; } lv_event_t;
typedef struct { int x, y; } lv_point_t;
typedef int lv_indev_t;
typedef void (*lv_event_cb_t)(lv_event_t *);
typedef enum { LV_EVENT_PRESSED = 1, LV_EVENT_CLICKED, LV_EVENT_PRESS_LOST } lv_event_code_t;
static lv_obj_t join_control;
static void (*approve)(lv_event_t *);
static lv_obj_t *s_current = &list, *s_portal = &list;
#define button(list,text,color,cb,out) (approve = (cb), &join_control)
static void lv_obj_add_event_cb(lv_obj_t *obj, lv_event_cb_t cb, int code, void *data) {
    assert(obj == &join_control && cb == approve && (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESS_LOST));
}
static lv_event_code_t lv_event_get_code(lv_event_t *e) { return e->code; }
static lv_obj_t *lv_event_get_current_target(lv_event_t *e) { return &join_control; }
static lv_indev_t indev;
static lv_indev_t *lv_indev_active(void) { return &indev; }
static void lv_indev_get_point(lv_indev_t *i, lv_point_t *pt) { *pt = (lv_point_t){0}; }
static bool lifted_off;   // the finger slid off Join before it lifted
static bool lv_obj_hit_test(lv_obj_t *obj, const lv_point_t *pt) { return obj == &join_control && !lifted_off; }
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
// The touch LVGL read last (muse_ui_touch_confirms): a finger on the panel or an injected press (a bench press, a
// Nordic UART line's press=, the cable mirror), and the showing read before it was last seen up.
static bool finger;
static uint32_t up_seq;
static bool muse_ui_touch_confirms(uint32_t *seq) { *seq = up_seq; return finger; }
// The showings (muse_link_prompt_seq), and the UI's frame rule (muse_ui_settings_prompt_ask): Join's frame reaches the
// panel at frame_on_panel(), uncovered, with a new showing.
static uint32_t showings = 7;
static bool covered;
static void (*frame_asked)(uint32_t);
static bool muse_ui_settings_prompt_covered(void) { return covered; }
static void muse_ui_settings_prompt_ask(void (*shown)(uint32_t)) { frame_asked = shown; }
static void frame_on_panel(void) {
    void (*shown)(uint32_t) = frame_asked;
    frame_asked = NULL;
    if (shown && !covered) shown(++showings);
}
static uint32_t proposals, shown_seq;
static uint32_t s_phone_proposal, s_join_seq, s_join_proposal;
static bool s_phone_on_show, s_phone_asked, s_join_down;
#define portENTER_CRITICAL(x) ((void)0)
#define portEXIT_CRITICAL(x) ((void)0)
#define LV_RESULT_OK 0
#define lv_obj_clean(x) ((void)0)
#define lv_obj_delete(x) ((void)0)
#define lv_qrcode_create(x) (x)
#define lv_qrcode_set_size(x,y) ((void)0)
#define lv_qrcode_set_quiet_zone(x,y) ((void)0)
#define lv_qrcode_set_dark_color(x,y) ((void)0)
#define lv_qrcode_set_light_color(x,y) ((void)0)
#define lv_label_set_text(x,y) ((void)0)
#define network_proxy_wipe(p,n) memset(p,0,n)
#define pdMS_TO_TICKS(t) (t)
#define vTaskDelay(t) (now_us += (t) * 1000LL)
static int64_t poked_at; // the display's idle clock (muse_state_idle_secs)
#define muse_state_poke() ((void)(poked_at = now_us))
#define setup_page ""
static int64_t esp_timer_get_time(void) { return now_us; }
#define lv_display_get_default() NULL
static void lv_display_trigger_activity(void *display) { last_activity = now_us; }
static uint32_t ui_inactive_ms(void) { return (now_us - last_activity) / 1000; }
static lv_obj_t *note(lv_obj_t *parent, const char *text) {
    if (!strcmp(text, "12345678901234567890123456789012")) saw_ssid = true;
    assert(!strstr(text, "private!"));
    return parent;
}
static int lv_qrcode_update(lv_obj_t *obj, const void *data, uint32_t len) {
    assert(strcmp(data, "WIFI:T:WPA;S:Muse-ABCDEF;P:TESTFIXTURE23456;;") == 0);
    ++codes;
    return LV_RESULT_OK;
}
typedef struct {
    struct { struct { char ssid[21], password[17]; } ap; } config;
    portal_server_t server;
    char networks[1], ticket[1];
    portal_join_t join;
} session_t;

bool muse_portal_cancelled(void) { return menu_closed || cancelled; }
static void publish(muse_portal_state_t state) {
    view = (muse_portal_view_t){.state=state};
}
#include "timers_under_test.c"

// A tap on Join: down, then up on it (or the press lost first).
static void tap(bool real, uint32_t seen_up, bool lost) {
    finger = real;
    up_seq = seen_up;
    approve(&(lv_event_t){LV_EVENT_PRESSED});
    if (lost) approve(&(lv_event_t){LV_EVENT_PRESS_LOST});
    approve(&(lv_event_t){LV_EVENT_CLICKED});
}

int portal_poll(portal_server_t *s, const char *page, const char *networks,
                const char *ticket, portal_join_t *join) {
    tick_phone();
    if (ui_inactive_ms() > MENU_IDLE_CLOSE_MS) menu_closed = true;
    if (submitted) {
        *join = (portal_join_t){.ssid="12345678901234567890123456789012", .password="private!"};
        return 1;
    }
    now_us += 200000;
    return 0;
}

int main(void) {
    session_t s = {.config.ap = {.ssid="Muse-ABCDEF", .password="TESTFIXTURE23456"}};
    lv_display_trigger_activity(NULL); // last touch opens the page
    muse_portal_state_t end = serve(&s);
    fprintf(stderr, "Portal stopped after %lld ms\n", (long long)(now_us / 1000));
    assert(!menu_closed && end == PORTAL_EXPIRED && now_us == 180000000);
    assert(codes == 1 && s_phone_left == 1);
    publish(end);
    tick_phone();
    assert(s_phone_timer == NULL && ui_inactive_ms() == 0);
    now_us += 31000000;
    tick_phone();
    assert(ui_inactive_ms() > MENU_IDLE_CLOSE_MS);

    submitted = true;
    assert(!muse_portal_confirm(1, showings)); // no approval before submission
    assert(serve(&s) == PORTAL_CONFIRM);
    tick_phone();
    assert(saw_ssid && approve && !view.key[0] && view.has_password && s_phone_left == 60);
    assert(view.state == PORTAL_CONFIRM && view.proposal && frame_asked);
    tap(true, showings, false); // Join not on the panel yet: a finger's tap approves nothing
    assert(view.state == PORTAL_CONFIRM);
    frame_on_panel();
    uint32_t on_show = showings;
    tap(false, on_show, false); // an injected tap (bench, Nordic UART press=, cable mirror), made now: nothing
    assert(view.state == PORTAL_CONFIRM);
    tap(true, on_show - 1, false); // a finger down since before Join was on show: nothing
    assert(view.state == PORTAL_CONFIRM);
    tap(true, on_show, true); // the press lost (slid off): nothing
    lifted_off = true;
    tap(true, on_show, false); // lifted off Join: nothing
    lifted_off = false;
    assert(view.state == PORTAL_CONFIRM);
    assert(!muse_portal_confirm(view.proposal + 1, on_show)); // another proposal's: nothing
    tap(true, on_show, false); // a fresh finger's tap: approved
    assert(view.state == PORTAL_JOIN);
    assert(await_confirmation() == PORTAL_JOIN);
    tick_phone();
    assert(!s_phone_timer && !frame_asked);

    // Covered (a card, the video, a dark screen): disarmed, and a finger seen up only before Join was on show again
    // approves nothing; a fresh one after does.
    request_confirmation(&s.join);
    tick_phone();
    frame_on_panel();
    covered = true;
    tick_phone();
    tap(true, showings, false);
    assert(view.state == PORTAL_CONFIRM);
    covered = false;
    tick_phone();
    on_show = showings;
    frame_on_panel();
    assert(showings == on_show + 1);
    tap(true, on_show, false);
    assert(view.state == PORTAL_CONFIRM);
    tap(true, showings, false);
    assert(view.state == PORTAL_JOIN);
    tick_phone();

    // A press that went down on one proposal's Join never approves the next one.
    request_confirmation(&s.join);
    tick_phone();
    frame_on_panel();
    finger = true;
    up_seq = showings;
    approve(&(lv_event_t){LV_EVENT_PRESSED});
    request_confirmation(&s.join);
    tick_phone();
    frame_on_panel();
    approve(&(lv_event_t){LV_EVENT_CLICKED});
    assert(view.state == PORTAL_CONFIRM);

    request_confirmation(&s.join);
    tick_phone();
    frame_on_panel();
    cancelled = true;
    tap(true, showings, false);
    assert(view.state == PORTAL_CONFIRM && await_confirmation() == PORTAL_CANCELLED);
    cancelled = false;
    request_confirmation(&s.join);
    tick_phone();
    frame_on_panel();
    assert(await_confirmation() == PORTAL_EXPIRED);
    tap(true, showings, false);
    assert(view.state == PORTAL_CONFIRM);

    // A setup waiting for the keeper (busy with a 20 s join) and then its scan: the display, at its shortest sleep,
    // stays awake from the tap until the QR shows; asleep, the keeper would take the setup as cancelled.
    int shortest = 0;
    for (size_t i = 0; i < sizeof(SLEEP_CHOICES) / sizeof(SLEEP_CHOICES[0]); i++)
        if (SLEEP_CHOICES[i] && (!shortest || SLEEP_CHOICES[i] < shortest)) shortest = SLEEP_CHOICES[i];
    assert(shortest > 0);
    for (muse_portal_state_t queued = PORTAL_REQUEST; queued <= PORTAL_SCAN; queued++) {
        publish(queued);
        poked_at = now_us; // the tap on Set up with phone
        for (int64_t end = now_us + 25000000; now_us < end; now_us += 200000) {
            tick_phone();
            assert(now_us - poked_at < shortest * 1000000LL);
        }
    }
}
