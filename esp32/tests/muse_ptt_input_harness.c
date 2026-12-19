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
#include <assert.h>
#include <stdarg.h>
#include "sdkconfig.h"
#if CONFIG_MUSE_VIDEO
/* The video view's bench words (a frame shot prints at a low priority, logs quiet). */
typedef unsigned UBaseType_t;
static inline void vTaskPrioritySet(void *t, UBaseType_t prio) { (void)t; (void)prio; }
#define ESP_LOG_NONE 0
#define ESP_LOG_INFO 3
static inline void esp_log_level_set(const char *tag, int level) { (void)tag; (void)level; }
#endif
#include "muse_input.c"

struct test_queue { muse_input_event_t items[32]; int n; } queue;
static bool asleep, call, notes_mode, ble, menu, pairing, queue_full, speaker = true;
static int slept, toggled, powered_off, shutdown, selected, speaker_toggles;
static int64_t clock_us;
static char caption[96];
static muse_mode_t mode = MUSE_MODE_IDLE;
BaseType_t xQueueSend(QueueHandle_t q,const void *p,TickType_t t) {
    (void)t; if (queue_full) return 0;
    assert(q->n<32); q->items[q->n++]=*(const muse_input_event_t *)p; return pdTRUE;
}
bool muse_settings_speaker_on(void) { return speaker; }
void muse_settings_set_speaker_on(bool v) { speaker=v; ++speaker_toggles; }
void muse_state_set_asleep(bool v) { asleep=v; slept+=v; }
bool muse_state_asleep(void) { return asleep; }
static bool on_battery = true;   /* muse_state's: false on USB (or with no battery reading) */
bool muse_state_on_battery(void) { return on_battery; }
/* The real power, for the power-off's gate (muse_power_off_ok): on battery as on_battery says. */
muse_power_t muse_state_power(void) { return (muse_power_t){ .battery_pct = on_battery ? 50 : -1, .usb = !on_battery }; }
static int pokes;   /* activity: a press, or a USB plug-in on a lit screen */
void muse_state_poke(void) { ++pokes; }
void muse_state_set_level(float v) { (void)v; }
void muse_state_set_progress(float v) { (void)v; }
void muse_state_set_mode(muse_mode_t v) { mode=v; }
muse_mode_t muse_state_mode(float *v) { if(v) *v=0; return mode; }
static float idle_s = 1000;
float muse_state_idle_secs(void) { return idle_s; }
static bool own_turn;   /* The turn is the gadget's own (its talk press) */
void muse_state_set_own_turn(bool v) { own_turn=v; }
bool muse_state_own_turn(void) { return own_turn; }
static bool reply_hold;   /* A client's stream_audio reaching the speaker, or subtitles' band on screen */
bool muse_voice_reply_holds_panel(void) { return reply_hold; }
void muse_state_set_caption(const char *fmt,...) {
    va_list ap; va_start(ap,fmt); vsnprintf(caption,sizeof(caption),fmt,ap); va_end(ap);
}
void muse_state_set_hint(const char *text) { snprintf(caption,sizeof(caption),"%s",text); }
uint32_t muse_state_set_caption_owned(const char *fmt,...) {
    va_list ap; va_start(ap,fmt); vsnprintf(caption,sizeof(caption),fmt,ap); va_end(ap);
    return 1;
}
bool muse_state_caption_is_owned(void) { return false; }
bool muse_state_hint_pending(void) { return false; }
bool muse_state_caption(char *p,size_t n,uint32_t *v) { (void)v; snprintf(p,n,"%s",caption); return true; }
bool muse_voice_in_call(void) { return call; }
bool muse_voice_ptt_enabled(void) { return CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE && !notes_mode; }
bool muse_voice_resting(void) { return false; }
static int talk_releases;
void muse_voice_talk_released(void) { ++talk_releases; }
static int talk_presses;
void muse_voice_talk_pressed(void) { ++talk_presses; }   /* the barge-in pause at touch-down */
static int clip_presses;
void muse_voice_clip_pressed(void) { ++clip_presses; }   /* a press that starts nothing still stops Muse's sound */
static muse_talk_mode_t talk_mode = MUSE_TALK_BOTH;   /* Settings > Talk */
static bool hold_region;   /* the home's hold region (with a talk key: the Talk setting applies) */
muse_talk_mode_t muse_settings_talk_mode(void) { return talk_mode; }
bool muse_ui_has_hold_region(void) { return hold_region; }
void muse_voice_shutdown(int ms) { assert(ms==3000); ++shutdown; call=false; }
void muse_voice_cancel_shutdown(void) { assert(powered_off); }
bool muse_wifi_connected(void) { return true; }
void muse_wifi_apply(void) {}
bool muse_console_host(void) { return true; }
bool muse_ui_dark(void) { return false; }
bool muse_ui_face_active(void) { return true; }
bool muse_passcode_ui_covering(void) { return false; }
bool muse_ui_card_shown(void) { return false; }
void muse_ui_show_volume_hint(int v) { (void)v; }
bool muse_passcode_ui_locked_face(void) { return false; }
static int volume = 50;
int muse_settings_volume(void) { return volume; }
void muse_settings_set_volume(int v) { volume = v; }
void xTaskNotifyGive(TaskHandle_t t) { (void)t; }
void vTaskDelay(int ms) { clock_us+=ms*1000; }
TickType_t xTaskGetTickCount(void) { return clock_us/1000; }
int64_t esp_timer_get_time(void) { return clock_us; }
const char *esp_err_to_name(esp_err_t e) { (void)e; return "failed"; }
bool muse_settings_ble_on(void) { return ble; }
void muse_settings_set_ble_on(bool v) { ble=v; ++toggled; }
void muse_ble_phone_setup(bool v) { muse_settings_set_ble_on(v); }
int muse_settings_sleep_s(void) { return 120; }
static bool sleep_when_charged = true;   /* Display > Sleep when charged: Always (true, the default) or Never */
bool muse_settings_sleep_when_charged(void) { return sleep_when_charged; }
void muse_ble_status(muse_ble_status_t *p) { memset(p,0,sizeof(*p)); }
static muse_link_state_t link_state = MUSE_LINK_ONLINE;
muse_link_state_t muse_link_state(void) { return link_state; }
static int confirm_keys;   /* a confirm key's press taken by the pairing prompt */
bool muse_link_confirm_key_press(uint32_t up_seq) {
    (void)up_seq;
    if (link_state != MUSE_LINK_CONFIRM) return false;
    ++confirm_keys;
    return true;
}
bool muse_link_talk_press(uint32_t up_seq) { (void)up_seq; return pairing; }
/* The setup prompt (link_state MUSE_LINK_CONFIRM) takes a talk press: it confirms once the prompt is on show (the UI
 * armed it), else the prompt swallows it (muse_link.c's press). */
static bool prompt_on_show;
static int confirms, swallowed;
bool muse_link_confirm_press(uint32_t up_seq) {
    (void)up_seq;
    if (link_state != MUSE_LINK_CONFIRM) return pairing;
    if (prompt_on_show) ++confirms; else ++swallowed;
    return true;
}
uint32_t muse_link_prompt_seq(void) { return 0; }   /* the press-before-the-prompt rule: test_pairing_fresh_press */
void muse_link_prompt_read(uint32_t seq) { (void)seq; }
void muse_link_prompt_touch_read(uint32_t seq) { (void)seq; }
bool muse_link_touch_press(bool talk_key, uint32_t up_seq) {   /* a touch's: as the talk key's or a confirm key's */
    return talk_key ? muse_link_confirm_press(up_seq) : muse_link_confirm_key_press(up_seq);
}
bool muse_menu_is_open(void) { return menu; }
/* The passcode lock: unlocked unless a scenario locks it. lapse_due: "After 5 min" lapsed in the dark, applied at
 * the next press (muse_passcode_locked_at_press) or the UI's tick. */
static bool locked, lapse_due;
static int keypads;
bool muse_passcode_locked(void) { return locked; }
bool muse_passcode_locked_at_press(void) { locked |= lapse_due; lapse_due = false; return locked; }
void muse_passcode_request_keypad(muse_pass_why_t why) { assert(why==MUSE_PASS_WHY_TALK || why==MUSE_PASS_WHY_CALL); ++keypads; }
void muse_menu_key(muse_menu_key_t key) { selected=key; }
static esp_err_t board_off(void) { assert(shutdown==1); ++powered_off; return ESP_FAIL; }
/* A two-button board with AUX (every board but the StopWatch), and the
 * StopWatch as it ships: talk, speaker and red POWER, each its own control. */
static esp_err_t board_mic(void) { return ESP_OK; }
static const muse_board_t board={.touch=true,.talk_button="yellow",.aux_button="blue",.power_off=board_off,
    .mic_init=board_mic};
static const muse_board_t stopwatch_board={.touch=true,.rim_controls=true,.talk_button="top-left",
    .speaker_button="top-right",.power_button="red bottom-left",.power_off=board_off,.mic_init=board_mic};
/* A board whose charger reports charge done, and one with the %
 * fallback (90 % takes, 85 % lets go); `board` hides Sleep when charged. */
static const muse_board_t done_board={.touch=true,.talk_button="yellow",.aux_button="blue",.power_off=board_off,
    .mic_init=board_mic,.charged=MUSE_CHARGED_DONE};
static const muse_board_t pct_board={.touch=true,.talk_button="yellow",.aux_button="blue",.power_off=board_off,
    .mic_init=board_mic,.charged=MUSE_CHARGED_PERCENT};
/* No speaker or microphone (the Waveshare 1.43, LCD-1.28): no voice task. */
static const muse_board_t display_board={.touch=true,.talk_button="boot",.power_off=board_off};
/* No touch: the aux button opens the menu (the AIPI). */
static const muse_board_t keys_board={.talk_button="bottom right",.aux_button="bottom left",.power_off=board_off,
    .mic_init=board_mic};
const muse_board_t *muse_board=&board;
static muse_power_t pw(bool usb, int pct, bool done) { return (muse_power_t){.usb=usb,.battery_pct=pct,.charge_done=done}; }
static void reading(bool usb, int pct, bool done) { muse_power_t p=pw(usb,pct,done); note_power(&p,true); }

/* What one poll of the input task reaches (input_poll): quiet, on battery, nothing else under way. */
void esp_restart(void) { assert(0); }
const char *muse_audio_lock_holder(void) { return NULL; }
void muse_battery_note_power(const muse_power_t *p, bool on) { (void)p; (void)on; }
void muse_battery_note_state(bool screen_off, bool resting) { (void)screen_off; (void)resting; }
void muse_state_set_as_if_battery(bool on) { (void)on; }
void muse_state_set_power(const muse_power_t *p) { (void)p; }
uint32_t muse_voice_quiet_ms(void) { return 0; }
const char *muse_voice_where(uint32_t *ms) { if (ms) *ms = 0; return "idle"; }
bool muse_link_confirm_dismiss_key(uint32_t up_seq, bool *dismissed) { (void)up_seq; *dismissed = false; return false; }
void muse_touch_poll(void) {}
bool muse_voice_notes_waiting(void) { return false; }
void muse_wifi_nap(bool nap) { (void)nap; }
/* An aux board with a poll: no key of its own down (the bench's are the only presses). */
static unsigned no_keys(void) { return 0; }
static const muse_board_t aux_board={.touch=true,.talk_button="yellow",.aux_button="blue",.power_off=board_off,
    .mic_init=board_mic,.poll_buttons=no_keys};
/* One poll of the input task: its loop runs to the watchdog feed (its locals start again at each poll). */
static void input_poll(void) {
    jmp_buf back; test_wdt_jump=&back;
    if(!setjmp(back)) input_task(NULL);
    test_wdt_jump=NULL;
}
#if CONFIG_MUSE_VIDEO
/* The phone video view: open over everything until a press closes it. */
static bool video_open;
static int video_closes;
bool muse_video_is_open(void) { return video_open; }
void muse_video_open(void) { video_open = true; }
void muse_video_close(void) { video_open = false; ++video_closes; }
int muse_video_last_summary(char *out, size_t cap) { if (cap) out[0] = 0; return 0; }
void muse_video_set_dirty(bool on) { (void)on; }
void muse_video_dirty_shadow(int frames) { (void)frames; }
void muse_video_dirty_tune(int win_cost, int full_pct, int max_windows) { (void)win_cost; (void)full_pct; (void)max_windows; }
void muse_video_dirty_status(char *buf, size_t n) { if (n) buf[0] = 0; }
void muse_video_avsync(bool on) { (void)on; }
void muse_video_avsync_tune(int late_ms, int resync_ms, int gap_ms, int max_skips) { (void)late_ms; (void)resync_ms; (void)gap_ms; (void)max_skips; }
int muse_video_avsync_status(char *out, size_t cap) { if (cap) out[0] = 0; return 0; }
bool muse_video_shot(const uint8_t **px, int *w, int *h, int timeout_ms) { (void)px; (void)w; (void)h; (void)timeout_ms; return false; }
bool muse_video_shot_last(const uint8_t **px, int *w, int *h) { (void)px; (void)w; (void)h; return false; }
/* A video board's keys as its poll reports them: each edge once. */
static unsigned key_events;
static unsigned scripted_keys(void) { unsigned e = key_events; key_events = 0; return e; }
static const muse_board_t video_board={.touch=true,.talk_button="top",.power_off=board_off,.mic_init=board_mic,
    .poll_buttons=scripted_keys};
static void key_press(void) { key_events=MUSE_BTN_TALK_PRESS; input_poll(); key_events=MUSE_BTN_TALK_RELEASE; input_poll(); }
#endif
/* A board with a talk key and the home's hold region (Settings > Talk applies), its key's edges as its poll reports
 * them: each once. */
static unsigned choice_events;
static unsigned choice_keys(void) { unsigned e = choice_events; choice_events = 0; return e; }
static const muse_board_t choice_board={.touch=true,.talk_button="top",.power_off=board_off,.mic_init=board_mic,
    .poll_buttons=choice_keys};
static int ptt(muse_ptt_t type) { int n=0; for(int i=0;i<queue.n;i++) n+=queue.items[i].type==type; return n; }
static void tap(void) { aux_button(true,true); aux_button(false,true); }
static void ticks(int n) { for(int i=0;i<n;i++) aux_button(false,false); }
/* The production poll path: dedicated_buttons() runs once per 10 ms poll. */
static void blue(void) { dedicated_buttons(MUSE_BTN_SPEAKER_PRESS); dedicated_buttons(MUSE_BTN_SPEAKER_RELEASE); }
static void polls(int n) { for(int i=0;i<n;i++) dedicated_buttons(0); }
static int ends(void) { int n=0; for(int i=0;i<queue.n;i++) n+=queue.items[i].type==MUSE_PTT_END_CALL; return n; }
int main(int argc,char **argv) {
    assert(argc==2); int scenario=atoi(argv[1]); s_queue=&queue;
    bool stopwatch=CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE;
    if(scenario==1) {
        tap(); assert(!slept); ticks(DOUBLE_TICKS); assert(slept==1 && asleep);
        tap(); ticks(DOUBLE_TICKS); assert(!asleep && slept==1 && !toggled);
    } else if(scenario==2) {
        tap(); ticks(4); tap(); ticks(DOUBLE_TICKS); assert(toggled==1 && ble && !slept);
    } else if(scenario==3) {
        aux_button(true,true);
        for(int i=0;i<LONG_TICKS;i++) aux_button(true,false);
        assert(powered_off==1 && shutdown==1 && !slept);
    } else if(scenario==4) {
        /* In a call blue hangs up on the press: the speaker setting is untouched,
         * and a quick second press (a double tap) doesn't toggle it either. */
        muse_board=&stopwatch_board;
        call=true; dedicated_buttons(MUSE_BTN_SPEAKER_PRESS); call=false;
        assert(queue.n==1 && queue.items[0].type==MUSE_PTT_END_CALL && speaker_toggles==0);
        dedicated_buttons(MUSE_BTN_SPEAKER_RELEASE); polls(4); blue();
        assert(speaker_toggles==0 && queue.n==1);
        polls(DOUBLE_TICKS); blue(); assert(speaker_toggles==1 && !speaker && queue.n==1);   /* its own role again */
    } else if(scenario==5) {
        /* A talk press the voice task hasn't taken up yet: blue already ends
         * the call it would start; once it's settled, blue mutes again. */
        muse_board=&stopwatch_board;
        talk_button(MUSE_BTN_TALK_PRESS);
        assert(queue.n==1 && queue.items[0].type==MUSE_PTT_DOWN && (atomic_load(&s_call_pending)!=0)==(bool)stopwatch);
        blue();
        assert(stopwatch ? (ends()==1 && speaker_toggles==0) : (!ends() && speaker_toggles==1));
        muse_input_clear_call_pending(queue.items[0].mark); polls(DOUBLE_TICKS); blue();
        assert(speaker_toggles==(stopwatch ? 1 : 2) && ends()==(stopwatch ? 1 : 0));
    } else if(scenario==6) {
        /* A press that wakes the screen counts as a call press too. */
        muse_board=&stopwatch_board;
        asleep=true; talk_button(MUSE_BTN_TALK_PRESS);
        assert(!asleep && queue.n==1 && queue.items[0].wake);
        assert((atomic_load(&s_call_pending)!=0)==(bool)stopwatch);
        blue(); assert(stopwatch ? (ends()==1 && speaker_toggles==0) : speaker_toggles==1);
    } else if(scenario==7) {
        asleep=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE);
        assert(!asleep && queue.n==2 && queue.items[0].wake && !queue.items[1].wake);
        queue.n=0; menu=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE);
        assert(!queue.n && selected==MUSE_MENU_SELECT);
        menu=false; pairing=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE); assert(!queue.n);
        /* Locked: the press opens the keypad and is dropped (the pairing's
         * confirming press still comes first), never replayed once unlocked;
         * a fresh press talks. */
        pairing=false; locked=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE);
        assert(!queue.n && keypads==1 && clip_presses==1);
        pairing=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE); assert(!queue.n && keypads==1);
        pairing=false; locked=false; talk_button(0); assert(!queue.n);
        talk_button(MUSE_BTN_TALK_PRESS); assert(queue.n==1 && queue.items[0].type==MUSE_PTT_DOWN);
    } else if(scenario==24) {
        /* "After 5 min": the screen dark that long, before the UI's tick has applied the lock, a talk press wakes it
         * and opens the keypad; it never talks. */
        asleep=true; lapse_due=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE);
        assert(!asleep && locked && !queue.n && keypads==1);
#if CONFIG_MUSE_REALTIME_VOICE_CALL_HOOKS
    } else if(scenario==32) {
        /* A talk press from the screen (its hold region's touch-down, before it can tell a hold from a swipe) is
         * posted as a touch's: never a hands-free start (muse_voice_call_handsfree()); a key's isn't. */
        muse_board=&aux_board;
        muse_input_touch_talk(true); input_poll();
        assert(queue.n==1 && queue.items[0].type==MUSE_PTT_DOWN && queue.items[0].touch);
        muse_input_touch_talk(false); input_poll();
        assert(queue.n==2 && queue.items[1].type==MUSE_PTT_UP && !queue.items[1].touch);
        talk_button(MUSE_BTN_TALK_PRESS);
        assert(queue.n==3 && queue.items[2].type==MUSE_PTT_DOWN && !queue.items[2].touch);
#endif
    } else if(scenario==30 || scenario==31) {
        /* The console's key=aux, a Nordic UART line's (30) or the wired console's (31), queued while no prompt is
         * up; the setup prompt arms before the input task takes the press. On a release image the wireless press
         * confirms nothing; the wired console's confirms; test and automation images confirm both. */
        muse_board=&aux_board;
        s_line_wireless = scenario==30; link_state=MUSE_LINK_ONLINE;
        bench_key("aux");   /* the console's key=aux */
        s_line_wireless=false;
        link_state=MUSE_LINK_CONFIRM;   /* the prompt arms (its first frame) */
        input_poll(); input_poll(); input_poll();
        bool confirms = scenario==31 || MUSE_NO_PERSON;
        assert(confirm_keys==(confirms ? 1 : 0) && !slept && !asleep);
        /* With no prompt up the wireless key presses as before: on a dark screen the aux button's press wakes it. */
        if(scenario==30) {
            link_state=MUSE_LINK_ONLINE; asleep=true; s_line_wireless=true;
            bench_key("aux");   /* the console's key=aux */
            s_line_wireless=false;
            input_poll();
            assert(confirm_keys==(confirms ? 1 : 0) && !asleep);
        }
#if CONFIG_MUSE_VIDEO
    } else if(scenario==40) {
        /* A setup prompt under the video view (disarmed: not on show), with the talk key talking and with Settings >
         * Talk at "Screen only": the first press closes the view and confirms nothing; once the prompt's frame is
         * on show, the next press confirms. No press is lost to the covered prompt. */
        muse_board=&video_board; hold_region=true;
        for(int screen=0;screen<2;screen++) {
            talk_mode=screen ? MUSE_TALK_SCREEN : MUSE_TALK_BOTH;
            confirms=swallowed=video_closes=0; queue.n=0;
            link_state=MUSE_LINK_CONFIRM; prompt_on_show=false; video_open=true;
            key_press();
            assert(!video_open && video_closes==1 && !confirms && !swallowed && !queue.n);
            prompt_on_show=true;   /* the UI shows the prompt again: armed by its frame */
            key_press();
            assert(confirms==1 && video_closes==1 && !queue.n);
        }
#endif
    } else if(scenario==41) {
        /* Settings > Talk at "Screen only" (the S3 1.75C's top key): the key pressed and let go while the screen holds
         * talk hands it nothing and ends nothing; the screen's lift ends the turn. A key press that talked before the
         * setting changed still ends its own turn at its release; one the setting kept from talking, let go after
         * the setting changed back, ends nothing the screen holds. */
        muse_board=&choice_board; hold_region=true; talk_mode=MUSE_TALK_SCREEN;
        muse_input_touch_talk(true); input_poll();                   /* the screen held: a turn */
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP));
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP));         /* still the screen's */
        muse_input_touch_talk(false); input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1);

        queue.n=0; talk_mode=MUSE_TALK_BOTH;
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* the key talks */
        talk_mode=MUSE_TALK_SCREEN;
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();           /* its own release */
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1);

        queue.n=0;
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* kept from talking */
        muse_input_touch_talk(true); input_poll();
        talk_mode=MUSE_TALK_BOTH;
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP));         /* the screen's turn goes on */
        muse_input_touch_talk(false); input_poll();
        assert(ptt(MUSE_PTT_UP)==1);
    } else if(scenario==42) {
        /* Settings > Talk at "Screen and button": a press of either control hands it the turn, and only the one
         * holding the turn ends it. The key's turn taken by the screen's hold goes on when the key is let go, until
         * the screen's lift; the screen's taken by the key goes on through the lift, until the key's release. */
        muse_board=&choice_board; hold_region=true; talk_mode=MUSE_TALK_BOTH;
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* the key talks */
        muse_input_touch_talk(true); input_poll();                   /* the screen takes the turn */
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==1);
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();           /* the key let go */
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==1);       /* still the screen's */
        muse_input_touch_talk(false); input_poll();
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==2);

        queue.n=0;
        muse_input_touch_talk(true); input_poll();                   /* the screen talks */
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* the key takes the turn */
        muse_input_touch_talk(false); input_poll();                  /* the screen's lift */
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==1);       /* still the key's */
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==2);
    } else if(scenario==43) {
        /* The update's confirm prompt over a turn the face's hold holds (a board's face hold, MUSE_BTN_TALK_HELD with
         * its keys, as on the S3 1.46): the talk key pressed on the prompt is the update's, and like any press of
         * another control it hands the turn over, here to the update: the held turn ends at that press (the board
         * reports no release of the face's once its key took the turn), and the key's own release is the update's. */
        muse_board=&choice_board; hold_region=false; talk_mode=MUSE_TALK_BOTH;
        choice_events=MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_HELD; input_poll();   /* the face's hold talks */
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP));
        test_update_prompt=true;
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* the key, on the update prompt */
        assert(test_local_presses==1 && ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1 && !s_talk_down);
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();           /* its release: the update's */
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1 && !s_talk_down);
        choice_events=MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE; input_poll(); input_poll();   /* a click after: a tap */
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==2 && !s_talk_down);
    } else if(scenario==44) {
        /* The home's hold region talks (the screen's touch talk) and the board's face hold matures on the same finger
         * (MUSE_BTN_TALK_HELD with its keys, as on the S3 1.46 with the home): one turn, never a second; the lift
         * ends it, whichever of the two reports it first. */
        muse_board=&choice_board; hold_region=true; talk_mode=MUSE_TALK_BOTH;
        muse_input_touch_talk(true); input_poll();                   /* the hold region talks */
        choice_events=MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_HELD; input_poll();   /* the face's hold, the same finger */
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP));
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();           /* the lift, the board's report first */
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP));
        muse_input_touch_talk(false); input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1);
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* the key talks after: its own turn */
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==2);
    } else if(scenario==45) {
        /* The screen's talk held, then let go, touched and let go again between two polls of the input task: its
         * events say both edges and that the last was a release, so the turn ends (the brief touch takes the turn
         * and lets it go at the next poll), never left open with the screen up. A release and a new press still held
         * hand the turn to that press, as before. */
        muse_board=&choice_board; hold_region=true; talk_mode=MUSE_TALK_BOTH;
        muse_input_touch_talk(true); input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && s_talk_down);
        muse_input_touch_talk(false); muse_input_touch_talk(true); muse_input_touch_talk(false);
        input_poll(); input_poll();
        assert(!s_talk_down && ptt(MUSE_PTT_DOWN)==ptt(MUSE_PTT_UP));
        queue.n=0;
        muse_input_touch_talk(true); input_poll();
        muse_input_touch_talk(false); muse_input_touch_talk(true);   /* let go and touched again, still held */
        input_poll(); input_poll();
        assert(s_talk_down && ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==1);
        muse_input_touch_talk(false); input_poll();
        assert(!s_talk_down && ptt(MUSE_PTT_UP)==2);
    } else if(scenario==46) {
        /* A latched aux key (a PMU's PWR) held, then let go, pressed and let go again between two reads: both edges
         * from held count as the release and a click, so the key is up after them, never left held: its next press
         * is a press (held on, it powers off as a long press does). */
        static const muse_board_t pmu_aux_board={.touch=true,.talk_button="top",.aux_button="pwr",
            .power_off=board_off,.mic_init=board_mic,.poll_buttons=choice_keys};
        muse_board=&pmu_aux_board;
        choice_events=MUSE_BTN_AUX_PRESS; input_poll();              /* aux held */
        choice_events=MUSE_BTN_AUX_RELEASE|MUSE_BTN_AUX_PRESS; input_poll();   /* let go, pressed, let go */
        for(int i=0;i<DOUBLE_TICKS+10;i++) input_poll();
        int naps=slept;
        choice_events=MUSE_BTN_AUX_PRESS; input_poll();              /* a tap */
        choice_events=MUSE_BTN_AUX_RELEASE; input_poll();
        for(int i=0;i<DOUBLE_TICKS+10;i++) input_poll();
        assert(slept==naps+1);                                       /* a single tap sleeps the screen */
    } else if(scenario==47) {
        /* A latched aux key (a PMU's PWR) held from before the update's card, then let go and clicked on the card
         * between two reads: the click is the update's, and the release is the press before's: the hold ends there,
         * never running on toward a power-off. */
        static const muse_board_t pmu_aux_board={.touch=true,.talk_button="top",.aux_button="pwr",
            .power_off=board_off,.mic_init=board_mic,.poll_buttons=choice_keys};
        muse_board=&pmu_aux_board;
        choice_events=MUSE_BTN_AUX_PRESS; input_poll();              /* aux held, before the card */
        test_update_prompt=true;
        choice_events=MUSE_BTN_AUX_RELEASE|MUSE_BTN_AUX_PRESS; input_poll();   /* let go, then a click on the card */
        assert(test_local_presses==1);
        for(int i=0;i<LONG_TICKS+10;i++) input_poll();
        assert(!powered_off && !shutdown);
    } else if(scenario==48) {
        /* The screen's talk holds the turn; the update's card asks and the talk key clicks on it (a press and its
         * release in one poll, a PMU's PWR): the click is the update's and ends the screen's turn, and the key's next
         * press talks and its release ends that turn (no release kept back for the update). */
        muse_board=&choice_board; hold_region=true; talk_mode=MUSE_TALK_BOTH;
        muse_input_touch_talk(true); input_poll();                   /* the screen talks */
        assert(ptt(MUSE_PTT_DOWN)==1 && s_talk_down);
        test_update_prompt=true;
        choice_events=MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE; input_poll();   /* the click, on the card */
        assert(test_local_presses==1 && ptt(MUSE_PTT_UP)==1 && !s_talk_down);
        muse_input_touch_talk(false); input_poll();                  /* the screen's lift: nothing */
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1);
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* the key talks */
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==2 && !s_talk_down);
    } else if(scenario==49) {
        /* BOOT confirms an update prompt and stays held, then a face hold takes the turn (MUSE_BTN_TALK_HELD, as on
         * the Waveshare S3 1.46 / 1.43C / 1.85C, whose talk_by handover reports no release for BOOT): the update's held
         * BOOT release is dropped, so the face's release ends the turn in either release order and leaves no turn open. */
        muse_board=&choice_board; hold_region=false; talk_mode=MUSE_TALK_BOTH;
        test_update_prompt=true;
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* BOOT confirms the update and stays held */
        assert(test_local_presses==1 && !ptt(MUSE_PTT_DOWN) && !s_talk_down);
        choice_events=MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_HELD; input_poll();   /* face hold takes the turn (talk_by = TALK_FACE) */
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP) && s_talk_down);
        choice_events=0; input_poll();                               /* BOOT let go: board suppresses its release */
        assert(s_talk_down);
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();           /* face let go: must end the turn */
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1 && !s_talk_down);

        /* Reverse release order: face lifts first, then BOOT lifts. */
        queue.n=0; test_update_prompt=true;
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();
        assert(test_local_presses==2 && !ptt(MUSE_PTT_DOWN) && !s_talk_down);
        choice_events=MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_HELD; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP) && s_talk_down);
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();           /* face let go first */
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1 && !s_talk_down);
        choice_events=0; input_poll();                               /* BOOT let go after */
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1 && !s_talk_down);

        /* With Settings > Talk = Screen and button and the home hold region active: BOOT confirms, face hold talks,
         * board's MUSE_BTN_TALK_HELD shadows it and drops the held BOOT release; both lift and a follow-up turn closes. */
        queue.n=0; hold_region=true; test_update_prompt=true;
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();
        assert(test_local_presses==3 && !s_talk_down);
        muse_input_touch_talk(true); input_poll();
        choice_events=MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_HELD; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && !ptt(MUSE_PTT_UP) && s_talk_down);
        muse_input_touch_talk(false); choice_events=MUSE_BTN_TALK_RELEASE; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1 && !s_talk_down);
        choice_events=MUSE_BTN_TALK_PRESS; input_poll();             /* a follow-up key turn ends cleanly */
        choice_events=MUSE_BTN_TALK_RELEASE; input_poll();
        assert(ptt(MUSE_PTT_DOWN)==2 && ptt(MUSE_PTT_UP)==2 && !s_talk_down);
#if CONFIG_MUSE_MIRROR
    } else if(scenario==50) {
        /* Cable mirror: a talk press and release followed by a mirrored aux press before one poll must keep
         * TOUCH_TALK_UP, so the tap opens and closes one turn instead of leaving talk held. */
        muse_board=&aux_board; hold_region=true; talk_mode=MUSE_TALK_BOTH;
        muse_input_inject(MUSE_BTN_TALK_PRESS);
        muse_input_inject(MUSE_BTN_TALK_RELEASE);
        muse_input_inject(MUSE_BTN_AUX_PRESS);
        input_poll();
        assert(ptt(MUSE_PTT_DOWN)==1 && ptt(MUSE_PTT_UP)==1 && !s_talk_down);
#endif
    } else if(scenario==8) {
        /* The routing is StopWatch-with-calls only; other builds keep mute. */
        muse_board=&stopwatch_board;
        call=true; blue(); polls(DOUBLE_TICKS*2);
        assert(stopwatch ? (ends()==1 && speaker_toggles==0) : (!queue.n && speaker_toggles==1));
        /* Legacy AUX boards: a press in a call still sleeps (no call role). */
        muse_board=&board; queue.n=0;
        tap(); ticks(DOUBLE_TICKS*2); assert(!queue.n && slept==1);
    } else if(scenario==10) {
        /* A talk press within a call is a new hold, not a pending call. */
        muse_board=&stopwatch_board;
        call=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE);
        assert(!(atomic_load(&s_call_pending)!=0));
        call=false; blue(); assert(speaker_toggles==1 && !ends());
    } else if(scenario==14) {
        /* Each pending press owns its mark: clearing an older one (the voice
         * task finishing with it) leaves a newer press's mark, so blue still
         * hangs up the call that one will start. */
        muse_board=&stopwatch_board;
        talk_button(MUSE_BTN_TALK_PRESS); talk_button(MUSE_BTN_TALK_RELEASE);
        uint32_t first=queue.items[0].mark;
        talk_button(MUSE_BTN_TALK_PRESS);
        uint32_t second=queue.items[2].mark;
        assert(stopwatch ? (first && second && first!=second) : (!first && !second));
        muse_input_clear_call_pending(first);
        assert((atomic_load(&s_call_pending)!=0)==(bool)stopwatch);
        blue(); assert(stopwatch ? (ends()==1 && !speaker_toggles) : speaker_toggles==1);
        muse_input_clear_call_pending(second); assert(!atomic_load(&s_call_pending));
        muse_input_clear_call_pending(0); assert(!atomic_load(&s_call_pending));
    } else if(scenario==11) {
        /* A hang-up that can't be queued still ends the call: the input epoch
         * moves, which the voice task treats as hung up, and nothing is pending. */
        muse_board=&stopwatch_board;
        uint32_t epoch=muse_input_call_epoch();
        call=true; queue_full=true; blue(); queue_full=false;
        assert(!queue.n && speaker_toggles==(stopwatch ? 0 : 1));
        assert(stopwatch ? muse_input_call_epoch()!=epoch : muse_input_call_epoch()==epoch);
        assert(!(atomic_load(&s_call_pending)!=0));
    } else if(scenario==12) {
        /* Screen asleep mid-call (red short press): blue wakes it and hangs up. */
        muse_board=&stopwatch_board;
        call=true;
        dedicated_buttons(MUSE_BTN_POWER_PRESS); dedicated_buttons(MUSE_BTN_POWER_RELEASE);
        assert(asleep && !queue.n);   /* the call goes on with the screen off */
        blue(); assert(stopwatch ? (!asleep && ends()==1 && speaker_toggles==0) : (!asleep && speaker_toggles==0));
    } else if(scenario==13) {
        /* Red held in a call: the talk hold is released and the call ended
         * (muse_voice_shutdown) before power goes. */
        muse_board=&stopwatch_board;
        call=true; talk_button(MUSE_BTN_TALK_PRESS); assert(s_talk_down);
        dedicated_buttons(MUSE_BTN_POWER_PRESS); dedicated_buttons(MUSE_BTN_POWER_LONG);
        assert(!s_talk_down && shutdown==1 && powered_off==1 && !call);
        assert(queue.items[queue.n-1].type==MUSE_PTT_UP);
    } else if(scenario==22) {
        /* Display-only: nothing reads the queue, so a talk press never posts.
         * It still wakes the screen, selects in the menu and confirms pairing. */
        muse_board=&display_board;
        asleep=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE);
        assert(!asleep && !queue.n && !s_talk_down);
        for(int i=0;i<40;i++) { talk_button(MUSE_BTN_TALK_PRESS); talk_button(MUSE_BTN_TALK_RELEASE); }
        assert(!queue.n && !s_talk_down && !atomic_load(&s_call_pending));
        menu=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE);
        assert(!queue.n && selected==MUSE_MENU_SELECT);
        menu=false; pairing=true; talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE); assert(!queue.n);
#if CONFIG_MUSE_VOICE_NOTE_TOGGLE
    } else if(scenario==23) {
        /* A toggled note records with talk let go: no button hides it. */
        muse_input_note_toggled(true);
        tap(); ticks(DOUBLE_TICKS*2); assert(!asleep && !slept);              /* aux: no sleep */
        dedicated_buttons(MUSE_BTN_POWER_PRESS); dedicated_buttons(MUSE_BTN_POWER_RELEASE);
        assert(!asleep && !slept);                                           /* power: no sleep */
        muse_board=&keys_board; selected=-1;
        menu_button(true,true); menu_button(false,true); assert(selected==-1);   /* no menu */
        talk_button(MUSE_BTN_TALK_PRESS|MUSE_BTN_TALK_RELEASE);
        assert(selected==-1 && queue.n==2 && queue.items[0].type==MUSE_PTT_DOWN);   /* stops the note */
        muse_input_note_toggled(false);
        muse_board=&board; tap(); ticks(DOUBLE_TICKS); assert(asleep && slept==1);   /* sleeps again */
#endif
    } else if(scenario==9) {
        call=true; check_sleep(); assert(!asleep); call=false; check_sleep(); assert(asleep);
        /* On USB the screen times out as on battery (no USB keep-alive). */
        asleep=false; on_battery=false; check_sleep(); assert(asleep); on_battery=true;
    } else if(scenario==20) {
        /* Sleep when charged, through note_power() and check_sleep()
         * (sleep after 120 s, the last touch long ago), on a board whose
         * charger reports charge done. */
        clock_us=1000000000; idle_s=1000; own_turn=false; mode=MUSE_MODE_IDLE;
        muse_board=&done_board;
        /* USB x charged x setting: only USB + charged + Never holds. */
        for(int usb=0;usb<2;usb++) for(int done=0;done<2;done++) for(int never=0;never<2;never++) {
            on_battery=!usb; sleep_when_charged=!never;
            reading(false,50,false);   /* unplugged first: each case is a plug-in of its own */
            reading(usb,50,done); asleep=false; check_sleep();
            bool held=usb && done && never;
            assert(muse_input_charged_hold()==held && asleep==!held);
        }
        /* Never, charged on USB: a lit screen stays lit however long. */
        on_battery=false; sleep_when_charged=false; reading(true,50,true); asleep=false; slept=0;
        for(int s=0;s<600;s++) { check_sleep(); assert(!asleep); clock_us+=1000000; }
        /* The charger tops up after termination (done drops): the latch holds. */
        for(int s=0;s<300;s++) { reading(true,97,s%60<30 ? false : true); check_sleep(); assert(!asleep); clock_us+=1000000; }
        /* Unplugged: it lets go, and the usual timeout runs from there. */
        on_battery=true; reading(false,97,false); assert(!muse_input_charged_hold());
        clock_us+=1000000; check_sleep(); assert(!asleep);
        clock_us+=118000000; check_sleep(); assert(!asleep);              /* 119 s after */
        clock_us+=2000000; check_sleep(); assert(asleep && slept==1);     /* 121 s */
        /* Plugged in again: not held until the charger's next done (the
         * plug-in itself is a wake, and the usual timeout runs). */
        on_battery=false; reading(true,99,false); assert(!asleep && !muse_input_charged_hold());
        clock_us+=121000000; idle_s=121; check_sleep(); assert(asleep);
        idle_s=1000;
        /* Dark when it becomes charged stays dark: Never only holds a lit screen. */
        reading(true,99,true); assert(asleep && muse_input_charged_hold());
        for(int s=0;s<30;s++) { check_sleep(); assert(asleep); clock_us+=1000000; }
        /* "Charged" is tracked whatever the setting: only
         * unplug clears it. Never -> Always during a top-up: no hold (the usual
         * timeout), the latch kept; back at Never it holds at once. */
        reading(true,99,false); assert(muse_input_charged_hold());
        sleep_when_charged=true; check_sleep(); assert(!muse_input_charged_hold());
        reading(true,99,false); assert(!muse_input_charged_hold());
        sleep_when_charged=false; check_sleep(); assert(muse_input_charged_hold());
        reading(true,99,false); assert(muse_input_charged_hold());
        /* Charged at Always, the charger topping up, then Never: a lit screen
         * is held at once, with no reading in between. */
        on_battery=true; reading(false,99,false); on_battery=false;
        sleep_when_charged=true; reading(true,99,false); reading(true,100,true); assert(!muse_input_charged_hold());
        reading(true,99,false); assert(!muse_input_charged_hold());
        clock_us+=121000000; asleep=false; slept=0; check_sleep(); assert(asleep && slept==1);   /* Always: the usual timeout */
        asleep=false; sleep_when_charged=false;
        for(int s=0;s<300;s++) { check_sleep(); assert(!asleep && muse_input_charged_hold()); clock_us+=1000000; }
        /* Unplugged at Always: cleared; plugged again, no hold at Never until the next done. */
        sleep_when_charged=true; on_battery=true; reading(false,99,false); on_battery=false; reading(true,99,false);
        sleep_when_charged=false; check_sleep(); assert(!muse_input_charged_hold());
        reading(true,99,true); assert(muse_input_charged_hold());
        /* The charger's word, never the percentage: 100 % without done isn't charged. */
        reading(false,100,false); reading(true,100,false); assert(!muse_input_charged_hold());
        reading(true,0,true); assert(muse_input_charged_hold());
        /* A failed read isn't an unplug: the latch stays, but an unknown
         * reading holds nothing; a good one with USB
         * holds again at once, mid top-up, with no plug-in wake. */
        muse_power_t p=pw(true,50,true); note_power(&p,false); assert(!muse_input_charged_hold());
        asleep=true; reading(true,50,false); assert(muse_input_charged_hold() && asleep);   /* no wake on recovery */
        /* Failed reads while unplugged can't keep a lit screen on: the usual
         * timeout runs; the first good reading without USB clears the latch. */
        asleep=false; slept=0; note_power(&p,false);
        for(int s=0;s<121;s++) { note_power(&p,false); check_sleep(); clock_us+=1000000; }
        check_sleep(); assert(asleep && slept==1);
        asleep=false;
        on_battery=true; reading(false,50,false); on_battery=false; reading(true,50,false);
        assert(!muse_input_charged_hold());
        note_power(&p,false); assert(!muse_input_charged_hold());   /* nor does one make it charged */
        reading(true,50,true); assert(muse_input_charged_hold());
        /* Unplugged (done can't hold without USB), or a bench's as-if-battery. */
        on_battery=true; reading(false,100,true); assert(!muse_input_charged_hold());
        reading(true,100,true); assert(!muse_input_charged_hold());   /* on_battery still true: as if on battery */
        /* A plug-in is a wake: a dark screen on battery lights when USB arrives... */
        on_battery=true; reading(false,60,false); asleep=true; slept=0;
        on_battery=false; reading(true,60,false); assert(!asleep);
        /* ...a second reading on USB is no plug-in, and one on a lit screen restarts its timer. */
        asleep=true; reading(true,60,false); assert(asleep);
        reading(false,60,false); asleep=false; int before=pokes; reading(true,60,false); assert(pokes==before+1 && !asleep);
        /* A failed read in between keeps USB's state: no plug-in when it was in all along. */
        asleep=true; note_power(&p,false); reading(true,60,false); assert(asleep);
        /* The % fallback: 90 % takes, below 85 % lets go (hysteresis), unknown is not charged. */
        muse_board=&pct_board; on_battery=false; sleep_when_charged=false;
        int pcts[]={89,90,86,85,84,89,90,100,-1,95};
        bool want[]={0,1,1,1,0,0,1,1,0,1};
        for(int i=0;i<10;i++) { reading(true,pcts[i],false); assert(muse_input_charged_hold()==want[i]); }
        reading(false,95,false); assert(!muse_input_charged_hold());   /* unplugged */
        /* A board that can't tell: the setting is hidden and never holds. */
        muse_board=&board; reading(true,100,true); assert(!muse_input_charged_hold());
        muse_board=&done_board; sleep_when_charged=true; reading(true,100,true); assert(!muse_input_charged_hold());
    } else if(scenario==21) {
        /* Auto-sleep (#281): fresh activity must not sleep, the gadget's own
         * turn in an active mode must not sleep, and a stale clock in IDLE
         * still sleeps. */
        idle_s=10; check_sleep(); assert(!asleep);   /* just poked (e.g. by a turn) */
        idle_s=1000; own_turn=true;
        mode=MUSE_MODE_SPEAKING; check_sleep(); assert(!asleep);
        mode=MUSE_MODE_THINKING; check_sleep(); assert(!asleep);
        mode=MUSE_MODE_LISTENING; check_sleep(); assert(!asleep);
        own_turn=false; mode=MUSE_MODE_IDLE; clock_us+=121000000;
        check_sleep(); assert(asleep);   /* truly idle: sleeps */
    } else if(scenario==25) {
        /* muse_input_call(): a call asked for of the current epoch goes on the queue, and a sleeping screen (and a
         * resting voice task) wakes for it; with no room, nothing is asked and nothing woken. */
        asleep=true;
        assert(muse_input_call());
        assert(queue.n==1 && queue.items[0].type==MUSE_PTT_CALL && queue.items[0].epoch==muse_input_call_epoch());
        assert(!asleep);
        queue_full=true; asleep=true;
        assert(!muse_input_call() && asleep && queue.n==1);
        /* Locked: "Unlock to call" on a woken screen, as a call press, and nothing asked. */
        queue_full=false; locked=true; asleep=true;
        assert(!muse_input_call() && queue.n==1 && keypads==1 && !asleep);
    } else {
        fprintf(stderr, "unknown input scenario %d\n", scenario);
        return 2;
    }
    return 0;
}
