// SPDX-License-Identifier: Apache-2.0

#include "board_pins.h"
#include "card_font.h"
#include "happy_anim.h"
#include "home_cache.h"
#include "config_store.h"
#include "jd79668.h"
#include "ink.h"
#include "image_fetch.h"
#include "led_status.h"
#include "tf_card.h"
#include "weather_summary.h"
#include "wifi_mgr.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "epd420.4c";
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_restore_task;
#define ROW_BYTES (EPD420_WIDTH / 4)

// Only one MCU row is staged. The panel holds the rest until commit.
static DMA_ATTR uint8_t s_band[JD79668_BAND_ROWS * ROW_BYTES];
static int s_written, s_band_y, s_band_rows, s_next_x;
static bool s_panel_started;
static bool s_staging;
typedef enum {
    CARD_NONE, CARD_STARTING, CARD_PAIR, CARD_CONFIRM, CARD_CONNECTING,
    CARD_PAIRED, CARD_CONNECTED, CARD_RECONNECTING, CARD_ERROR,
} status_card_t;

static atomic_int s_card;
static atomic_bool s_led_ready, s_led_on;
static atomic_bool s_ready, s_paired, s_restore_pending, s_picture_visible;
static atomic_bool s_force_restore;
static bool s_tf_ready;
static atomic_uint s_tf_page;
static atomic_bool s_tf_more, s_gallery, s_return_home;
static int64_t s_slide_due;
static unsigned s_slide_seconds;
static portMUX_TYPE s_slide_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_title_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_title[32] = "Muse";

// A single bounded record. The version changes if the stored layout changes.
typedef struct {
    uint32_t version;
    epd420_dashboard_t data;
} dashboard_record_t;

enum { DASHBOARD_VERSION = 2 };
static const char *const dashboard_names[EPD420_DESK_SECTIONS] = {
    "Weather", "Agenda", "Tasks", "Mail",
};
static SemaphoreHandle_t s_dashboard_lock;
static dashboard_record_t s_dashboard;
static const epd420_dashboard_t s_empty_dashboard;
static atomic_bool s_dashboard_available, s_dashboard_visible;
static atomic_int s_dashboard_section = -1;
static epd420_weather_t s_dashboard_forecast;
static unsigned s_dashboard_weather_count;
typedef enum { READER_CLOSED, READER_LIST, READER_BODY } reader_view_t;
static atomic_int s_reader_view;
static epd420_mailbox_t *s_readers[EPD420_DESK_CONTENT + 1];
static unsigned s_reader_source;
static bool reader_draw(unsigned source, unsigned selected, unsigned page, reader_view_t view);
static unsigned s_reader_revision, s_reader_view_revision;
static unsigned s_reader_selected, s_reader_body_page, s_reader_body_pages;
static unsigned s_dashboard_page;
static bool s_dashboard_wifi;
// Access to the retained card is serialized by the display reservation.
static epd420_card_t s_native_card;
static unsigned s_native_page;
static atomic_uint s_native_pages;
static bool s_dashboard_cached;

static void dashboard_load(void) {
    nvs_handle_t handle;
    if (nvs_open("epd420_desk", NVS_READONLY, &handle) != ESP_OK) return;
    size_t size = sizeof(s_dashboard);
    esp_err_t err = nvs_get_blob(handle, "latest", &s_dashboard, &size);
    nvs_close(handle);
    const size_t legacy_size = offsetof(dashboard_record_t, data) +
                               offsetof(epd420_dashboard_t, weather_city);
    bool legacy = size == legacy_size && s_dashboard.version == 1;
    bool current = size == sizeof(s_dashboard) && s_dashboard.version == DASHBOARD_VERSION;
    if (err != ESP_OK || (!legacy && !current) ||
        !memchr(s_dashboard.data.updated, '\0', sizeof(s_dashboard.data.updated))) return;
    if (legacy) memset(s_dashboard.data.weather_city, 0, sizeof(s_dashboard.data.weather_city));
    if (!memchr(s_dashboard.data.weather_city, '\0', sizeof(s_dashboard.data.weather_city))) return;
    for (unsigned i = 0; i < EPD420_DESK_SECTIONS; ++i) {
        if (!memchr(s_dashboard.data.sections[i], '\0', EPD420_DESK_TEXT)) return;
    }
    if (!s_dashboard.data.weather_city[0]) {
        epd420_weather_summary_city(s_dashboard.data.sections[EPD420_DESK_WEATHER],
                                   s_dashboard.data.weather_city, sizeof(s_dashboard.data.weather_city));
    }
    s_dashboard.version = DASHBOARD_VERSION;
    s_dashboard_cached = current;
    atomic_store(&s_dashboard_available, true);
}

static bool dashboard_store(const epd420_dashboard_t *desk) {
    nvs_handle_t handle;
    if (nvs_open("epd420_desk", NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t err = ESP_OK;
    if (desk) {
        err = nvs_set_blob(handle, "latest", &s_dashboard, sizeof(s_dashboard));
    } else {
        err = nvs_erase_key(handle, "latest");
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}

bool epd420_dashboard_visible(void) {
    return atomic_load(&s_dashboard_visible);
}

bool epd420_dashboard_forget(void) {
    if (!s_dashboard_lock) return dashboard_store(NULL);
    xSemaphoreTake(s_dashboard_lock, portMAX_DELAY);
    atomic_store(&s_dashboard_available, false);
    atomic_store(&s_dashboard_visible, false);
    s_dashboard_cached = false;
    s_dashboard_page = 0;
    for (unsigned i = EPD420_DESK_AGENDA; i <= EPD420_DESK_CONTENT; ++i) {
        free(s_readers[i]);
        s_readers[i] = NULL;
    }
    s_dashboard_weather_count = 0;
    atomic_store(&s_reader_view, READER_CLOSED);
    memset(&s_dashboard, 0, sizeof(s_dashboard));
    const bool ok = dashboard_store(NULL);
    xSemaphoreGive(s_dashboard_lock);
    return ok;
}

static void put_pixel(int x, int y, unsigned ink) {
    epd420_set_ink(s_band + (y - s_band_y) * ROW_BYTES, x, ink);
}

static bool write_band(int rows) {
    size_t bytes = rows * ROW_BYTES;
    if (jd79668_write_band(s_band, bytes) != ESP_OK) return false;
    epd420_home_band(s_band, bytes);
    s_written += rows;
    return true;
}

static bool write_white_to(int end) {
    memset(s_band, 0x55, sizeof(s_band));
    while (s_written < end) {
        int rows = end - s_written;
        if (rows > JD79668_BAND_ROWS) rows = JD79668_BAND_ROWS;
        if (!write_band(rows)) return false;
    }
    return true;
}

static bool flush_band(void) {
    if (!s_band_rows) return true;
    if (!write_band(s_band_rows)) return false;
    s_band_rows = 0;
    return true;
}

static void card_label(const char *text, int left, int width, int y, unsigned ink,
                       bool heading, bool center);

static void card_banner(const char *title, const char *counter);

static void draw_mascot(void) {
    enum { SCALE = 2, Y = 78 };
    const int x0 = (EPD420_WIDTH - HAPPY_ANIM_WIDTH * SCALE) / 2;
    for (int y = s_band_y; y < s_band_y + s_band_rows; ++y) {
        if (y < Y || y >= Y + HAPPY_ANIM_HEIGHT * SCALE) continue;
        const uint8_t *cells = happy_anim_frames[0] + (y - Y) / SCALE * HAPPY_ANIM_WIDTH;
        for (int x = 0; x < HAPPY_ANIM_WIDTH; ++x) {
            if (!cells[x]) continue;
            uint16_t be = happy_anim_palette[cells[x]];
            uint16_t rgb = (uint16_t)(be >> 8 | be << 8);
            for (int dx = 0; dx < SCALE; ++dx) {
                int px = x0 + x * SCALE + dx;
                put_pixel(px, y, epd420_ink(rgb, px, y));
            }
        }
    }
}

static bool draw_status_card(status_card_t card) {
    char title[sizeof(s_title)];
    portENTER_CRITICAL(&s_title_lock);
    memcpy(title, s_title, sizeof(title));
    portEXIT_CRITICAL(&s_title_lock);
    static const char *const labels[] = {
        [CARD_NONE] = "Starting", [CARD_STARTING] = "Starting",
        [CARD_PAIR] = "Open Muse to pair", [CARD_CONFIRM] = "Press BOOT to confirm",
        [CARD_CONNECTING] = "Connecting", [CARD_PAIRED] = "Pairing successful",
        [CARD_CONNECTED] = "Paired / Connected", [CARD_RECONNECTING] = "Reconnecting",
        [CARD_ERROR] = "Connection error",
    };
    const char *state = labels[card];
    s_written = 0;
    bool ok = jd79668_begin_frame() == ESP_OK;
    while (ok && s_written < EPD420_HEIGHT) {
        s_band_y = s_written;
        s_band_rows = EPD420_HEIGHT - s_written;
        if (s_band_rows > JD79668_BAND_ROWS) s_band_rows = JD79668_BAND_ROWS;
        memset(s_band, 0x55, sizeof(s_band));
        card_banner(title, NULL);
        draw_mascot();
        card_label(state, 12, 376, 219, INK_BLACK, true, true);
        if (s_tf_ready) card_label("TF ready - MODE: files", 12, 376, 263, INK_BLACK, false, true);
        ok = flush_band();
    }
    return jd79668_end_frame(ok) == ESP_OK && ok;
}

// Generated by tools/gen_olighker_cjk_font.py, sorted by codepoint.
enum { CJK_CELL_ROWS = 20, CJK_CELL_COLS = 16 };
typedef struct {
    uint8_t code_lo, code_hi, advance;
    uint8_t pixels[CJK_CELL_ROWS][CJK_CELL_COLS / 8];
} card_cjk_glyph_t;

extern const card_cjk_glyph_t card_cjk_start[] asm("_binary_epd420_cjk_bin_start");
extern const uint8_t card_cjk_end[] asm("_binary_epd420_cjk_bin_end");

static uint32_t tf_next_character(const char **cursor) {
    const unsigned char *text = (const unsigned char *)*cursor;
    uint32_t cp = *text++;
    if (cp >= 0x80) {
        unsigned count = cp >= 0xf0 && cp <= 0xf4 ? 3 :
                         cp >= 0xe0 && cp < 0xf0 ? 2 :
                         cp >= 0xc2 && cp < 0xe0 ? 1 : 0;
        uint32_t value = cp & (0x7fU >> (count + 1));
        cp = '?';
        if (count) {
            unsigned i = 0;
            for (; i < count && (text[i] & 0xc0) == 0x80; ++i) {
                value = (value << 6) | (text[i] & 0x3f);
            }
            text += i;
            if (i == count) cp = value;
        }
    }
    *cursor = (const char *)text;
    return cp;
}

static const card_cjk_glyph_t *card_cjk_glyph(uint32_t code) {
    size_t lo = 0;
    size_t hi = ((uintptr_t)card_cjk_end - (uintptr_t)card_cjk_start) / sizeof(*card_cjk_start);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const card_cjk_glyph_t *glyph = &card_cjk_start[mid];
        uint32_t key = (uint32_t)glyph->code_hi << 8 | glyph->code_lo;
        if (key == code) return glyph;
        if (key < code) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

static void tf_pixel(int x, int y, unsigned ink) {
    if (x >= 0 && x < EPD420_WIDTH && y >= s_band_y && y < s_band_y + s_band_rows) {
        put_pixel(x, y, ink);
    }
}

static int card_cjk_character(int x, int y, uint32_t code, unsigned ink) {
    const card_cjk_glyph_t *glyph = card_cjk_glyph(code);
    if (!glyph) return 0;
    for (int gy = 0; gy < CJK_CELL_ROWS; ++gy) {
        if (y + gy < s_band_y || y + gy >= s_band_y + s_band_rows) continue;
        for (int gx = 0; gx < CJK_CELL_COLS; ++gx) {
            if (glyph->pixels[gy][gx / 8] & (0x80U >> (gx % 8))) {
                tf_pixel(x + gx, y + gy, ink);
            }
        }
    }
    return glyph->advance;
}

enum { CARD_LEFT = 14, CARD_RIGHT = EPD420_WIDTH - 14, CARD_LINES = 11 };

typedef struct {
    const char *start, *end;
} card_line_t;

static const card_latin_glyph_t *card_latin_glyph(uint32_t code, bool heading) {
    if (code == 0x2018 || code == 0x2019) code = '\'';
    if (code == 0x201c || code == 0x201d) code = '"';
    if (code == 0x2013 || code == 0x2014 || code == 0x2212) code = '-';
    if (code == 0xa0) code = ' ';
    if (code == 0x2022 || code == 0xb7) code = '-';
    const card_latin_glyph_t *glyphs = heading ? card_latin_heading : card_latin_body;
    if (code >= 0x20 && code <= 0x7e) return &glyphs[code - 0x20];
    for (unsigned i = 95; i < sizeof(card_latin_codes) / sizeof(card_latin_codes[0]); ++i) {
        if (card_latin_codes[i] == code) return &glyphs[i];
    }
    return NULL;
}

static int card_glyph_width(uint32_t code, bool heading) {
    const card_latin_glyph_t *latin = card_latin_glyph(code, heading);
    if (latin) return latin->advance;
    const card_cjk_glyph_t *glyph = code >= 0x80 ? card_cjk_glyph(code) : NULL;
    return glyph ? glyph->advance : card_latin_glyph('?', heading)->advance;
}

static void card_draw_latin(const card_latin_glyph_t *g, const uint8_t *bits,
                            int x, int baseline, unsigned ink) {
    const uint8_t *bitmap = bits + g->offset;
    for (int row = 0; row < g->height; ++row) {
        int py = baseline + g->top + row;
        if (py < s_band_y || py >= s_band_y + s_band_rows) continue;
        for (int col = 0; col < g->width; ++col) {
            unsigned bit = (unsigned)(row * g->width + col);
            if (bitmap[bit / 8] & (0x80U >> (bit % 8))) tf_pixel(x + g->left + col, py, ink);
        }
    }
}

static int card_character(int x, int y, uint32_t code, unsigned ink, bool heading) {
    const card_latin_glyph_t *g = card_latin_glyph(code, heading);
    if (!g) {
        int advance = card_cjk_character(x, y, code, ink);
        if (advance > 0) return advance;
        g = card_latin_glyph('?', heading);
    }
    card_draw_latin(g, heading ? card_latin_heading_bits : card_latin_body_bits, x, y + 16, ink);
    return g->advance;
}

static unsigned clock_glyph(char ch) {
    return ch == ':' ? 10U : (unsigned)(ch - '0');
}

static void card_clock(const char *text, int baseline, bool large) {
    const card_latin_glyph_t *glyphs = large ? card_latin_large_clock : card_latin_clock;
    const uint8_t *bits = large ? card_latin_large_clock_bits : card_latin_clock_bits;
    int width = 0;
    for (const char *p = text; *p; ++p) {
        unsigned i = clock_glyph(*p);
        if (i > 10) return;
        width += glyphs[i].advance;
    }
    int x = (EPD420_WIDTH - width) / 2;
    for (; *text; ++text) {
        const card_latin_glyph_t *g = &glyphs[clock_glyph(*text)];
        card_draw_latin(g, bits, x, baseline, INK_BLACK);
        x += g->advance;
    }
}

static const char *card_wrap_line(const char *start, const char **end, int width_limit) {
    const char *text = start;
    const char *space = NULL;
    const char *after_space = NULL;
    int width = 0;
    while (*text && *text != '\n' && *text != '\r') {
        const char *before = text;
        uint32_t code = tf_next_character(&text);
        int advance = card_glyph_width(code, false);
        if (width + advance > width_limit) {
            if (space) {
                *end = space;
                return after_space;
            }
            *end = before;
            return before;
        }
        if (code == ' ' && before != start) {
            space = before;
            after_space = text;
        }
        width += advance;
    }
    *end = text;
    if (*text == '\r') ++text;
    if (*text == '\n') ++text;
    return text;
}

static unsigned card_body_lines(const char *body, unsigned page, card_line_t *lines) {
    unsigned line = 0;
    unsigned first = (page - 1) * CARD_LINES;
    while (*body) {
        while (*body == ' ') ++body;
        if (!*body) break;
        const char *end;
        const char *next = card_wrap_line(body, &end, CARD_RIGHT - CARD_LEFT - 2);
        if (lines && line >= first && line - first < CARD_LINES) {
            lines[line - first] = (card_line_t){body, end};
        }
        body = next;
        ++line;
    }
    return (line + CARD_LINES - 1) / CARD_LINES;
}

static void card_text(const char *text, const char *end, int x, int y, unsigned ink, bool bold) {
    if (y - 5 >= s_band_y + s_band_rows || y + 25 <= s_band_y) return;
    while (*text && (end ? text < end : x <= EPD420_WIDTH - 35)) {
        x += card_character(x, y, tf_next_character(&text), ink, bold);
    }
    if (!end && *text) card_character(x, y, 0x2026, ink, bold);
}

static void card_label_fit(const char *text, int left, int width, int y, unsigned ink,
                       bool bold, bool center, bool clipped) {
    if (y - 5 >= s_band_y + s_band_rows || y + 25 <= s_band_y) return;
    const char *end = text;
    int used = 0;
    while (*end && *end != '\n' && *end != '\r') {
        const char *next = end;
        uint32_t glyph = tf_next_character(&next);
        int advance = card_glyph_width(glyph, bold);
        if (advance + used > width - 3) break;
        used += advance;
        end = next;
    }
    clipped = clipped || (*end && *end != '\n' && *end != '\r');
    int ellipsis = clipped ? card_glyph_width(0x2026, bold) : 0;
    if (clipped && used + ellipsis > width - 3) {
        end = text;
        used = 0;
        while (*end && *end != '\n' && *end != '\r') {
            const char *next = end;
            int advance = card_glyph_width(tf_next_character(&next), bold);
            if (used + advance + ellipsis > width - 3) break;
            used += advance;
            end = next;
        }
    }
    int x = left + (center ? (width - used - ellipsis) / 2 : 0);
    card_text(text, end, x, y, ink, bold);
    if (clipped) card_character(x + used, y, 0x2026, ink, bold);
}

static void card_label(const char *text, int left, int width, int y, unsigned ink,
                       bool heading, bool center) {
    card_label_fit(text, left, width, y, ink, heading, center, false);
}

static void card_fill(int x, int y, int w, int h, unsigned ink) {
    int top = y > s_band_y ? y : s_band_y;
    int bottom = y + h < s_band_y + s_band_rows ? y + h : s_band_y + s_band_rows;
    for (int row = top; row < bottom; ++row) {
        for (int col = x; col < x + w; ++col) tf_pixel(col, row, ink);
    }
}

static void card_banner(const char *title, const char *counter) {
    card_fill(12, 6, 376, 33, INK_YELLOW);
    card_fill(12, 6, 4, 33, INK_RED);
    card_label(title, 23, counter ? 276 : 348, 12, INK_BLACK, true, false);
    if (counter) card_label(counter, 307, 72, 12, INK_BLACK, false, true);
}

enum { WEATHER_PER_PAGE = 3, ROWS_PER_PAGE = 5 };

static void weather_disc(int cx, int cy, int radius, unsigned ink) {
    for (int dy = -radius; dy <= radius; ++dy) {
        int y = cy + dy;
        if (y < s_band_y || y >= s_band_y + s_band_rows) continue;
        for (int dx = -radius; dx <= radius; ++dx) {
            if (dx * dx + dy * dy <= radius * radius) tf_pixel(cx + dx, y, ink);
        }
    }
}

static void weather_icon(epd420_weather_icon_t icon, int x, int top) {
    switch (icon) {
        case EPD420_WEATHER_SUN:
            weather_disc(x, top + 26, 16, INK_BLACK);
            weather_disc(x, top + 26, 12, INK_YELLOW);
            card_fill(x - 1, top, 3, 6, INK_BLACK);
            card_fill(x - 1, top + 47, 3, 6, INK_BLACK);
            card_fill(x - 26, top + 25, 6, 3, INK_BLACK);
            card_fill(x + 21, top + 25, 6, 3, INK_BLACK);
            break;
        case EPD420_WEATHER_FOG:
            card_fill(x - 24, top + 14, 48, 3, INK_BLACK);
            card_fill(x - 17, top + 24, 34, 3, INK_BLACK);
            card_fill(x - 22, top + 34, 44, 3, INK_BLACK);
            break;
        case EPD420_WEATHER_CLOUD:
        case EPD420_WEATHER_RAIN:
        case EPD420_WEATHER_SNOW:
            weather_disc(x - 15, top + 24, 10, INK_BLACK);
            weather_disc(x, top + 17, 15, INK_BLACK);
            weather_disc(x + 15, top + 23, 11, INK_BLACK);
            card_fill(x - 16, top + 25, 32, 10, INK_BLACK);
            if (icon == EPD420_WEATHER_RAIN || icon == EPD420_WEATHER_SNOW) {
                for (int i = -1; i <= 1; ++i) {
                    int drop = x + 13 * i;
                    if (icon == EPD420_WEATHER_RAIN) {
                        card_fill(drop - 1, top + 40, 3, 7, INK_BLACK);
                    } else {
                        card_fill(drop - 2, top + 42, 5, 1, INK_BLACK);
                        card_fill(drop, top + 40, 1, 5, INK_BLACK);
                    }
                }
            }
            break;
        case EPD420_WEATHER_OTHER:
            card_fill(x - 14, top + 25, 28, 2, INK_BLACK);
            break;
    }
}

static void card_weather(const epd420_weather_t *forecast, const char *title, unsigned days,
                         unsigned page, const char *counter) {
    card_banner(title, counter);
    if (!days) {
        card_clock(forecast->clock, 154, true);
        card_fill(28, 180, 344, 2, INK_RED);
        card_label(forecast->date, 12, 376, 204, INK_BLACK, true, true);
        return;
    }
    bool has_clock = forecast->clock[0] != '\0';
    if (has_clock) card_clock(forecast->clock, 91, false);
    int top = has_clock ? 121 : (forecast->date[0] ? 78 : 51);
    if (has_clock && !forecast->date[0] && forecast->days[0].date[0]) {
        char forecast_start[48];
        snprintf(forecast_start, sizeof(forecast_start), "Forecast from %s", forecast->days[0].date);
        card_label(forecast_start, 8, 384, 99, INK_BLACK, false, true);
    } else {
        card_label(forecast->date, 8, 384, has_clock ? 99 : 50, INK_BLACK, false, true);
    }
    card_fill(7, top, 386, 2, INK_RED);
    unsigned first = (page - 1) * WEATHER_PER_PAGE;
    unsigned count = days - first;
    if (count > WEATHER_PER_PAGE) count = WEATHER_PER_PAGE;
    for (unsigned i = 0; i < count; ++i) {
        int left = 7 + (int)(386 * i / count);
        int right = 7 + (int)(386 * (i + 1) / count);
        int width = right - left;
        const epd420_weather_day_t *day = &forecast->days[first + i];
        if (i) card_fill(left, top + 4, 1, 288 - top, INK_YELLOW);
        card_fill(left + 12, 230, width - 24, 1, i % 2 ? INK_RED : INK_YELLOW);
        card_label(day->date, left + 4, width - 8, top + 14, INK_BLACK, false, true);
        weather_icon(day->icon, left + width / 2, (top + 121) / 2 + 37);
        card_label(day->condition, left + 4, width - 8, 211, INK_BLACK, strlen(day->condition) <= 9, true);
        char value[20];
        if (forecast->unit) {
            snprintf(value, sizeof(value), "%d~%d %c", day->low, day->high, forecast->unit);
        } else {
            snprintf(value, sizeof(value), "%d~%d°", day->low, day->high);
        }
        card_label(value, left + 4, width - 8, 237, INK_BLACK, strlen(value) <= 9, true);
        if (day->rain >= 0) {
            snprintf(value, sizeof(value), "%d%%", day->rain);
            card_label(value, left + 4, width - 8, 266,
                       day->rain >= 50 ? INK_RED : INK_BLACK, false, true);
        }
    }
    card_fill(7, 292, 386, 1, INK_RED);
}

// Section pages follow the overview. They are computed from the same UTF-8
// line wrapping used by standalone text cards.
static unsigned section_pages(const epd420_dashboard_t *desk, unsigned section) {
    if (section == EPD420_DESK_WEATHER) {
        unsigned days = s_dashboard_weather_count;
        if (!days) days = epd420_weather_from_summary(desk->sections[section], NULL);
        if (days) return (days + WEATHER_PER_PAGE - 1) / WEATHER_PER_PAGE;
    }
    if (section != EPD420_DESK_WEATHER && s_readers[section]) {
        unsigned count = s_readers[section]->count;
        return count ? (count + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE : 1;
    }
    unsigned count = card_body_lines(desk->sections[section], 1, NULL);
    return count ? count : 1;
}

static unsigned dashboard_total(const epd420_dashboard_t *desk) {
    unsigned total = 1;
    for (unsigned i = 0; i < EPD420_DESK_SECTIONS; ++i) {
        total += section_pages(desk, i);
    }
    return total;
}

static void dashboard_wifi_icon(bool connected) {
    static const uint16_t rows[] = {
        0x0fe0, 0x3ff8, 0x701c, 0xc006, 0, 0x0fe0, 0x1ff0,
        0x3018, 0, 0x07c0, 0x0c60, 0, 0x0100, 0x0380,
    };
    enum { X = 368, Y = 279, WIDTH = 17 };
    for (int y = 0; y < (int)(sizeof(rows) / sizeof(rows[0])); ++y) {
        if (Y + y < s_band_y || Y + y >= s_band_y + s_band_rows) continue;
        for (int x = 0; x < WIDTH; ++x) {
            if (rows[y] & (1U << (WIDTH - 1 - x))) tf_pixel(X + x, Y + y, INK_BLACK);
        }
    }
    if (!connected) {
        for (int y = -1; y <= 14; ++y) card_fill(X + y, Y + y, 2, 1, INK_RED);
    }
}

static bool dashboard_draw(const epd420_dashboard_t *desk, unsigned page) {
    unsigned total = dashboard_total(desk);
    if (page >= total || !epd420_begin_image()) return false;
    const bool wifi = wifi_mgr_is_connected();
    const char *title = "Today";
    card_line_t lines[CARD_LINES] = {0};
    int section = -1;
    unsigned section_page = page;
    if (page) {
        for (unsigned i = 0; i < EPD420_DESK_SECTIONS; ++i) {
            unsigned count = section_pages(desk, i);
            if (section_page <= count) {
                section = (int)i;
                title = i == EPD420_DESK_WEATHER && desk->weather_city[0] ?
                        desk->weather_city : dashboard_names[i];
                card_body_lines(desk->sections[i], section_page, lines);
                break;
            }
            section_page -= count;
        }
    }

    s_panel_started = true;
    bool ok = jd79668_begin_frame() == ESP_OK;
    char footer[64];
    if (desk == &s_empty_dashboard) {
        strlcpy(footer, "Waiting for Muse update", sizeof(footer));
    } else if (!desk->updated[0]) {
        strlcpy(footer, "Update time unavailable", sizeof(footer));
    } else {
        snprintf(footer, sizeof(footer), "Updated %s", desk->updated);
    }
    epd420_weather_t summary_forecast;
    const epd420_weather_t *forecast = &s_dashboard_forecast;
    const char *weather_title = desk->weather_city[0] ? desk->weather_city : title;
    unsigned days = s_dashboard_weather_count;
    if (section == EPD420_DESK_WEATHER && !days) {
        days = epd420_weather_from_summary(desk->sections[section], &summary_forecast);
        forecast = &summary_forecast;
    }
    char counter[24];
    snprintf(counter, sizeof(counter), "%u/%u", page + 1, total);
    while (ok && s_written < EPD420_HEIGHT) {
        s_band_y = s_written;
        s_band_rows = EPD420_HEIGHT - s_written;
        if (s_band_rows > JD79668_BAND_ROWS) s_band_rows = JD79668_BAND_ROWS;
        memset(s_band, 0x55, sizeof(s_band));
        if (section == EPD420_DESK_WEATHER && days) {
            card_weather(forecast, weather_title, days, section_page, counter);
            ok = flush_band();
            continue;
        }
        card_fill(12, 7, 376, 33, INK_YELLOW);
        card_fill(12, 7, 4, 33, INK_RED);
        card_label(title, 23, 278, 13, INK_BLACK, true, false);
        card_label(counter, 311, 67, 13, INK_BLACK, false, true);
        if (section >= EPD420_DESK_AGENDA && (section == EPD420_DESK_MAIL || s_readers[section])) {
            card_label("MODE: open", 139, 165, 13, INK_BLACK, false, false);
        }
        if (!page) {
            for (unsigned i = 0; i < EPD420_DESK_SECTIONS; ++i) {
                int x = 14 + (int)(i % 2) * 197;
                int y = 52 + (int)(i / 2) * 108;
                unsigned accent = (i == 0 || i == 3) ? INK_YELLOW : INK_RED;
                card_fill(x, y + 3, 4, 14, accent);
                card_fill(x, y + 23, 174, 1, accent);
                card_label(dashboard_names[i], x + 10, 164, y, INK_BLACK, true, false);
                const char *text = desk->sections[i][0] ? desk->sections[i] : "No data";
                for (int line = 0; *text && line < 3; ++line) {
                    while (*text == ' ') ++text;
                    const char *end;
                    const char *next = card_wrap_line(text, &end, 169);
                    card_text(text, end, x, y + 29 + line * 20, INK_BLACK, false);
                    text = next;
                }
            }
        } else if (section >= EPD420_DESK_AGENDA && s_readers[section] && s_readers[section]->count) {
            const epd420_mailbox_t *items = s_readers[section];
            unsigned first = (section_page - 1) * ROWS_PER_PAGE;
            for (unsigned i = 0; i < ROWS_PER_PAGE && first + i < items->count; ++i) {
                const epd420_mail_item_t *item = &items->items[first + i];
                int y = 43 + (int)i * 44;
                card_label(item->subject, 20, 356, y, INK_BLACK, true, false);
                char detail[100];
                snprintf(detail, sizeof(detail), "%s%s%s", item->sender,
                         item->sender[0] && item->date[0] ? "  " : "", item->date);
                card_label(detail, 20, 356, y + 20, INK_BLACK, false, false);
                if (i + 1 < ROWS_PER_PAGE && first + i + 1 < items->count) {
                    card_fill(20, y + 41, 356, 1, INK_RED);
                }
            }
        } else if (lines[0].start) {
            for (unsigned i = 0; i < CARD_LINES && lines[i].start; ++i) {
                card_text(lines[i].start, lines[i].end, CARD_LEFT, 47 + 20 * (int)i, INK_BLACK, false);
            }
        } else {
            card_label("No data", CARD_LEFT, 372, 54, INK_BLACK, false, false);
        }
        card_fill(12, 271, 376, 1, INK_RED);
        card_label_fit(footer, CARD_LEFT, 345, 277, INK_BLACK, false, false, true);
        dashboard_wifi_icon(wifi);
        ok = flush_band();
    }
    if (!epd420_finish_image(ok)) return false;
    s_dashboard_page = page;
    s_dashboard_wifi = wifi;
    atomic_store(&s_dashboard_section, section);
    atomic_store(&s_dashboard_visible, true);
    epd420_tf_page_shown(0, false);
    epd420_gallery_close();
    epd420_home_clear();
    return true;
}

static bool dashboard_update_locked(const epd420_dashboard_t *desk, bool *cached, bool *unchanged) {
    if (!config_setup_complete()) return false;
    bool same = atomic_load(&s_dashboard_available) &&
                !memcmp(desk->sections, s_dashboard.data.sections, sizeof(desk->sections)) &&
                !strcmp(desk->weather_city, s_dashboard.data.weather_city);
    *unchanged = same && atomic_load(&s_dashboard_visible) && s_dashboard_page == 0;
    bool ok = *unchanged || dashboard_draw(same ? &s_dashboard.data : desk, 0);
    if (ok) {
        if (!same) {
            s_dashboard.version = DASHBOARD_VERSION;
            s_dashboard.data = *desk;
            atomic_store(&s_dashboard_available, true);
            s_dashboard_cached = false;
        }
        if (!s_dashboard_cached) s_dashboard_cached = dashboard_store(&s_dashboard.data);
        *cached = s_dashboard_cached;
    }
    return ok;
}

static const char *preview_sender(const char *body) {
    static const char *const labels[] = {"From:", "Sender:", "发件人:", "发件人："};
    const char *line = body;
    for (int i = 0; *line && i < 4; ++i) {
        for (unsigned j = 0; j < sizeof(labels) / sizeof(labels[0]); ++j) {
            size_t n = strlen(labels[j]);
            if (!strncmp(line, labels[j], n)) return line + n + strspn(line + n, " \t");
        }
        line += strcspn(line, "\r\n");
        line += strspn(line, "\r\n");
    }
    return NULL;
}

static bool copy_mail_excerpt(char *out, size_t capacity, const char *text, size_t length) {
    size_t bytes = length < capacity ? length : capacity - 1;
    if (bytes < length) {
        while (bytes > 0 && ((unsigned char)text[bytes] & 0xc0) == 0x80) --bytes;
    }
    memcpy(out, text, bytes);
    out[bytes] = '\0';
    return bytes < length;
}

// Older Muse clients may send a message as a regular native text preview.
void epd420_mailbox_cache_preview(const char *title, const char *body) {
    if (!s_dashboard_lock || !*body || strpbrk(title, "\r\n")) return;
    const char *sender = preview_sender(body);
    xSemaphoreTake(s_dashboard_lock, portMAX_DELAY);
    const char *summary = s_dashboard.data.sections[EPD420_DESK_MAIL];
    bool is_mail = (sender && *sender && *sender != '\r' && *sender != '\n') ||
                   (atomic_load(&s_dashboard_available) && strlen(title) >= 6 && strstr(summary, title));
    if (!config_setup_complete() || !is_mail) goto done;

    if (s_readers[EPD420_DESK_MAIL]) goto done;
    epd420_mailbox_t *mailbox = calloc(1, sizeof(*mailbox) + sizeof(mailbox->items[0]) + EPD420_ITEM_BODY);
    if (!mailbox) goto done;
    epd420_mail_item_t *item = &mailbox->items[0];
    char *body_storage = (char *)(item + 1);
    strlcpy(item->subject, title, sizeof(item->subject));
    if (sender) copy_mail_excerpt(item->sender, sizeof(item->sender), sender, strcspn(sender, "\r\n"));
    item->truncated = copy_mail_excerpt(body_storage, EPD420_ITEM_BODY, body, strlen(body));
    item->body = body_storage;
    mailbox->count = 1;
    s_readers[EPD420_DESK_MAIL] = mailbox;
    ++s_reader_revision;
done:
    xSemaphoreGive(s_dashboard_lock);
}

static void section_summary(epd420_dashboard_t *desk, unsigned section, const epd420_mailbox_t *items) {
    char *summary = desk->sections[section];
    memset(summary, 0, sizeof(desk->sections[section]));
    if (!items->count) {
        strlcpy(summary, section == EPD420_DESK_MAIL ? "No mail" :
                        section == EPD420_DESK_AGENDA ? "No events" : "No tasks", EPD420_DESK_TEXT);
        return;
    }
    size_t used = 0;
    for (unsigned i = 0; i < items->count; ++i) {
        const epd420_mail_item_t *item = &items->items[i];
        int bytes = snprintf(summary + used, EPD420_DESK_TEXT - used, "%s%s%s%s",
                             i ? "\n" : "", item->sender, item->sender[0] ? ": " : "", item->subject);
        if (bytes < 0 || (size_t)bytes >= EPD420_DESK_TEXT - used) {
            summary[used] = '\0';
            break;
        }
        used += (size_t)bytes;
    }
}

bool epd420_dashboard_update(epd420_dashboard_t *desk, epd420_mailbox_t **mailbox,
                             bool weather_only,
                             bool *cached, bool *unchanged) {
    if (!s_dashboard_lock) return false;
    xSemaphoreTake(s_dashboard_lock, portMAX_DELAY);
    if (weather_only) {
        for (unsigned i = EPD420_DESK_AGENDA; i <= EPD420_DESK_MAIL; ++i) {
            memcpy(desk->sections[i], s_dashboard.data.sections[i], EPD420_DESK_TEXT);
        }
    }
    epd420_mailbox_t *previous = s_readers[EPD420_DESK_MAIL];
    if (*mailbox) s_readers[EPD420_DESK_MAIL] = *mailbox;
    for (unsigned i = EPD420_DESK_AGENDA; i <= EPD420_DESK_MAIL; ++i) {
        if (s_readers[i]) section_summary(desk, i, s_readers[i]);
    }
    unsigned previous_weather_count = s_dashboard_weather_count;
    const char *previous_weather = s_dashboard.data.sections[EPD420_DESK_WEATHER];
    const char *previous_city = s_dashboard.data.weather_city;
    char *weather = desk->sections[EPD420_DESK_WEATHER];
    char *city = desk->weather_city;
    if (!city[0]) epd420_weather_summary_city(weather, city, sizeof(desk->weather_city));
    if (s_dashboard_weather_count && !weather[0]) {
        memcpy(weather, previous_weather, EPD420_DESK_TEXT);
    }
    bool city_changed = city[0] && previous_city[0] && strcmp(city, previous_city);
    if (s_dashboard_weather_count && (city_changed || strcmp(weather, previous_weather))) {
        if (city_changed || epd420_weather_from_summary(weather, NULL)) {
            s_dashboard_weather_count = 0;
        } else {
            memcpy(weather, previous_weather, EPD420_DESK_TEXT);
        }
    }
    if (!city[0] && !strcmp(weather, previous_weather)) {
        strlcpy(city, previous_city, sizeof(desk->weather_city));
    }
    bool ok = dashboard_update_locked(desk, cached, unchanged);
    if (!ok) s_dashboard_weather_count = previous_weather_count;
    if (*mailbox) {
        if (ok) {
            free(previous);
            *mailbox = NULL;
            ++s_reader_revision;
        } else {
            s_readers[EPD420_DESK_MAIL] = previous;
        }
    }
    xSemaphoreGive(s_dashboard_lock);
    return ok;
}

bool epd420_update_items(unsigned source, epd420_mailbox_t **items, const char *updated,
                         bool *cached, bool *unchanged) {
    if (!s_dashboard_lock || source < EPD420_DESK_AGENDA || source > EPD420_DESK_CONTENT) return false;
    xSemaphoreTake(s_dashboard_lock, portMAX_DELAY);
    epd420_mailbox_t *previous = s_readers[source];
    s_readers[source] = *items;
    ++s_reader_revision;
    bool ok = false;
    if (config_setup_complete()) {
        if (source == EPD420_DESK_CONTENT) {
            ok = reader_draw(source, 0, 1, READER_LIST);
        } else {
            epd420_dashboard_t desk = s_dashboard.data;
            if (*updated) strlcpy(desk.updated, updated, sizeof(desk.updated));
            section_summary(&desk, source, *items);
            if (source == EPD420_DESK_MAIL) {
                ok = reader_draw(source, 0, 1, READER_LIST);
                if (ok) {
                    bool changed = !atomic_load(&s_dashboard_available) ||
                                   memcmp(&s_dashboard.data, &desk, sizeof(desk));
                    s_dashboard.data = desk;
                    s_dashboard.version = DASHBOARD_VERSION;
                    atomic_store(&s_dashboard_available, true);
                    if (changed || !s_dashboard_cached) s_dashboard_cached = dashboard_store(&s_dashboard.data);
                    *cached = s_dashboard_cached;
                }
            } else {
                ok = dashboard_update_locked(&desk, cached, unchanged);
            }
        }
    }
    if (ok) {
        *items = NULL;
        free(previous);
    } else {
        s_readers[source] = previous;
        --s_reader_revision;
    }
    xSemaphoreGive(s_dashboard_lock);
    return ok;
}

bool epd420_dashboard_weather(epd420_card_t *card, bool preview,
                              bool *cached, bool *unchanged) {
    unsigned count = card->count;
    epd420_weather_t *forecast = &card->forecast;
    if (!s_dashboard_lock || !count || count > EPD420_WEATHER_DAYS) return false;
    xSemaphoreTake(s_dashboard_lock, portMAX_DELAY);
    // Time-only refreshes can omit the date. Reuse an explicit date only
    // for the same city and forecast start, without crossing midnight.
    if (forecast->clock[0] && !forecast->date[0] && s_dashboard_weather_count &&
        !strcmp(card->title, s_dashboard.data.weather_city) &&
        !strcmp(forecast->days[0].date, s_dashboard_forecast.days[0].date) &&
        !(s_dashboard_forecast.clock[0] && strcmp(forecast->clock, s_dashboard_forecast.clock) < 0)) {
        strlcpy(forecast->date, s_dashboard_forecast.date, sizeof(forecast->date));
    }
    epd420_dashboard_t desk = {0};
    if (atomic_load(&s_dashboard_available)) desk = s_dashboard.data;
    strlcpy(desk.weather_city, card->title, sizeof(desk.weather_city));
    memset(desk.sections[0], 0, sizeof(desk.sections[0]));
    size_t used = 0;
    for (unsigned i = 0; i < count; ++i) {
        const epd420_weather_day_t *day = &forecast->days[i];
        char line[100];
        char rain[18] = "";
        if (day->rain >= 0) snprintf(rain, sizeof(rain), " Rain %d%%", day->rain);
        int n = snprintf(line, sizeof(line), "%s%s %s %d~%d%c%s",
                         i ? "\n" : "", day->date, day->condition, day->low, day->high,
                         forecast->unit ? forecast->unit : ' ', rain);
        if (n < 0 || (size_t)n >= sizeof(line) ||
            used + (size_t)n >= sizeof(desk.sections[0])) break;
        memcpy(desk.sections[0] + used, line, (size_t)n);
        used += (size_t)n;
    }
    if (forecast->clock[0] && forecast->date[0]) {
        memset(desk.updated, 0, sizeof(desk.updated));
        int n = snprintf(desk.updated, sizeof(desk.updated), "%s %s", forecast->date, forecast->clock);
        if (n < 0 || (size_t)n >= sizeof(desk.updated)) desk.updated[0] = '\0';
    }
    epd420_weather_t previous = s_dashboard_forecast;
    unsigned previous_count = s_dashboard_weather_count;
    s_dashboard_forecast = *forecast;
    s_dashboard_weather_count = count;
    bool ok = false;
    if (used && config_setup_complete()) {
        if (preview) {
            unsigned pages = 0;
            ok = epd420_present_card(card, 1, &pages);
            if (ok) {
                bool changed = !atomic_load(&s_dashboard_available) ||
                               memcmp(&s_dashboard.data, &desk, sizeof(desk));
                s_dashboard.data = desk;
                s_dashboard.version = DASHBOARD_VERSION;
                atomic_store(&s_dashboard_available, true);
                if (changed || !s_dashboard_cached) s_dashboard_cached = dashboard_store(&s_dashboard.data);
                *cached = s_dashboard_cached;
            }
        } else {
            ok = dashboard_update_locked(&desk, cached, unchanged);
        }
    }
    if (!ok) {
        s_dashboard_forecast = previous;
        s_dashboard_weather_count = previous_count;
    }
    xSemaphoreGive(s_dashboard_lock);
    return ok;
}

// The fetch reservation serializes local pages with Muse and TF commands.
static bool dashboard_navigate(int direction, bool restore) {
    if (!s_dashboard_lock || !image_fetch_claim()) return false;
    xSemaphoreTake(s_dashboard_lock, portMAX_DELAY);
    bool ok = false;
    if (config_setup_complete() &&
        (!restore || !atomic_load(&s_return_home) || !epd420_home_available())) {
        const epd420_dashboard_t *desk = atomic_load(&s_dashboard_available) ?
                                       &s_dashboard.data : &s_empty_dashboard;
        unsigned total = dashboard_total(desk);
        bool visible = atomic_load(&s_dashboard_visible);
        unsigned next = 0;
        if (visible && direction) {
            next = direction > 0 ? (s_dashboard_page + 1) % total
                                 : (s_dashboard_page + total - 1) % total;
        }
        ok = (visible && next == s_dashboard_page) || dashboard_draw(desk, next);
    }
    xSemaphoreGive(s_dashboard_lock);
    image_fetch_release();
    return ok;
}

bool epd420_dashboard_open_home(void) {
    return dashboard_navigate(0, false);
}

static bool stage_card(const epd420_card_t *card, unsigned page, unsigned *pages,
                       const char *footer) {
    if (!s_staging || s_panel_started || !card || !page) return false;
    card_line_t lines[CARD_LINES] = {0};
    if (card->weather) {
        if ((!card->count && !card->forecast.clock[0]) || card->count > EPD420_WEATHER_DAYS) return false;
        *pages = card->count ? (card->count + WEATHER_PER_PAGE - 1) / WEATHER_PER_PAGE : 1;
    } else if (card->page) {
        *pages = card_body_lines(card->body, page, lines);
    } else {
        if (!card->count || card->count > EPD420_CARD_ROWS) return false;
        *pages = (card->count + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE;
    }
    if (page > *pages) return false;
    char counter[24];
    snprintf(counter, sizeof(counter), "%u/%u", page, *pages);
    s_panel_started = true;
    if (jd79668_begin_frame() != ESP_OK) return false;
    while (s_written < EPD420_HEIGHT) {
        s_band_y = s_written;
        s_band_rows = EPD420_HEIGHT - s_written;
        if (s_band_rows > JD79668_BAND_ROWS) s_band_rows = JD79668_BAND_ROWS;
        memset(s_band, 0x55, sizeof(s_band));
        if (card->weather) {
            card_weather(&card->forecast, card->title, card->count, page, *pages > 1 ? counter : NULL);
        } else {
            card_banner(card->title, *pages > 1 ? counter : NULL);
            if (card->page) {
                for (unsigned i = 0; i < CARD_LINES && lines[i].start; ++i) {
                    card_text(lines[i].start, lines[i].end, CARD_LEFT, 47 + 20 * (int)i, INK_BLACK, false);
                }
            } else {
                unsigned first = (page - 1) * ROWS_PER_PAGE;
                unsigned count = card->count - first;
                if (count > ROWS_PER_PAGE) count = ROWS_PER_PAGE;
                for (unsigned i = 0; i < count; ++i) {
                    const epd420_card_row_t *row = &card->rows[first + i];
                    int top = footer ? 44 + (int)i * 44 : 49 + (int)i * 48;
                    unsigned accent = i % 2 ? INK_RED : INK_YELLOW;
                    card_fill(12, top + 3, 3, 14, accent);
                    if (card->table) {
                        card_fill(150, top, 1, 42, accent);
                        card_label(row->heading, 22, 120, top + 10, INK_BLACK, true, false);
                        card_label(row->detail, 157, 228, top + 10, INK_BLACK, false, false);
                    } else {
                        card_label(row->heading, 22, 362, top, INK_BLACK, true, false);
                        card_label(row->detail, 22, 362, top + 20, INK_BLACK, false, false);
                    }
                    if (i + 1 < count) card_fill(22, top + 44, 362, 1, accent);
                }
            }
        }
        if (footer || (card->page && *pages > 1)) {
            card_fill(12, 276, 376, 1, INK_RED);
            card_label(footer ? footer : "UP / DOWN: page", CARD_LEFT, 372, 279,
                       INK_BLACK, false, false);
        }
        if (!flush_band()) return false;
    }
    return true;
}

bool epd420_present_card(const epd420_card_t *card, unsigned page, unsigned *pages) {
    if (!epd420_begin_image()) return false;
    if (card != &s_native_card) epd420_capture_home();
    bool staged = stage_card(card, page, pages, NULL);
    if (!epd420_finish_image(staged)) return false;
    if (*pages > 1) {
        if (card != &s_native_card) s_native_card = *card;
        s_native_page = page;
        atomic_store(&s_native_pages, *pages);
    }
    epd420_gallery_close();
    epd420_tf_page_shown(0, false);
    return true;
}

static void native_navigate(int direction) {
    if (!image_fetch_claim()) return;
    unsigned pages = atomic_load(&s_native_pages);
    if (pages && ((direction < 0 && s_native_page > 1) ||
                  (direction > 0 && s_native_page < pages))) {
        unsigned target = direction < 0 ? s_native_page - 1 : s_native_page + 1;
        epd420_present_card(&s_native_card, target, &pages);
    }
    image_fetch_release();
}

bool epd420_stage_tf_page(const epd420_tf_page_t *page) {
    if (!s_staging || s_panel_started) return false;
    s_panel_started = true;
    if (jd79668_begin_frame() != ESP_OK) return false;
    while (s_written < EPD420_HEIGHT) {
        s_band_y = s_written;
        s_band_rows = EPD420_HEIGHT - s_written;
        if (s_band_rows > JD79668_BAND_ROWS) s_band_rows = JD79668_BAND_ROWS;
        memset(s_band, 0x55, sizeof(s_band));
        char counter[20];
        snprintf(counter, sizeof(counter), "%u%s", page->number, page->more ? "+" : "");
        card_banner("TF Files", counter);
        if (!page->count) card_label("The card is empty", 16, 368, 53, INK_BLACK, false, false);
        for (unsigned i = 0; i < page->count; ++i) {
            const epd420_tf_entry_t *entry = &page->entries[i];
            unsigned depth = entry->depth < 8 ? entry->depth : 8;
            int x = 12 + (int)depth * 11;
            int y = 42 + (int)i * 23;
            unsigned accent = entry->directory ? INK_RED : INK_YELLOW;
            card_fill(x + 2, y + 5, 7, 7, accent);
            card_label_fit(entry->name, x + 18, 370 - x, y, INK_BLACK, false, false, entry->clipped);
        }
        card_fill(12, 271, 376, 1, INK_RED);
        card_label("UP/DOWN: page   Hold MODE: photo", 12, 376, 279, INK_BLACK, false, false);
        if (!flush_band()) return false;
    }
    return true;
}

void epd420_tf_page_shown(unsigned page, bool more) {
    atomic_store(&s_tf_more, more);
    atomic_store(&s_tf_page, page);
}

bool epd420_gallery_active(void) {
    return atomic_load(&s_gallery) && !atomic_load(&s_return_home);
}

bool epd420_gallery_available(void) {
    return s_tf_ready;
}

void epd420_gallery_start_timer(unsigned seconds) {
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_slide_lock);
    s_slide_seconds = atomic_load(&s_return_home) ? 0 : seconds;
    s_slide_due = now + (int64_t)s_slide_seconds * 1000000;
    portEXIT_CRITICAL(&s_slide_lock);
}

void epd420_gallery_stop(void) {
    epd420_gallery_start_timer(0);
}

void epd420_gallery_close(void) {
    epd420_gallery_stop();
    atomic_store(&s_gallery, false);
}

void epd420_gallery_shown(void) {
    if (atomic_load(&s_return_home)) return;
    atomic_store(&s_gallery, true);
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_slide_lock);
    s_slide_due = now + (int64_t)s_slide_seconds * 1000000;
    portEXIT_CRITICAL(&s_slide_lock);
}

void epd420_gallery_exit(void) {
    atomic_store(&s_return_home, true);
    epd420_gallery_close();
    atomic_store(&s_restore_pending, true);
    xTaskNotifyGive(s_restore_task);
}

void epd420_capture_home(void) {
    if (s_tf_ready) epd420_home_capture();
}

static bool restore_cached_home(void) {
    if (!epd420_home_available()) return false;
    bool ok = jd79668_begin_frame() == ESP_OK;
    s_written = 0;
    while (ok && s_written < EPD420_HEIGHT) {
        int rows = EPD420_HEIGHT - s_written;
        if (rows > JD79668_BAND_ROWS) rows = JD79668_BAND_ROWS;
        ok = epd420_home_read(s_written * ROW_BYTES, s_band, rows * ROW_BYTES) && write_band(rows);
    }
    return jd79668_end_frame(ok) == ESP_OK && ok;
}

static void local_tf_done(const image_fetch_result_t *result, void *user) {
    (void)user;
    if (!result->ok) ESP_LOGW(TAG, "TF: %s", result->message);
}

static void poll_slideshow(void) {
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_slide_lock);
    bool advance = s_slide_seconds && now >= s_slide_due;
    if (advance) s_slide_due = now + 1000000;
    portEXIT_CRITICAL(&s_slide_lock);
    if (!advance || !epd420_gallery_active()) return;
    const char *code, *message;
    if (image_fetch_start_tf_step(1, local_tf_done, NULL, &code, &message)) {
        portENTER_CRITICAL(&s_slide_lock);
        s_slide_due = now + (int64_t)s_slide_seconds * 1000000;
        portEXIT_CRITICAL(&s_slide_lock);
    }
}

static unsigned tf_buttons(void) {
    return (gpio_get_level(EPD420_UP) ? 0U : 1U) |
           (gpio_get_level(EPD420_DOWN) ? 0U : 2U) |
           (gpio_get_level(EPD420_MODE) ? 0U : 4U);
}

// The caller holds the dashboard lock and the display reservation.
static bool reader_draw(unsigned source, unsigned selected, unsigned page, reader_view_t view) {
    const epd420_mailbox_t *items = s_readers[source];
    unsigned count = items ? items->count : 0;
    if (!epd420_begin_image()) return false;
    epd420_card_t *card = &s_native_card;
    memset(card, 0, sizeof(*card));
    char list_footer[58];
    const char *footer = "Hold MODE: Today";
    const char *title = items && items->title[0] ? items->title :
                        source == EPD420_DESK_CONTENT ? "Items" : dashboard_names[source];
    strlcpy(card->title, title, sizeof(card->title));
    if (view == READER_BODY) {
        const epd420_mail_item_t *item = &items->items[selected];
        strlcpy(card->title, item->subject, sizeof(card->title));
        card->page = page;
        snprintf(card->body, sizeof(card->body), "%s%s%s%s%s%s",
                 item->sender, item->sender[0] && item->date[0] ? "  " : "", item->date,
                 item->truncated ? "\n[Partial content]" : "",
                 item->sender[0] || item->date[0] || item->truncated ? "\n\n" : "", item->body);
        footer = "MODE: back   Hold MODE: Today";
    } else if (count) {
        unsigned first = selected / ROWS_PER_PAGE * ROWS_PER_PAGE;
        card->count = count - first;
        if (card->count > ROWS_PER_PAGE) card->count = ROWS_PER_PAGE;
        for (unsigned i = 0; i < card->count; ++i) {
            const epd420_mail_item_t *item = &items->items[first + i];
            epd420_card_row_t *row = &card->rows[i];
            snprintf(row->heading, sizeof(row->heading), "%s%s",
                     first + i == selected ? "> " : "", item->subject);
            snprintf(row->detail, sizeof(row->detail), "%s%s%s",
                     item->sender, item->sender[0] && item->date[0] ? "  " : "", item->date);
        }
        snprintf(list_footer, sizeof(list_footer), "%u/%u  MODE: open  Hold MODE: Today",
                 selected + 1, count);
        footer = list_footer;
    } else {
        card->page = 1;
        strlcpy(card->body, "No entries available. Ask Muse to update this section.", sizeof(card->body));
    }
    unsigned pages = 0;
    if (!epd420_finish_image(stage_card(card, page, &pages, footer))) return false;
    epd420_tf_page_shown(0, false);
    epd420_gallery_close();
    s_reader_source = source;
    s_reader_view_revision = s_reader_revision;
    s_reader_selected = selected;
    s_reader_body_page = page;
    s_reader_body_pages = pages;
    atomic_store(&s_reader_view, view);
    return true;
}

static bool reader_navigate(int step, bool mode, bool held) {
    reader_view_t view = atomic_load(&s_reader_view);
    if (view == READER_CLOSED && (!mode || held || !atomic_load(&s_dashboard_visible) ||
                                 atomic_load(&s_dashboard_section) < EPD420_DESK_AGENDA)) return false;
    if (!image_fetch_claim()) return true;
    xSemaphoreTake(s_dashboard_lock, portMAX_DELAY);
    view = atomic_load(&s_reader_view);
    bool handled = false;
    if (view == READER_CLOSED) {
        int section = atomic_load(&s_dashboard_section);
        if (mode && !held && atomic_load(&s_dashboard_visible) &&
            section >= EPD420_DESK_AGENDA && section <= EPD420_DESK_MAIL &&
            (section == EPD420_DESK_MAIL || s_readers[section])) {
            reader_draw((unsigned)section, 0, 1, READER_LIST);
            handled = true;
        }
    } else {
        unsigned source = s_reader_source;
        const epd420_mailbox_t *items = s_readers[source];
        unsigned count = items ? items->count : 0;
        if (held) {
            const epd420_dashboard_t *desk = atomic_load(&s_dashboard_available) ?
                                            &s_dashboard.data : &s_empty_dashboard;
            dashboard_draw(desk, 0);
        } else if (s_reader_view_revision != s_reader_revision) {
            reader_draw(source, 0, 1, READER_LIST);
        } else if (view == READER_LIST && count) {
            unsigned selected = (unsigned)(((int)s_reader_selected + step + (int)count * EPD420_READER_ITEMS)
                                           % (int)count);
            if (mode || selected != s_reader_selected) {
                reader_draw(source, selected, 1, mode ? READER_BODY : READER_LIST);
            }
        } else if (view == READER_BODY) {
            int page = (int)s_reader_body_page + step;
            if (mode) reader_draw(source, s_reader_selected, 1, READER_LIST);
            else if (page > 0 && page <= (int)s_reader_body_pages) {
                reader_draw(source, s_reader_selected, (unsigned)page, READER_BODY);
            }
        }
        handled = true;
    }
    xSemaphoreGive(s_dashboard_lock);
    image_fetch_release();
    return handled;
}

static void poll_display_buttons(void) {
    static unsigned previous, stable;
    static TickType_t mode_pressed, reader_key_at;
    static int reader_step;
    if (atomic_load(&s_reader_view) != READER_LIST) reader_step = 0;
    unsigned current = tf_buttons();
    unsigned old = previous;
    previous = current;
    if (current != old || current == stable) {
        if (!current && reader_step && xTaskGetTickCount() - reader_key_at >= pdMS_TO_TICKS(200)) {
            reader_navigate(reader_step, false, false);
            reader_step = 0;
        }
        return;
    }
    unsigned releases = stable & ~current;
    if ((current & 4) && !(stable & 4)) mode_pressed = xTaskGetTickCount();
    stable = current;
    const char *code, *message;
    unsigned page = atomic_load(&s_tf_page);
    if (releases & 4) {
        bool held = xTaskGetTickCount() - mode_pressed >= pdMS_TO_TICKS(800);
        bool handled = reader_navigate(reader_step, true, held);
        reader_step = 0;
        if (handled) return;
        if (held) {
            if (epd420_gallery_active()) epd420_gallery_exit();
            else if (s_tf_ready) image_fetch_start_tf("", 0, local_tf_done, NULL, &code, &message);
            else dashboard_navigate(0, false);
            return;
        }
        if (page || epd420_gallery_active()) {
            epd420_gallery_exit();
            return;
        }
        if (!s_tf_ready || atomic_load(&s_native_pages)) {
            dashboard_navigate(0, false);
            return;
        }
        page = 1;
    } else if ((releases & 3) && atomic_load(&s_reader_view) == READER_LIST) {
        reader_step += (releases & 1) ? -1 : 1;
        if (reader_step > EPD420_READER_ITEMS) reader_step = EPD420_READER_ITEMS;
        if (reader_step < -EPD420_READER_ITEMS) reader_step = -EPD420_READER_ITEMS;
        reader_key_at = xTaskGetTickCount();
        return;
    } else if ((releases & 3) && reader_navigate(releases & 1 ? -1 : 1, false, false)) {
        return;
    } else if (epd420_gallery_active() && (releases & 3)) {
        image_fetch_start_tf_step(releases & 1 ? -1 : 1, local_tf_done, NULL, &code, &message);
        return;
    } else if ((releases & 1) && page > 1) {
        --page;
    } else if ((releases & 2) && page && atomic_load(&s_tf_more)) {
        ++page;
    } else if (!page && (releases & 3)) {
        int direction = releases & 1 ? -1 : 1;
        if (atomic_load(&s_native_pages)) native_navigate(direction);
        else dashboard_navigate(direction, false);
        return;
    } else {
        return;
    }
    image_fetch_start_tf_list(page, local_tf_done, NULL, &code, &message);
}

// Wait for two matching samples so brief Wi-Fi drops do not trigger a full refresh.
static void poll_dashboard_wifi(void) {
    static TickType_t last_check;
    static bool previous;
    if (!atomic_load(&s_dashboard_visible)) return;
    TickType_t now = xTaskGetTickCount();
    if (now - last_check < pdMS_TO_TICKS(1000)) return;
    last_check = now;
    bool connected = wifi_mgr_is_connected();
    if (previous != connected) {
        previous = connected;
        return;
    }
    if (xSemaphoreTake(s_dashboard_lock, 0) != pdTRUE) return;
    if (atomic_load(&s_dashboard_visible) && connected != s_dashboard_wifi && image_fetch_claim()) {
        const epd420_dashboard_t *desk = atomic_load(&s_dashboard_available) ?
                                       &s_dashboard.data : &s_empty_dashboard;
        dashboard_draw(desk, s_dashboard_page);
        image_fetch_release();
    }
    xSemaphoreGive(s_dashboard_lock);
}

static void restore_task(void *arg) {
    (void)arg;
    for (;;) {
        uint32_t wake = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(40));
        poll_display_buttons();
        if (s_tf_ready) poll_slideshow();
        if (!wake) {
            poll_dashboard_wifi();
            continue;
        }
        // Collapse rapid startup and pairing transitions before a full refresh.
        vTaskDelay(pdMS_TO_TICKS(900));
        status_card_t state = atomic_load(&s_card);
        bool returning = atomic_load(&s_return_home);
        if (!atomic_load(&s_force_restore) &&
            (state == CARD_CONNECTING || state == CARD_CONNECTED || state == CARD_PAIRED ||
             state == CARD_RECONNECTING || state == CARD_ERROR) &&
            (returning || !atomic_load(&s_picture_visible)) &&
            atomic_exchange(&s_restore_pending, false)) {
            if (dashboard_navigate(0, true)) {
                atomic_store(&s_return_home, false);
                continue;
            }
            atomic_store(&s_restore_pending, true);
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!s_staging && atomic_exchange(&s_restore_pending, false)) {
            bool back = atomic_load(&s_return_home);
            bool logo = atomic_exchange(&s_force_restore, false);
            if (logo || back || !atomic_load(&s_picture_visible)) {
                bool restored = back && !logo && restore_cached_home();
                if (!restored) epd420_home_clear();
                status_card_t card = atomic_load(&s_card);
                if (restored || draw_status_card(card)) {
                    atomic_store(&s_picture_visible, restored);
                    atomic_store(&s_dashboard_visible, false);
                    atomic_store(&s_reader_view, READER_CLOSED);
                    atomic_store(&s_native_pages, 0);
                    epd420_tf_page_shown(0, false);
                }
                epd420_gallery_close();
                atomic_store(&s_return_home, false);
            }
        }
        xSemaphoreGive(s_lock);
    }
}

bool led_status_init(void) {
    bool led_ready = gpio_set_level(EPD420_LED, 0) == ESP_OK &&
                     gpio_set_direction(EPD420_LED, GPIO_MODE_OUTPUT) == ESP_OK;
    atomic_store(&s_led_ready, led_ready);
    if (!led_ready) ESP_LOGW(TAG, "LED GPIO initialization failed");
    if (jd79668_init_bus() != ESP_OK) return false;
    s_tf_ready = epd420_tf_mount();
    if (s_tf_ready) epd420_home_init();
    s_lock = xSemaphoreCreateMutex();
    s_dashboard_lock = xSemaphoreCreateMutex();
    if (s_dashboard_lock) dashboard_load();
    if (!s_lock || !s_dashboard_lock ||
        xTaskCreate(restore_task, "epd420_status", 4096, NULL, 2, &s_restore_task) != pdPASS) {
        if (s_lock) vSemaphoreDelete(s_lock);
        if (s_dashboard_lock) vSemaphoreDelete(s_dashboard_lock);
        s_dashboard_lock = NULL;
        return false;
    }
    atomic_store(&s_ready, true);
    ESP_LOGI(TAG, "JD79668 SPI3 ready; 400x300, four inks, 1600-byte DMA band");
    return true;
}

bool epd420_user_led_set(bool on) {
    if (!atomic_load(&s_led_ready) || gpio_set_level(EPD420_LED, on) != ESP_OK) return false;
    atomic_store(&s_led_on, on);
    return true;
}

bool epd420_user_led_get(bool *on) {
    if (!atomic_load(&s_led_ready)) return false;
    *on = atomic_load(&s_led_on);
    return true;
}

void led_status_set_state(led_state_t state) {
    if (!atomic_load(&s_ready)) return;

    status_card_t card;
    switch (state) {
        case LED_STATE_BOOT: card = CARD_STARTING; break;
        case LED_STATE_BLE_ADVERTISING:
        case LED_STATE_SETUP_IDLE:
        case LED_STATE_UNPAIRED:
            card = CARD_PAIR;
            atomic_store(&s_paired, false);
            atomic_store(&s_picture_visible, false);
            break;
        case LED_STATE_PAIRING_CONFIRM_REQUIRED: card = CARD_CONFIRM; break;
        case LED_STATE_BLE_CONNECTED: card = CARD_PAIR; break;
        case LED_STATE_AUTH_OK:
            atomic_store(&s_paired, true);
            card = CARD_PAIRED;
            break;
        case LED_STATE_WS_CONNECTED:
            atomic_store(&s_paired, true);
            card = CARD_CONNECTED;
            break;
        case LED_STATE_WS_DISCONNECTED:
            card = atomic_load(&s_paired) ? CARD_RECONNECTING : CARD_CONNECTING;
            break;
        case LED_STATE_ERROR: card = CARD_ERROR; break;
        default: card = atomic_load(&s_paired) ? CARD_PAIRED : CARD_CONNECTING; break;
    }
    if (atomic_exchange(&s_card, card) != (int)card && !atomic_load(&s_picture_visible)) {
        atomic_store(&s_restore_pending, true);
        xTaskNotifyGive(s_restore_task);
    }
}

void led_status_set_title(const char *title) {
    portENTER_CRITICAL(&s_title_lock);
    strlcpy(s_title, title && title[0] ? title : "Muse", sizeof(s_title));
    portEXIT_CRITICAL(&s_title_lock);
}

bool led_status_display_info(int *width, int *height) {
    if (!atomic_load(&s_ready)) return false;
    *width = EPD420_WIDTH;
    *height = EPD420_HEIGHT;
    return true;
}

int led_status_display_bits(void) {
    return atomic_load(&s_ready) ? 2 : 0;
}

bool epd420_begin_image(void) {
    if (!atomic_load(&s_ready)) return false;
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) return false;
    bool available = !s_staging;
    if (available) {
        s_staging = true;
        s_panel_started = false;
        s_written = 0;
        s_band_rows = 0;
    }
    xSemaphoreGive(s_lock);
    return available;
}

void epd420_reset_staged_image(void) {
    if (s_panel_started) jd79668_end_frame(false);
    s_panel_started = false;
    s_written = 0;
    s_band_rows = 0;
}

static bool draw_pixels(int x, int y, int w, int h, const uint8_t *pixels, bool rgb888) {
    if (!s_staging || !pixels || x < 0 || y < 0 || w <= 0 || h <= 0 ||
        x >= EPD420_WIDTH || y >= EPD420_HEIGHT || w > EPD420_WIDTH - x ||
        h > EPD420_HEIGHT - y || h > JD79668_BAND_ROWS) return false;
    if (!s_panel_started) {
        s_panel_started = true;
        if (jd79668_begin_frame() != ESP_OK) return false;
    }
    if (!s_band_rows || y != s_band_y) {
        if (!flush_band() || y < s_written || !write_white_to(y)) return false;
        s_band_y = y;
        s_band_rows = h;
        s_next_x = x;
    }
    if (h != s_band_rows || x != s_next_x) return false;
    const uint8_t *src = pixels;
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            int px = x + col, py = y + row;
            unsigned ink = rgb888 ? epd420_ink_rgb(src[0], src[1], src[2], px, py) :
                           epd420_ink((uint16_t)src[0] << 8 | src[1], px, py);
            put_pixel(px, py, ink);
            src += rgb888 ? 3 : 2;
        }
    }
    s_next_x = x + w;
    return true;
}

bool led_status_draw_rect(int x, int y, int w, int h, const uint16_t *pixels) {
    return draw_pixels(x, y, w, h, (const uint8_t *)pixels, false);
}

bool epd420_draw_rgb888(int x, int y, int w, int h, const uint8_t *pixels) {
    return draw_pixels(x, y, w, h, pixels, true);
}

bool epd420_stage_packed(const uint8_t *pixels, int rows) {
    if (!s_staging || !pixels || rows <= 0 || rows > JD79668_BAND_ROWS ||
        rows > EPD420_HEIGHT - s_written || s_band_rows) return false;
    if (!s_panel_started) {
        s_panel_started = true;
        if (jd79668_begin_frame() != ESP_OK) return false;
    }
    memcpy(s_band, pixels, (size_t)rows * ROW_BYTES);
    return write_band(rows);
}

bool epd420_finish_image(bool decoded) {
    if (!s_staging) return false;
    bool ok = decoded && s_panel_started && flush_band() && write_white_to(EPD420_HEIGHT);
    if (s_panel_started && jd79668_end_frame(ok) != ESP_OK) ok = false;
    epd420_home_finish(ok);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (ok) {
        atomic_store(&s_picture_visible, true);
        atomic_store(&s_dashboard_visible, false);
        atomic_store(&s_reader_view, READER_CLOSED);
        atomic_store(&s_native_pages, 0);
    }
    s_staging = false;
    xSemaphoreGive(s_lock);
    if (atomic_load(&s_restore_pending)) xTaskNotifyGive(s_restore_task);
    return ok;
}

void led_status_draw_done(void) {
    epd420_finish_image(true);
}

void led_status_show_animation(void) {
    if (!atomic_load(&s_ready)) return;
    epd420_gallery_close();
    atomic_store(&s_force_restore, true);
    atomic_store(&s_restore_pending, true);
    xTaskNotifyGive(s_restore_task);
}
