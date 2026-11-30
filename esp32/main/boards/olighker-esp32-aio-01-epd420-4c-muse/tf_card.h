// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum { EPD420_TF_PAGE_ROWS = 10, EPD420_TF_PAGE_MAX = 10000 };
typedef struct {
    char name[140];
    unsigned depth;
    bool directory, clipped;
} epd420_tf_entry_t;

typedef struct {
    unsigned number, count;
    bool more;
    epd420_tf_entry_t entries[EPD420_TF_PAGE_ROWS];
} epd420_tf_page_t;

bool epd420_tf_list(epd420_tf_page_t *page, int64_t deadline,
                   const char **code, const char **message);
FILE *epd420_tf_open_next(unsigned *cursor, int64_t deadline,
                         const char **code, const char **message);

FILE *epd420_tf_open_previous(unsigned before, unsigned *cursor, int64_t deadline,
                             const char **code, const char **message);
unsigned epd420_tf_file_cursor(const char *relative_path, int64_t deadline);

bool epd420_gallery_active(void);
bool epd420_gallery_available(void);
void epd420_gallery_shown(void);
void epd420_gallery_close(void);
void epd420_gallery_stop(void);
void epd420_gallery_exit(void);
void epd420_gallery_start_timer(unsigned seconds);
void epd420_capture_home(void);
bool epd420_draw_rgb888(int x, int y, int w, int h, const uint8_t *pixels);
bool epd420_stage_packed(const uint8_t *pixels, int rows);

// Staging uses the same panel reservation as an image download.
enum { EPD420_CARD_ROWS = 8, EPD420_CARD_TITLE = 80,
       EPD420_CARD_HEADING = 108, EPD420_CARD_DETAIL = 160, EPD420_CARD_BODY = 1200 };
typedef struct {
    char heading[EPD420_CARD_HEADING];
    char detail[EPD420_CARD_DETAIL];
} epd420_card_row_t;

enum { EPD420_WEATHER_DAYS = 7 };
typedef enum {
    EPD420_WEATHER_OTHER,
    EPD420_WEATHER_SUN,
    EPD420_WEATHER_CLOUD,
    EPD420_WEATHER_FOG,
    EPD420_WEATHER_RAIN,
    EPD420_WEATHER_SNOW,
} epd420_weather_icon_t;

typedef struct {
    char date[24];
    char condition[40];
    int low, high, rain;
    epd420_weather_icon_t icon;
} epd420_weather_day_t;

typedef struct {
    char clock[6];
    char date[52];
    char unit;
    epd420_weather_day_t days[EPD420_WEATHER_DAYS];
} epd420_weather_t;

typedef struct {
    char title[EPD420_CARD_TITLE];
    unsigned count;
    unsigned page;
    bool weather;
    bool table;
    union {
        epd420_weather_t forecast;
        epd420_card_row_t rows[EPD420_CARD_ROWS];
        char body[EPD420_CARD_BODY];
    };
} epd420_card_t;

enum { EPD420_DESK_WEATHER = 0, EPD420_DESK_AGENDA = 1, EPD420_DESK_TASKS = 2,
       EPD420_DESK_MAIL = 3, EPD420_DESK_CONTENT = 4, EPD420_DESK_SECTIONS = 4, EPD420_DESK_TEXT = 240, EPD420_DESK_UPDATED = 40 };
typedef struct {
    char updated[EPD420_DESK_UPDATED];
    char sections[EPD420_DESK_SECTIONS][EPD420_DESK_TEXT];
    char weather_city[EPD420_CARD_TITLE];
} epd420_dashboard_t;

typedef struct {
    char subject[EPD420_CARD_TITLE];
    char sender[64];
    char date[32];
    const char *body;
    bool truncated;
} epd420_mail_item_t;

enum { EPD420_MAIL_ITEMS = 10, EPD420_READER_ITEMS = 10, EPD420_ITEM_BODY = 641 };
typedef struct {
    unsigned count;
    char title[EPD420_CARD_TITLE];
    epd420_mail_item_t items[];
} epd420_mailbox_t;

// The caller holds the display reservation. Successful updates consume *mailbox if present.
bool epd420_dashboard_update(epd420_dashboard_t *desk, epd420_mailbox_t **mailbox,
                             bool weather_only,
                             bool *cached, bool *unchanged);
bool epd420_dashboard_weather(epd420_card_t *card, bool preview,
                              bool *cached, bool *unchanged);
bool epd420_dashboard_forget(void);
bool epd420_dashboard_visible(void);
// On success consumes *items. The caller holds the display reservation.
bool epd420_update_items(unsigned source, epd420_mailbox_t **items, const char *updated,
                         bool *cached, bool *unchanged);
void epd420_mailbox_cache_preview(const char *title, const char *body);
bool epd420_dashboard_open_home(void);

bool epd420_present_card(const epd420_card_t *card, unsigned page, unsigned *pages);
bool epd420_user_led_set(bool on);
bool epd420_user_led_get(bool *on);
bool epd420_stage_tf_page(const epd420_tf_page_t *page);
void epd420_tf_page_shown(unsigned page, bool more);
void epd420_reset_staged_image(void);

// Mount at boot before any e-paper transfer. Only image reads are exposed.
bool epd420_tf_mount(void);
FILE *epd420_tf_open(const char *relative_path, const char **code, const char **message);
