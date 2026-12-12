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

/* A TLS 1.2 client connection on the AP (mg_wifi_tls.h). */
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "lwip/dns.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include "mg_wifi.h"
#include "mg_wifi_ca.h"
#include "mg_wifi_tls.h"

#define TAG "mg.tls"

struct mgw_tls {
	mbedtls_net_context net;
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	mbedtls_ctr_drbg_context drbg;
	mbedtls_x509_crt ca;
	int (*random)(uint8_t *, size_t);
	bool plain;   /* MGW_PLAIN: TCP only */
	uint32_t timeout_ms;   /* the connect, the handshake, each write and each read */
	uint32_t until;        /* the connection's own deadline (rtos_get_time; 0 none): nothing on it goes past it */
	uint32_t op_until;     /* the running operation's: every receive and send inside it waits at most what's left */
};

static int entropy(void *ctx, unsigned char *out, size_t len)
{
	mgw_tls_t *t = ctx;
	return t->random && t->random(out, len) == 0 ? 0 : MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
}

static void free_all(mgw_tls_t *t)
{
	mbedtls_net_free(&t->net);
	mbedtls_ssl_free(&t->ssl);
	mbedtls_ssl_config_free(&t->conf);
	mbedtls_ctr_drbg_free(&t->drbg);
	mbedtls_x509_crt_free(&t->ca);
	os_free(t);
}

/* The deadline of an operation that starts now and takes up to ms, never past the connection's own. */
static uint32_t op_deadline(const mgw_tls_t *t, uint32_t ms)
{
	uint32_t d = (rtos_get_time() + (ms ? ms : 1)) | 1u;   /* 0 is "none" to until */
	return t->until && (int32_t)(t->until - d) < 0 ? t->until : d;
}

/* What's left of a deadline, in ms (0: it has passed). */
static uint32_t left_ms(uint32_t until)
{
	int32_t left = (int32_t)(until - rtos_get_time());
	return left > 0 ? (uint32_t)left : 0;
}

/* ---- a host's address (mg_wifi.h) ---- */

#define DNS_SLICE_MS 500   /* the longest a lookup waits before it asks its caller for time again */

/* One lookup's answer. lwIP's thread writes it with the core lock held; its waiter frees it, or the answer does when
 * the waiter gave up first (lwIP 2.1 always answers a lookup it queued: an address, or NULL once its retries are
 * spent). */
typedef struct {
	beken_semaphore_t sem;
	bool done, found, abandoned;
	ip_addr_t addr;
} dns_wait_t;

static void dns_wait_free(dns_wait_t *w)
{
	rtos_deinit_semaphore(&w->sem);
	os_free(w);
}

static void dns_found(const char *name, const ip_addr_t *ip, void *arg)
{
	(void)name;
	dns_wait_t *w = arg;   /* lwIP's thread, the core lock held */
	if (w->abandoned) {
		dns_wait_free(w);
		return;
	}
	w->found = ip != NULL;
	if (ip) {
		ip_addr_copy(w->addr, *ip);
	}
	w->done = true;
	rtos_set_semaphore(&w->sem);
}

int mg_wifi_resolve(const char *host, uint32_t *ipv4, uint32_t (*left)(void *ctx), void *ctx)
{
	if (!left(ctx)) {
		return -2;   /* no lookup starts without the time for it */
	}
	dns_wait_t *w = os_zalloc(sizeof(*w));
	if (!w || rtos_init_semaphore(&w->sem, 1) != BK_OK) {
		os_free(w);
		return -3;
	}
	ip_addr_t addr;
	LOCK_TCPIP_CORE();
	err_t e = dns_gethostbyname_addrtype(host, &addr, dns_found, w, LWIP_DNS_ADDRTYPE_IPV4);
	UNLOCK_TCPIP_CORE();
	if (e != ERR_INPROGRESS) {   /* a literal or a cached name (ERR_OK), or none: lwIP holds no answer for w */
		if (e == ERR_OK) {
			*ipv4 = ip4_addr_get_u32(ip_2_ip4(&addr));
		}
		dns_wait_free(w);
		return e == ERR_OK ? 0 : -1;
	}
	for (uint32_t l; (l = left(ctx)) != 0;) {
		(void)rtos_get_semaphore(&w->sem, l < DNS_SLICE_MS ? l : DNS_SLICE_MS);
		LOCK_TCPIP_CORE();
		bool done = w->done;
		UNLOCK_TCPIP_CORE();
		if (done) {   /* lwIP is through with w */
			int rc = w->found ? 0 : -1;
			if (w->found) {
				*ipv4 = ip4_addr_get_u32(ip_2_ip4(&w->addr));
			}
			dns_wait_free(w);
			return rc;
		}
	}
	LOCK_TCPIP_CORE();
	bool done = w->done;
	w->abandoned = true;   /* retired: its late answer frees it */
	UNLOCK_TCPIP_CORE();
	if (done) {
		dns_wait_free(w);
	}
	return -2;
}

/* ---- the connection ---- */

static uint32_t until_left(void *ctx)
{
	return left_ms(*(const uint32_t *)ctx);
}

/* TCP to host:port by until (rtos_get_time): the name through mg_wifi_resolve, then a non-blocking connect (lwIP's
 * blocking one waits out every SYN retry, minutes) and a wait for the socket to become writable, each within what's
 * left; nothing starts once it has passed. 0, or an MBEDTLS_ERR_NET_* code (MBEDTLS_ERR_SSL_TIMEOUT: out of time). */
static int connect_bounded(mbedtls_net_context *net, const char *host, uint16_t port, uint32_t until)
{
	uint32_t ip = 0, l;
	int r = mg_wifi_resolve(host, &ip, until_left, &until);
	if (r) {
		return r == -2 ? MBEDTLS_ERR_SSL_TIMEOUT : r == -3 ? MBEDTLS_ERR_NET_SOCKET_FAILED : MBEDTLS_ERR_NET_UNKNOWN_HOST;
	}
	if (!left_ms(until)) {
		return MBEDTLS_ERR_SSL_TIMEOUT;
	}
	struct sockaddr_in sa = {.sin_len = sizeof(sa), .sin_family = AF_INET, .sin_port = lwip_htons(port)};
	sa.sin_addr.s_addr = ip;
	net->fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (net->fd < 0) {
		return MBEDTLS_ERR_NET_SOCKET_FAILED;
	}
	int err = -1;
	socklen_t elen = sizeof(err);
	if (mbedtls_net_set_nonblock(net) == 0 &&
	    (lwip_connect(net->fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 ||
	     ((l = left_ms(until)) != 0 && mbedtls_net_poll(net, MBEDTLS_NET_POLL_WRITE, l) == MBEDTLS_NET_POLL_WRITE &&
	      lwip_getsockopt(net->fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0)) &&
	    mbedtls_net_set_block(net) == 0) {
		return 0;
	}
	lwip_close(net->fd);
	net->fd = -1;
	return left_ms(until) ? MBEDTLS_ERR_NET_CONNECT_FAILED : MBEDTLS_ERR_SSL_TIMEOUT;
}

/* Socket-level send and receive timeouts (SO_SNDTIMEO/SO_RCVTIMEO): no send or receive blocks longer than ms,
 * whatever lwIP waits on (a send short of buffers waits for ACKs that may never come). */
static void io_timeout(mgw_tls_t *t, uint32_t ms, bool rcv)
{
	struct timeval tv = {.tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000};
	if (t->net.fd >= 0) {
		(void)lwip_setsockopt(t->net.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		if (rcv) {
			(void)lwip_setsockopt(t->net.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		}
	}
}

/* Mbed TLS's BIO: every receive and send, record assembly and the handshake's included, waits at most what's left
 * of the running operation's deadline (Mbed TLS asks again with the full read timeout for every piece of a record,
 * so a peer that trickles bytes would hold one call far past it otherwise). */
static int bio_recv(void *ctx, unsigned char *buf, size_t len, uint32_t timeout)
{
	mgw_tls_t *t = ctx;
	uint32_t left = left_ms(t->op_until);
	if (!left) {
		return MBEDTLS_ERR_SSL_TIMEOUT;
	}
	return mbedtls_net_recv_timeout(&t->net, buf, len, timeout && timeout < left ? timeout : left);
}

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
	mgw_tls_t *t = ctx;
	uint32_t left = left_ms(t->op_until);
	if (!left) {
		return MBEDTLS_ERR_NET_SEND_FAILED;
	}
	io_timeout(t, left < t->timeout_ms ? left : t->timeout_ms, false);
	return mbedtls_net_send(&t->net, buf, len);
}

mgw_tls_t *mgw_tls_open(const char *host, uint16_t port, uint32_t timeout_ms, int (*random)(uint8_t *, size_t))
{
	return mgw_tls_open_ca(host, port, timeout_ms, 0, random, MGW_TLS_MUSE);
}

/* The roots: the Muse hosts' one, or each of the set parsed alone (a curve this mbedTLS lacks skips that root, not
 * the set). */
static int load_roots(mbedtls_x509_crt *ca, int which)
{
	if (which == MGW_TLS_MUSE) {
		const mgw_ca_t *r = mgw_ca_find(MGW_CA_MUSE);
		return r ? mbedtls_x509_crt_parse_der(ca, r->der, r->len) : -1;
	}
	int ok = 0;
	for (size_t i = 0; i < mgw_ca_count; i++) {
		ok += mbedtls_x509_crt_parse_der(ca, mgw_ca_roots[i].der, mgw_ca_roots[i].len) == 0;
	}
	return ok ? 0 : -1;
}

mgw_tls_t *mgw_tls_open_ca(const char *host, uint16_t port, uint32_t timeout_ms, uint32_t until,
			   int (*random)(uint8_t *, size_t), int ca)
{
	int rc;
	uint32_t t0 = rtos_get_time();
	mgw_tls_t *t = os_zalloc(sizeof(*t));
	if (!t) {
		BK_LOGE(TAG, "no memory\r\n");
		return NULL;
	}
	t->random = random;
	t->plain = ca == MGW_PLAIN;
	t->timeout_ms = timeout_ms ? timeout_ms : 1;
	t->until = until;
	mbedtls_net_init(&t->net);
	mbedtls_ssl_init(&t->ssl);
	mbedtls_ssl_config_init(&t->conf);
	mbedtls_ctr_drbg_init(&t->drbg);
	mbedtls_x509_crt_init(&t->ca);
	if (t->plain) {
		if ((rc = connect_bounded(&t->net, host, port, op_deadline(t, t->timeout_ms))) != 0) {
			BK_LOGE(TAG, "connect to %s:%u failed (-0x%x%s)\r\n", host, (unsigned)port, -rc,
				rc == MBEDTLS_ERR_SSL_TIMEOUT ? ", timed out" : "");
			goto fail;
		}
		io_timeout(t, t->timeout_ms, true);
		BK_LOGI(TAG, "TCP up with %s:%u (no TLS) in %u ms\r\n", host, (unsigned)port,
			(unsigned)(rtos_get_time() - t0));
		return t;
	}
	if ((rc = mbedtls_ctr_drbg_seed(&t->drbg, entropy, t, (const unsigned char *)"mg.tls", 6)) != 0 ||
	    (rc = load_roots(&t->ca, ca)) != 0 ||
	    (rc = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
					      MBEDTLS_SSL_PRESET_DEFAULT)) != 0) {
		BK_LOGE(TAG, "setup failed (-0x%x)\r\n", -rc);
		goto fail;
	}
	mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
	mbedtls_ssl_conf_ca_chain(&t->conf, &t->ca, NULL);
	mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->drbg);
	mbedtls_ssl_conf_read_timeout(&t->conf, timeout_ms);
	if ((rc = mbedtls_ssl_setup(&t->ssl, &t->conf)) != 0 || (rc = mbedtls_ssl_set_hostname(&t->ssl, host)) != 0) {
		BK_LOGE(TAG, "setup failed (-0x%x)\r\n", -rc);
		goto fail;
	}
	/* the name lookup and the TCP connect within the timeout (and the connection's deadline) */
	if ((rc = connect_bounded(&t->net, host, port, op_deadline(t, t->timeout_ms))) != 0) {
		BK_LOGE(TAG, "connect to %s:%u failed (-0x%x%s)\r\n", host, (unsigned)port, -rc,
			rc == MBEDTLS_ERR_SSL_TIMEOUT ? ", timed out" : "");
		goto fail;
	}
	/* the whole handshake within the timeout (and the connection's deadline), every receive and send in it */
	io_timeout(t, t->timeout_ms, true);
	mbedtls_ssl_set_bio(&t->ssl, t, bio_send, NULL, bio_recv);
	t->op_until = op_deadline(t, t->timeout_ms);
	while ((rc = mbedtls_ssl_handshake(&t->ssl)) != 0) {
		if ((rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) || !left_ms(t->op_until)) {
			BK_LOGE(TAG, "handshake with %s failed (-0x%x%s, verify flags 0x%x)\r\n", host, -rc,
				rc == MBEDTLS_ERR_SSL_TIMEOUT || !left_ms(t->op_until) ? ", timed out" : "",
				(unsigned)mbedtls_ssl_get_verify_result(&t->ssl));
			goto fail;
		}
	}
	BK_LOGI(TAG, "TLS up with %s (%s, %s) in %u ms, certificate verified\r\n", host, mbedtls_ssl_get_version(&t->ssl),
		mbedtls_ssl_get_ciphersuite(&t->ssl), (unsigned)(rtos_get_time() - t0));
	return t;
fail:
	free_all(t);
	return NULL;
}

/* A send the socket timeout ended comes back as WANT_WRITE (the SDK's net_would_block doesn't tell a blocking socket
 * apart): retried only until the call's deadline, which partial sends don't move. */
int mgw_tls_write(mgw_tls_t *t, const uint8_t *buf, size_t len)
{
	t->op_until = op_deadline(t, t->timeout_ms);
	for (size_t off = 0; off < len;) {
		if (!left_ms(t->op_until)) {
			BK_LOGW(TAG, "write timed out (%u of %u B in %u ms)\r\n", (unsigned)off, (unsigned)len,
				(unsigned)t->timeout_ms);
			return -1;
		}
		int rc = t->plain ? bio_send(t, buf + off, len - off) : mbedtls_ssl_write(&t->ssl, buf + off, len - off);
		if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
			continue;
		}
		if (rc <= 0) {
			BK_LOGW(TAG, "write failed (-0x%x)\r\n", -rc);
			return -1;
		}
		off += (size_t)rc;
	}
	return 0;
}

int mgw_tls_read(mgw_tls_t *t, uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
	t->op_until = op_deadline(t, timeout_ms);
	if (t->plain) {
		int rc = bio_recv(t, buf, cap, timeout_ms);
		return rc > 0 ? rc : rc == MBEDTLS_ERR_SSL_TIMEOUT ? 0 : rc == 0 ? -1 : -2;
	}
	mbedtls_ssl_conf_read_timeout(&t->conf, timeout_ms ? timeout_ms : 1);
	for (;;) {
		int rc = mbedtls_ssl_read(&t->ssl, buf, cap);
		if (rc > 0) {
			return rc;
		}
		if (rc == MBEDTLS_ERR_SSL_TIMEOUT) {
			return 0;
		}
		if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
			if (!left_ms(t->op_until)) {
				return 0;   /* records without application data for the whole timeout */
			}
			continue;
		}
		if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
			return -1;
		}
		BK_LOGW(TAG, "read failed (-0x%x)\r\n", -rc);
		return -2;
	}
}

void mgw_tls_close(mgw_tls_t *t)
{
	if (!t) {
		return;
	}
	if (!t->plain) {
		t->op_until = op_deadline(t, t->timeout_ms);   /* the close_notify waits no longer than a write */
		mbedtls_ssl_close_notify(&t->ssl);
	}
	free_all(t);
}
