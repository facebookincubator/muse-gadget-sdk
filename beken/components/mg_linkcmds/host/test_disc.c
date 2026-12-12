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
 * Host checks of device.discover (core/lc_disc.c) over fake sockets: answers from a scripted LAN (an ARP table,
 * mDNS responders whose records come out of order and share hosts, an SSDP root device, a WS-Discovery printer, an
 * SNMP agent, a NetBIOS host, a Kasa plug and junk on a vendor port), the host hints, a virtual clock, and the
 * ESP32 Home Link's result shape.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lc_disc.h"

static int s_fails;
#define CHECK(c)                                                            \
	do {                                                                \
		if (!(c)) {                                                 \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			s_fails++;                                          \
		}                                                           \
	} while (0)

static uint32_t IP(int a, int b, int c, int d)
{
	uint32_t n;
	uint8_t *p = (uint8_t *)&n;
	p[0] = (uint8_t)a;
	p[1] = (uint8_t)b;
	p[2] = (uint8_t)c;
	p[3] = (uint8_t)d;
	return n;
}

/* ---- the fake LAN ---- */

#define MAXQ 8
typedef struct {
	bool open;
	uint16_t port;
	bool reuse, bcast;
	int nq;
	uint8_t q[MAXQ][1500];
	int qlen[MAXQ];
	uint32_t qfrom[MAXQ];
	uint16_t qport[MAXQ];
	bool joined;
} sock_t;

static sock_t s_socks[8];
static uint32_t s_now;
static int s_open_now, s_open_max, s_arp_reqs;
static bool s_port5353_taken;
static uint16_t s_fail_port;   /* a send to this port fails */

static int f_open(void *ctx, uint16_t port, bool reuse, bool bcast)
{
	(void)ctx;
	if (port == 5353 && s_port5353_taken) {
		return -1;
	}
	for (int i = 0; i < 8; i++) {
		if (!s_socks[i].open) {
			memset(&s_socks[i], 0, sizeof(s_socks[i]));
			s_socks[i] = (sock_t){.open = true, .port = port, .reuse = reuse, .bcast = bcast};
			if (++s_open_now > s_open_max) {
				s_open_max = s_open_now;
			}
			return i;
		}
	}
	return -1;
}

static int f_member(void *ctx, int fd, uint32_t group, bool join)
{
	(void)ctx;
	CHECK(group == IP(224, 0, 0, 251));
	s_socks[fd].joined = join;
	return 0;
}

static void queue_from(int fd, const void *p, int n, uint32_t from, uint16_t port)
{
	sock_t *s = &s_socks[fd];
	if (s->nq < MAXQ) {
		memcpy(s->q[s->nq], p, (size_t)n);
		s->qlen[s->nq] = n;
		s->qfrom[s->nq] = from;
		s->qport[s->nq] = port;
		s->nq++;
	}
}

static void queue(int fd, const void *p, int n, uint32_t from)
{
	queue_from(fd, p, n, from, 5353);
}

static int sock_on(uint16_t port)
{
	for (int i = 0; i < 8; i++) {
		if (s_socks[i].open && s_socks[i].port == port) {
			return i;
		}
	}
	return -1;
}

static int put_name(uint8_t *b, const char *name)
{
	int n = lc_dns_encode_name(name, b, 200);
	CHECK(n > 0);
	return n;
}

static int rr(uint8_t *b, const char *name, uint16_t type, const uint8_t *rd, int rdlen)
{
	int p = put_name(b, name);
	b[p++] = (uint8_t)(type >> 8);
	b[p++] = (uint8_t)type;
	b[p++] = 0x80;   /* cache flush, class IN */
	b[p++] = 1;
	b[p++] = 0;
	b[p++] = 0;
	b[p++] = 0x11;
	b[p++] = 0x94;
	b[p++] = (uint8_t)(rdlen >> 8);
	b[p++] = (uint8_t)rdlen;
	memcpy(b + p, rd, (size_t)rdlen);
	return p + rdlen;
}

static void mdns_answer(int fd)
{
	uint8_t pkt[600] = {0, 0, 0x84, 0, 0, 0, 0, 4, 0, 0, 0, 0};
	int p = 12;
	uint8_t rd[200];
	int n = lc_dns_encode_name("Living Room._googlecast._tcp.local", rd, sizeof(rd));
	p += rr(pkt + p, "_googlecast._tcp.local", 12, rd, n);
	uint8_t srv[200] = {0, 0, 0, 0, 0x1f, 0x49};   /* port 8009 */
	n = lc_dns_encode_name("chromecast-1.local", srv + 6, 190);
	p += rr(pkt + p, "Living Room._googlecast._tcp.local", 33, srv, 6 + n);
	uint8_t a[4] = {192, 168, 1, 23};
	p += rr(pkt + p, "chromecast-1.local", 1, a, 4);
	uint8_t txt[] = {7, 'm', 'd', '=', 'C', 'C', 'v', '3', 6, 'f', 'n', '=', 'L', 'R', 0x01};   /* a control char */
	p += rr(pkt + p, "Living Room._googlecast._tcp.local", 16, txt, sizeof(txt));
	queue(fd, pkt, p, IP(192, 168, 1, 23));
}

static int srv(uint8_t *b, const char *owner, uint16_t port, const char *target)
{
	uint8_t rd[200] = {0, 0, 0, 0, (uint8_t)(port >> 8), (uint8_t)port};
	int n = lc_dns_encode_name(target, rd + 6, 190);
	return rr(b, owner, 33, rd, 6 + n);
}

static int ptr(uint8_t *b, const char *owner, const char *instance)
{
	uint8_t rd[200];
	int n = lc_dns_encode_name(instance, rd, sizeof(rd));
	return rr(b, owner, 12, rd, n);
}

/* Two web cameras: one answer carries another host's A record before its own SRV, the names overlap
 * ("othercam" ends in "cam"), and the other host runs two services, its A record already sent. */
static void mdns_http(int fd)
{
	uint8_t pkt[600] = {0, 0, 0x84, 0, 0, 0, 0, 4, 0, 0, 0, 0};
	int p = 12;
	uint8_t cam[4] = {192, 168, 1, 30}, other[4] = {192, 168, 1, 31};
	p += ptr(pkt + p, "_http._tcp.local", "othercam._http._tcp.local");
	p += rr(pkt + p, "cam.local", 1, cam, 4);
	p += srv(pkt + p, "othercam._http._tcp.local", 80, "othercam.local");
	p += rr(pkt + p, "othercam.local", 1, other, 4);
	queue(fd, pkt, p, IP(192, 168, 1, 31));
	uint8_t pk2[600] = {0, 0, 0x84, 0, 0, 0, 0, 4, 0, 0, 0, 0};
	p = 12;
	p += ptr(pk2 + p, "_http._tcp.local", "cam._http._tcp.local");
	p += ptr(pk2 + p, "_http._tcp.local", "cam-admin._http._tcp.local");
	p += srv(pk2 + p, "CAM._http._tcp.local", 8080, "cam.local");   /* DNS names match case-insensitively */
	p += srv(pk2 + p, "cam-admin._http._tcp.local", 8443, "cam.local");
	queue(fd, pk2, p, IP(192, 168, 1, 30));
}

/* Kasa's cipher, as the plug answers. */
static int kasa(uint8_t *out, const char *json)
{
	uint8_t key = 171;
	int n = (int)strlen(json);
	for (int i = 0; i < n; i++) {
		out[i] = key ^ (uint8_t)json[i];
		key = out[i];
	}
	return n;
}

static int f_send(void *ctx, int fd, const void *buf, size_t len, uint32_t ip, uint16_t port)
{
	(void)ctx;
	const char *s = buf;
	if (port == s_fail_port) {
		return -1;
	}
	if (port == 5353 && ip == IP(224, 0, 0, 251)) {
		char name[128];
		CHECK(((const uint8_t *)buf)[5] == 1);
		lc_dns_decode_name(buf, (int)len, 12, name, sizeof(name));
		const uint8_t *q = (const uint8_t *)buf + len - 4;
		CHECK(q[1] == 12 && q[2] == 0x80);   /* PTR, unicast-response bit */
		if (!strcmp(name, "_hap._tcp.local")) {
			queue(fd, "", 0, IP(192, 168, 1, 99));   /* an empty datagram: the window goes on */
		} else if (!strcmp(name, "_googlecast._tcp.local")) {
			mdns_answer(fd);
		} else if (!strcmp(name, "_http._tcp.local")) {
			mdns_http(fd);
		}
	} else if (port == 1900) {
		CHECK(strstr(s, "M-SEARCH * HTTP/1.1") && strstr(s, "ST: ssdp:all"));
		const char *r = "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nLOCATION: http://192.168.1.1:5000/rootDesc.xml\r\n"
				"SERVER: Linux UPnP/1.0 MiniUPnPd/2.1\r\nST: upnp:rootdevice\r\nUSN: uuid:abcd::upnp:rootdevice\r\n\r\n";
		queue(fd, r, (int)strlen(r), IP(192, 168, 1, 1));
	} else if (port == 3702) {
		CHECK(strstr(s, "<wsd:Probe/>") != NULL);
		const char *r = "<soap:Envelope><soap:Body><wsd:ProbeMatches><wsd:ProbeMatch><wsd:Types>wsdp:Device "
				"pri:Printer</wsd:Types></wsd:ProbeMatch></wsd:ProbeMatches></soap:Body></soap:Envelope>";
		queue(fd, r, (int)strlen(r), IP(192, 168, 1, 40));
	} else if (port == 161) {
		CHECK(ip == IP(192, 168, 1, 255) && s_socks[fd].bcast);
		const uint8_t r[] = {0x30, 0x2c, 0x02, 0x01, 0x00, 0x04, 0x06, 'p', 'u', 'b', 'l', 'i', 'c', 0xa2, 0x1f, 0x02,
				     0x01, 0x01, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00, 0x30, 0x14, 0x30, 0x12, 0x06, 0x08, 0x2b,
				     0x06, 0x01, 0x02, 0x01, 0x01, 0x01, 0x00, 0x04, 0x06, 'R', 'o', 'u', 't', 'e', 'r'};
		queue(fd, r, sizeof(r), IP(192, 168, 1, 1));
	} else if (port == 137) {
		uint8_t r[200] = {0x82, 0xb2, 0x84, 0x00, 0, 0, 0, 1, 0, 0, 0, 0, 0x20};
		int p = 13;
		memset(r + p, 'A', 32);
		p += 32;
		r[p++] = 0;
		uint8_t tail[] = {0, 0x21, 0, 1, 0, 0, 0, 0, 0, 37, 2};
		memcpy(r + p, tail, sizeof(tail));
		p += sizeof(tail);
		memcpy(r + p, "NAS-BOX        \x00\x04\x00", 18);
		p += 18;
		memcpy(r + p, "WORKGROUP      \x00\x84\x00", 18);
		p += 18;
		queue(fd, r, p, IP(192, 168, 1, 50));
	} else if (port == 9999 && ip == IP(255, 255, 255, 255)) {
		uint8_t r[200];
		int n = kasa(r, "{\"system\":{\"get_sysinfo\":{\"model\":\"HS100(US)\",\"alias\":\"Lamp\",\"mac\":"
			       "\"50:C7:BF:00:00:01\",\"latitude_i\":1}}}");
		queue_from(fd, r, n, IP(192, 168, 1, 70), 9999);
		int tuya = sock_on(6666);   /* not a Tuya frame: ignored */
		CHECK(tuya >= 0 && s_socks[tuya].bcast && s_socks[tuya].reuse);
		if (tuya >= 0) {
			queue_from(tuya, "hello", 5, IP(192, 168, 1, 71), 6666);
		}
		int govee = sock_on(4002);   /* nested past the ESP32's cJSON limit: not parsed */
		if (govee >= 0) {
			char deep[300];
			int k = snprintf(deep, sizeof(deep), "{\"msg\":{\"data\":{\"sku\":\"H6159\",\"x\":");
			for (int i = 0; i < 20; i++) {
				deep[k++] = '[';
			}
			for (int i = 0; i < 20; i++) {
				deep[k++] = ']';
			}
			k += snprintf(deep + k, sizeof(deep) - (size_t)k, "}}}");
			queue_from(govee, deep, k, IP(192, 168, 1, 72), 4001);
		}
	}
	return (int)len;
}

static int f_recv(void *ctx, int fd, void *buf, size_t cap, uint32_t timeout_ms, uint32_t *from, uint16_t *port)
{
	(void)ctx;
	sock_t *s = &s_socks[fd];
	if (!s->nq) {
		s_now += timeout_ms;   /* nothing more: the window passes */
		return LC_NET_TIMEOUT;
	}
	int n = s->qlen[0] < (int)cap ? s->qlen[0] : (int)cap;
	memcpy(buf, s->q[0], (size_t)n);
	*from = s->qfrom[0];
	*port = s->qport[0];
	memmove(s->q, s->q + 1, sizeof(s->q[0]) * (size_t)(s->nq - 1));
	memmove(s->qlen, s->qlen + 1, sizeof(int) * (size_t)(s->nq - 1));
	memmove(s->qfrom, s->qfrom + 1, sizeof(uint32_t) * (size_t)(s->nq - 1));
	memmove(s->qport, s->qport + 1, sizeof(uint16_t) * (size_t)(s->nq - 1));
	s->nq--;
	s_now += 3;
	return n;
}

static void f_close(void *ctx, int fd)
{
	(void)ctx;
	CHECK(s_socks[fd].open && !s_socks[fd].joined);   /* the group is left first */
	s_socks[fd].open = false;
	s_open_now--;
}

static uint32_t f_now(void *ctx)
{
	(void)ctx;
	return s_now;
}

static void f_sleep(void *ctx, uint32_t ms)
{
	(void)ctx;
	s_now += ms;
}

static int f_arp_req(void *ctx, uint32_t ip)
{
	(void)ctx;
	(void)ip;
	s_arp_reqs++;
	return 0;
}

/* The router, the Chromecast, the printer (a locally administered MAC), and two Espressif-made hosts of one batch
 * that answer nothing but ARP. */
static int f_arp_entry(void *ctx, int i, uint32_t *ip, uint8_t mac[6])
{
	(void)ctx;
	static const int hosts[] = {1, 23, 40, 60, 61};
	static const uint8_t macs[][6] = {{0x00, 0x1a, 0x2b, 0x00, 0x00, 0x01}, {0xf4, 0xf5, 0xd8, 0x11, 0x22, 0x33},
					  {0x02, 0x11, 0x22, 0x33, 0x44, 0x28}, {0x24, 0x0a, 0xc4, 0x00, 0x10, 0x00},
					  {0x24, 0x0a, 0xc4, 0x00, 0x10, 0x05}};
	if (i >= 5 || s_arp_reqs < 8 * (i + 1)) {
		return 0;   /* answers come in as the sweep goes */
	}
	*ip = IP(192, 168, 1, hosts[i]);
	memcpy(mac, macs[i], 6);
	return 1;
}

static void f_log(void *ctx, const char *line)
{
	(void)ctx;
	(void)line;
}

static const lc_net_ops_t s_ops = {NULL,    f_open,  f_member,    f_send,	  f_recv, f_close,
				   f_now,   f_sleep, f_arp_req, f_arp_entry, 10,	  f_log};

/* ---- checks ---- */

static const cJSON *obs_of(const cJSON *r, const char *source, int nth)
{
	const cJSON *o;
	cJSON_ArrayForEach(o, cJSON_GetObjectItem(r, "observations")) {
		if (!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(o, "source")), source) && nth-- == 0) {
			return o;
		}
	}
	return NULL;
}

static const char *s(const cJSON *o, const char *k)
{
	const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
	return v ? v : "";
}

static double n(const cJSON *o, const char *k)
{
	return cJSON_GetNumberValue(cJSON_GetObjectItem(o, k));
}

static const cJSON *mdns_of(const cJSON *r, const char *instance)
{
	const cJSON *o;
	for (int i = 0; (o = obs_of(r, "mdns", i)); i++) {
		if (!strcmp(s(o, "instance"), instance)) {
			return o;
		}
	}
	return NULL;
}

static void test_all(void)
{
	lc_net_info_t net = {IP(192, 168, 1, 77), IP(255, 255, 255, 0), IP(192, 168, 1, 1)};
	s_now = 1000;
	cJSON *r = lc_disc_run(&s_ops, &net, NULL);
	CHECK(r && cJSON_IsTrue(cJSON_GetObjectItem(r, "ok")) && cJSON_IsTrue(cJSON_GetObjectItem(r, "complete")));
	CHECK(!cJSON_GetObjectItem(r, "error"));
	const cJSON *nw = cJSON_GetObjectItem(r, "network");
	CHECK(!strcmp(s(nw, "ip"), "192.168.1.77") && !strcmp(s(nw, "netmask"), "255.255.255.0") &&
	      !strcmp(s(nw, "gateway"), "192.168.1.1"));

	const cJSON *a = obs_of(r, "arp", 2);
	CHECK(a && !strcmp(s(a, "ip"), "192.168.1.40") && !strcmp(s(a, "mac"), "02:11:22:33:44:28"));
	CHECK(!obs_of(r, "arp", 5));
	const cJSON *src = cJSON_GetObjectItem(r, "sources");
	const cJSON *arp = cJSON_GetObjectItem(src, "arp");
	CHECK(n(arp, "found") == 5 && n(arp, "cap") == 1024 && n(arp, "subnet_hosts") == 254 && n(arp, "swept_hosts") == 254);
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(arp, "truncated")) && s_arp_reqs == 254);
	/* the hints: the router, the Chromecast and the printer answered more than ARP; the Espressif pair didn't */
	for (int i = 0; i < 3; i++) {
		a = obs_of(r, "arp", i);
		CHECK(a && !cJSON_GetObjectItem(a, "silent") && !cJSON_GetObjectItem(a, "maker") &&
		      !cJSON_GetObjectItem(a, "mac_batch"));
	}
	for (int i = 3; i < 5; i++) {
		a = obs_of(r, "arp", i);
		CHECK(a && !strcmp(s(a, "maker"), "espressif") && cJSON_IsTrue(cJSON_GetObjectItem(a, "silent")) &&
		      !strcmp(s(a, "mac_batch"), "24:0a:c4:00:10:00"));
	}

	const cJSON *m = mdns_of(r, "Living Room._googlecast._tcp.local");
	CHECK(m && !strcmp(s(m, "hostname"), "chromecast-1.local") && !strcmp(s(m, "ip"), "192.168.1.23") && n(m, "port") == 8009);
	CHECK(m && strstr(s(m, "txt"), "md=CCv3") && !strchr(s(m, "txt"), 0x01));
	/* each service gets its own host's address and port, whatever came first and however the names overlap */
	m = mdns_of(r, "othercam._http._tcp.local");
	CHECK(m && !strcmp(s(m, "hostname"), "othercam.local") && !strcmp(s(m, "ip"), "192.168.1.31") && n(m, "port") == 80);
	m = mdns_of(r, "cam._http._tcp.local");
	CHECK(m && !strcmp(s(m, "hostname"), "cam.local") && !strcmp(s(m, "ip"), "192.168.1.30") && n(m, "port") == 8080);
	m = mdns_of(r, "cam-admin._http._tcp.local");
	CHECK(m && !strcmp(s(m, "ip"), "192.168.1.30") && n(m, "port") == 8443);
	CHECK(n(cJSON_GetObjectItem(src, "mdns"), "listen_ms") == 3000 && n(cJSON_GetObjectItem(src, "mdns"), "found") == 4);

	const cJSON *u = obs_of(r, "ssdp", 0);
	CHECK(u && !strcmp(s(u, "ip"), "192.168.1.1") && !strcmp(s(u, "location"), "http://192.168.1.1:5000/rootDesc.xml"));
	CHECK(u && !strcmp(s(u, "st"), "upnp:rootdevice") && !strcmp(s(u, "usn"), "uuid:abcd::upnp:rootdevice") &&
	      strstr(s(u, "server"), "MiniUPnPd"));
	const cJSON *w = obs_of(r, "wsd", 0);
	CHECK(w && !strcmp(s(w, "types"), "wsdp:Device pri:Printer") && !strcmp(s(w, "ip"), "192.168.1.40"));
	const cJSON *sn = obs_of(r, "snmp", 0);
	CHECK(sn && !strcmp(s(sn, "raw"), "Router"));
	const cJSON *nb = obs_of(r, "netbios", 0);
	CHECK(nb && !strcmp(s(nb, "raw"), "NAS-BOX<00>;WORKGROUP<00>") && !strcmp(s(nb, "ip"), "192.168.1.50"));
	/* the plug once though asked twice, decrypted, its location left out; the junk on Tuya's port and the deep
	 * Govee answer ignored */
	const cJSON *v = obs_of(r, "vendor", 0);
	CHECK(v && !strcmp(s(v, "protocol"), "kasa") && !strcmp(s(v, "ip"), "192.168.1.70") && n(v, "port") == 9999 &&
	      !strcmp(s(v, "model"), "HS100(US)") && !strcmp(s(v, "name"), "Lamp") && !strcmp(s(v, "mac"), "50:C7:BF:00:00:01") &&
	      !cJSON_GetObjectItem(v, "latitude_i"));
	CHECK(!obs_of(r, "vendor", 1) && n(cJSON_GetObjectItem(src, "vendor"), "found") == 1 &&
	      n(cJSON_GetObjectItem(src, "vendor"), "listen_ms") == 6000);
	CHECK(s_open_now == 0 && s_open_max == 6);   /* the vendor source's six at once, every one closed */
	cJSON_Delete(r);
}

static void test_filter_fallback(void)
{
	lc_net_info_t net = {IP(192, 168, 1, 77), IP(255, 255, 255, 0), IP(192, 168, 1, 1)};
	s_port5353_taken = true;   /* the mDNS port in use: any port instead */
	cJSON *p = cJSON_Parse("{\"sources\":[\"mdns\",\"ssdp\"]}");
	cJSON *r = lc_disc_run(&s_ops, &net, p);
	const cJSON *src = cJSON_GetObjectItem(r, "sources");
	CHECK(cJSON_GetArraySize((cJSON *)src) == 2 && cJSON_GetObjectItem(src, "mdns") && !cJSON_GetObjectItem(src, "arp"));
	CHECK(obs_of(r, "mdns", 0) && obs_of(r, "ssdp", 0) && !obs_of(r, "arp", 0));
	CHECK(!cJSON_GetObjectItem(obs_of(r, "arp", 0), "silent"));
	cJSON_Delete(p);
	cJSON_Delete(r);
	s_port5353_taken = false;
	/* a probe that couldn't be sent: the run isn't complete */
	s_fail_port = 1900;
	p = cJSON_Parse("{\"sources\":[\"ssdp\"]}");
	r = lc_disc_run(&s_ops, &net, p);
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "ok")) && cJSON_IsFalse(cJSON_GetObjectItem(r, "complete")) &&
	      cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "sources"), "ssdp"), "truncated")));
	cJSON_Delete(p);
	cJSON_Delete(r);
	s_fail_port = 0;
}

static void test_names(void)
{
	uint8_t b[64];
	char out[64];
	int len = lc_dns_encode_name("_hap._tcp.local", b, sizeof(b));
	CHECK(len == 17 && b[0] == 4 && b[5] == 4 && b[10] == 5 && b[16] == 0);
	CHECK(lc_dns_decode_name(b, len, 0, out, sizeof(out)) == len && !strcmp(out, "_hap._tcp.local"));
	/* a compression pointer back to offset 5, and a pointer to itself */
	uint8_t c[] = {4, 'h', 'o', 's', 't', 5, 'l', 'o', 'c', 'a', 'l', 0, 3, 'w', 'w', 'w', 0xc0, 5, 0xc0, 18};
	CHECK(lc_dns_decode_name(c, sizeof(c), 12, out, sizeof(out)) == 6 && !strcmp(out, "www.local"));
	CHECK(lc_dns_decode_name(c, sizeof(c), 18, out, sizeof(out)) == 2 && !out[0]);   /* the loop ends, as the ESP32 Home Link does */
	char t[] = "ok\x01\x7f\xc3\xa9!";
	lc_sanitize_ascii(t);
	CHECK(!strchr(t, 0x01) && !strchr(t, 0x7f) && strstr(t, "ok") && strchr(t, '!'));
}

int main(void)
{
	test_names();
	test_all();
	test_filter_fallback();
	printf("test_disc: %s\n", s_fails ? "FAILED" : "ok");
	return s_fails ? 1 : 0;
}
