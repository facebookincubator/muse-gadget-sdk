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
#include <stdint.h>
/* The VM's Gadget API: the identity, and the prefix of every avatar file URL
 * it hands out. Both are requested on ServiceType::Gadget. */
#define AVATAR_IDENTITY_PATH "/api/gadget/identity"
#define AVATAR_IDENTITY_FILE_PREFIX "/api/gadget/identity/avatar?"
/* Avatar sync decodes a still to at most this many pixels on a side, from a
 * source of at most AVATAR_IDENTITY_SOURCE_EDGE. */
#define AVATAR_IDENTITY_STILL_EDGE 466
#define AVATAR_IDENTITY_SOURCE_EDGE 2048
/* path: the still's Gadget API URL; revision: the identity's updated_ms, which
 * changes whenever the identity or any avatar file does; etag: the still's
 * ETag from its download, "" when unknown (never from the identity). */
typedef struct { char path[512]; char revision[128]; char etag[96]; } avatar_identity_t;
/* 1: available; 0: explicitly absent; -1: invalid/unknown, retain last good.
 * When the identity lists still_renditions with webp, path asks for that copy
 * (&size=N&format=webp, N the smallest listed size covering
 * AVATAR_IDENTITY_STILL_EDGE, else the largest below it), so the ETag and cache
 * follow the copy; otherwise, or when it doesn't fit, it's the URL as given. */
int avatar_identity_parse(const char *json, size_t len, avatar_identity_t *out);
/* The length of path without a trailing &size=N&format=webp, the only form
 * parse adds (the VM's own URLs carry neither): the still's own URL, which the
 * animation pack binding hashes. */
size_t avatar_identity_source_len(const char *path);
/* True for an avatar file URL from the Gadget API that fits in cap bytes. */
bool avatar_identity_url_ok(const char *url, size_t cap);
struct cJSON;
/* A {"light": URL, "dark": URL} object's light URL, else its dark one; only a
 * URL avatar_identity_url_ok accepts. NULL when neither is. */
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
/* 202s in a row for one copy (copy: an id of its URL). */
typedef struct { unsigned tries; uint32_t copy; } avatar_pending_t;
/* Seconds to wait after a sync whose first piece got a 202 (pending): its
 * Retry-After (0 when it had none: 5), clamped to 2..60, for up to 3 in a row.
 * 0 otherwise, for the regular backoff, so a copy that never comes falls back
 * to it. Any other outcome, or another copy, starts the streak over. */
unsigned avatar_identity_pending_wait(avatar_pending_t *streak, bool pending, uint32_t copy, unsigned retry_after_s);
