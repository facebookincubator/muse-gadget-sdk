// SPDX-License-Identifier: Apache-2.0
// Fast-forward the firmware's portal and UI against a single simulated clock.
// Check idle expiry, then exercise confirmation, Back and a missed deadline.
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
typedef int lv_event_t;
static void (*approve)(lv_event_t *);
#define button(list,text,color,cb,out) (approve = (cb))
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
    muse_portal_confirm(); // no approval before submission
    assert(serve(&s) == PORTAL_CONFIRM);
    tick_phone();
    assert(saw_ssid && approve && !view.key[0] && view.has_password && s_phone_left == 60);
    assert(view.state == PORTAL_CONFIRM);
    approve(NULL);
    assert(await_confirmation() == PORTAL_JOIN);
    tick_phone();
    assert(!s_phone_timer);

    request_confirmation(&s.join);
    cancelled = true;
    approve(NULL);
    assert(view.state == PORTAL_CONFIRM && await_confirmation() == PORTAL_CANCELLED);
    cancelled = false;
    request_confirmation(&s.join);
    assert(await_confirmation() == PORTAL_EXPIRED);
    approve(NULL);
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
