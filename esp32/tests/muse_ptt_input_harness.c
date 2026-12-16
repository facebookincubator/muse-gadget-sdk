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
/* The owned caption and its conditional replace, as muse_state.c's (tested with it in test_muse_caption_hint):
 * any other caption, the same text or a hint too, ends the owner's claim. */
static uint32_t caption_owner, caption_owners;
void muse_state_set_caption(const char *fmt,...) {
    va_list ap; va_start(ap,fmt); vsnprintf(caption,sizeof(caption),fmt,ap); va_end(ap); caption_owner=0;
}
void muse_state_set_hint(const char *text) { snprintf(caption,sizeof(caption),"%s",text); caption_owner=0; }
bool muse_state_caption_is_owned(void) { return caption_owner && caption[0]; }   /* as muse_state.c's */
bool muse_state_hint_pending(void) { return false; }
bool muse_state_caption(char *p,size_t n,uint32_t *v) { (void)v; snprintf(p,n,"%s",caption); return true; }
uint32_t muse_state_set_caption_owned(const char *fmt,...) {
    va_list ap; va_start(ap,fmt); vsnprintf(caption,sizeof(caption),fmt,ap); va_end(ap);
    return caption_owner=++caption_owners;
}
bool muse_state_replace_caption(uint32_t token, const char *text) {
    if (!token || token != caption_owner) return false;
    snprintf(caption,sizeof(caption),"%s",text); caption_owner=0; return true;
}
bool muse_voice_in_call(void) { return call; }
bool muse_voice_ptt_enabled(void) { return CONFIG_MUSE_BOARD_M5STACK_STOPWATCH && CONFIG_MUSE_REALTIME_VOICE && !notes_mode; }
bool muse_voice_resting(void) { return false; }
static int talk_releases;
void muse_voice_talk_released(void) { ++talk_releases; }
static int talk_presses;
void muse_voice_talk_pressed(void) { ++talk_presses; }   /* the barge-in pause at touch-down */
muse_talk_mode_t muse_settings_talk_mode(void) { return MUSE_TALK_BOTH; }
bool muse_ui_has_hold_region(void) { return false; }
static int ups_at_shutdown = -1;   /* MUSE_PTT_UPs posted by the time the shutdown began (its waits follow) */
void muse_voice_shutdown(int ms) {
    assert(ms==3000); ++shutdown; call=false;
    ups_at_shutdown=0; for(int i=0;i<queue.n;i++) ups_at_shutdown+=queue.items[i].type==MUSE_PTT_UP;
}
static int cancels;
void muse_voice_cancel_shutdown(void) { assert(shutdown > cancels); ++cancels; }   /* undoes a shutdown */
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
bool muse_link_confirm_key_press(void) { if (link_state != MUSE_LINK_CONFIRM) return false; ++confirm_keys; return true; }
bool muse_link_talk_press(void) { return pairing; }
bool muse_link_confirm_press(int64_t released_us, uint32_t down_seq) { (void)released_us; (void)down_seq; return pairing; }
uint32_t muse_link_prompt_seq(void) { return 0; }   /* the press-before-the-prompt rule: test_pairing_fresh_press */
bool muse_menu_is_open(void) { return menu; }
/* The passcode lock: unlocked unless a scenario locks it. lapse_due: "After 5 min" lapsed in the dark, applied at
 * the next press (muse_passcode_locked_at_press) or the UI's tick. */
static bool locked, lapse_due;
static int keypads;
bool muse_passcode_locked(void) { return locked; }
bool muse_passcode_locked_at_press(void) { locked |= lapse_due; lapse_due = false; return locked; }
void muse_passcode_request_keypad(muse_pass_why_t why) { assert(why==MUSE_PASS_WHY_TALK || why==MUSE_PASS_WHY_CALL); ++keypads; }
void muse_menu_key(muse_menu_key_t key) { selected=key; }
static int runs_ended;   /* muse_battery_recheck's answers that end a run, and muse_battery_call_off (below) */
static int runs_ended_at_off = -1;   /* how many had ended by the board's power_off */
static esp_err_t board_off(void) { assert(shutdown==1); ++powered_off; runs_ended_at_off=runs_ended; return ESP_FAIL; }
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
/* A board with its own low-battery cut (muse_board_t.power_off_low_battery): the readings its power-off
 * takes before the goodbye and after it, and the battery policy's answer for a confirmed shutdown
 * (muse_battery_recheck: a 5 % cutoff, called off at 6 %). */
static muse_power_t fresh[2];
static bool fresh_failed[2];
static int fresh_n, low_offs;
static void (*recheck_hook)(int n);   /* runs at each fresh reading: what the screen saw meanwhile */
static esp_err_t fresh_read(muse_power_t *p) {
    int i=fresh_n<2 ? fresh_n : 1; ++fresh_n;
    if(recheck_hook) recheck_hook(i);
    if(fresh_failed[i]) return ESP_FAIL;
    *p=fresh[i]; return ESP_OK;
}
bool muse_battery_recheck(const muse_power_t *p) {
    bool low=p && !p->usb && p->battery_pct>=0 && p->battery_pct<6;
    runs_ended+=!low; return low;
}
void muse_battery_call_off(const char *why) { (void)why; ++runs_ended; }
/* Its cut, which returns: cut_err, ESP_FAIL for one that failed (a write, a motion task that didn't stop) or
 * ESP_ERR_INVALID_STATE for one its own check refused (USB, the battery no longer low). */
static const char *cut_caption;   /* another task's caption landing while the cut runs */
static esp_err_t cut_err = ESP_FAIL;
static esp_err_t board_low_off(void) {
    assert(shutdown==1); ++low_offs;
    if (cut_caption) muse_state_set_caption("%s", cut_caption);
    return cut_err;
}
static const muse_board_t low_board={.touch=true,.talk_button="power",.power_off=board_off,.mic_init=board_mic,
    .read_power=fresh_read,.power_off_low_battery=board_low_off,.battery_shutdown_below_pct=5};
/* A board whose screen USB keeps on (muse_board_t.screen_on_external_power), its charger reporting done, and
 * a low-battery cut of its own. */
static const muse_board_t usb_on_board={.touch=true,.talk_button="power",.power_off=board_off,.mic_init=board_mic,
    .charged=MUSE_CHARGED_DONE,.screen_on_external_power=true,.read_power=fresh_read,
    .power_off_low_battery=board_low_off,.battery_shutdown_below_pct=5};
const muse_board_t *muse_board=&board;
static muse_power_t pw(bool usb, int pct, bool done) { return (muse_power_t){.usb=usb,.battery_pct=pct,.charge_done=done}; }
/* A confirmed low battery's power-off, as muse_battery.c asks for it: the UI's warning (its caption token),
 * then the request. */
static void low_off_asked(void) {
    muse_input_request_low_battery_off(muse_state_set_caption_owned("Battery empty, turning off"));
    s_low_battery_off_requested=false;
}
static void low_off(muse_power_t before, bool before_ok, muse_power_t after, bool after_ok) {
    fresh[0]=before; fresh_failed[0]=!before_ok; fresh[1]=after; fresh_failed[1]=!after_ok;
    fresh_n=shutdown=cancels=powered_off=low_offs=runs_ended=0; mode=MUSE_MODE_SPEAKING;
    low_off_asked();
    shut_down(true);
}
static void reading(bool usb, int pct, bool done) { muse_power_t p=pw(usb,pct,done); note_power(&p,true); }
/* The screen's talk control during the goodbye (the reading after it): pressed, let go, pressed again. */
static void tap_during_goodbye(int n) {
    if(n==1) { muse_input_touch_talk(true); muse_input_touch_talk(false); muse_input_touch_talk(true); }
}
static void release_during_read(int n) { if(n==0) muse_input_touch_talk(false); }

/* What one poll of the input task reaches (input_poll): quiet, on battery, nothing else under way. */
void esp_restart(void) { assert(0); }
const char *muse_audio_lock_holder(void) { return NULL; }
/* The battery meter's reading (its log and flash): what USB hold the screen saw by then. */
static int hold_at_meter = -1;
void muse_battery_note_power(const muse_power_t *p, bool on) { (void)p; (void)on; hold_at_meter=muse_input_charged_hold(); }
void muse_battery_note_state(bool screen_off, bool resting) { (void)screen_off; (void)resting; }
void muse_state_set_as_if_battery(bool on) { (void)on; }
/* muse_state's latest-reading USB and the hold it gives: on_battery true with USB stands for a bench nap. */
static bool state_usb;
void muse_state_set_power(const muse_power_t *p) { state_usb=p->usb; }
void muse_state_set_power_unknown(void) { state_usb=false; }
bool muse_state_usb_hold(void) { return state_usb && !on_battery; }
uint32_t muse_voice_quiet_ms(void) { return 0; }
const char *muse_voice_where(uint32_t *ms) { if (ms) *ms = 0; return "idle"; }
bool muse_link_confirm_dismiss(void) { return false; }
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
        assert(!queue.n && keypads==1);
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
    } else if(scenario==40) {
        /* A confirmed low battery (muse_input_request_low_battery_off): the board's own cut where it has one,
         * only while a fresh reading before the goodbye and after it is still low. */
        muse_board=&low_board; muse_input_request_low_battery_off(0);
        assert(s_low_battery_off_requested && !s_power_off_requested);
        muse_board=&board; s_low_battery_off_requested=false; muse_input_request_low_battery_off(0);
        assert(s_power_off_requested && !s_low_battery_off_requested);   /* none of its own: its power_off */
        s_power_off_requested=false; muse_board=&low_board;
        muse_power_t low=pw(false,4,false), usb=pw(true,4,false), back=pw(false,6,false);
        /* Low both times: the board's cut, here refused, and back as after any failed one, the run ended. */
        low_off(low,true,low,true);
        assert(fresh_n==2 && shutdown==1 && low_offs==1 && !powered_off && cancels==1 && runs_ended==1);
        assert(mode==MUSE_MODE_IDLE && !strcmp(caption,"Couldn't power off"));   /* in place of its "Goodbye!" */
        cut_caption="NO REPLY FROM MUSE"; low_off(low,true,low,true); cut_caption=NULL;
        assert(low_offs==1 && !strcmp(caption,"NO REPLY FROM MUSE"));   /* a newer caption stays */
        /* Refused by the cut's own check: called off as at the rechecks, its "Goodbye!" gone, the run ended. */
        cut_err=ESP_ERR_INVALID_STATE; low_off(low,true,low,true);
        assert(low_offs==1 && cancels==1 && runs_ended==1 && mode==MUSE_MODE_IDLE && !caption[0]);
        cut_caption="NO REPLY FROM MUSE"; low_off(low,true,low,true); cut_caption=NULL; cut_err=ESP_FAIL;
        assert(low_offs==1 && !strcmp(caption,"NO REPLY FROM MUSE"));   /* a newer caption stays */
        /* USB, the gauge back at 6 % or a failed read before the goodbye: nothing ends, and the warning goes. */
        muse_power_t before[]={usb,back,low};
        for(int i=0;i<3;i++) {
            low_off(before[i],i<2,low,true);
            assert(fresh_n==1 && !shutdown && !low_offs && !powered_off && mode==MUSE_MODE_SPEAKING && !caption[0]);
        }
        /* ...but a caption set since (a turn's) stays, even the same text written again. */
        low_off_asked(); muse_state_set_caption("LISTENING"); fresh[0]=usb; fresh_n=0; shut_down(true);
        assert(fresh_n==1 && !strcmp(caption,"LISTENING"));
        low_off_asked(); muse_state_set_caption("Battery empty, turning off"); fresh_n=0; shut_down(true);
        assert(fresh_n==1 && !strcmp(caption,"Battery empty, turning off"));
        /* ...after it: what the goodbye ended comes back, its "Goodbye!" goes, and nothing is cut. */
        for(int i=0;i<2;i++) {
            low_off(low,true,i ? low : usb,!i);
            assert(fresh_n==2 && shutdown==1 && cancels==1 && !low_offs && !powered_off && mode==MUSE_MODE_IDLE);
            assert(!caption[0]);
        }
        /* A person's power-off takes the board's power_off, with no rechecks. */
        fresh_n=shutdown=cancels=0; power_off(); assert(powered_off==1 && !fresh_n && !low_offs);
    } else if(scenario==41) {
        /* USB keeps this board's screen on, by the latest reading (power_sample), except as if on battery (a
         * bench nap), after a failed read (unknown power) or while it powers off. */
        muse_board=&usb_on_board; sleep_when_charged=true; on_battery=false; asleep=true;
        fresh[0]=fresh[1]=pw(true,50,false); fresh_n=0;
        power_sample(); on_battery=true; check_sleep(); assert(asleep && !muse_input_charged_hold());
        on_battery=false; fresh_failed[1]=true; power_sample();
        check_sleep(); assert(asleep && !muse_input_charged_hold());
        fresh_failed[1]=false; power_sample(); assert(hold_at_meter==1);   /* held before the meter's work */
        mode=MUSE_MODE_OFF; check_sleep(); assert(asleep);
        mode=MUSE_MODE_IDLE; check_sleep(); assert(!asleep && muse_input_charged_hold());
        /* Unplugged while a pairing prompt shows, well past the timeout, the prompt then going (the link
         * dropped): the battery timeout (120 s here) runs from the reading that showed the unplug. */
        link_state=MUSE_LINK_CONFIRM; check_sleep(); clock_us+=200000000; check_sleep();
        on_battery=true; fresh[1]=pw(false,50,false); power_sample();
        assert(!muse_input_charged_hold() && hold_at_meter==0);
        clock_us+=1000000; link_state=MUSE_LINK_ONLINE;
        check_sleep(); assert(!asleep);
        clock_us+=118000000; check_sleep(); assert(!asleep);
        clock_us+=2000000; check_sleep(); assert(asleep);
        /* A low-battery power-off's recheck that finds USB: held at once, before the next regular reading;
         * one that fails: unknown, no hold. Neither counts as a reading of the battery meter's. */
        asleep=false; hold_at_meter=-1; on_battery=false;
        low_off(pw(true,4,false),true,pw(false,4,false),true);
        assert(fresh_n==1 && muse_input_charged_hold() && hold_at_meter==-1);
        low_off(pw(true,4,false),false,pw(false,4,false),true);
        assert(fresh_n==1 && !muse_input_charged_hold() && hold_at_meter==-1);
    } else if(scenario==42) {
        /* A person's power-off and a low-battery one asked for in one poll: the person's goes, the low-battery
         * one's run of readings (and its marker) ended before it. A board with no low-battery cut of its own:
         * its power_off, as before. */
        muse_board=&low_board; s_power_off_requested=true; s_low_battery_off_requested=true;
        power_requests();
        assert(powered_off==1 && shutdown==1 && !fresh_n && !low_offs && runs_ended==1 && runs_ended_at_off==1);
        assert(!s_power_off_requested && !s_low_battery_off_requested);
        muse_board=&board; shutdown=powered_off=cancels=runs_ended=0;
        muse_input_request_low_battery_off(0); power_requests();
        assert(powered_off==1 && !runs_ended);
    } else if(scenario==43) {
        /* A talk press held (a voice note recording) when a low-battery power-off goes ahead: its release is
         * posted before the shutdown waits out the calls and the goodbye, so the note records nothing past it;
         * called off after the goodbye, the press stays ended. A person's power-off does the same. */
        muse_board=&low_board; mode=MUSE_MODE_LISTENING;
        talk_button(MUSE_BTN_TALK_PRESS); assert(s_talk_down && queue.n==1 && queue.items[0].type==MUSE_PTT_DOWN);
        fresh[0]=pw(false,4,false); fresh[1]=pw(true,4,false); fresh_failed[0]=fresh_failed[1]=false;
        fresh_n=shutdown=cancels=0; low_off_asked(); shut_down(true);
        assert(shutdown==1 && cancels==1 && ups_at_shutdown==1 && !s_talk_down);
        assert(queue.n==2 && queue.items[1].type==MUSE_PTT_UP);
        queue.n=0; talk_button(MUSE_BTN_TALK_PRESS); assert(s_talk_down && queue.n==1);
        shutdown=cancels=powered_off=0; power_off();
        assert(powered_off==1 && ups_at_shutdown==1 && !s_talk_down && queue.items[1].type==MUSE_PTT_UP);
    } else if(scenario==44) {
        /* The screen's talk control tapped during a low-battery power-off's goodbye (the input task held up),
         * then the power-off called off: the queued press starts nothing, a queued release is kept. */
        muse_board=&low_board; mode=MUSE_MODE_IDLE;
        fresh[0]=pw(false,4,false); fresh[1]=pw(true,4,false); fresh_failed[0]=fresh_failed[1]=false;
        recheck_hook=tap_during_goodbye;
        fresh_n=shutdown=cancels=0; low_off_asked(); shut_down(true);
        assert(shutdown==1 && cancels==1);
        unsigned left=atomic_load(&s_touch_talk_events);
        assert(!(left & MUSE_BTN_TALK_PRESS) && (left & MUSE_BTN_TALK_RELEASE));
        /* Called off before the goodbye (nothing held up for long): a release queued meanwhile still counts. */
        atomic_store(&s_touch_talk_events, 0); recheck_hook=release_during_read;
        fresh[0]=pw(true,4,false); fresh_n=shutdown=cancels=0; low_off_asked(); shut_down(true);
        assert(!shutdown && (atomic_load(&s_touch_talk_events) & MUSE_BTN_TALK_RELEASE));
        recheck_hook=NULL;
    } else {
        fprintf(stderr, "unknown input scenario %d\n", scenario);
        return 2;
    }
    return 0;
}
