/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#include "avatar_identity.h"
#include "avatar_webp.h"
#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *pick(const cJSON *urls, size_t cap, const char *first, const char *then) {
    const char *const appearances[] = {first, then};
    for (size_t i = 0; i < sizeof(appearances) / sizeof(appearances[0]); i++) {
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(urls, appearances[i]);
        if (cJSON_IsString(url) && avatar_identity_url_ok(url->valuestring, cap)) return url->valuestring;
    }
    return NULL;
}

/* The dark variant (the avatar on black, as the screen around it) when it is a valid URL, else the light one. */
const char *avatar_identity_pick_url(const cJSON *urls, size_t cap) {
    return pick(urls, cap, "dark", "light");
}

/* The still: as avatar_identity_pick_url, but with the white matte the light one first, whose white background the
 * matte makes transparent over whatever the screen shows (a dark one's black background stays). */
static const char *pick_still_url(const cJSON *urls, size_t cap) {
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    return pick(urls, cap, "light", "dark");
#else
    return avatar_identity_pick_url(urls, cap);
#endif
}

bool avatar_identity_etag_ok(const char *etag) {
    size_t n = etag ? strlen(etag) : 0;
    if (n < 2 || n >= sizeof(((avatar_identity_t *)0)->etag) || etag[0] != '"' || etag[n - 1] != '"') return false;
    for (size_t i = 1; i + 1 < n; i++) {
        unsigned char c = (unsigned char)etag[i];
        if (c <= ' ' || c >= 0x7f || c == '"' || c == '\\') return false;
    }
    return true;
}

const char *avatar_identity_known_etag(const avatar_identity_t *shown, bool have_image, const char *path) {
    return have_image && shown && path && !strcmp(shown->path, path) && avatar_identity_etag_ok(shown->etag)
               ? shown->etag : "";
}

void avatar_identity_piece_headers(const char *range, size_t offset, const char *known, const char *out[5]) {
    out[0] = "Range"; out[1] = range; out[2] = NULL; out[3] = NULL; out[4] = NULL;
    if (!offset && avatar_identity_etag_ok(known)) { out[2] = "If-None-Match"; out[3] = known; }
}

avatar_piece_t avatar_identity_piece_reply(int status, size_t offset, bool asked_unchanged,
                                           const char *first, const char *etag) {
    if (!offset && status == 304) return asked_unchanged ? AVATAR_PIECE_UNCHANGED : AVATAR_PIECE_FAIL;
    if (!offset && status == 202) return AVATAR_PIECE_PENDING;
    if (!offset) return status == 206 || status == 200 ? AVATAR_PIECE_TAKE : AVATAR_PIECE_FAIL;
    if (status != 206) return AVATAR_PIECE_FAIL;
    /* Each piece names the file it came from: all of them have to be the first's. */
    const char *a = first ? first : "", *b = etag ? etag : "";
    return !strcmp(a, b) ? AVATAR_PIECE_TAKE : AVATAR_PIECE_FAIL;
}

unsigned avatar_identity_pending_wait(unsigned *streak, bool pending, unsigned retry_after_s) {
    if (!pending) *streak = 0;
    if (!pending || *streak >= 3) return 0;
    ++*streak;
    if (!retry_after_s) retry_after_s = 5;
    return retry_after_s < 2 ? 2 : retry_after_s > 60 ? 60 : retry_after_s;
}

/* The copy to ask for: the smallest listed size that covers the decode, else
 * the largest below it. 0 without webp or a usable size. */
static unsigned rendition_size(const cJSON *renditions) {
    const cJSON *sizes = cJSON_GetObjectItemCaseSensitive(renditions, "sizes");
    const cJSON *formats = cJSON_GetObjectItemCaseSensitive(renditions, "formats");
    const cJSON *item;
    bool webp = false;
    if (!cJSON_IsArray(sizes) || !cJSON_IsArray(formats)) return 0;
    cJSON_ArrayForEach(item, formats) webp = webp || (cJSON_IsString(item) && !strcmp(item->valuestring, "webp"));
    if (!webp) return 0;
    unsigned above = 0, below = 0;
    cJSON_ArrayForEach(item, sizes) {
        double v = cJSON_IsNumber(item) ? item->valuedouble : 0;
        if (!(v >= 1 && v <= AVATAR_WEBP_MAX_SOURCE) || v != (unsigned)v) continue;
        unsigned size = (unsigned)v;
        if (size >= AVATAR_WEBP_MAX_EDGE) { if (!above || size < above) above = size; }
        else if (size > below) below = size;
    }
    return above ? above : below;
}

size_t avatar_identity_source_len(const char *path) {
    static const char key[] = "&size=", tail[] = "&format=webp";
    size_t n = path ? strlen(path) : 0, k = sizeof(key) - 1, t = sizeof(tail) - 1;
    if (n < k + 1 + t || strcmp(path + n - t, tail)) return n;
    size_t i = n - t;   /* just past the size's digits */
    while (i > n - t - 4 && i > k && path[i - 1] >= '0' && path[i - 1] <= '9') i--;
    return i < n - t && !strncmp(path + i - k, key, k) ? i - k : n;
}

/* updated_ms as decimal digits, without floating-point printf. */
static void revision_digits(const cJSON *updated, char *out, size_t cap) {
    double ms = updated ? updated->valuedouble : -1;
    if (!(ms >= 0 && ms < 9007199254740992.0)) return;  /* exact integers only */
    uint64_t v = (uint64_t)ms;
    char digits[24];
    size_t n = 0;
    do { digits[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < sizeof(digits));
    if (n >= cap) return;
    for (size_t i = 0; i < n; i++) out[i] = digits[n - 1 - i];
    out[n] = 0;
}

int avatar_identity_parse(const char *json, size_t len, avatar_identity_t *out) {
    if (!out || !avatar_identity_json_ok(json, len)) return -1;
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(json, len, &end, false);
    while (end && end < json + len && (*end == ' ' || *end == '\n' || *end == '\r' || *end == '\t')) end++;
    if (!root || end != json + len) { cJSON_Delete(root); return -1; }
    /* GET /api/gadget/identity: {"ok":true,"result":{..., "updated_ms":N,
     * "avatar":{"image":{"light":URL,"dark":URL}, "still_renditions":{"sizes":[...],
     * "formats":[...]}, ...}}}. */
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(root, "ok");
    cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "result");
    cJSON *avatar = cJSON_GetObjectItemCaseSensitive(result, "avatar");
    cJSON *image = cJSON_GetObjectItemCaseSensitive(avatar, "image");
    cJSON *updated = cJSON_GetObjectItemCaseSensitive(result, "updated_ms");
    int status = -1;
    avatar_identity_t candidate = {0};
    if (cJSON_IsTrue(ok) && cJSON_IsObject(result) && (!updated || cJSON_IsNumber(updated))) {
        /* No avatar, or no still yet: it can be still being made, which does
         * not prove the person chose the built-in character. */
        if (!avatar || cJSON_IsNull(avatar) || (cJSON_IsObject(avatar) && (!image || cJSON_IsNull(image)))) status = 0;
        else if (cJSON_IsObject(image)) {
            const char *url = pick_still_url(image, sizeof(candidate.path));
            if (url) {
                size_t n = strlen(url);
                memcpy(candidate.path, url, n + 1);
                /* A copy avatar sync can decode, when the identity lists them
                 * (the still itself can be a large JPEG). */
                unsigned size = rendition_size(cJSON_GetObjectItemCaseSensitive(avatar, "still_renditions"));
                char query[32];
                int q = size ? snprintf(query, sizeof(query), "&size=%u&format=webp", size) : 0;
                if (q > 0 && n + (size_t)q < sizeof(candidate.path)) memcpy(candidate.path + n, query, (size_t)q + 1);
                /* Changes whenever the identity or any avatar file does. */
                revision_digits(updated, candidate.revision, sizeof(candidate.revision));
                status = 1;
            }
        }
    }
    cJSON_Delete(root);
    if (status >= 0) *out = candidate;
    return status;
}
