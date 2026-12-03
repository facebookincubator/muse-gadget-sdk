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
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "muse_eink_text.h"
#include "muse_eink_board.h"
using namespace muse_eink;

#define pdTRUE 1
#define portMAX_DELAY -1
#define MIC_PX 26
#define MIC_HIT_PAD 12
#define LONG_PRESS_MS 600
#define SWIPE_PX 80
#define METER_SEGS 14
#define METER_SEG_PX 9
#define METER_GAP_PX 4
#define CAPTION_W 256
#define CAPTION_LINE_SPACE 2
#define MALLOC_CAP_SPIRAM 0
using QueueHandle_t = int;
static int g_w = 8, g_h = 8, s_task = 1;
static std::atomic<bool> s_ready{true}, s_paused, s_dark, s_draw_now;
static std::atomic<bool> s_face_active{true}, s_image_shown, s_need_clean{true};
static std::atomic<uint32_t> s_navigation_epoch{}, s_presented_epoch{};
static const BoardRendering *s_board_rendering;
static int s_fast_count;
static int64_t now_us;
static std::vector<bool> ptt;
static int wakes, pokes, notifications;
static bool asleep, pairing;
/* The board's panel read (touch_read_once): a finger at the mic, none, or a read that fails. */
static bool panel_finger, panel_fail;
static int panel_read(int16_t *x, int16_t *y) {
    if (panel_fail) return -1;
    *x = 240; *y = 737;
    return panel_finger;
}
struct Board { bool touch_talk; bool touch; int (*touch_read)(int16_t *, int16_t *); };
static Board board{true, true, panel_read}, *muse_board = &board;
#define MUSE_LINK_CONFIRM 1
static int confirms;   /* the pairing prompt's confirm, never as the talk key's press */
static int muse_link_state() { return pairing ? MUSE_LINK_CONFIRM : 0; }
static uint32_t muse_input_touch_press_seq() { return 0; }   /* the press-before-the-prompt rule: test_pairing_fresh_press */
static bool muse_link_touch_press(bool, uint32_t) { confirms++; return true; }
static int dismisses;   /* the prompt's back swipe (test_pairing_fresh_press covers it) */
static bool muse_link_confirm_dismiss_touch(uint32_t, bool *dismissed) { *dismissed = true; dismisses++; return true; }
static void muse_state_set_caption(const char *, ...) {}
[[maybe_unused]] static bool muse_link_prompt_current();   /* the prompt on show (prompt_on_show, below) */
static void muse_input_touch_talk(bool down) { ptt.push_back(down); }
static void muse_state_poke() { pokes++; }
static bool muse_state_asleep() { return asleep; }
static void muse_state_set_asleep(bool v) { asleep = v; wakes++; }
static void xTaskNotifyGive(int) { notifications++; }
static int64_t esp_timer_get_time() { return now_us; }
static void request_draw() { s_draw_now = true; }
static void settings_home() {}
static void settings_scroll(int) {}
static bool settings_typing() { return true; }
static bool settings_keyboard_changed() { return false; }
static bool settings_back() { return false; }
struct InputSnapshot {
    int16_t touchX{}, touchY{};
    bool touchReleased{}, longPress{};
};
struct App {
    std::vector<InputSnapshot> inputs;
    bool route(const InputSnapshot &in) { inputs.push_back(in); return true; }
};
static App app, *g_app = &app;
#include "eink_epoch.inc"
struct TouchEvent;
static int xQueueSend(QueueHandle_t, const TouchEvent *, int);
#include "eink_touch.inc"
static std::deque<TouchEvent> events;
static bool queue_full;   /* the touch queue has no room: a send fails */
static int xQueueSend(QueueHandle_t, const TouchEvent *e, int) {
    if (queue_full) return 0;
    events.push_back(*e);
    return pdTRUE;
}
static int xQueueReceive(QueueHandle_t, TouchEvent *e, int) {
    if (events.empty()) return 0;
    *e = events.front(); events.pop_front(); return pdTRUE;
}

static std::atomic<bool> paused_in_bitmap{}, continue_bitmap{};
static bool pause_bitmap;
static std::atomic<int> waiting_writers{};
template <typename Predicate>
static void wait_for_condition(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!ready()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::yield();
    }
}
struct Mutex { std::mutex m; };
using SemaphoreHandle_t = Mutex *;
static void xSemaphoreTake(Mutex *m, int) {
    if (!m->m.try_lock()) {
        waiting_writers++;
        m->m.lock();
    }
}
static void xSemaphoreGive(Mutex *m) { m->m.unlock(); }
/* muse_input.c's samples of the panel (pairing's order): false is a lift. */
static std::vector<bool> samples;
static uint32_t muse_link_prompt_seq() { return 1; }
static void muse_input_touch_sample(bool down, uint32_t) { samples.push_back(down); }
#include "eink_read.inc"
/* touch_task and arm_touch_read take this lock; the harness calls touch_read_once directly (GCC warns on the unused
 * static otherwise). */
[[maybe_unused]] static SemaphoreHandle_t *const s_touch_lock_used = &s_touch_lock;
static void read(bool down) { panel_finger = down; touch_read_once(); }
static std::atomic<int> freed;
static bool fail_planes;
static void *heap_caps_malloc(size_t size, int) { return fail_planes ? nullptr : malloc(size); }
static void *heap_caps_calloc(size_t count, size_t size, int) { return calloc(count, size); }
static void heap_caps_free(void *p) { if (p) freed++; free(p); }
struct Rect { int16_t x, y, width, height; };
enum class Color { Black, White, DarkGray };
struct Paint { static Paint solid(Color) { return {}; } };
enum class BitmapFormat { BW1 };
enum class BitmapMode { Center };
struct BitmapRef { const uint8_t *data; uint16_t width, height; BitmapFormat format; bool progmem; };
namespace freeink { enum class GrayscaleMode { Absolute }; }
static std::vector<std::vector<uint8_t>> copied;
struct Target {
    void bitmap(Rect, BitmapRef ref, BitmapMode) {
        if (pause_bitmap && copied.empty()) {
            paused_in_bitmap = true;
            wait_for_condition([] { return continue_bitmap.load(); });
        }
        const size_t size = ((ref.width + 7) / 8) * ref.height;
        copied.emplace_back(ref.data, ref.data + size);
    }
    void fill(Rect, Paint) {}
    void stroke(Rect, Paint, int) {}
};
static Target target, *s_target = &target;
/* Link's setup prompt (muse_link.c): on show (it takes a press) until a hiding; whole-panel refreshes made while it
 * was on show. */
static bool prompt_on_show;
static int prompt_hides, whole_refreshes_on_show;
[[maybe_unused]] static void muse_link_prompt_hidden() { prompt_on_show = false; prompt_hides++; }
[[maybe_unused]] static bool muse_link_prompt_current() { return prompt_on_show; }
struct EInkDisplay {
    enum { FULL_REFRESH, FAST_REFRESH };
    uint8_t fb[8]{};
    bool grayscale = true;
    int refreshes = 0;
    uint8_t *getFrameBuffer() { return fb; }
    int getDisplayWidthBytes() { return 1; }
    int getDisplayHeight() { return 8; }
    bool displayGrayscaleBase(freeink::GrayscaleMode) { return grayscale; }
    void copyGrayscaleBuffers(uint8_t *, uint8_t *) {}
    void displayGrayBuffer() { refreshes++; whole_refreshes_on_show += prompt_on_show; }
    void displayBuffer(int mode) { refreshes++; whole_refreshes_on_show += mode == FULL_REFRESH && prompt_on_show; }
};
static EInkDisplay s_display;
struct Read { int px = 4, y{}, w = 256, h = 32, top{}, lines = 2; };
static Read s_read;
static int s_canvas_px = 4, s_big_y, s_dy;
#define MUSE_MODE_LISTENING 1
#define MUSE_MODE_THINKING 2
struct Face {
    bool answering{}, mic = true;
    int ring{}, bar_x{}, mode{}, lit{};
    const char *state = "READY";
    char name[4]{}, caption[4]{};
    bool confirm{};
};
static Face s_face, s_drawn;
using FontId = int;
#define FONT_UNSCII16 0
static int line_height(FontId) { return 16; }
static void draw_status_line(const Face &, int) {}
static void draw_art(int, int) {}
static void draw_mic(int, int, int) {}
static void draw_text_centered(int, int, FontId, const char *, Color, int = 0) {}
static void draw_wrapped(int, int, int, FontId, const char *, int, int, bool) {}
static void draw_pairing(const Face &) {}
struct Frame { void hit(Rect, int) {} };
struct Screen {
    Frame f;
    Frame &frame() { return f; }
};
static Screen screen;
static void settings_screen(Screen &) {}
static bool settings_in_subpage() { return true; }
static void draw_dots(bool) {}
#define ACTION_MUSE 1
#define ACTION_IMAGE 2
#include "eink_face.inc"
#include "eink_image.inc"
#include "eink_pages.inc"
#include "eink_handle_touch.inc"
#include "eink_done.inc"
#define CLEAN_EVERY 30
#define TAG "muse_eink"
static void log_sink(const char *, ...) {}
#define ESP_LOGD(tag, ...) ((void)(tag), log_sink(__VA_ARGS__))
#include "eink_present.inc"

static int text_width(FontId, const char *s) {
    int count = 0;
    for (size_t i = 0; s[i];) {
        unsigned char c = s[i];
        int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        assert(c < 0x80 || c >= 0xC2);
        for (int j = 1; j < n; j++) assert(s[i+j] && ((unsigned char)s[i+j] & 0xC0) == 0x80);
        i += n; count++;
    }
    return count;
}
#define strlcat muse_test_strlcat
static size_t muse_test_strlcat(char *out, const char *src, size_t cap) {
    const size_t n = strlen(out), len = strlen(src);
    if (n < cap) {
        size_t copy = len < cap - n - 1 ? len : cap - n - 1;
        memcpy(out+n, src, copy); out[n+copy] = 0;
    }
    return n + len;
}
#include "eink_fit.inc"

static void init_image() {
    static Mutex mutex;
    s_image_mutex = &mutex;
    s_image_bits = static_cast<uint8_t *>(malloc(16));
    assert(s_image_bits);
    memset(s_image_bits, 0xAA, 8); memset(s_image_bits+8, 0xBB, 8);
    s_image_shown = true;
}
static void image_race(bool replacement) {
    init_image(); pause_bitmap = true;
    if (replacement) {
        s_image_buf = static_cast<uint16_t *>(calloc(64, sizeof(uint16_t)));
        assert(s_image_buf);
    }
    std::thread reader([] { assert(present_image()); });
    wait_for_condition([] { return paused_in_bitmap.load(); });
    std::thread writer([replacement] { if (replacement) muse_ui_image_done(); else image_hide(); });
    wait_for_condition([] { return waiting_writers.load() > 0; });
    assert(freed == 0);   // writer is blocked inside the real lifetime mutex
    continue_bitmap = true;
    reader.join(); writer.join();
    assert(copied.size() == 2);
    assert(copied[0] == std::vector<uint8_t>(8, 0xAA));
    assert(copied[1] == std::vector<uint8_t>(8, 0xBB));
    assert(s_display.refreshes == 1);
    image_hide();
}
static void paint_view() {
    root_screen(screen,nullptr);
    s_presented_epoch = s_navigation_epoch.load();
}
static void init_touch() {
    g_w = 480; g_h = 800;
    s_touch = {}; s_paused = false; s_dark = false; s_image_shown = false;
    s_face_active = true; s_mic_visible = false;
    prompt_on_show = false;
    paint_view(); assert(s_mic_visible);
}
static void tap(int x = 240, int y = 737) {
    touch_sample(true, x, y); now_us += 100000; touch_sample(false, x, y);
}
static void test_touch(const std::string &name) {
    init_touch();
    if (name == "touch_face") {
        tap(); assert(ptt == std::vector<bool>({true,false})); assert(events.empty());
    } else if (name == "touch_settings") {
        set_page(true); assert(!mic_available()); paint_view();
        tap(); handle_touch(); assert(ptt.empty()); assert(app.inputs.size() == 1);
        set_page(false); assert(!mic_available()); paint_view(); assert(mic_available());
    } else if (name == "touch_image") {
        s_image_shown = true; assert(!mic_available()); paint_view();
        tap(); handle_touch(); assert(ptt.empty()); assert(app.inputs.size() == 1);
    } else if (name == "touch_hold_modal") {
        touch_sample(true,240,737); set_page(true); touch_sample(true,240,737);
        touch_sample(false,240,737);
        assert(ptt == std::vector<bool>({true,false})); assert(events.empty());
    } else if (name == "touch_wake_pairing") {
        asleep = true; tap(); assert(wakes == 1); assert(ptt.empty()); assert(events.empty());
        /* The pairing prompt: a tap anywhere is its Confirm (a confirm key's press, never the talk key's). */
        pairing = prompt_on_show = true; tap(20,20); assert(confirms == 1); assert(ptt.empty());
    } else if (name == "touch_queue_full") {
        /* Settings (no mic): a press whose release finds the queue full, then a tap: the tap is at its own point (the
         * press that lost its release ends with no tap), never a tap or a swipe from the old press's point. */
        set_page(true); paint_view();
        touch_sample(true, 100, 100);
        queue_full = true; now_us += 100000; touch_sample(false, 100, 100); queue_full = false;
        tap(300, 600); handle_touch();
        assert(app.inputs.size() == 1 && app.inputs[0].touchX == 300 && app.inputs[0].touchY == 600);
    } else if (name == "touch_failed_reads") {
        /* A held mic press whose reads fail: no lift, no end of its talk turn, until the third in a row ends it (its
         * talk turn, never a tap); read down again it is the same press (no new talk turn, no confirm), until it is
         * read up. */
        read(false); samples.clear();
        read(true); assert(ptt == std::vector<bool>({true}));
        panel_fail = true;
        touch_read_once(); touch_read_once();
        assert(ptt == std::vector<bool>({true}) && samples == std::vector<bool>({true}));
        touch_read_once();
        assert(ptt == std::vector<bool>({true,false}) && events.empty());
        touch_read_once();
        assert(ptt.size() == 2 && samples.size() == 1);
        pairing = prompt_on_show = true;
        panel_fail = false;
        read(true); assert(ptt.size() == 2 && confirms == 0 && events.empty());
        read(false); read(true); assert(ptt.size() == 2 && confirms == 0);   /* the prompt's press: no talk turn */
        read(false); assert(ptt.size() == 2 && confirms == 1 && events.empty());   /* its tap, at its release */
        pairing = false; ptt.clear();
        /* A Settings press whose reads fail ends with no tap, and the next tap is its own. */
        set_page(true); paint_view();
        read(true); panel_fail = true;
        touch_read_once(); touch_read_once(); touch_read_once();
        now_us += 3000000; handle_touch();
        assert(app.inputs.empty() && ptt.empty());
        panel_fail = false;
        read(true); read(false);
        read(true); now_us += 100000; read(false); handle_touch();
        assert(app.inputs.size() == 1 && !app.inputs[0].longPress);
    } else if (name == "touch_pairing_press") {
        /* A press the pairing prompt takes (a first setup or a re-setup) is the prompt's through its release: on the
         * mic no talk turn starts or ends, and on Settings no tap reaches the page. */
        pairing = prompt_on_show = true;
        tap(); assert(confirms == 1 && ptt.empty() && events.empty());
        set_page(true); paint_view();
        tap(20, 20); handle_touch(); assert(confirms == 2 && app.inputs.empty());
        pairing = false;   /* off the prompt, a tap is the page's again */
        tap(20, 20); handle_touch(); assert(app.inputs.size() == 1);
    } else if (name == "touch_hidden_prompt") {
        /* A setup waiting with its prompt off show (not yet presented, or the passkey's frame replaced it): a tap is
         * the screen's, for what is on the panel (here Settings), and the prompt takes nothing; on show, a tap is
         * the prompt's. */
        pairing = true; prompt_on_show = false;
        set_page(true); paint_view();
        tap(20, 20); handle_touch(); assert(confirms == 0 && app.inputs.size() == 1);
        prompt_on_show = true;
        tap(20, 20); handle_touch(); assert(confirms == 1 && app.inputs.size() == 1);
        pairing = false;
    } else if (name == "touch_longpress") {
        set_page(true); paint_view(); touch_sample(true,240,737); now_us += 650000;
        touch_sample(false,240,737); now_us += 3000000; handle_touch();
        assert(app.inputs.size() == 1 && app.inputs[0].longPress);
        touch_sample(true,240,737); now_us += 100000; touch_sample(false,240,737);
        now_us += 3000000; handle_touch();
        assert(app.inputs.size() == 2 && !app.inputs[1].longPress);
    } else assert(false);
}
/* A whole-panel refresh (a full one, every CLEAN_EVERY-th or after a page change, or an image's) redraws the prompt's
 * card too: the prompt is off show while it runs (the loop arms it again once it's done); a fast refresh leaves it on
 * show, unless its frame drops the card (the passkey took it): then the prompt is off show as that refresh starts, not
 * before; and with no card on the panel nothing is hidden. */
static void test_present_prompt() {
    s_drawn.confirm = true;
    s_need_clean = false; s_fast_count = 0; prompt_on_show = true;
    present();
    assert(prompt_on_show && !prompt_hides);                                   /* a fast refresh */
    s_need_clean = true;
    present();
    assert(!prompt_on_show && prompt_hides == 1 && !whole_refreshes_on_show);   /* a page change's full refresh */
    s_fast_count = CLEAN_EVERY - 1; prompt_on_show = true;
    present();
    assert(prompt_hides == 2 && !whole_refreshes_on_show);                      /* the cleaning cadence */
    init_image(); prompt_on_show = true;
    assert(present_image());
    assert(prompt_hides == 3 && !whole_refreshes_on_show);                      /* an image under the card */
    image_hide();
    s_drawn.confirm = false; s_need_clean = false; prompt_on_show = true;
    present();
    assert(prompt_hides == 4 && !prompt_on_show);                               /* a fast frame without the card */
    s_need_clean = true; prompt_on_show = true;
    present();
    assert(prompt_hides == 4);                                                  /* no card: nothing to hide */
}
static void test_utf8() {
    const char *words[] = {"ASCII", "éééé", "ЖЖЖЖ", "中文中文", "😀😀😀", "aéЖ文😀z"};
    for (const char *word : words) {
        for (size_t cap = 1; cap <= strlen(word)+5; cap++) {
            for (int w = 0; w < 12; w++) {
                char out[64]; memset(out,0x5A,sizeof(out));
                fit(out,cap,word,0,w); assert(strlen(out) < cap);
                text_width(0,out); assert(out[cap] == 0x5A);
            }
        }
    }
    char out[16]; fit(out,sizeof(out),"ééééé",0,5); assert(strcmp(out,"ééééé") == 0);
    fit(out,sizeof(out),"éééééé",0,5); assert(strcmp(out,"éé...") == 0);
    out[0] = 'X'; fit(out,0,"é",0,0); assert(out[0] == 'X');
}
int main(int argc, char **argv) {
    assert(argc == 2); const std::string name = argv[1];
    if (name == "image_hide") image_race(false);
    else if (name == "image_replace") image_race(true);
    else if (name == "image_empty") {
        init_image(); image_hide(); assert(!present_image()); assert(copied.empty());
    } else if (name == "image_allocation_failure") {
        init_image(); fail_planes = true; assert(present_image()); assert(s_display.refreshes == 1); image_hide();
    } else if (name.compare(0,6,"touch_") == 0) test_touch(name);
    else if (name == "utf8") test_utf8();
    else if (name == "present_prompt") test_present_prompt();
    else assert(false);
}
