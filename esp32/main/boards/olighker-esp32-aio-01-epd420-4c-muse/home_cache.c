// SPDX-License-Identifier: Apache-2.0
#include "home_cache.h"
#include "board_pins.h"
#include "esp_log.h"
#include "esp_partition.h"
#include <string.h>

enum { SLOT_SIZE = 32 * 1024, SLOT_COUNT = 4, WRITE_ALIGN = 16 };
static const esp_partition_t *s_partition;
static int s_last = -1, s_pending = -1;
static bool s_wanted, s_capture;
static unsigned s_next;
static size_t s_written, s_tail_len;
static uint8_t s_tail[WRITE_ALIGN];

void epd420_home_init(void) {
    s_partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "epd_home");
    if (s_partition && s_partition->size < SLOT_COUNT * SLOT_SIZE) s_partition = NULL;
    if (!s_partition) ESP_LOGW("epd420.home", "home snapshot partition unavailable");
}

void epd420_home_capture(void) {
    s_capture = true;
    s_wanted = s_partition != NULL;
    s_written = s_tail_len = 0;
}

static bool write_cache(const uint8_t *data, size_t bytes) {
    esp_err_t err = esp_partition_write(s_partition, s_pending * SLOT_SIZE + s_written, data, bytes);
    if (err != ESP_OK) return false;
    s_written += bytes;
    return true;
}

void epd420_home_band(const uint8_t *data, size_t bytes) {
    if (!s_wanted) return;
    if (s_pending < 0) {
        while ((int)s_next == s_last) s_next = (s_next + 1) % SLOT_COUNT;
        s_pending = (int)s_next;
        s_next = (s_next + 1) % SLOT_COUNT;
        if (esp_partition_erase_range(s_partition, s_pending * SLOT_SIZE, SLOT_SIZE) != ESP_OK) {
            s_wanted = false;
            return;
        }
    }
    if (s_tail_len) {
        size_t n = WRITE_ALIGN - s_tail_len;
        if (n > bytes) n = bytes;
        memcpy(s_tail + s_tail_len, data, n);
        data += n;
        bytes -= n;
        s_tail_len += n;
        if (s_tail_len < WRITE_ALIGN) return;
        if (!write_cache(s_tail, WRITE_ALIGN)) {
            s_wanted = false;
            return;
        }
        s_tail_len = 0;
    }
    size_t aligned = bytes & ~(size_t)(WRITE_ALIGN - 1);
    if (aligned && !write_cache(data, aligned)) {
        s_wanted = false;
        return;
    }
    s_tail_len = bytes - aligned;
    if (s_tail_len) memcpy(s_tail, data + aligned, s_tail_len);
}

void epd420_home_finish(bool displayed) {
    if (s_capture && displayed) {
        s_last = s_wanted && s_written == EPD420_BYTES ? s_pending : -1;
    }
    s_pending = -1;
    s_wanted = s_capture = false;
}

bool epd420_home_available(void) {
    return s_last >= 0;
}

void epd420_home_clear(void) {
    s_last = -1;
}

bool epd420_home_read(size_t offset, uint8_t *data, size_t bytes) {
    return s_last >= 0 && offset <= EPD420_BYTES && bytes <= EPD420_BYTES - offset &&
           esp_partition_read(s_partition, s_last * SLOT_SIZE + offset, data, bytes) == ESP_OK;
}
