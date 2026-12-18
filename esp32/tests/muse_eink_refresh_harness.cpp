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

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <atomic>
#include "esp_heap_caps.h"
static int64_t esp_timer_get_time() { return 0; }
/* Link's setup prompt (muse_link.c): on show (it takes a press) until a hiding; full refreshes made while it was. */
static bool prompt_on_show;
static int prompt_hides, fulls, fulls_on_show;
static void muse_link_prompt_hidden() { prompt_on_show = false; prompt_hides++; }
template <typename... T> static void log(const char *, const char *, T...) {}
#define ESP_LOGD log
#define ESP_LOGW log
struct EInkDisplay {
    enum { FULL_REFRESH, FAST_REFRESH };
    std::vector<uint8_t> fb = std::vector<uint8_t>(48000, 255), red = fb;
    const char *ctrl = "SSD1677";
    int calls = 0, gray_base = 0, mode = -1, x = 0, y = 0, w = 0, h = 0, drive = 0;
    bool custom = false;
    bool last_turn_off = false;
    const char *getControllerName() const { return ctrl; }
    uint8_t *getFrameBuffer() { return fb.data(); }
    int getDisplayWidthBytes() { return 100; }
    int getDisplayHeight() { return 480; }
    void setCustomLUT(bool on, const unsigned char * = nullptr) { custom = on; }
    void cleanupGrayscaleBuffers(const uint8_t *previous) {
        memcpy(red.data(), previous, red.size()); memcpy(fb.data(), previous, fb.size());
    }
    void displayBuffer(int refresh, bool turnOff = false) {
        ++calls; mode = refresh; last_turn_off = turnOff; red = fb; drive = 0;
        if (refresh == FULL_REFRESH) { ++fulls; fulls_on_show += prompt_on_show; }
    }
    void displayGrayscaleBase(int refresh, bool turnOff = false) {
        ++gray_base; ++calls; mode = refresh; last_turn_off = turnOff; red = fb;
        fulls_on_show += prompt_on_show;
    }
    void displayWindow(int left, int top, int width, int height, bool turnOff = false) {
        ++calls; x = left; y = top; w = width; h = height; last_turn_off = turnOff;
        if ((red[3] ^ fb[3]) & 1) drive += (fb[3] & 1) ? 1 : -1;
        for (int row = y; row < y + h; ++row)
            memcpy(red.data() + row * 100 + x / 8, fb.data() + row * 100 + x / 8, w / 8);
    }
};
#include "boards/board_reterminal_sticky_eink.cpp"
/* The e-ink UI's present() and its hiding (muse_eink_ui.cpp), over this board's renderer. */
namespace ui {
using muse_eink::BoardRendering;
static const char *TAG = "muse_eink";
#define CLEAN_EVERY 30
static const BoardRendering *s_board_rendering;
static std::atomic<bool> s_need_clean{};
static int s_fast_count;
static EInkDisplay s_display;
static struct { bool confirm; } s_drawn;
#include "eink_whole_refresh.inc"
#include "eink_present.inc"
}
#undef CLEAN_EVERY   /* the board's own cadence below */
/* The UI's frames with the setup prompt's card up: the loop arms it again after a frame it hid (ui_task). */
static void frame(EInkDisplay &panel, bool change) {
    if (change) panel.fb[3] ^= 1;
    ui::present();
    prompt_on_show = true;
}
int main() {
    void *probe = heap_caps_malloc(1, 0);
    bool psram = probe != nullptr; heap_caps_free(probe);
    EInkDisplay panel; const auto *r = muse_eink::board_rendering();
    r->begin(&panel); r->present(true, muse_link_prompt_hidden);
    ui::s_board_rendering = r;
    if (!psram) {
        for (int i = 1; i <= 30; ++i) {
            panel.fb[3] ^= 1; r->present(false, muse_link_prompt_hidden);
            assert(panel.mode == (i == 30 ? EInkDisplay::FULL_REFRESH : EInkDisplay::FAST_REFRESH));
            assert(panel.calls == i + 1 && !panel.custom && !r->pending());
        }
        /* With the setup prompt's card up, the board's own cleaning refresh (every 30th here) hides the prompt as it
         * starts: a press during it confirms nothing, and the loop arms it again after. */
        ui::s_drawn.confirm = true; prompt_on_show = true; fulls = prompt_hides = 0;
        for (int i = 1; i <= 30; ++i) frame(panel, true);
        assert(fulls == 1 && prompt_hides == 1 && !fulls_on_show);
        EInkDisplay panel2677; panel2677.ctrl = "SSD2677";
        r->begin(&panel2677); r->present(true, muse_link_prompt_hidden);
        assert(panel2677.calls == 2 && panel2677.gray_base == 1 && panel2677.mode == EInkDisplay::FAST_REFRESH);
        assert(panel2677.last_turn_off);
        panel2677.fb[3] ^= 1; r->present(false, muse_link_prompt_hidden);
        assert(panel2677.calls == 3 && panel2677.gray_base == 1 && panel2677.mode == EInkDisplay::FAST_REFRESH);
        assert(panel2677.last_turn_off);
        /* Same on SSD2677 without PSRAM: its 30th frame's full+reinforcement pass hides the prompt as it starts. */
        r->begin(&panel2677); r->present(true, muse_link_prompt_hidden);
        ui::s_drawn.confirm = true; prompt_on_show = true; fulls = prompt_hides = fulls_on_show = 0;
        for (int i = 1; i <= 30; ++i) frame(panel2677, true);
        assert(fulls == 1 && prompt_hides == 1 && !fulls_on_show);
        return 0;
    }
    panel.fb[3] ^= 1; r->present(false, muse_link_prompt_hidden);
    assert(panel.x == 24 && panel.y == 0 && panel.w == 8 && panel.h == 1);
    for (int i = 1; i < 5; ++i) { assert(r->pending()); r->present(false, muse_link_prompt_hidden); }
    assert(!r->pending() && panel.calls == 6 && panel.drive == -5);
    panel.fb[3] ^= 1; r->present(false, muse_link_prompt_hidden); r->present(false, muse_link_prompt_hidden);
    assert(panel.drive == -3 && r->pending());
    panel.fb[3] ^= 1; r->present(false, muse_link_prompt_hidden);
    assert(panel.drive == -4 && r->pending()); r->present(false, muse_link_prompt_hidden);
    assert(panel.drive == -5 && !r->pending() && panel.calls == 10);
    /* With the setup prompt's card up, every full refresh the board picks hides the prompt as it starts: its cleaning
     * cadence (every CLEAN_EVERY-th changed frame) and the first after an invalidate (an image, say); one the UI asks
     * for hides it once. Fast refreshes leave it on show. */
    ui::s_drawn.confirm = true; prompt_on_show = true; fulls = prompt_hides = 0;
    for (int i = 1; i < CLEAN_EVERY; ++i) {
        frame(panel, true);
        while (r->pending()) frame(panel, false);
    }
    assert(fulls == 1 && prompt_hides == 1 && !fulls_on_show);   /* the cadence counted from the earlier frames */
    r->invalidate(); frame(panel, true);
    assert(fulls == 2 && prompt_hides == 2 && !fulls_on_show);
    ui::s_need_clean = true; frame(panel, false);
    assert(fulls == 3 && prompt_hides == 3 && !fulls_on_show);
    frame(panel, true);
    assert(fulls == 3 && prompt_hides == 3 && prompt_on_show);
    /* A frame without the card (the passkey took it): the prompt is off show as its refresh starts, fast or not;
     * then, no card on the panel: nothing to hide. */
    ui::s_drawn.confirm = false; frame(panel, true);
    assert(fulls == 3 && prompt_hides == 4);
    while (r->pending()) frame(panel, false);
    ui::s_need_clean = true; frame(panel, false);
    assert(fulls == 4 && prompt_hides == 4);

    EInkDisplay panel2677; panel2677.ctrl = "SSD2677";
    r->begin(&panel2677);
    r->present(true, muse_link_prompt_hidden);
    assert(panel2677.calls == 2 && panel2677.gray_base == 1);
    assert(panel2677.mode == EInkDisplay::FAST_REFRESH && panel2677.last_turn_off && !r->pending());
    r->present(false, muse_link_prompt_hidden);
    assert(panel2677.calls == 2);
    for (int i = 1; i < CLEAN_EVERY; ++i) {
        panel2677.fb[3] ^= 1;
        r->present(false, muse_link_prompt_hidden);
        assert(panel2677.calls == 2 + i && panel2677.gray_base == 1);
        assert(panel2677.mode == EInkDisplay::FAST_REFRESH && panel2677.last_turn_off);
    }
    panel2677.fb[3] ^= 1;
    r->present(false, muse_link_prompt_hidden);
    assert(panel2677.calls == 2 + CLEAN_EVERY + 1 && panel2677.gray_base == 2);
    assert(panel2677.mode == EInkDisplay::FAST_REFRESH && panel2677.last_turn_off);
    /* Same prompt-hiding contract on SSD2677: unchanged frames skip without hiding; every full refresh (cadence,
     * after invalidate, or s_need_clean) hides the prompt before both the full pass and the white-to-black pass;
     * fast refreshes leave it on show; dropping the card hides it. */
    ui::s_drawn.confirm = true; prompt_on_show = true; fulls = prompt_hides = fulls_on_show = 0;
    frame(panel2677, false);
    assert(fulls == 0 && prompt_hides == 0 && prompt_on_show);
    for (int i = 1; i <= CLEAN_EVERY; ++i) frame(panel2677, true);
    assert(fulls == 1 && prompt_hides == 1 && !fulls_on_show);
    r->invalidate(); frame(panel2677, true);
    assert(fulls == 2 && prompt_hides == 2 && !fulls_on_show);
    ui::s_need_clean = true; frame(panel2677, false);
    assert(fulls == 3 && prompt_hides == 3 && !fulls_on_show);
    frame(panel2677, true);
    assert(fulls == 3 && prompt_hides == 3 && prompt_on_show);
    ui::s_drawn.confirm = false; frame(panel2677, true);
    assert(fulls == 3 && prompt_hides == 4);
    ui::s_need_clean = true; frame(panel2677, false);
    assert(fulls == 4 && prompt_hides == 4);
    heap_caps_free(s_presented_frame); s_presented_frame = nullptr;
    heap_caps_free(s_settling.cycles); heap_caps_free(s_settling.baseline); s_settling = {};
    return 0;
}
