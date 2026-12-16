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
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
/* The VM's Gadget API: the identity, and the prefix of every avatar file URL
 * it hands out. Both are requested on ServiceType::Gadget. */
#define AVATAR_IDENTITY_PATH "/api/gadget/identity"
#define AVATAR_IDENTITY_FILE_PREFIX "/api/gadget/identity/avatar?"
/* path: the still's Gadget API URL; revision: the identity's updated_ms, which
 * changes whenever the identity or any avatar file does; etag: the still's
 * ETag from its download, "" when unknown (never from the identity). */
typedef struct { char path[512]; char revision[128]; char etag[96]; } avatar_identity_t;
/* 1: available; 0: explicitly absent; -1: invalid/unknown, retain last good.
 * When the identity lists still_renditions with webp, path asks for that copy
 * (&size=N&format=webp, N the smallest listed size covering the
 * decoder's AVATAR_WEBP_MAX_EDGE, else the largest below it), so the ETag and cache
 * follow the copy; otherwise, or when it doesn't fit, it's the URL as given. */
int avatar_identity_parse(const char *json, size_t len, avatar_identity_t *out);
/* The length of path without a trailing &size=N&format=webp, the only form
 * parse adds (the VM's own URLs carry neither): the still's own URL, which the
 * animation pack binding hashes. */
size_t avatar_identity_source_len(const char *path);
/* True for an avatar file URL from the Gadget API that fits in cap bytes:
 * the Gadget API names each avatar file by a URL under the prefix, and
 * anything else in a reply is refused rather than requested. Inline, as
 * avatar_identity_json_ok(): the avatar face (mg_face_core.c) uses both in
 * builds without avatar sync. */
static inline bool avatar_identity_url_ok(const char *url, size_t cap) {
    static const char prefix[] = AVATAR_IDENTITY_FILE_PREFIX;
    size_t n = url ? strlen(url) : 0;
    if (n <= sizeof(prefix) - 1 || n >= cap || strncmp(url, prefix, sizeof(prefix) - 1)) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c <= ' ' || c >= 0x7f || c == '"' || c == '\\' || c == '#') return false;
    }
    return true;
}
/* An identity reply's structural guards, before it is parsed: its size, no
 * NUL (raw or \u0000), nesting at most 12 deep and at most 256 nodes, every
 * string and bracket closed. */
static inline bool avatar_identity_json_ok(const char *json, size_t len) {
    if (!json || !len || len > 8192 || memchr(json, 0, len)) return false;
    unsigned nodes = 0, depth = 0;
    bool quoted = false, escape = false;
    for (size_t i = 0; i < len; i++) {
        char c = json[i];
        if (quoted) {
            if (escape) { escape = false; continue; }
            if (c == '\\') {
                if (i + 5 < len && !memcmp(json + i, "\\u0000", 6)) return false;
                escape = true;
            } else if (c == '"') quoted = false;
        } else if (c == '"') quoted = true;
        else if (c == '{' || c == '[') { if (++depth > 12 || ++nodes > 256) return false; }
        else if (c == '}' || c == ']') { if (!depth) return false; depth--; }
        else if ((c == ',' || c == ':') && ++nodes > 256) return false;
    }
    return !quoted && !depth;
}
struct cJSON;
/* A {"light": URL, "dark": URL} object's dark URL, else its light one (as the
 * avatar face picks); only a URL avatar_identity_url_ok accepts. NULL when
 * neither is. avatar_identity_parse picks the still the same way, except with
 * CONFIG_MUSE_AVATAR_WHITE_MATTE, light first: the matte makes its white
 * background transparent. */
const char *avatar_identity_pick_url(const struct cJSON *urls, size_t cap);
/* A strong ETag safe to keep and send back: "..." of visible ASCII without
 * quotes or backslashes inside, short enough for avatar_identity_t. A weak
 * one (W/"...") can't tell two pictures apart byte for byte, so it's refused. */
bool avatar_identity_etag_ok(const char *etag);
/* The ETag to revalidate the still at path with: the shown image's, when
 * there is one from the same URL, else "". */
const char *avatar_identity_known_etag(const avatar_identity_t *shown, bool have_image, const char *path);
/* The headers of one piece of the still, NULL-terminated: its Range, and on
 * the first piece (offset 0) If-None-Match with known, when it's a good ETag.
 * out keeps pointers to the arguments. */
void avatar_identity_piece_headers(const char *range, size_t offset, const char *known, const char *out[5]);
typedef enum { AVATAR_PIECE_FAIL, AVATAR_PIECE_TAKE, AVATAR_PIECE_UNCHANGED, AVATAR_PIECE_PENDING } avatar_piece_t;
/* What a piece's reply means. 206, or 200 to the first piece, carries bytes;
 * 304 to a first piece that asked If-None-Match means the image shown is
 * current; 202 to the first piece means the copy is still being made. A later
 * piece also has to carry the first piece's ETag (first, "" when it had none):
 * another one means the still changed mid-download. Anything else fails. */
avatar_piece_t avatar_identity_piece_reply(int status, size_t offset, bool asked_unchanged,
                                           const char *first, const char *etag);
/* Seconds to wait after a sync whose first piece got a 202 (pending): its
 * Retry-After (0 when it had none: 5), clamped to 2..60, for up to 3 in a row.
 * 0 otherwise, for the regular backoff, so a copy that never comes falls back
 * to it. *streak counts the 202s in a row: only another outcome resets it, not
 * a new URL or revision, which the VM could change every time. */
unsigned avatar_identity_pending_wait(unsigned *streak, bool pending, unsigned retry_after_s);
