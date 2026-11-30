// SPDX-License-Identifier: Apache-2.0

#include "tf_card.h"
#include "tf_path.h"
#include "board_pins.h"

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>

#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "epd420.tf";
static const char *const mount_point = "/tfcard";
static sdmmc_card_t *s_card;

bool epd420_tf_mount(void) {
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    host.max_freq_khz = 4000;
    sdspi_device_config_t device = SDSPI_DEVICE_CONFIG_DEFAULT();
    device.host_id = SPI3_HOST;
    device.gpio_cs = EPD420_TF_CS;
    const esp_vfs_fat_sdmmc_mount_config_t config = {
        .format_if_mount_failed = false,
        .max_files = 1,
    };
    esp_err_t err = esp_vfs_fat_sdspi_mount(mount_point, &host, &device, &config, &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        ESP_LOGI(TAG, "TF unavailable: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "TF ready");
    }
    return err == ESP_OK;
}

static FILE *open_jpeg(const char *path) {
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size <= 2 || info.st_size > EPD420_TF_PHOTO_LIMIT) return NULL;
    return fopen(path, "rb");
}

typedef bool (*tf_visit_t)(const char *path, const char *name, unsigned depth,
                           bool directory, unsigned index, void *user);

// Reopen parents at their saved directory positions. Only one DIR allocation
// is live, even for deep trees, and no card-wide index is kept.
static int walk_card(tf_visit_t visit, void *user, int64_t deadline) {
    enum { MAX_DEPTH = 24 };
    struct { long offset; size_t end; } parents[MAX_DEPTH];
    char path[EPD420_TF_PATH_MAX + 16] = "/tfcard";
    size_t end = strlen(path);
    unsigned depth = 0, index = 0;
    DIR *dir = opendir(path);
    if (!dir) return -1;

    for (;;) {
        if (esp_timer_get_time() >= deadline) {
            closedir(dir);
            return -2;
        }
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (!entry) {
            int error = errno;
            closedir(dir);
            if (error) return -1;
            if (!depth) return 0;
            --depth;
            end = parents[depth].end;
            path[end] = '\0';
            dir = opendir(path);
            if (!dir) return -1;
            seekdir(dir, parents[depth].offset);
            continue;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        size_t length = strlen(name);
        bool fits = length < sizeof(path) - end - 1;
        bool directory = entry->d_type == DT_DIR;
        if (fits) {
            path[end] = '/';
            memcpy(path + end + 1, name, length + 1);
        }
        if (!visit(fits ? path : NULL, name, depth, directory, index++, user)) {
            closedir(dir);
            return 1;
        }
        if (fits && directory && depth < MAX_DEPTH) {
            long offset = telldir(dir);
            if (offset >= 0) {
                closedir(dir);
                dir = opendir(path);
                if (dir) {
                    parents[depth].offset = offset;
                    parents[depth++].end = end;
                    end += 1 + length;
                    continue;
                }
                path[end] = '\0';
                dir = opendir(path);
                if (!dir) return -1;
                seekdir(dir, offset);
            }
        }
        path[end] = '\0';
        // Give the idle task time to run on cards with many tiny entries.
        if (index % 64 == 0) vTaskDelay(1);
    }
}

typedef struct {
    unsigned next, before;
    bool backward;
    char path[EPD420_TF_PATH_MAX + 16];
} photo_search_t;

static bool find_photo(const char *path, const char *name, unsigned depth,
                       bool directory, unsigned index, void *user) {
    (void)depth;
    photo_search_t *search = user;
    if (search->backward && index >= search->before) return false;
    if ((!search->backward && index < search->next) || directory ||
        !path || !epd420_tf_jpeg_path(name)) return true;
    // macOS resource forks look like JPEGs by extension alone.
    if (name[0] == '.' && name[1] == '_') return true;
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size <= 2 || info.st_size > EPD420_TF_PHOTO_LIMIT) return true;
    strlcpy(search->path, path, sizeof(search->path));
    search->next = index + 1;
    return search->backward;
}

static FILE *open_with_search(photo_search_t *search, unsigned *cursor, int64_t deadline,
                              const char **code, const char **message) {
    if (!s_card) {
        *code = "tf_unavailable";
        *message = "insert a FAT32 card before turning on the device";
        return NULL;
    }
    int status = walk_card(find_photo, search, deadline);
    if (status >= 0 && search->path[0]) {
        *cursor = search->next;
        FILE *file = open_jpeg(search->path);
        if (file) return file;
        *code = "tf_photo_read_failed";
        *message = "could not read this photo";
        return NULL;
    }
    *code = status == -2 ? "tf_scan_timeout" : status < 0 ? "tf_read_failed" : "tf_no_photo";
    *message = status == -2 ? "TF photo search timed out" :
               status < 0 ? "could not read the TF directory" : "no more JPEG photos found";
    return NULL;
}

FILE *epd420_tf_open_next(unsigned *cursor, int64_t deadline,
                         const char **code, const char **message) {
    photo_search_t search = {.next = *cursor};
    return open_with_search(&search, cursor, deadline, code, message);
}

FILE *epd420_tf_open_previous(unsigned before, unsigned *cursor, int64_t deadline,
                             const char **code, const char **message) {
    photo_search_t search = {.before = before, .backward = true};
    return open_with_search(&search, cursor, deadline, code, message);
}

typedef struct { const char *name; unsigned cursor; } tf_named_photo_t;

static bool find_named_photo(const char *path, const char *name, unsigned depth,
                             bool directory, unsigned index, void *user) {
    (void)name;
    (void)depth;
    tf_named_photo_t *photo = user;
    if (directory || !path || strcasecmp(path + sizeof("/tfcard"), photo->name)) return true;
    photo->cursor = index + 1;
    return false;
}

unsigned epd420_tf_file_cursor(const char *relative_path, int64_t deadline) {
    tf_named_photo_t photo = {.name = relative_path};
    if (s_card) walk_card(find_named_photo, &photo, deadline);
    return photo.cursor;
}

static bool collect_page(const char *path, const char *name, unsigned depth,
                         bool directory, unsigned index, void *user) {
    (void)path;
    epd420_tf_page_t *page = user;
    if (index < (page->number - 1) * EPD420_TF_PAGE_ROWS) return true;
    if (page->count == EPD420_TF_PAGE_ROWS) {
        page->more = true;
        return false;
    }
    epd420_tf_entry_t *row = &page->entries[page->count++];
    row->directory = directory;
    row->depth = depth;
    row->clipped = strlcpy(row->name, name, sizeof(row->name)) >= sizeof(row->name);
    return true;
}

bool epd420_tf_list(epd420_tf_page_t *page, int64_t deadline, const char **code,
                   const char **message) {
    if (!s_card) {
        *code = "tf_unavailable";
        *message = "insert a FAT32 card before turning on the device";
        return false;
    }
    int status = walk_card(collect_page, page, deadline);
    if (status >= 0 && (page->count || page->number == 1)) return true;
    *code = status == -2 ? "tf_scan_timeout" : status < 0 ? "tf_read_failed" : "tf_no_page";
    *message = status == -2 ? "TF directory scan timed out" :
               status < 0 ? "could not read the TF directory" : "no entries on this page";
    return false;
}

FILE *epd420_tf_open(const char *relative_path, const char **code, const char **message) {
    if (!s_card) {
        *code = "tf_unavailable";
        *message = "TF card unavailable; insert a FAT32 card before turning on the device";
        return NULL;
    }
    FILE *file = NULL;
    if (relative_path[0]) {
        if (!epd420_tf_jpeg_path(relative_path)) {
            *code = "invalid_params";
            *message = "use a relative JPEG filename on the TF card, e.g. photos/sample.jpg";
            return NULL;
        }
        char path[EPD420_TF_PATH_MAX + 16];
        snprintf(path, sizeof(path), "%s/%s", mount_point, relative_path);
        file = open_jpeg(path);
    } else {
        unsigned cursor = 0;
        return epd420_tf_open_next(&cursor, esp_timer_get_time() + 20000000, code, message);
    }
    if (!file) {
        *code = "tf_file_unavailable";
        *message = "could not open this JPEG (TF limit: 16 MiB)";
    }
    return file;
}
