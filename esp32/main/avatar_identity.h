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
/* The VM's Gadget API: the identity, and the prefix of every avatar file URL
 * it hands out. Both are requested on ServiceType::Gadget. */
#define AVATAR_IDENTITY_PATH "/api/gadget/identity"
#define AVATAR_IDENTITY_FILE_PREFIX "/api/gadget/identity/avatar?"
/* path: the still's Gadget API URL; revision: the identity's updated_ms, which
 * changes whenever the identity or any avatar file does; etag: the still's
 * ETag from its download, "" when unknown (never from the identity). */
typedef struct { char path[512]; char revision[128]; char etag[96]; } avatar_identity_t;
/* 1: available; 0: explicitly absent; -1: invalid/unknown, retain last good. */
int avatar_identity_parse(const char *json, size_t len, avatar_identity_t *out);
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
typedef enum { AVATAR_PIECE_FAIL, AVATAR_PIECE_TAKE, AVATAR_PIECE_UNCHANGED } avatar_piece_t;
/* What a piece's reply means. 206, or 200 to the first piece, carries bytes;
 * 304 to a first piece that asked If-None-Match means the image shown is
 * current. A later piece also has to carry the first piece's ETag (first,
 * "" when it had none): another one means the still changed mid-download.
 * Anything else fails. */
avatar_piece_t avatar_identity_piece_reply(int status, size_t offset, bool asked_unchanged,
                                           const char *first, const char *etag);
