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

#include "muse_review.h"

#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_log.h"
#endif
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "muse_chat_priv.h"
#include "muse_text.h"

#define REVIEW_CAP MUSE_REVIEW_CAP

static SemaphoreHandle_t s_lock;
static char *s_text;
static uint32_t s_turn, s_next_turn, s_version;
static uint32_t s_first_turn;   /* the first turn whose reply may still be stored (muse_review_forget()) */
static bool s_have_turn, s_active, s_shortened, s_failed;
static uint32_t s_content_version;
static uint32_t s_withdrawn;   /* muse_review_drop()s so far */
/* Where each reply stored under s_turn sits in s_text, its break before it included, by its message's id
 * (muse_review_drop()). */
#define REVIEW_PARTS 8
typedef struct {
    char message[80];
    size_t from, to;
    bool shortened;   /* the text was cut short here (a reply stored after that keeps nothing, and says nothing) */
} part_t;
static part_t s_parts[REVIEW_PARTS];
static int s_nparts;
/* The messages of the replies the last fresh store replaced: a copy shown from before may still hold one. */
static char s_replaced[REVIEW_PARTS][80];
static int s_nreplaced;
/* The messages of the replies in the last copy handed out (muse_review_snapshot() with out): a screen still showing it
 * holds them, however many turns stored since. */
static char s_copied[REVIEW_PARTS][80];
static int s_ncopied;
static int s_page, s_pages;   /* s_pages: 0 until the text is paged */

esp_err_t muse_review_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    return s_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

uint32_t muse_review_turn(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t turn = ++s_next_turn;
    xSemaphoreGive(s_lock);
    return turn;
}

void muse_review_store(uint32_t turn, const char *text)
{
    muse_review_store_complete(turn, text, false);
}

void muse_review_store_complete(uint32_t turn, const char *text, bool shortened)
{
    muse_review_store_reply(turn, NULL, text, shortened);
}

void muse_review_store_reply(uint32_t turn, const char *message, const char *text, bool shortened)
{
    if (!s_lock || !text || !text[0]) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if ((int32_t)(turn - s_first_turn) < 0) {   /* a turn handed out before the account changed: never stored */
        xSemaphoreGive(s_lock);
        return;
    }
    if (!s_text) s_text = heap_caps_malloc(REVIEW_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_failed = !s_text;
#ifdef ESP_PLATFORM
    if (s_failed) ESP_LOGW("muse_review", "reply storage allocation failed");
#endif
    if (s_text) {
        s_content_version++;
        bool fresh = !s_have_turn || turn != s_turn;
        s_version++;
        if (fresh) {
            s_text[0] = '\0';
            s_shortened = false;
            s_turn = turn;
            s_have_turn = true;
            s_active = false;
            s_page = 0;
            for (int i = 0; i < s_nparts; i++) strlcpy(s_replaced[i], s_parts[i].message, sizeof(s_replaced[i]));
            s_nreplaced = s_nparts;
            s_nparts = 0;
        }
        size_t from = strlen(s_text);
        bool cut = !s_shortened;   /* whether this store can be the one cut short */
        if (!fresh && s_text[0] && !s_shortened) {
            strlcat(s_text, "\n\n", REVIEW_CAP);
        }
        if (!s_shortened) {
            size_t used = strlen(s_text);
            if (strlen(text) >= REVIEW_CAP - used) shortened = true;
            strlcat(s_text, text, REVIEW_CAP);
        }
        s_shortened |= shortened;
        s_pages = 0;   /* steps before the next paging aren't clamped to the old count */
        /* Truncation must not leave half a UTF-8 character at the end. */
        size_t len = strlen(s_text);
        if (len) {
            size_t at = len - 1;
            while (at && ((unsigned char)s_text[at] & 0xc0) == 0x80) at--;
            unsigned char lead = (unsigned char)s_text[at];
            size_t need = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
            if (len - at < need) s_text[at] = '\0';
        }
        if (message && message[0] && s_nparts < REVIEW_PARTS) {
            part_t *part = &s_parts[s_nparts++];
            strlcpy(part->message, message, sizeof(part->message));
            part->from = from;
            part->to = strlen(s_text);
            part->shortened = cut && s_shortened;
        }
    }
    xSemaphoreGive(s_lock);
}

void muse_review_drop(const char *message)
{
    if (!s_lock || !message || !message[0]) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool held = false;   /* not kept any more, but a copy shown may still read it: reload */
    for (int i = 0; i < s_nreplaced; i++) {
        if (!strcmp(s_replaced[i], message)) {
            s_replaced[i][0] = '\0';
            held = true;
        }
    }
    for (int i = 0; i < s_ncopied; i++) {
        if (!strcmp(s_copied[i], message)) {
            s_copied[i][0] = '\0';
            held = true;
        }
    }
    if (held) s_withdrawn++;
    for (int i = 0; s_text && s_have_turn && i < s_nparts; i++) {
        if (strcmp(s_parts[i].message, message)) continue;
        bool shortened = s_parts[i].shortened;
        size_t len = strlen(s_text), from = s_parts[i].from, to = s_parts[i].to;
        if (from > to || to > len) break;
        if (!from && i + 1 < s_nparts && !strncmp(s_text + to, "\n\n", 2)) to += 2;   /* first: the next one's break goes */
        memmove(s_text + from, s_text + to, len - to + 1);
        size_t cut = to - from;
        for (int j = i + 1; j < s_nparts; j++) {
            s_parts[j - 1] = s_parts[j];
            s_parts[j - 1].from = s_parts[j].from >= cut ? s_parts[j].from - cut : 0;
            s_parts[j - 1].to -= cut;
        }
        s_nparts--;
        if (shortened) {
            /* The reply cut short gone, and nothing stored after it missing: the rest is whole again. */
            bool still = false;
            for (int j = 0; j < s_nparts; j++) still |= s_parts[j].shortened;
            s_shortened = still;
        }
        s_content_version++;
        s_version++;
        s_withdrawn++;
        s_pages = 0;
        break;
    }
    xSemaphoreGive(s_lock);
}

void muse_review_forget(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_text) memset(s_text, 0, REVIEW_CAP);
    s_have_turn = s_active = s_shortened = s_failed = false;
    s_page = s_pages = s_ncopied = 0;
    s_content_version++;
    s_version++;
    s_first_turn = s_next_turn + 1;
    xSemaphoreGive(s_lock);
}

void muse_review_unavailable(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_failed = true;
    xSemaphoreGive(s_lock);
}

void muse_review_snapshot(char *out, size_t cap, muse_review_snapshot_t *snapshot)
{
    *snapshot = (muse_review_snapshot_t){0};
    if (out && cap) out[0] = '\0';
    if (!s_lock) { snapshot->failed = true; return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snapshot->revision = s_content_version;
    snapshot->epoch = s_first_turn;
    snapshot->withdrawn = s_withdrawn;
    snapshot->available = s_text && s_text[0];
    snapshot->failed = s_failed;
    snapshot->shortened = s_shortened;
    if (out && cap && snapshot->available) {
        strlcpy(out, s_text, cap);
        for (int i = 0; i < s_nparts; i++) strlcpy(s_copied[i], s_parts[i].message, sizeof(s_copied[i]));
        s_ncopied = s_nparts;
    }
    xSemaphoreGive(s_lock);
}

bool muse_review_step(int direction)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool have = s_text && s_text[0];
    if (have) {
        s_version++;
        if (!s_active) {
            s_active = true;
            s_page = 0;
        } else {
            s_page += direction;
            if (s_page < 0) s_page = 0;
            if (s_pages && s_page >= s_pages) s_page = s_pages - 1;
        }
    }
    xSemaphoreGive(s_lock);
    return have;
}

void muse_review_close(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) s_version++;
    s_active = false;
    xSemaphoreGive(s_lock);
}

bool muse_review_active(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_active;
    xSemaphoreGive(s_lock);
    return active;
}

bool muse_review_page(char *out, size_t cap, int *page, int *pages)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_active && s_text && s_text[0];
    if (active) {
        s_pages = muse_chat_caption_page(s_text, s_page, out, cap);
        if (s_pages) muse_text_to_caption(out, cap);
        if (!s_pages) {
            s_active = active = false;
            s_version++;
        } else {
            if (s_page >= s_pages) s_page = s_pages - 1;
            *page = s_page + 1;
            *pages = s_pages;
        }
    }
    xSemaphoreGive(s_lock);
    return active;
}

bool muse_review_frame(muse_review_view_t *view, char *out, size_t cap, bool *changed)
{
    *changed = false;
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_active && s_text && s_text[0];
    uint32_t version = s_version;
    xSemaphoreGive(s_lock);
    if (active && (!view->shown || view->stale || view->version != version)) {
        /* Another store or step in between moves the version again: the next frame catches it. */
        view->version = version;
        view->stale = false;
        active = muse_review_page(out, cap, &view->page, &view->pages);
        *changed = active;
    }
    if (active != view->shown) {
        view->shown = active;
        *changed = true;
    }
    return active;
}
