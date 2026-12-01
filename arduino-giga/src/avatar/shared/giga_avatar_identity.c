/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
/* GIGA build wrapper: compiles the SDK's Gadget-API avatar identity parser
 * (esp32/main/avatar_identity.c as on main 440e06ff: GET /api/gadget/identity,
 * avatar file URLs under /api/gadget/identity/avatar?), unmodified, and
 * exposes it to the C++ client through a small C ABI so no other translation
 * unit includes avatar_identity.h. That keeps avatar_identity_t defined once
 * even in a tree whose other headers (PR539's avatar_cache.h, ...) include
 * an older avatar_identity.h, and this module never compiles PR539's
 * Daemon /identity parser.
 *
 * Which file: GIGA_AVATAR_IDENTITY_SOURCE (a quoted path) when defined,
 * otherwise the target-local third_party/gadget_identity/avatar_identity.c.
 * The build refuses the older parser (no
 * AVATAR_IDENTITY_FILE_PREFIX) rather than fall back to Daemon routes.
 * Needs include dir third_party/cjson (for "cJSON.h"); cJSON itself is
 * compiled once elsewhere. */
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#if defined(GIGA_AVATAR_IDENTITY_SOURCE)
#include GIGA_AVATAR_IDENTITY_SOURCE
#else
#include "../../../third_party/gadget_identity/avatar_identity.c"
#endif

#ifndef AVATAR_IDENTITY_FILE_PREFIX
#error "avatar_identity.c is the old Daemon /identity parser: build against main's Gadget-API parser (define GIGA_AVATAR_IDENTITY_SOURCE)"
#endif

_Static_assert(sizeof(((avatar_identity_t *)0)->path) == 512, "avatar_identity_t.path layout");
_Static_assert(sizeof(((avatar_identity_t *)0)->revision) == 128, "avatar_identity_t.revision layout");

const char *giga_avatar_identity_path(void) { return AVATAR_IDENTITY_PATH; }
const char *giga_avatar_identity_file_prefix(void) { return AVATAR_IDENTITY_FILE_PREFIX; }

/* avatar_identity_parse(): 1 available, 0 explicitly absent, -1 invalid.
 * path/revision get copies on 1 only (path_cap >= 512, revision_cap >= 128). */
int giga_avatar_identity_parse(const char *json, size_t len, char *path, size_t path_cap,
                               char *revision, size_t revision_cap) {
    if (!path || !revision || path_cap < sizeof(((avatar_identity_t *)0)->path) ||
        revision_cap < sizeof(((avatar_identity_t *)0)->revision)) {
        return -1;
    }
    avatar_identity_t id;
    memset(&id, 0, sizeof(id));
    int status = avatar_identity_parse(json, len, &id);
    if (status == 1) {
        memcpy(path, id.path, sizeof(id.path));
        memcpy(revision, id.revision, sizeof(id.revision));
    }
    memset(&id, 0, sizeof(id));
    return status;
}

bool giga_avatar_identity_url_ok(const char *url, size_t cap) {
    return avatar_identity_url_ok(url, cap);
}
