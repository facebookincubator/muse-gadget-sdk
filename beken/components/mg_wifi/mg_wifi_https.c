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

/*
 * A streaming HTTPS GET for downloads from wherever a URL points (the bench build's ota.url, docs/wifi.md), as the ESP32
 * Home Link's esp_https_ota fetch: the whole root set (mg_wifi_ca.h), SNI, up to 3 redirects to https URLs, HTTP/1.1
 * with Connection: close, the body handed on as it arrives against the response's Content-Length. Plain http:// (a
 * file served on the LAN) only in CONFIG_MG_AUTOMATION builds, and only when the caller asks. URLs reach the log
 * only through mgh_url_for_log (no userinfo, query or token-like segment).
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "mg_https_core.h"
#include "mg_wifi.h"
#include "mg_wifi_priv.h"
#include "mg_wifi_tls.h"

#define TAG "mg.get"

#define MAX_REDIRECTS 3      /* OTA_MAX_REDIRECTS */
#define HOST_CAP 128
#define TARGET_CAP 1536      /* a signed URL's path and query */
#define URL_CAP 2048
#define HEAD_CAP 4096
#define BUF_CAP 4096

static int random_bytes(uint8_t *out, size_t n)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	return ops && ops->random ? ops->random(out, n) : -1;
}

/* One wait before the final head: timeout_ms, or what's left of head_deadline when that's less (0: none left). */
static uint32_t head_wait(const mg_wifi_get_t *g)
{
	if (!g->head_deadline) {
		return g->timeout_ms;
	}
	int32_t left = (int32_t)(g->head_deadline - rtos_get_time());
	if (left <= 0) {
		return 0;
	}
	return (uint32_t)left < g->timeout_ms ? (uint32_t)left : g->timeout_ms;
}

/* An absolute https URL for a Location (absolute, or a path on the same host). */
static bool location_url(const mgh_head_t *h, bool tls, bool allow_http, const char *host, uint16_t port, char *out,
			 size_t cap)
{
	if (!h->location || !h->location_len || h->location_len >= cap - HOST_CAP - 16) {
		return false;
	}
	if ((h->location_len > 8 && !strncmp(h->location, "https://", 8)) ||
	    (allow_http && h->location_len > 7 && !strncmp(h->location, "http://", 7))) {
		memcpy(out, h->location, h->location_len);
		out[h->location_len] = 0;
		return true;
	}
	if (h->location[0] == '/') {
		const char *sch = tls ? "https" : "http";
		int n = port == (tls ? 443 : 80) ? snprintf(out, cap, "%s://%s", sch, host)
						 : snprintf(out, cap, "%s://%s:%u", sch, host, port);
		if (n < 0 || (size_t)n + h->location_len >= cap) {
			return false;
		}
		memcpy(out + n, h->location, h->location_len);
		out[n + h->location_len] = 0;
		return true;
	}
	return false;   /* http://, or relative to the path: not followed */
}

int mg_wifi_https_get(const char *url, const mg_wifi_get_t *g, char *why, size_t why_cap)
{
	char *host = os_malloc(HOST_CAP), *target = psram_malloc(TARGET_CAP), *cur = psram_malloc(URL_CAP);
	char *req = psram_malloc(TARGET_CAP + 512);
	uint8_t *buf = psram_malloc(HEAD_CAP > BUF_CAP ? HEAD_CAP : BUF_CAP);
	char log_url[128];
	uint16_t port;
	bool tls = true;
	int rc = -1;
#if CONFIG_MG_AUTOMATION
	const bool allow_http = g->allow_http;
#else
	const bool allow_http = false;   /* release builds: https only, whatever the caller asks */
#endif
	if (!host || !target || !cur || !req || !buf) {
		snprintf(why, why_cap, "no memory");
		goto out;
	}
	if (strlen(url) >= URL_CAP) {
		snprintf(why, why_cap, "the URL is too long");
		goto out;
	}
	strcpy(cur, url);
	for (int hop = 0;; hop++) {
		if (mgh_url_split(cur, allow_http ? &tls : NULL, host, HOST_CAP, &port, target, TARGET_CAP) != 0) {
			snprintf(why, why_cap, allow_http ? "not an http(s) URL" : "not an https URL");
			goto out;
		}
		mgh_url_for_log(cur, log_url, sizeof(log_url));
		BK_LOGI(TAG, "GET %s://%s\r\n", tls ? "https" : "http", log_url);
		int n = snprintf(req, TARGET_CAP + 512,
				 "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nAccept: */*\r\nConnection: close\r\n\r\n",
				 target, host, g->user_agent ? g->user_agent : "MuseGadget");
		if (n <= 0 || n >= TARGET_CAP + 512 || strpbrk(target, "\r\n")) {
			snprintf(why, why_cap, "the request is too long");
			goto out;
		}
		uint32_t wait = head_wait(g);
		if (!wait) {
			snprintf(why, why_cap, "no answer from %s in time", host);
			goto out;
		}
		mgw_tls_t *t = mgw_tls_open_ca(host, port, wait, g->deadline, random_bytes, tls ? MGW_TLS_PUBLIC : MGW_PLAIN);
		if (!t) {
			snprintf(why, why_cap, tls ? "no TLS connection to %s" : "no connection to %s", host);
			goto out;
		}
		if (mgw_tls_write(t, (const uint8_t *)req, (size_t)n) != 0) {
			mgw_tls_close(t);
			snprintf(why, why_cap, "the request didn't go to %s", host);
			goto out;
		}
		/* the head */
		size_t got = 0;
		mgh_head_t h;
		int hr = 1;
		while (hr == 1) {
			if (got >= HEAD_CAP - 1) {
				hr = -2;
				break;
			}
			wait = head_wait(g);
			int r = wait ? mgw_tls_read(t, buf + got, HEAD_CAP - 1 - got, wait) : -1;
			if (r <= 0) {
				hr = -3;
				break;
			}
			got += (size_t)r;
			buf[got] = 0;
			hr = mgh_head((const char *)buf, got, &h);
		}
		if (hr != 0) {
			mgw_tls_close(t);
			snprintf(why, why_cap, hr == -3 ? "no answer from %s" : "a bad answer from %s", host);
			goto out;
		}
		if ((h.status == 301 || h.status == 302 || h.status == 303 || h.status == 307 || h.status == 308) && h.location) {
			bool ok = hop < MAX_REDIRECTS && location_url(&h, tls, allow_http, host, port, cur, URL_CAP);
			mgw_tls_close(t);
			if (!ok) {
				snprintf(why, why_cap, "%s (HTTP %d)",
					 hop < MAX_REDIRECTS ? "a redirect this build doesn't follow" : "too many redirects", h.status);
				goto out;
			}
			BK_LOGI(TAG, "HTTP %d: redirected\r\n", h.status);
			continue;
		}
		if (h.chunked) {
			mgw_tls_close(t);
			snprintf(why, why_cap, "the server sent no length (chunked, HTTP %d)", h.status);
			goto out;
		}
		BK_LOGI(TAG, "HTTP %d, %ld bytes\r\n", h.status, h.content_length);
		int cr = g->head(g->ctx, h.status, h.content_length);
		if (cr < 0) {
			mgw_tls_close(t);
			rc = cr;
			goto out;
		}
		long want = h.content_length, have = (long)(got - h.head_len);
		if (have > want && want >= 0) {
			have = want;
		}
		if (have > 0 && (cr = g->body(g->ctx, buf + h.head_len, (size_t)have)) < 0) {
			mgw_tls_close(t);
			rc = cr;
			goto out;
		}
		uint32_t t0 = rtos_get_time();
		long next_log = 256 * 1024;
		while (want < 0 || have < want) {
			size_t cap = BUF_CAP;
			if (want >= 0 && (long)cap > want - have) {
				cap = (size_t)(want - have);
			}
			int r = mgw_tls_read(t, buf, cap, g->timeout_ms);
			if (r < 0 && want < 0) {
				break;   /* no length: the body ends with the connection */
			}
			if (r <= 0) {
				mgw_tls_close(t);
				bool late = g->deadline && (int32_t)(rtos_get_time() - g->deadline) >= 0;
				snprintf(why, why_cap, "the download %s after %ld of %ld bytes", late ? "ran out of time" : "stopped",
					 have, want);
				goto out;
			}
			have += r;
			if (have >= next_log) {   /* progress, so a stall shows where it stopped */
				uint32_t ms = rtos_get_time() - t0;
				BK_LOGI(TAG, "%ld of %ld bytes (%u KB/s)\r\n", have, want, (unsigned)(ms ? have / ms : 0));
				next_log += 256 * 1024;
			}
			if ((cr = g->body(g->ctx, buf, (size_t)r)) < 0) {
				mgw_tls_close(t);
				rc = cr;
				goto out;
			}
		}
		mgw_tls_close(t);
		rc = 0;
		goto out;
	}
out:
	if (host) {
		os_free(host);
	}
	if (target) {
		memset(target, 0, TARGET_CAP);
		psram_free(target);
	}
	if (cur) {
		memset(cur, 0, URL_CAP);
		psram_free(cur);
	}
	if (req) {
		memset(req, 0, TARGET_CAP + 512);
		psram_free(req);
	}
	if (buf) {
		psram_free(buf);
	}
	return rc;
}
