// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <string.h>
#include <strings.h>

enum { EPD420_TF_PATH_MAX = 512, EPD420_IMAGE_LIMIT = 2 * 1024 * 1024,
       EPD420_TF_PHOTO_LIMIT = 16 * 1024 * 1024 };

static inline bool epd420_tf_jpeg_path(const char *path) {
    if (!path || !path[0] || strnlen(path, EPD420_TF_PATH_MAX) >= EPD420_TF_PATH_MAX) return false;
    const char *part = path;
    for (const char *p = path;; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '/' || !ch) {
            // FAT can normalize trailing spaces/dots. Reject before opening.
            if (p == part || p[-1] == '.' || p[-1] == ' ' || *part == ' ') return false;
            if (!ch) break;
            part = p + 1;
        } else if (ch < 32 || strchr("\\:\"*?<>|", ch)) {
            return false;
        }
    }
    const char *ext = strrchr(part, '.');
    return ext && ext != part && (!strcasecmp(ext, ".jpg") || !strcasecmp(ext, ".jpeg"));
}
