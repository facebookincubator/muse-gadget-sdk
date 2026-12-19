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
 * The Voice PE's call loop (run_call in main/voice.c) against fakes of the
 * board, the player and the call, for test_muse_voice_call.py: the mute switch
 * is the privacy gate, so no captured audio may be handed on once it's on,
 * and no caller text may reach the log.
 */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host_compat.h"

/* Logged lines, to check none carries caller text. */
static char s_log[8192];
static void fake_log(const char *fmt, ...)
{
    size_t n = strlen(s_log);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_log + n, sizeof(s_log) - n, fmt, ap);
    va_end(ap);
    strlcat(s_log, "\n", sizeof(s_log));
}
#define ESP_LOGE(tag, ...) fake_log(__VA_ARGS__)
#define ESP_LOGW(tag, ...) fake_log(__VA_ARGS__)
#define ESP_LOGI(tag, ...) fake_log(__VA_ARGS__)
#define MUSE_FAKE_LOG_DEFINED

#include "../main/voice.c"

/* ---- FreeRTOS ---- */

struct fake_queue {
    int items[16];
    int n;
};

QueueHandle_t xQueueCreate(size_t length, size_t item)
{
    (void)length;
    assert(item == sizeof(int));
    return calloc(1, sizeof(struct fake_queue));
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    (void)wait;
    if (q->n == 16) return pdFALSE;
    memcpy(&q->items[q->n++], item, sizeof(int));
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait)
{
    (void)wait;
    if (!q->n) return pdFALSE;
    memcpy(item, &q->items[0], sizeof(int));
    memmove(q->items, q->items + 1, (size_t)--q->n * sizeof(int));
    return pdTRUE;
}

BaseType_t xQueuePeek(QueueHandle_t q, void *item, TickType_t wait)
{
    (void)wait;
    if (!q->n) return pdFALSE;
    memcpy(item, &q->items[0], sizeof(int));
    return pdTRUE;
}

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, unsigned prio, TaskHandle_t *out)
{
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)out;
    return pdPASS;
}

BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, unsigned prio,
                               TaskHandle_t *out, uint32_t caps)
{
    (void)caps;
    return xTaskCreate(fn, name, stack, arg, prio, out);
}

static int64_t s_now = 1000000;
void vTaskDelay(TickType_t ticks) { s_now += (int64_t)ticks * 1000; }
void vTaskSuspend(TaskHandle_t task) { (void)task; abort(); }
int64_t esp_timer_get_time(void) { return s_now; }
void *heap_caps_malloc_prefer(size_t size, size_t num, ...) { (void)num; return malloc(size); }

/* ---- The board, LEDs, settings ---- */

static bool s_muted;
static bool s_read_muted;   /* the switch was on when the last capture finished */
static int s_reads, s_mute_on_read = -1, s_mute_after_read = -1;
static int s_release_on_read = -1;   /* the button is let go while this chunk is captured (the button task's call) */
static int s_fail_on_read = -1;      /* this chunk's read fails (the I2S read times out) */
static int s_quiet_from = -1;        /* from this chunk on, the room is silent */
static void (*s_on_read)(int read);  /* another task's doing while this chunk is captured */
static bool on_press(bool pressed);
static char s_seq[512];               /* D down, U up, B begin, A audio, E end: what the client side saw, in order */
static void seq(char c) { size_t n = strlen(s_seq); if (n + 1 < sizeof(s_seq)) { s_seq[n] = c; s_seq[n + 1] = 0; } }

static int s_mic_starts;
esp_err_t voice_board_mic_start(void) { s_mic_starts++; return ESP_OK; }
void voice_board_mic_stop(void) {}
size_t voice_board_mic_read(int16_t *pcm, size_t frames, int *peak)
{
    s_now += 20000;   /* the read blocks for the chunk */
    s_reads++;
    if (s_reads == s_fail_on_read) {
        *peak = 0;
        return 0;
    }
    if (s_reads == s_mute_on_read) {
        s_muted = true;   /* the switch goes on while this chunk is captured */
    }
    if (s_reads == s_release_on_read) {
        on_press(false);
    }
    if (s_on_read) s_on_read(s_reads);
    bool quiet = s_quiet_from >= 0 && s_reads >= s_quiet_from;
    for (size_t i = 0; i < frames; i++) pcm[i] = quiet ? 0 : (int16_t)(i % 2 ? 3000 : -3000);
    *peak = 3000;
    s_read_muted = s_muted;
    return frames;
}
bool voice_board_muted(void)
{
    bool m = s_muted;
    if (s_reads == s_mute_after_read) {
        s_muted = true;   /* goes on right after this check */
    }
    return m;
}
bool voice_board_echo_cancelled(void) { return false; }
void voice_board_set_volume(int percent) { (void)percent; }
int voice_board_dial_steps(void) { return 0; }
esp_err_t voice_board_init(void) { return ESP_OK; }

esp_err_t voice_player_init(void) { return ESP_OK; }
void voice_player_begin(void) {}
esp_err_t voice_player_write(const int16_t *pcm, size_t samples) { (void)pcm; (void)samples; return ESP_OK; }
void voice_player_end(void) {}
bool voice_player_wait(int timeout_ms) { (void)timeout_ms; return true; }
void voice_player_stop(void) {}
bool voice_player_started(void) { return false; }
size_t voice_player_queued(void) { return 0; }

static led_voice_t s_led_voice;
void led_status_set_voice(led_voice_t voice) { s_led_voice = voice; }
void led_status_set_level(float level) { (void)level; }
void led_status_show_volume(int percent) { (void)percent; }
bool config_get_str(const char *key, char *out, size_t cap) { (void)key; (void)out; (void)cap; return false; }
bool config_set_str(const char *key, const char *value) { (void)key; (void)value; return true; }
void button_set_press_cb(button_press_cb cb) { (void)cb; }
void voice_chat_refresh(void) {}
bool link_pairing_confirmation_required(void) { return false; }

/* ---- Muse's session and the call ---- */

static int s_audio_calls, s_audio_while_muted, s_end_calls, s_polls;
static bool s_ended;

void muse_chat_start(void) {}
bool muse_chat_ready(void) { return true; }
static bool (*s_turn_guard)(void);   /* muse_chat_turn_guard: what the session asks before each part */
void muse_chat_turn_begin(void) { s_turn_guard = NULL; }
void muse_chat_turn_guard(bool (*wanted)(void)) { s_turn_guard = wanted; }
static int s_turn_audio, s_turn_audio_muted, s_turn_ends, s_turn_cancels;
void muse_chat_turn_audio(const int16_t *pcm, size_t frames)
{
    (void)pcm; (void)frames;
    s_turn_audio++;
    if (s_read_muted) s_turn_audio_muted++;
}
#if CONFIG_MUSE_WAKEWORD_ENABLE
static bool s_disable_on_end;   /* listening is turned off right after the note's end is queued */
static int s_guard_at_end = -1;  /* the note's guard then: -1 none, else its answer before the off */
static bool wake_word_console_off(void);
#endif
void muse_chat_turn_end(void)
{
    s_turn_ends++;
#if CONFIG_MUSE_WAKEWORD_ENABLE
    s_guard_at_end = s_turn_guard ? s_turn_guard() : -1;
    if (s_disable_on_end) (void)wake_word_console_off();
#endif
}
void muse_chat_turn_cancel(void) { s_turn_cancels++; }
/* A sent turn's reply is done at once (no audio). */
muse_chat_ev_t muse_chat_turn_event(char *text, size_t cap)
{
    if (!s_turn_ends || !cap) return MUSE_CHAT_EV_NONE;
    static int done;
    if (done++) return MUSE_CHAT_EV_NONE;
    text[0] = '\0';
    return MUSE_CHAT_EV_DONE;
}
size_t muse_chat_turn_read(int16_t *pcm, size_t frames, int wait_ms) { (void)pcm; (void)frames; (void)wait_ms; return 0; }

static bool s_calls_off;   /* a board where a tap starts no call (case 30) */
bool muse_voice_call_ready(void) { return !s_calls_off; }
static int s_call_starts;
void muse_voice_call_start(void) { s_call_starts++; }
void muse_voice_call_end(void) { s_end_calls++; }
bool muse_voice_call_audio(const int16_t *pcm, size_t frames)
{
    (void)pcm; (void)frames;
    s_audio_calls++;
    if (s_read_muted) s_audio_while_muted++;   /* captured with the switch on */
    return true;
}
size_t muse_voice_call_read(int16_t *pcm, size_t frames, bool *flushed)
{
    (void)pcm; (void)frames;
    *flushed = false;
    return 0;
}
muse_voice_call_ev_t muse_voice_call_event(char *text, size_t cap)
{
    s_polls++;
    if (s_polls == 1) {
        text[0] = '\0';
        return MUSE_VOICE_CALL_EV_READY;
    }
    if (s_polls == 3) {
        strlcpy(text, "SECRET CALLER WORDS", cap);
        return MUSE_VOICE_CALL_EV_HEARD;
    }
    if (s_end_calls && !s_ended) {
        s_ended = true;
        strlcpy(text, "CALL ENDED", cap);
        return MUSE_VOICE_CALL_EV_ENDED;
    }
    return MUSE_VOICE_CALL_EV_NONE;
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
/* musegadgets BLE around the real route decision (mg_route.c). */
#include "mg_route.h"
static mg_policy_t s_policy = MG_POLICY_AUTO;
static bool s_client;
static int s_mg_begins, s_mg_ends;
static mg_route_t s_mg_route = MG_ROUTE_NONE;
mg_route_t mg_voice_route(bool wifi_ready)
{
    mg_route_inputs_t in = { .wifi_ready = wifi_ready, .client_connected = s_client, .client_ready = s_client,
                             .ptt_enabled = s_client };
    return mg_route_decide(s_policy, &in);
}
static bool s_refuse_down;   /* the gadget refuses a button_down (its capture queue full with an earlier close) */
static int s_press_refused;
bool mg_voice_gesture(bool down)
{
    if (down && s_refuse_down) {
        seq('R');
        return false;
    }
    seq(down ? 'D' : 'U');
    return s_client;
}
void mg_voice_press_refused(void) { s_press_refused++; }
bool mg_voice_held_begin(void) { return false; }   /* the held live turn: test_mg_ble's */
bool mg_voice_begin(mg_route_t route, bool from_client) { (void)from_client; s_mg_begins++; s_mg_route = route; seq('B'); return true; }
static int s_mg_audio, s_mg_audio_muted, s_mg_kept = -1;
static int s_link_drop_at = -1;   /* the client's link drops at this mg_voice_audio (the capture ends there) */
static bool s_linked, s_linked_stays;
bool mg_voice_audio(const int16_t *pcm, size_t frames)
{
    (void)pcm; (void)frames;
    s_mg_audio++;
    seq('A');
    if (s_read_muted) s_mg_audio_muted++;
    if (s_mg_audio == s_link_drop_at) {
        s_linked = s_linked_stays;
        return false;
    }
    return true;
}
bool mg_voice_client_linked(void) { return s_linked; }
bool mg_ble_haptic_talk_cue(uint16_t ms) { (void)ms; return false; }
void mg_voice_end(bool keep) { s_mg_kept = keep; s_mg_ends++; seq('E'); }
bool mg_voice_capture_requested(void) { return false; }
void mg_voice_claim(bool claim) { (void)claim; }
void mg_voice_claim_turn(bool on) { (void)on; }
bool mg_voice_playing(void) { return false; }
bool mg_voice_audible(void) { return false; }
bool mg_voice_client_reports_state(void) { return true; }
void mg_voice_face(const char *what) { (void)what; }
#endif


#if CONFIG_MUSE_WAKEWORD_ENABLE
/* "Hey Muse" on this path: main/wake_word.c (its own object) over these fakes, and voice.c's listen and
 * hands-free note around it. */
#include "esp_app_desc.h"
#include "muse_wakeword_glue.h"
#include "nvs.h"
#include "ww_runner.h"

/* NVS: the one key wake_word.c keeps ("muse"/"ww_on"), and a storage that can fail. */
static int s_nvs_ww = -1;   /* -1: no entry */
static bool s_nvs_fails;
esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *out)
{
    (void)mode;
    assert(!strcmp(name, "muse"));
    *out = 1;
    return s_nvs_fails ? ESP_FAIL : ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out)
{
    (void)h;
    assert(!strcmp(key, "ww_on"));
    if (s_nvs_ww < 0) return ESP_ERR_NVS_NOT_FOUND;
    *out = (uint8_t)s_nvs_ww;
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t value)
{
    (void)h;
    assert(!strcmp(key, "ww_on"));
    s_nvs_ww = value;
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    (void)h;
    assert(!strcmp(key, "ww_on"));
    if (s_nvs_ww < 0) return ESP_ERR_NVS_NOT_FOUND;
    s_nvs_ww = -1;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
void nvs_close(nvs_handle_t h) { (void)h; }
const char *esp_err_to_name(esp_err_t err) { (void)err; return "ESP_FAIL"; }
const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t desc = {.version = "test"};
    return &desc;
}
void *heap_caps_malloc(size_t size, uint32_t caps) { (void)caps; return malloc(size); }
void heap_caps_free(void *p) { free(p); }
size_t heap_caps_get_free_size(uint32_t caps) { (void)caps; return 0; }

/* The model: hears "Hey Muse" at the s_wake_at-th chunk it's fed. */
struct ww_runner { int fed; };
static int s_wake_at = -1;
ww_runner_t *ww_runner_create(const ww_config_t *cfg) { (void)cfg; return calloc(1, sizeof(ww_runner_t)); }
void ww_runner_destroy(ww_runner_t *r) { free(r); }
void ww_runner_reset(ww_runner_t *r) { (void)r; }
bool ww_runner_ok(ww_runner_t *r) { return r != NULL; }
ww_event_t ww_runner_feed(ww_runner_t *r, const int16_t *pcm, size_t frames)
{
    (void)pcm; (void)frames;
    return ++r->fed == s_wake_at ? WW_EVENT_WAKE : WW_EVENT_NONE;
}

/* The ring, and the note's audio as Muse's session takes it. */
static bool s_led_listening;
void led_status_set_wake_listening(bool on) { s_led_listening = on; }
void led_status_show_wake_word(bool on) { (void)on; }
static size_t s_note_frames;   /* every frame handed to the turn, pre-roll included */
size_t muse_chat_turn_audio_wait(const int16_t *pcm, size_t frames, int wait_ms)
{
    (void)pcm; (void)wait_ms;
    s_note_frames += frames;
    return frames;
}

static bool wake_word_console_off(void) { return wake_word_console("wake.off"); }

/* Listening on, through the USB console's own words, as the web flasher sends them. */
static void listening_on(void)
{
    assert(wake_word_init());
    assert(wake_word_console("wake.on"));
    assert(wake_word_enabled() && s_nvs_ww == 1);
}

/* A wake heard on the 3rd chunk of a listen, and its turn run. */
static int s_wake_chunk = 3;   /* the chunk the wake is heard at: the pre-roll before it */
static void hands_free_turn(void)
{
    s_wake_at = s_wake_chunk;
    assert(wake_word_wait() == WAKE_WAIT_WAKE);
    s_wake_triggered = true;
    while (run_turn()) s_wake_triggered = false;
}

/* Another task turns listening off, then on again, while this chunk is captured. */
static int s_toggle_at = -1;
static bool s_toggle_back_on;
static void toggle_on_read(int read)
{
    if (read != s_toggle_at) return;
    assert(wake_word_console("wake.off"));
    if (s_toggle_back_on) assert(wake_word_console("wake.on"));
}

/* The talk button goes down at one chunk and up at another. */
static int s_press_at = -1, s_lift_at = -1;
static void button_on_read(int read)
{
    if (read == s_press_at) assert(on_press(true));
    if (read == s_lift_at) on_press(false);
}

static bool s_seen_listening;
static void ring_on_read(int read)
{
    if (s_led_listening) s_seen_listening = true;
    if (read == 4) assert(wake_word_console("wake.off"));
}

static int wake_case(int which)
{
    atomic_store(&s_ready, true);
    if (which == 27) {
        /* Asked before boot has loaded the setting (the console comes up first): the saved one. */
        s_nvs_ww = 1;
        assert(wake_word_console("status"));
        return 0;
    }
    if (which == 20) {
        /* Listening off and no press: the wait comes back with nothing, for the voice task to wait again at
         * once (a press after it isn't held up); a mic that fails is an error, for the short back-off. */
        assert(wake_word_init());
        assert(wake_word_wait() == WAKE_WAIT_IDLE);
        assert(wake_word_console("wake.on"));
        s_fail_on_read = s_reads + 1;
        assert(wake_word_wait() == WAKE_WAIT_ERROR);
        printf("ok no press: idle, a failed mic: error\n");
        return 0;
    }
    listening_on();
    if (which == 21 || which == 22) {
        /* Turned off during a hands-free note (22: and on again at once): the chunk captured then and
         * none after reach Muse, and the note is dropped, not sent. */
        s_on_read = toggle_on_read;
        s_toggle_back_on = which == 22;
        s_toggle_at = 3 + 1 + 5;   /* the listen's 3, the 1 that starts the speech, then 5 into the note */
        hands_free_turn();
        assert(s_turn_cancels == 1 && !s_turn_ends);
        assert(s_turn_audio == 4);   /* note chunks 1-4; the 5th was captured as it went off */
        printf("ok turned off%s mid-note: %d chunks, dropped\n", which == 22 ? " and on" : "", s_turn_audio);
        return 0;
    }
    if (which == 23) {
        /* The talk button pressed during a hands-free note holds it through a pause: the note ends at
         * the release (and its tail), not at the silence. */
        s_on_read = button_on_read;
        s_press_at = 3 + 1 + 3;   /* the note's 3rd chunk */
        s_quiet_from = s_press_at + 1;   /* 0.8 s of silence follows, past the 0.7 s that ends a note */
        s_lift_at = s_quiet_from + 40;
        hands_free_turn();
        assert(s_turn_ends == 1 && !s_turn_cancels);
        assert(s_reads >= s_lift_at && s_reads <= s_lift_at + 14);   /* the release's 250 ms tail */
        assert(!strstr(s_log, "capture limit reached"));
        printf("ok held through %d silent chunks, ended at the release\n", s_lift_at - s_quiet_from);
        return 0;
    }
    if (which == 29) {
        /* The talk button pressed while the wake waits for speech: the wake gives way and sends nothing; the
         * press, left queued, is a turn of its own, here a held note with none of the wake's audio. */
        s_on_read = button_on_read;
        s_quiet_from = 4;   /* nothing said after "Hey Muse" */
        s_press_at = 5;
        s_lift_at = s_press_at + 40;
        hands_free_turn();
        assert(!s_turn_ends && !s_note_frames);
        assert(wake_word_wait() == WAKE_WAIT_PRESS);
        s_wake_triggered = false;
        while (run_turn()) {
        }
        assert(s_turn_ends == 1 && !s_note_frames && !s_call_starts);
        assert(s_reads >= s_lift_at && s_reads <= s_lift_at + 14);
        printf("ok a press in the wait is its own turn: %d chunks\n", s_turn_audio);
        return 0;
    }
    if (which == 31) {
        /* The press comes during the read that hears speech: the press wins, and none of the wake's audio goes. */
        s_on_read = button_on_read;
        s_calls_off = true;
        s_wake_chunk = 20;
        s_press_at = 21;   /* the first read of the wait, which hears speech (nothing is quiet) */
        s_lift_at = s_press_at + 5;
        hands_free_turn();
        assert(!s_turn_ends && !s_note_frames);
        assert(wake_word_wait() == WAKE_WAIT_PRESS);
        s_wake_triggered = false;
        while (run_turn()) {
        }
        assert(!s_turn_ends && !s_note_frames && !s_call_starts);
        printf("ok a press during the voiced read wins\n");
        return 0;
    }
    if (which == 28) {
        /* Turned off once the note's end is queued: the note's guard, which the session asks before each part
         * (test_muse_voice_note), says no from then on, so whatever is still queued doesn't go. A note that had
         * all gone still gets its reply. */
        s_disable_on_end = true;
        hands_free_turn();
        assert(s_turn_ends == 1 && !s_turn_cancels);
        assert(s_guard_at_end == 1 && s_turn_guard && !s_turn_guard());
        printf("ok turned off after the end: the guard says no\n");
        return 0;
    }
    if (which == 30) {
        /* A tap (100 ms) while the wake waits for speech, after a wake with 400 ms of pre-roll: nothing of the
         * wake's audio goes, and the tap is a tap (here, with no calls, too short), never a note. */
        s_on_read = button_on_read;
        s_calls_off = true;
        s_wake_chunk = 20;
        s_quiet_from = 1;
        s_press_at = 22;
        s_lift_at = s_press_at + 5;
        hands_free_turn();
        assert(!s_turn_ends && !s_note_frames);
        assert(wake_word_wait() == WAKE_WAIT_PRESS);
        s_wake_triggered = false;
        while (run_turn()) {
        }
        assert(!s_turn_ends && !s_note_frames && !s_call_starts);
        assert(strstr(s_log, "press too short"));
        printf("ok a tap in the wait sends no audio\n");
        return 0;
    }
    if (which == 24) {
        /* Speech that never stops: the note ends at the hands-free limit (2 s in this build), not the
         * button's 15 s. */
        hands_free_turn();
        assert(s_turn_ends == 1);
        /* The limit is the speech's, after the pre-roll (which can be a whole second). */
        size_t speech = (size_t)s_turn_audio * CAPTURE_CHUNK;
        assert(s_note_frames > 0 && speech == (size_t)VOICE_MIC_RATE * CONFIG_MUSE_WAKEWORD_MAX_CAPTURE_MS / 1000);
        assert(strstr(s_log, "capture limit reached"));
        printf("ok capped at %zu frames of speech after %zu of pre-roll\n", speech, s_note_frames);
        return 0;
    }
    if (which == 25) {
        /* The ring shows listening while the model hears the mic, and not once the listen has ended
         * (here: turned off at the 4th chunk). */
        s_on_read = ring_on_read;
        assert(wake_word_wait() == WAKE_WAIT_IDLE);
        assert(s_seen_listening && !s_led_listening);
        printf("ok ring: listening shown, then cleared\n");
        return 0;
    }
    if (which == 26) {
        /* wake.off that can't be saved stops listening now and says it wasn't saved (the next boot would
         * listen again); the status reports the saved setting, still on. */
        s_nvs_fails = true;
        assert(wake_word_console("wake.off"));
        assert(!wake_word_enabled());
        s_nvs_fails = false;
        assert(wake_word_console("status"));
        return 0;
    }
    return 2;
}
#endif

static void reset(void)
{
    s_muted = s_read_muted = false;
    s_reads = s_audio_calls = s_audio_while_muted = s_end_calls = s_polls = 0;
    s_mute_on_read = s_mute_after_read = -1;
    s_ended = false;
    s_log[0] = '\0';
    s_seq[0] = '\0';
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    s_events = xQueueCreate(8, sizeof(voice_evt_t));
    int which = atoi(argv[1]);
    reset();
    if (which == 0) {
        /* The switch goes on during the 5th capture: that chunk and every one after stay put. */
        s_mute_on_read = 5;
    } else if (which == 1) {
        /* ...or right after a check: the chunk captured before it may go, the next may not. */
        s_mute_after_read = 5;
    } else if (which == 14 || which == 15) {
        /* A Wi-Fi press: only the audio up to the release counts toward the 300 ms minimum, not the
         * 250 ms tail. 14, let go at the 14th chunk (280 ms): a tap, so a live call and no note; 15,
         * let go at the 25th chunk (500 ms): a note. The switch goes on at the 60th capture, past
         * either capture, to hang up a call. */
        s_release_on_read = which == 14 ? 14 : 25;
        s_mute_on_read = 60;
        atomic_store(&s_ready, true);
        assert(on_press(true));
        assert(!run_turn());
        if (which == 14) {
            assert(s_call_starts == 1 && s_end_calls == 1 && s_turn_cancels == 1 && !s_turn_ends);
        } else {
            assert(!s_call_starts && s_turn_ends == 1 && !s_turn_cancels);
        }
        printf("ok %s\n", which == 14 ? "280 ms + tail: a call" : "500 ms: a note");
        return 0;
    } else if (which == 16) {
        /* A Wi-Fi press whose 5th read fails while the button is still down: a failed turn, not a
         * tap, so no call and no note. */
        s_fail_on_read = 5;
        s_mute_on_read = 60;
        atomic_store(&s_ready, true);
        assert(on_press(true));
        assert(!run_turn());
        assert(!s_call_starts && !s_turn_ends && s_turn_cancels == 1 && s_led_voice == LED_VOICE_ERROR);
        printf("ok a failed capture is no tap\n");
        return 0;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    } else if (which >= 2 && which <= 4) {
        /* A press, released at once (a tap), routed as the policy says: to the
         * phone over BLE, or on Wi-Fi to Muse, where a tap is a realtime call
         * (the mute switch then hangs it up, at the 20th capture: past the tap's 250 ms tail, ~13 captures,
         * which the switch would otherwise cancel before any call). */
        s_policy = which == 4 ? MG_POLICY_WIFI_ONLY : MG_POLICY_AUTO;
        s_client = which != 3;
        s_mute_on_read = 20;
        atomic_store(&s_ready, true);
        assert(on_press(true));
        on_press(false);
        assert(!run_turn());
        if (which == 2) {
            /* A tap to the phone sends nothing at all (no gesture, no turn, no stop_mic). */
            assert(s_route == MG_ROUTE_BLE && s_mg_begins == 0 && s_mg_ends == 0 && !s_seq[0]);
            assert(!s_call_starts && !s_audio_calls);
        } else {
            assert(s_route == MG_ROUTE_WIFI && !s_mg_begins && s_call_starts == 1 && s_end_calls == 1);
        }
        printf("ok route %d\n", (int)s_route);
        return 0;
    } else if (which == 5) {
        /* A client's start_mic with the mute switch on: the mic never opens, nothing goes, and the end tells the
         * client (and clears its request). */
        s_muted = true;
        s_client = true;
        mg_turn(MG_ROUTE_BLE, true);
        assert(s_mic_starts == 0 && s_reads == 0 && s_mg_audio == 0 && s_mg_begins == 1 && s_mg_ends == 1 && !s_mg_kept);
        printf("ok start_mic refused while muted\n");
        return 0;
    } else if (which == 6 || which == 7) {
        /* A press to the phone (6: held until the release; 7: a client's start_mic), the switch going on during
         * the 4th capture: chunks 1-3 went, the 4th and none after; the turn ends unsent. */
        s_client = true;
        s_mute_on_read = which == 6 ? 17 : 4;   /* a press: after its threshold (13 chunks of pre-roll) */
        mg_turn(MG_ROUTE_BLE, which == 7);
        assert(s_mic_starts == 1 && s_reads == s_mute_on_read && s_mg_audio == s_mute_on_read - 1 &&
               s_mg_audio_muted == 0 && !s_mg_kept);
        printf("ok capture stopped by mute after %d chunks\n", s_mg_audio);
        return 0;
    } else if (which == 9 || which == 10) {
        /* A press to the phone past the minimum (25 chunks, 500 ms) ending with the capture: 9, the client's
         * link drops there: idle, not thinking for 60 s; 10, still linked: thinking (the assistant has it). */
        s_client = true;
        s_linked = true;
        s_link_drop_at = 25;
        if (which == 10) {
            s_linked_stays = true;
        }
        mg_turn(MG_ROUTE_BLE, false);
        assert(s_mg_audio == 25 && s_mg_kept == 1);
        assert(s_led_voice == (which == 9 ? LED_VOICE_IDLE : LED_VOICE_THINKING));
        printf("ok link %s mid-turn: ring %s\n", which == 9 ? "dropped" : "kept", which == 9 ? "idle" : "thinking");
        return 0;
    } else if (which >= 11 && which <= 13) {
        /* The hold contract on the phone route: 11, a tap (let go at the 5th chunk): nothing reaches the client; 12, held to the
         * 20th chunk: button_down at the threshold, the turn opens with its 13 chunks of pre-roll first, button_up at
         * the release, kept; 13, let go at the 14th chunk (280 ms held): the tail after it (250 ms) doesn't count
         * toward the 300 ms minimum, so the turn isn't kept. */
        s_client = true;
        atomic_store(&s_ready, true);
        s_release_on_read = which == 11 ? 5 : which == 12 ? 20 : 14;
        assert(on_press(true));
        assert(!run_turn());
        if (which == 11) {
            assert(!s_seq[0] && s_mg_begins == 0 && s_mg_ends == 0);
            printf("ok tap: nothing sent\n");
        } else {
            assert(!strncmp(s_seq, "DBAAAAAAAAAAAAA", 15));   /* the down, the turn, the pre-roll in order */
            char *u = strchr(s_seq, 'U'), *e = strchr(s_seq, 'E');
            assert(u && e && u < e && !strchr(u + 1, 'U') && e[1] == 0);
            assert(s_mg_kept == (which == 12));
            printf("ok %s: %s\n", which == 12 ? "held 400 ms, kept" : "held 280 ms + tail, not kept", s_seq);
        }
        return 0;
    } else if (which == 17) {
        /* A press to the phone held past the threshold whose button_down the gadget refuses (its capture queue full
         * with an earlier close): no turn, no audio, no end, and no button_up at the release; the client still
         * linked, the ring goes idle. */
        s_client = true;
        s_linked = true;
        s_refuse_down = true;
        atomic_store(&s_ready, true);
        assert(on_press(true));
        assert(!run_turn());
        on_press(false);   /* the release, on the button task */
        assert(!strcmp(s_seq, "R") && s_press_refused == 1 && !s_mg_begins && !s_mg_ends && !s_mg_audio);
        assert(s_reads == HOLD_CHUNKS && s_led_voice == LED_VOICE_IDLE);
        printf("ok refused button_down: no turn\n");
        return 0;
    } else if (which == 8) {
        /* A Wi-Fi press (record), the switch going on during the 4th capture: chunks 1-3 went to Muse, the
         * 4th and none after; the turn is cancelled, no reply, no call. */
        s_policy = MG_POLICY_WIFI_ONLY;
        s_client = false;
        s_mute_on_read = 4;
        atomic_store(&s_ready, true);
        assert(on_press(true));
        assert(!run_turn());
        assert(s_reads == 4 && s_turn_audio == 3 && s_turn_audio_muted == 0 && s_turn_cancels == 1 && !s_turn_ends);
        assert(!s_call_starts);
        printf("ok Wi-Fi turn cancelled by mute after %d chunks\n", s_turn_audio);
        return 0;
#endif
#if CONFIG_MUSE_WAKEWORD_ENABLE
    } else if (which >= 20 && which <= 31) {
        return wake_case(which);
#endif
    } else {
        return 2;
    }
    run_call();
    assert(s_end_calls == 1);
    assert(s_audio_while_muted == 0);
    assert(s_audio_calls == (which == 0 ? 3 : 4));   /* reads 2-4 (and 5) after READY on read 1 */
    assert(!strstr(s_log, "SECRET"));
    printf("ok %d chunks before mute\n", s_audio_calls);
    return 0;
}
