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
 * A picture's bytes for display.* (lc_bk.h):
 * - A URL over the gadget's own Wi-Fi: HTTP/1.1 (lc_http.c) on the SDK's mbedTLS sockets, https:// with TLS 1.2 and
 *   SNI. The server's chain is mbedTLS's check with its top against the gadget's roots (mg_wifi_ca.h, lc_trust.c, one
 *   root parsed at a time: the SRAM a whole bundle would take isn't there), read before the request goes. TLS
 *   needs SHA-384 in the image's mbedTLS (projects/aitoy/ap/config/bk7258_ap/mbedtls_user_config.h) for
 *   Let's Encrypt's ECDSA chains. Everything is in PSRAM: the task's stack (CONFIG_TASK_STACK_IN_PSRAM), these
 *   contexts, mbedTLS's buffers (CONFIG_MBEDTLS_USE_PSRAM). Big buffers live here, not on the stack.
 *   Redirects: 3 at most, never to another scheme (the ESP32 Home Link's rule). 10 s per read, 60 s for the whole:
 *   the name lookup goes to lwIP's resolver without blocking, the socket is non-blocking from the connect on, and
 *   every wait (the lookup, the connect, the handshake, the request, each read, close_notify) ends by the download's
 *   deadline. Logs show a URL without its query (lc_url_shown), and an error page's words only go to the call's
 *   answer (lc_fetch_said): a page may echo what its URL carried.
 * - A file on Muse's VM: GET /fs/raw/<path> on the device session (mg_bk_cmd_request), in Range requests of the
 *   command path's response size (MGC_REQ_RESP_MAX), each asked once the last is consumed.
 * Every wait looks at the caller's stop (a dismissal) at least every SLICE_MS, and so does every read.
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "lwip/sockets.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include "lc_bk.h"
#include "lc_cmds.h"
#include "mg_wifi.h"
#include "mg_wifi_ca.h"
#include "lc_trust.h"
#include "mg_bk.h"
#include "lc_http.h"
#include "mgc_core.h"

#define TAG "mg.fetch"
#ifndef MBEDTLS_SSL_IN_CONTENT_LEN
#define MBEDTLS_SSL_IN_CONTENT_LEN 16384
#endif
#define IN_KB (MBEDTLS_SSL_IN_CONTENT_LEN / 1024)
#define READ_MS 10000
#define VM_PREFIX "/fs/raw/"
#define VM_CHUNK MGC_REQ_RESP_MAX
#define VM_WAIT_SESSION_MS 10000
#define SLICE_MS 500   /* the longest any wait goes before it looks at the caller's stop again */

bool mg_bk_random(uint8_t *out, size_t n);   /* mg_bk_priv.h */

/* Who asks: a name, a version and a contact (Wikimedia's policy; a bare name gets HTTP 429 there). */
#define USER_AGENT "MuseGadget-AIT1/" MG_BK_FW_VERSION " (+https://github.com/facebookincubator/muse-gadget-sdk)"
/* Plain http:// only in automation builds (a picture served on the LAN); a redirect never changes the scheme. */
#if CONFIG_MG_AUTOMATION
#define LC_PLAIN_HTTP 1
#define LC_URL_RULE "url must be http:// or https://"
#else
#define LC_PLAIN_HTTP 0
#define LC_URL_RULE "url must be https://"
#endif

struct lc_fetch {
	bool vm;
	uint32_t call;      /* a VM file's: the call it is for (0: a console word) */
	uint32_t deadline;
	lc_fetch_stop_fn stop;
	void *stop_arg;
	bool stopped;       /* the caller's stop said so: the reason is a dismissal */
	const char *code, *err;
	char msg[160];
	char said[100];     /* what an error page said: the call's answer only, never a log */
	bool retry;         /* the reason is the transport's: another try may do */
	size_t bytes;
	/* a URL */
	lc_url_t url;
	bool tls_up;
	lc_trust_t trust;   /* the chain's check (lc_trust.c) */
	mbedtls_net_context net;
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	mbedtls_ctr_drbg_context drbg;
	lc_http_t http;
	char reqbuf[LC_URL_PATH_MAX + LC_URL_HOST_MAX + 160];   /* the request, and a redirect's URL: off the stack */
	lc_url_t redirect;
	/* a VM file: /fs/raw/ and the path (up to LC_PATH_MAX bytes), every byte of it percent-encoded at worst */
	char path[sizeof(VM_PREFIX) + 3 * LC_PATH_MAX];
	uint8_t *body;
	size_t body_len, body_pos, next;
	bool eof;
	beken_semaphore_t sem;
	volatile bool done;
	volatile int status;
	volatile size_t got;
	int req;
};

_Static_assert(sizeof(((lc_fetch_t *)0)->path) <= MGC_REQ_PATH_MAX, "a VM file's request path fits mg_cmd's request");

static uint32_t now(void)
{
	return rtos_get_time();
}

/* The time left: 0 once the deadline passed or the caller's stop says so. */
static uint32_t left_ms(lc_fetch_t *f)
{
	if (!f->stopped && f->stop && f->stop(f->stop_arg)) {
		f->stopped = true;
	}
	int32_t l = (int32_t)(f->deadline - now());
	return f->stopped || l <= 0 ? 0 : (uint32_t)l;
}

static uint32_t slice(uint32_t ms)
{
	return ms < SLICE_MS ? ms : SLICE_MS;
}

static void vset(lc_fetch_t *f, const char *code, bool retry, const char *fmt, va_list ap)
{
	if (f->err) {
		return;   /* the first reason stands */
	}
	if (f->stopped) {   /* whatever the wait it ended */
		snprintf(f->msg, sizeof(f->msg), "dismissed before it was shown");
		code = "cancelled";
		retry = false;
	} else {
		vsnprintf(f->msg, sizeof(f->msg), fmt, ap);
	}
	f->code = code;
	f->err = f->msg;
	f->retry = retry;
	BK_LOGW(TAG, "%s (%s)\r\n", f->msg, retry ? "the transport's" : "final");
}

static void set_err(lc_fetch_t *f, const char *code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_err(lc_fetch_t *f, const char *code, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vset(f, code, false, fmt, ap);
	va_end(ap);
}

/* A reason another try may get past: a connection dropped, timed out or refused. */
static void set_retry(lc_fetch_t *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_retry(lc_fetch_t *f, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vset(f, "download_failed", true, fmt, ap);
	va_end(ap);
}

/* ---- a URL ---- */

static int entropy(void *ctx, unsigned char *out, size_t len)
{
	(void)ctx;
	return mg_bk_random(out, len) ? 0 : -1;
}

/* fd writable (write) or readable within ms: 1, 0 not in time, < 0 failed. */
static int wait_fd(int fd, bool write, uint32_t ms)
{
	fd_set set;
	FD_ZERO(&set);
	FD_SET(fd, &set);
	struct timeval tv = {.tv_sec = (long)(ms / 1000), .tv_usec = (long)(ms % 1000) * 1000};
	int n = lwip_select(fd + 1, write ? NULL : &set, write ? &set : NULL, NULL, &tv);
	return n > 0 ? 1 : n;
}

/* The socket's I/O for TLS and plain HTTP: a send waits for room, a receive for data, never past the deadline (a
 * receive no longer than timeout either, when it has one). MBEDTLS_ERR_SSL_TIMEOUT when the time is up. */
static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
	lc_fetch_t *f = ctx;
	for (;;) {
		int n = mbedtls_net_send(&f->net, buf, len);
		if (n != MBEDTLS_ERR_SSL_WANT_WRITE) {
			return n;
		}
		uint32_t l = left_ms(f);
		if (!l) {
			return MBEDTLS_ERR_SSL_TIMEOUT;
		}
		if (wait_fd(f->net.fd, true, slice(l)) < 0) {
			return MBEDTLS_ERR_NET_SEND_FAILED;
		}
	}
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len, uint32_t timeout)
{
	lc_fetch_t *f = ctx;
	uint32_t t0 = now();
	for (;;) {
		uint32_t l = left_ms(f), used = now() - t0;
		if (timeout) {
			l = used >= timeout ? 0 : l < timeout - used ? l : timeout - used;
		}
		if (!l) {
			return MBEDTLS_ERR_SSL_TIMEOUT;
		}
		int n = mbedtls_net_recv_timeout(&f->net, buf, len, slice(l));
		if (n != MBEDTLS_ERR_SSL_WANT_READ && n != MBEDTLS_ERR_SSL_TIMEOUT) {
			return n;
		}
	}
}

static uint32_t fetch_left(void *ctx)
{
	return left_ms(ctx);
}

/* The host's IPv4 address (the station is IPv4 only) within the download's time, its stop looked at every slice
 * (mg_wifi_resolve). 0, MBEDTLS_ERR_NET_UNKNOWN_HOST, or MBEDTLS_ERR_SSL_TIMEOUT out of time. */
static int resolve(lc_fetch_t *f, uint32_t *ip)
{
	int r = mg_wifi_resolve(f->url.host, ip, fetch_left, f);
	return !r ? 0 : r == -2 ? MBEDTLS_ERR_SSL_TIMEOUT : r == -3 ? MBEDTLS_ERR_NET_SOCKET_FAILED : MBEDTLS_ERR_NET_UNKNOWN_HOST;
}

/* A non-blocking connect that didn't complete at once: connected within the download's time? It is under way only
 * if its SYN went (the socket has its peer); an immediate failure leaves none. Its outcome is the socket's own
 * SO_ERROR: lwIP's errno is one global every task's socket calls write. */
static bool connect_done(lc_fetch_t *f, int fd)
{
	struct sockaddr_in peer;
	socklen_t pl = sizeof(peer);
	if (lwip_getpeername(fd, (struct sockaddr *)&peer, &pl) != 0) {
		return false;
	}
	for (;;) {
		uint32_t l = left_ms(f);
		if (!l) {
			return false;
		}
		int w = wait_fd(fd, true, slice(l));
		if (w < 0) {
			return false;
		}
		if (w == 1) {
			break;
		}
	}
	int err = 0;
	socklen_t el = sizeof(err);
	return lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0;
}

/* mbedtls_net_connect's, within the download's time, leaving the socket non-blocking. A socket that didn't connect
 * is closed here and f->net.fd is -1 (the SDK's mbedtls_net_connect left a closed descriptor's number there for
 * mbedtls_net_free to close again). 0, or an MBEDTLS_ERR_NET_* error, MBEDTLS_ERR_SSL_TIMEOUT out of time. */
static int tcp_connect(lc_fetch_t *f)
{
	uint32_t ip = 0;
	int rc = resolve(f, &ip);
	if (rc) {
		return rc;
	}
	struct sockaddr_in sa = {.sin_len = sizeof(sa), .sin_family = AF_INET, .sin_port = lwip_htons(f->url.port)};
	sa.sin_addr.s_addr = ip;
	int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (fd < 0) {
		return MBEDTLS_ERR_NET_SOCKET_FAILED;
	}
	f->net.fd = fd;
	if (left_ms(f) && mbedtls_net_set_nonblock(&f->net) == 0 &&
	    (lwip_connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 || connect_done(f, fd))) {
		return 0;
	}
	lwip_close(fd);
	f->net.fd = -1;
	return left_ms(f) ? MBEDTLS_ERR_NET_CONNECT_FAILED : MBEDTLS_ERR_SSL_TIMEOUT;
}

static void log_url(const char *what, const lc_url_t *u)
{
	size_t n = strcspn(u->path, "?#");
	BK_LOGI(TAG, "%s %s://%s%.*s%s\r\n", what, u->https ? "https" : "http", u->host, (int)n, u->path,
		u->path[n] ? "?..." : "");
}

static int raw_read(void *ctx, uint8_t *buf, size_t cap)
{
	lc_fetch_t *f = ctx;
	uint32_t l = left_ms(f);
	if (!l) {
		set_retry(f, "download timed out after %u bytes", (unsigned)f->http.body_bytes);
		return -1;
	}
	uint32_t t = l < READ_MS ? l : READ_MS;
	int n;
	if (f->url.https) {
		mbedtls_ssl_conf_read_timeout(&f->conf, t);
		do {
			n = mbedtls_ssl_read(&f->ssl, buf, cap);
		} while ((n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) && left_ms(f));
		if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || n == 0) {
			BK_LOGI(TAG, "%s: TLS %s after %u body bytes\r\n", f->url.host, n ? "close_notify" : "EOF",
				(unsigned)f->http.body_bytes);
			return 0;
		}
		if (n == MBEDTLS_ERR_SSL_INVALID_RECORD) {
			set_err(f, "download_failed",
				"the server sends TLS records larger than the toy takes (%d KB)", IN_KB);
			return -1;
		}
	} else {
		n = bio_recv(f, buf, cap, t);
		if (n == 0) {
			BK_LOGI(TAG, "%s: TCP closed after %u body bytes\r\n", f->url.host, (unsigned)f->http.body_bytes);
			return 0;
		}
	}
	if (n == MBEDTLS_ERR_SSL_TIMEOUT || n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) {
		if (!left_ms(f)) {
			set_retry(f, "download timed out after %u bytes", (unsigned)f->http.body_bytes);
		} else {
			set_retry(f, "no data for %u s after %u bytes", (unsigned)(t / 1000), (unsigned)f->http.body_bytes);
		}
		return -1;
	}
	if (n < 0) {
		set_retry(f, "the connection failed (%s read -0x%x) after %u bytes", f->url.https ? "TLS" : "TCP",
			  (unsigned)-n, (unsigned)f->http.body_bytes);
		return -1;
	}
	return n;
}

static int raw_write(lc_fetch_t *f, const uint8_t *buf, size_t len)
{
	for (size_t off = 0; off < len;) {
		int n = f->url.https ? mbedtls_ssl_write(&f->ssl, buf + off, len - off) : bio_send(f, buf + off, len - off);
		if ((n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) && left_ms(f)) {
			continue;
		}
		if (n <= 0) {
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

static void conn_close(lc_fetch_t *f)
{
	if (f->tls_up) {
		mbedtls_ssl_close_notify(&f->ssl);
	}
	mbedtls_ssl_free(&f->ssl);
	mbedtls_ssl_config_free(&f->conf);
	mbedtls_ctr_drbg_free(&f->drbg);
	mbedtls_net_free(&f->net);
	f->tls_up = false;
}

static bool conn_open(lc_fetch_t *f)
{
	mbedtls_net_init(&f->net);
	mbedtls_ssl_init(&f->ssl);
	mbedtls_ssl_config_init(&f->conf);
	mbedtls_ctr_drbg_init(&f->drbg);
	uint32_t t0 = now();
	int rc = tcp_connect(f);
	if (rc) {
		if (rc == MBEDTLS_ERR_NET_UNKNOWN_HOST) {
			set_err(f, "download_failed", "could not connect: unknown host %s", f->url.host);
		} else if (rc == MBEDTLS_ERR_SSL_TIMEOUT) {
			set_retry(f, "could not connect to %s in time", f->url.host);
		} else {
			set_retry(f, "could not connect to %s (-0x%x)", f->url.host, (unsigned)-rc);
		}
		return false;
	}
	if (!f->url.https) {
		BK_LOGI(TAG, "connected to %s:%u in %u ms\r\n", f->url.host, (unsigned)f->url.port, (unsigned)(now() - t0));
		return true;
	}
	if ((rc = mbedtls_ctr_drbg_seed(&f->drbg, entropy, NULL, (const unsigned char *)"lc.fetch", 8)) ||
	    (rc = mbedtls_ssl_config_defaults(&f->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
					      MBEDTLS_SSL_PRESET_DEFAULT))) {
		set_err(f, "out_of_memory", "TLS setup failed (-0x%x)", (unsigned)-rc);
		return false;
	}
	/* The chain: mbedTLS's check, its top against our roots (lc_trust.c); the result read once the handshake is
	 * through, before anything is sent. */
	mbedtls_ssl_conf_authmode(&f->conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
	memset(&f->trust, 0, sizeof(f->trust));
	mbedtls_ssl_conf_verify(&f->conf, lc_trust_vrfy, &f->trust);
	mbedtls_ssl_conf_rng(&f->conf, mbedtls_ctr_drbg_random, &f->drbg);
	mbedtls_ssl_conf_read_timeout(&f->conf, READ_MS);
#if defined(MBEDTLS_SSL_MAX_FRAGMENT_LENGTH) && MBEDTLS_SSL_IN_CONTENT_LEN < 16384
	mbedtls_ssl_conf_max_frag_len(&f->conf, MBEDTLS_SSL_MAX_FRAG_LEN_4096);   /* a record buffer under 16 KB */
#endif
	if ((rc = mbedtls_ssl_setup(&f->ssl, &f->conf)) || (rc = mbedtls_ssl_set_hostname(&f->ssl, f->url.host))) {
		set_err(f, "out_of_memory", "TLS setup failed (-0x%x)", (unsigned)-rc);
		return false;
	}
	mbedtls_ssl_set_bio(&f->ssl, f, bio_send, NULL, bio_recv);
	while ((rc = mbedtls_ssl_handshake(&f->ssl)) != 0) {
		if (rc == MBEDTLS_ERR_SSL_TIMEOUT) {
			set_retry(f, "the TLS handshake with %s timed out", f->url.host);
			return false;
		}
		if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
			set_err(f, "download_failed", rc == MBEDTLS_ERR_SSL_INVALID_RECORD
							     ? "the server sends TLS records larger than the toy takes"
							     : "TLS handshake with %s failed (-0x%x)",
				f->url.host, (unsigned)-rc);
			return false;
		}
		if (!left_ms(f)) {
			set_retry(f, "the TLS handshake with %s timed out", f->url.host);
			return false;
		}
	}
	f->tls_up = true;
	uint32_t flags = mbedtls_ssl_get_verify_result(&f->ssl);
	if (flags) {
		if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED) {
			set_err(f, "download_failed", "the server's certificate comes from a root the toy doesn't carry");
		} else if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) {
			set_err(f, "download_failed", "the server's certificate is for another name");
		} else {
			set_err(f, "download_failed", "the server's certificate didn't verify (flags 0x%x)", (unsigned)flags);
		}
		return false;
	}
	BK_LOGI(TAG, "%s: certificate verified (%s)\r\n", f->url.host, f->trust.root ? f->trust.root : "?");
	BK_LOGI(TAG, "TLS up with %s (%s, %s) in %u ms\r\n", f->url.host, mbedtls_ssl_get_version(&f->ssl),
		mbedtls_ssl_get_ciphersuite(&f->ssl), (unsigned)(now() - t0));
	return true;
}

static bool url_open(lc_fetch_t *f)
{
	for (int hop = 0;; hop++) {
		if (!conn_open(f)) {
			return false;
		}
		size_t n = lc_http_request(f->reqbuf, sizeof(f->reqbuf), &f->url, USER_AGENT);
		if (!n) {
			set_err(f, "download_failed", "the request doesn't fit");
			return false;
		}
		if (raw_write(f, (const uint8_t *)f->reqbuf, n)) {
			set_retry(f, "the request didn't go");
			return false;
		}
		lc_http_init(&f->http, raw_read, f);
		int rc = lc_http_head(&f->http);
		if (rc == -1) {
			set_retry(f, "the server closed the connection before answering");
			return false;
		}
		if (rc) {
			set_err(f, "download_failed", "the server's answer isn't HTTP");
			return false;
		}
		int st = f->http.status;
		if (!lc_http_redirect(st) || hop == LC_HTTP_MAX_REDIRECTS) {
			if (st != 200) {
				/* what the error page says (Wikimedia: "Use thumbnail sizes listed on ..."), for Muse to fix: kept
				 * apart from the reason, which the log shows */
				char *page = psram_malloc(1025);
				int k = page ? lc_http_body(&f->http, (uint8_t *)page, 1024) : 0;
				if (k > 0) {
					page[k] = 0;
					(void)lc_http_error_text((const uint8_t *)page, (size_t)k, f->said, sizeof(f->said));
				}
				os_free(page);
				if (st >= 500) {
					set_retry(f, "server answered HTTP %d", st);
				} else {
					set_err(f, "download_failed", "server answered HTTP %d", st);
				}
				return false;
			}
			BK_LOGI(TAG, "HTTP 200 from %s (%s, %ld bytes%s)\r\n", f->url.host,
				f->http.content_type[0] ? f->http.content_type : "no type", f->http.content_length,
				f->http.chunked ? ", chunked" : "");
			return true;
		}
		lc_url_t *next = &f->redirect;
		if (lc_url_resolve(&f->url, f->http.location, next)) {
			set_err(f, "download_failed", "the redirect's Location isn't a URL the toy can take");
			return false;
		}
		if (next->https != f->url.https) {
			set_err(f, "download_failed", "redirect changed scheme");
			return false;
		}
		char what[16];
		snprintf(what, sizeof(what), "HTTP %d: to", st);
		log_url(what, next);
		conn_close(f);
		f->url = *next;
	}
}

lc_fetch_t *lc_fetch_url(const char *url, uint32_t deadline_ms, lc_fetch_stop_fn stop, void *arg, const char **code,
			 const char **message)
{
	lc_fetch_t *f = psram_zalloc(sizeof(*f));   /* the URL is parsed into it: 900 bytes off the stack */
	if (!f) {
		*code = "out_of_memory";
		*message = "failed to allocate";
		return NULL;
	}
	int rc = lc_url_parse(url, &f->url);
	if (!rc && !f->url.https && !LC_PLAIN_HTTP) {
		rc = -1;   /* HTTPS only, as the ESP32 Home Link's draw_url */
	}
	if (rc || !lc_net_up(NULL, NULL, NULL)) {
		*code = rc ? "invalid_params" : "no_network";
		*message = rc == -2 ? "url is too long" : rc ? LC_URL_RULE : "the toy's Wi-Fi isn't connected";
		os_free(f);
		return NULL;
	}
	f->deadline = now() + deadline_ms;
	f->stop = stop;
	f->stop_arg = arg;
	log_url("GET", &f->url);
	(void)url_open(f);   /* a failure's reason stays for the result: the caller reads it and closes */
	return f;
}

/* ---- a file on the VM ---- */

static void vm_done(int status, const uint8_t *body, size_t len, void *arg)
{
	/* the mg worker, mg_lock held: copy and signal */
	lc_fetch_t *f = arg;
	size_t n = len < VM_CHUNK ? len : VM_CHUNK;
	if (status == 200 || status == 206) {
		memcpy(f->body, body, n);
	}
	f->got = n;
	f->status = status;
	f->done = true;
	rtos_set_semaphore(&f->sem);
}

/* The next range into body. False with the reason set. */
static bool vm_range(lc_fetch_t *f)
{
	if (!left_ms(f)) {   /* no new range once the time is up or the picture was dismissed */
		set_retry(f, "the VM didn't answer in time (%u bytes so far)", (unsigned)f->bytes);
		return false;
	}
	char range[48];
	snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)f->next, (unsigned)(f->next + VM_CHUNK - 1));
	const char *hdrs[] = {"Range", range};
	f->done = false;
	f->status = 0;
	f->got = 0;
	while (rtos_get_semaphore(&f->sem, 0) == BK_OK) {
	}
	/* for a call, only while it waits and its owner is the gadget's: a range never reaches the next owner's VM */
	int id = f->call ? mg_bk_cmd_call_request(f->call, "GET", f->path, hdrs, 1, NULL, 0, VM_WAIT_SESSION_MS, vm_done, f)
			 : mg_bk_cmd_request("GET", f->path, hdrs, 1, NULL, 0, VM_WAIT_SESSION_MS, vm_done, f);
	if (id == -6) {
		set_err(f, "cancelled", "the call ended or the gadget's owner changed");
		return false;
	}
	if (id <= 0) {
		set_err(f, id == -3 ? "busy" : "download_failed",
			id == -3 ? "busy: other requests to the VM are running" : "could not send the request to the VM");
		return false;
	}
	bool answered = false;
	for (uint32_t l; !answered && (l = left_ms(f)) != 0;) {
		answered = rtos_get_semaphore(&f->sem, slice(l)) == BK_OK;
	}
	if (!answered) {
		mg_bk_cmd_request_cancel(id);   /* takes mg_lock: done ran before it or never runs */
		if (!f->done) {
			set_retry(f, "the VM didn't answer in time (%u bytes so far)", (unsigned)f->bytes);
			return false;
		}
	}
	int st = f->status;
	if (st == 416) {
		f->eof = true;   /* starts at the end: an empty file, or the last range was full */
		return true;
	}
	/* A VM ignoring Range sends the whole file: fine when it fit one response. */
	if (st == 206 || (st == 200 && f->next == 0)) {
		f->body_len = f->got;
		f->body_pos = 0;
		f->next += f->got;
		f->bytes += f->got;
		if (st == 200 || f->got < VM_CHUNK) {
			f->eof = true;
		}
		return true;
	}
	if (st == -2) {
		set_err(f, "download_failed", "Muse isn't connected: the toy reads the file through the phone's Muse app");
	} else if (st == -1) {
		set_retry(f, "the VM connection dropped (%u bytes so far)", (unsigned)f->bytes);
	} else if (st == -4) {
		set_retry(f, "the VM didn't answer in time (%u bytes so far)", (unsigned)f->bytes);
	} else if (st == 200) {
		set_err(f, "download_failed", "the VM ignored Range and sent the whole file");
	} else {
		set_err(f, "download_failed", "VM answered HTTP %d", st);
	}
	return false;
}

lc_fetch_t *lc_fetch_vm(const char *path, uint32_t call, uint32_t deadline_ms, lc_fetch_stop_fn stop, void *arg,
			const char **code, const char **message)
{
	while (*path == '/') {
		path++;
	}
	if (!*path) {
		*code = "invalid_params";
		*message = "path names no file";
		return NULL;
	}
	lc_fetch_t *f = psram_zalloc(sizeof(*f));
	uint8_t *body = f ? psram_malloc(VM_CHUNK) : NULL;
	if (!body || rtos_init_semaphore(&f->sem, 1) != BK_OK) {
		os_free(body);
		os_free(f);
		*code = "out_of_memory";
		*message = "failed to allocate";
		return NULL;
	}
	f->vm = true;
	f->call = call;
	f->body = body;
	/* GET /fs/raw/ and the path, percent-encoded but for its slashes */
	size_t k = strlen(VM_PREFIX);
	memcpy(f->path, VM_PREFIX, k);
	for (const unsigned char *c = (const unsigned char *)path; *c; c++) {
		bool plain = isalnum(*c) || strchr("-._~/", *c);
		if (k + (plain ? 1 : 3) >= sizeof(f->path)) {
			lc_fetch_close(f);
			*code = "invalid_params";
			*message = "path is too long";
			return NULL;
		}
		if (plain) {
			f->path[k++] = (char)*c;
		} else {
			f->path[k++] = '%';
			f->path[k++] = "0123456789ABCDEF"[*c >> 4];
			f->path[k++] = "0123456789ABCDEF"[*c & 15];
		}
	}
	f->path[k] = 0;
	f->deadline = now() + deadline_ms;
	f->stop = stop;
	f->stop_arg = arg;
	BK_LOGI(TAG, "GET %s, %u bytes at a time\r\n", f->path, (unsigned)VM_CHUNK);
	(void)vm_range(f);   /* the first range now: its failure is the result's reason */
	return f;
}

/* ---- reading ---- */

int lc_fetch_read(void *arg, uint8_t *buf, size_t len)
{
	lc_fetch_t *f = arg;
	if (f->err) {
		return -1;
	}
	if (!left_ms(f)) {   /* the deadline and a dismissal hold for the decode too, whatever is buffered */
		set_retry(f, "download timed out after %u bytes", (unsigned)(f->vm ? f->bytes : f->http.body_bytes));
		return -1;
	}
	if (!f->vm) {
		int n = lc_http_body(&f->http, buf, len);
		if (n < 0) {
			/* the transport's own reason came first when it had one (raw_read) */
			const lc_http_t *h = &f->http;
			if (h->why && !strcmp(h->why, "bad chunk")) {
				set_err(f, "download_failed", "the server's chunked body is broken after %u bytes",
					(unsigned)h->body_bytes);
			} else if (h->content_length >= 0) {
				set_retry(f, "the server closed the connection after %u of %ld bytes", (unsigned)h->body_bytes,
					  h->content_length);
			} else {
				set_retry(f, "the server closed the connection after %u bytes, before the last chunk",
					  (unsigned)h->body_bytes);
			}
			return -1;
		}
		f->bytes = f->http.body_bytes;
		return n;
	}
	size_t have = 0;
	while (have < len) {
		if (f->body_pos == f->body_len) {
			if (f->eof) {
				break;
			}
			if (!vm_range(f)) {
				return -1;
			}
			continue;
		}
		size_t n = f->body_len - f->body_pos;
		if (n > len - have) {
			n = len - have;
		}
		memcpy(buf + have, f->body + f->body_pos, n);
		f->body_pos += n;
		have += n;
	}
	return (int)have;
}

bool lc_fetch_retryable(lc_fetch_t *f)
{
	return f->err && f->retry;
}

const char *lc_fetch_said(lc_fetch_t *f)
{
	return f->said;
}

const char *lc_fetch_error(lc_fetch_t *f, const char **code)
{
	if (code) {
		*code = f->code ? f->code : "download_failed";
	}
	return f->err;
}

size_t lc_fetch_bytes(lc_fetch_t *f)
{
	return f->bytes;
}

void lc_fetch_close(lc_fetch_t *f)
{
	if (!f) {
		return;
	}
	if (!f->vm) {
		conn_close(f);
	} else {
		rtos_deinit_semaphore(&f->sem);
		os_free(f->body);
	}
	os_free(f);
}
