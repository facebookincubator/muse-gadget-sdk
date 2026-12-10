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
#include "esp_heap_caps.h"
static int64_t esp_timer_get_time() { return 0; }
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
    }
    void displayGrayscaleBase(int refresh, bool turnOff = false) {
        ++gray_base; ++calls; mode = refresh; last_turn_off = turnOff; red = fb;
    }
    void displayWindow(int left, int top, int width, int height, bool turnOff = false) {
        ++calls; x = left; y = top; w = width; h = height; last_turn_off = turnOff;
        if ((red[3] ^ fb[3]) & 1) drive += (fb[3] & 1) ? 1 : -1;
        for (int row = y; row < y + h; ++row)
            memcpy(red.data() + row * 100 + x / 8, fb.data() + row * 100 + x / 8, w / 8);
    }
};
#include "boards/board_reterminal_sticky_eink.cpp"
int main() {
    void *probe = heap_caps_malloc(1, 0);
    bool psram = probe != nullptr; heap_caps_free(probe);
    EInkDisplay panel; const auto *r = muse_eink::board_rendering();
    r->begin(&panel); r->present(true);
    if (!psram) {
        for (int i = 1; i <= 30; ++i) {
            panel.fb[3] ^= 1; r->present(false);
            assert(panel.mode == (i == 30 ? EInkDisplay::FULL_REFRESH : EInkDisplay::FAST_REFRESH));
            assert(panel.calls == i + 1 && !panel.custom && !r->pending());
        }
        EInkDisplay panel2677; panel2677.ctrl = "SSD2677";
        r->begin(&panel2677); r->present(true);
        assert(panel2677.calls == 2 && panel2677.gray_base == 1 && panel2677.mode == EInkDisplay::FAST_REFRESH);
        assert(panel2677.last_turn_off);
        panel2677.fb[3] ^= 1; r->present(false);
        assert(panel2677.calls == 3 && panel2677.gray_base == 1 && panel2677.mode == EInkDisplay::FAST_REFRESH);
        assert(panel2677.last_turn_off);
        return 0;
    }
    panel.fb[3] ^= 1; r->present(false);
    assert(panel.x == 24 && panel.y == 0 && panel.w == 8 && panel.h == 1);
    for (int i = 1; i < 5; ++i) { assert(r->pending()); r->present(false); }
    assert(!r->pending() && panel.calls == 6 && panel.drive == -5);
    panel.fb[3] ^= 1; r->present(false); r->present(false);
    assert(panel.drive == -3 && r->pending());
    panel.fb[3] ^= 1; r->present(false);
    assert(panel.drive == -4 && r->pending()); r->present(false);
    assert(panel.drive == -5 && !r->pending() && panel.calls == 10);

    EInkDisplay panel2677; panel2677.ctrl = "SSD2677";
    r->begin(&panel2677);
    r->present(true);
    assert(panel2677.calls == 2 && panel2677.gray_base == 1);
    assert(panel2677.mode == EInkDisplay::FAST_REFRESH && panel2677.last_turn_off && !r->pending());
    r->present(false);
    assert(panel2677.calls == 2);
    for (int i = 1; i < CLEAN_EVERY; ++i) {
        panel2677.fb[3] ^= 1;
        r->present(false);
        assert(panel2677.calls == 2 + i && panel2677.gray_base == 1);
        assert(panel2677.mode == EInkDisplay::FAST_REFRESH && panel2677.last_turn_off);
    }
    panel2677.fb[3] ^= 1;
    r->present(false);
    assert(panel2677.calls == 2 + CLEAN_EVERY + 1 && panel2677.gray_base == 2);
    assert(panel2677.mode == EInkDisplay::FAST_REFRESH && panel2677.last_turn_off);
    heap_caps_free(s_presented_frame); s_presented_frame = nullptr;
    heap_caps_free(s_settling.cycles); heap_caps_free(s_settling.baseline); s_settling = {};
    return 0;
}
