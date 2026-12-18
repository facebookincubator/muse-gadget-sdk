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
#include "muse_server_trust.h"

#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"

/* Muse's own servers: these domains and every name under them. They are the
 * domains Meta's apps pin to the same roots. */
static const char *const k_pinned_domains[] = {"muse.ai", "metaaivm.com", "meta.ai"};

#define HOST_MAX 253   /* the longest DNS name */

bool muse_server_trust_is_pinned(const char *host) {
    if (!host) return false;
    size_t len = strlen(host);
    if (len && host[len - 1] == '.') len--;   /* the root's dot */
    if (len == 0) return false;
    for (size_t i = 0; i < sizeof(k_pinned_domains) / sizeof(k_pinned_domains[0]); i++) {
        const char *domain = k_pinned_domains[i];
        size_t dlen = strlen(domain);
        if (len < dlen) continue;
        const char *tail = host + len - dlen;
        if (strncasecmp(tail, domain, dlen) != 0) continue;
        /* The domain itself, or a name under it: never "evilmuse.ai". */
        if (len == dlen || tail[-1] == '.') return true;
    }
    return false;
}

muse_server_trust_attach_t muse_server_trust_for_host(const char *host) {
    if (!host || !host[0] || muse_server_trust_is_pinned(host)) {
        return muse_server_trust_attach_pinned;
    }
    return esp_crt_bundle_attach;
}

/* The host of scheme://[userinfo@]host[:port][/...]: an IPv6 literal keeps
 * its brackets, so it never matches a name. False if there is none. */
static bool url_host(const char *url, char *out, size_t cap) {
    const char *p = url ? strstr(url, "://") : NULL;
    if (!p) return false;
    p += 3;
    size_t authority = strcspn(p, "/?#");
    const char *host = p;
    for (size_t i = 0; i < authority; i++) {
        if (p[i] == '@') host = p + i + 1;   /* the last '@' ends userinfo */
    }
    size_t rest = authority - (size_t)(host - p);
    size_t len;
    if (rest && host[0] == '[') {
        const char *close = memchr(host, ']', rest);
        if (!close) return false;
        len = (size_t)(close - host) + 1;
    } else {
        const char *colon = memchr(host, ':', rest);
        len = colon ? (size_t)(colon - host) : rest;
    }
    if (len == 0 || len >= cap) return false;
    memcpy(out, host, len);
    out[len] = '\0';
    return true;
}

muse_server_trust_attach_t muse_server_trust_for_url(const char *url) {
    char host[HOST_MAX + 1];
    if (!url_host(url, host, sizeof(host))) return muse_server_trust_attach_pinned;
    return muse_server_trust_for_host(host);
}
