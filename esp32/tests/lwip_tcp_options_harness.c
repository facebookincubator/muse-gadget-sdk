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
 * The gadget's Wi-Fi video listener on ESP-IDF's own lwIP, driven by packets
 * from one LAN peer (tests/test_lwip_tcp_options.py).
 *
 * The listener here does what muse_video_wifi.c does to an unauthenticated
 * peer: accept_client() -> greet() writes a hello of up to 400 bytes as soon
 * as the peer connects, and on_json() answers a "status" message with a
 * buffer message, whether or not the Phone camera view is open.
 *
 * Cases: attack, attack-split (the peer's TCP options arrive in two pbufs),
 * attack-window (no option at all: a window that resizes what lwIP may build),
 * attack-oversize (a window that leaves room for the queued bytes but not for
 * the preallocated tail lwIP keeps with them), drain (a window update alone
 * must still release queued output), normal, synmss.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"

#define DEV_IP "192.168.5.10"
#define PEER_IP "192.168.5.99"
#define VIDEO_PORT 7766
#define PEER_PORT 46120

#define HELLO_LEN 400  /* muse_video_wifi.c greet(): uint8_t m[400] */
#define REPLY_LEN 96   /* its buffer message fits in m[96] */
#define SYNMSS_LEN 1200 /* more than the 536 the synmss case negotiates */

static struct netif s_nif;
static struct tcp_pcb *s_client;
static int s_writes_failed;
static u16_t s_hello_len = HELLO_LEN;

static u32_t s_rx_seq;
static u8_t s_rx_flags;
static u16_t s_rx_len;
static int s_rx_count;
static u16_t s_rx_maxlen;
static unsigned s_rx_bytes;

u32_t sys_now(void)
{
    static u32_t ms = 10000;
    return ms += 10;
}

/* ---- the wire ---------------------------------------------------------- */

static u16_t csum(const u8_t *b, size_t n, u32_t sum)
{
    for (size_t i = 0; i + 1 < n; i += 2) {
        sum += (u32_t)((b[i] << 8) | b[i + 1]);
    }
    if (n & 1) {
        sum += (u32_t)(b[n - 1] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (u16_t)(~sum & 0xffff);
}

static err_t dev_output(struct netif *netif, struct pbuf *p, const ip4_addr_t *dst)
{
    (void)netif;
    (void)dst;
    u8_t buf[1600];
    u16_t n = pbuf_copy_partial(p, buf, sizeof(buf), 0);
    if (n < 40) {
        return ERR_OK;
    }
    u16_t ihl = (u16_t)((buf[0] & 0x0f) * 4);
    u16_t total = (u16_t)((buf[2] << 8) | buf[3]);
    const u8_t *t = buf + ihl;
    u16_t thl = (u16_t)((t[12] >> 4) * 4);
    s_rx_seq = ((u32_t)t[4] << 24) | ((u32_t)t[5] << 16) | ((u32_t)t[6] << 8) | t[7];
    s_rx_flags = t[13];
    s_rx_len = (u16_t)(total - ihl - thl);
    s_rx_count++;
    s_rx_bytes += s_rx_len;
    if (s_rx_len > s_rx_maxlen) {
        s_rx_maxlen = s_rx_len;
    }
    printf("  dev -> peer: flags 0x%02x seq %u len %u\n", s_rx_flags, (unsigned)s_rx_seq,
           (unsigned)s_rx_len);
    fflush(stdout);
    return ERR_OK;
}

static err_t dev_netif_init(struct netif *netif)
{
    netif->name[0] = 'v';
    netif->name[1] = '0';
    netif->output = dev_output;
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

/* One IPv4/TCP packet from the peer, with real checksums. With split, the
 * first pbuf ends two bytes into the TCP options, as it does when a driver
 * hands lwIP a chain. */
static void peer_send(u8_t flags, u32_t seq, u32_t ack, u16_t wnd, const u8_t *opts, u16_t optlen,
                      const u8_t *payload, u16_t paylen, int split)
{
    u8_t pkt[1600];
    u16_t thl = (u16_t)(20 + optlen);
    u16_t total = (u16_t)(20 + thl + paylen);
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x45;
    pkt[2] = (u8_t)(total >> 8);
    pkt[3] = (u8_t)total;
    pkt[4] = 0x61;
    pkt[5] = 0x20;
    pkt[6] = 0x40; /* DF */
    pkt[8] = 64;
    pkt[9] = 6;
    ip4_addr_t src, dst;
    ip4addr_aton(PEER_IP, &src);
    ip4addr_aton(DEV_IP, &dst);
    memcpy(pkt + 12, &src.addr, 4);
    memcpy(pkt + 16, &dst.addr, 4);
    u16_t ipsum = csum(pkt, 20, 0);
    pkt[10] = (u8_t)(ipsum >> 8);
    pkt[11] = (u8_t)ipsum;

    u8_t *t = pkt + 20;
    t[0] = (u8_t)(PEER_PORT >> 8);
    t[1] = (u8_t)PEER_PORT;
    t[2] = (u8_t)(VIDEO_PORT >> 8);
    t[3] = (u8_t)VIDEO_PORT;
    t[4] = (u8_t)(seq >> 24);
    t[5] = (u8_t)(seq >> 16);
    t[6] = (u8_t)(seq >> 8);
    t[7] = (u8_t)seq;
    t[8] = (u8_t)(ack >> 24);
    t[9] = (u8_t)(ack >> 16);
    t[10] = (u8_t)(ack >> 8);
    t[11] = (u8_t)ack;
    t[12] = (u8_t)((thl / 4) << 4);
    t[13] = flags;
    t[14] = (u8_t)(wnd >> 8);
    t[15] = (u8_t)wnd;
    if (optlen) {
        memcpy(t + 20, opts, optlen);
    }
    if (paylen) {
        memcpy(t + thl, payload, paylen);
    }
    u8_t pseudo[12];
    memcpy(pseudo, pkt + 12, 8);
    pseudo[8] = 0;
    pseudo[9] = 6;
    pseudo[10] = (u8_t)((thl + paylen) >> 8);
    pseudo[11] = (u8_t)(thl + paylen);
    u32_t sum = 0;
    for (int i = 0; i < 12; i += 2) {
        sum += (u32_t)((pseudo[i] << 8) | pseudo[i + 1]);
    }
    u16_t tsum = csum(t, (size_t)(thl + paylen), sum);
    t[16] = (u8_t)(tsum >> 8);
    t[17] = (u8_t)tsum;

    u16_t first = split && optlen > 2 ? (u16_t)(20 + 20 + 2) : total;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, first, PBUF_RAM);
    if (!p) {
        printf("  (out of pbufs)\n");
        exit(3);
    }
    pbuf_take(p, pkt, first);
    if (first < total) {
        struct pbuf *q = pbuf_alloc(PBUF_RAW, (u16_t)(total - first), PBUF_RAM);
        if (!q) {
            printf("  (out of pbufs)\n");
            exit(3);
        }
        pbuf_take(q, pkt + first, (u16_t)(total - first));
        pbuf_cat(p, q);
    }
    if (s_nif.input(p, &s_nif) != ERR_OK) {
        pbuf_free(p);
    }
    sys_check_timeouts();
}

/* ---- the listener, as muse_video_wifi.c has it ------------------------- */

static void write_msg(struct tcp_pcb *pcb, u8_t kind, u16_t len)
{
    u8_t m[SYNMSS_LEN];
    memset(m, 0x20, sizeof(m));
    m[0] = kind;
    m[1] = (u8_t)((len - 3) & 0xff);
    m[2] = (u8_t)((len - 3) >> 8);
    err_t e = tcp_write(pcb, m, len, TCP_WRITE_FLAG_COPY);
    if (e != ERR_OK) {
        s_writes_failed++;
        printf("  tcp_write: %d\n", e);
        return;
    }
    tcp_output(pcb);
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)arg;
    (void)err;
    if (!p) {
        tcp_close(pcb);
        s_client = NULL;
        return ERR_OK;
    }
    printf("  peer -> dev: %u bytes of control message\n", p->tot_len);
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    printf("  answering status\n");
    fflush(stdout);
    write_msg(pcb, 'B', REPLY_LEN);
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    (void)err;
    printf("  client connected (mss %u)\n", pcb->mss);
    s_client = pcb;
    tcp_recv(pcb, on_recv);
    tcp_nagle_disable(pcb);
    write_msg(pcb, 'H', s_hello_len);
    return ERR_OK;
}

/* ---- the peer's scripts ------------------------------------------------ */

/* A LAN peer's usual offer, over the gadget's own TCP_MSS: the connection runs at TCP_MSS. */
static const u8_t MSS_1460[] = { 0x02, 0x04, 0x05, 0xb4 };
static const u8_t MSS_536[] = { 0x02, 0x04, 0x02, 0x18 };
/* MSS 1, behind a NOP, after the kinds lwIP's parser walks past. */
static const u8_t MSS_1_LATE[] = { 0x01, 0x04, 0x02, 0x02, 0x04, 0x00, 0x01, 0x01 };
static const u8_t NO_MSS[] = { 0x01, 0x01, 0x04, 0x02 };
/* 'J' u16le(17) {"type":"status"}: muse_video_wire.c's control message */
static const u8_t STATUS[] = { 0x4a, 0x11, 0x00, '{', '"', 't', 'y', 'p', 'e', '"',
                               ':',  '"',  's',  't', 'a', 't', 'u', 's', '"', '}' };

#define C_ISN 0x61200001u

static u32_t handshake(const u8_t *syn_opts, u16_t syn_optlen, u16_t wnd)
{
    peer_send(0x02, C_ISN, 0, wnd, syn_opts, syn_optlen, NULL, 0, 0);
    if (!(s_rx_flags & 0x02)) {
        printf("FAIL: no SYN-ACK\n");
        exit(2);
    }
    u32_t sn = s_rx_seq + 1;
    peer_send(0x10, C_ISN + 1, sn, wnd, NULL, 0, NULL, 0, 0);
    return sn;
}

static int attack(int split)
{
    /* The peer's zero receive window keeps the hello the device wrote on
     * accept queued, unsent. */
    printf("[1] SYN, MSS 1460, window 0\n");
    u32_t sn = handshake(MSS_1460, sizeof(MSS_1460), 0);
    if (!s_client) {
        printf("FAIL: no connection\n");
        return 2;
    }
    u16_t mss = s_client->mss;
    printf("[2] hello queued; %d segments out\n", s_rx_count);
    printf("[3] established ACK/PSH carrying an MSS option of 1%s, and the status request\n",
           split ? ", options split across two pbufs" : "");
    peer_send(0x18, C_ISN + 1, sn, 0, MSS_1_LATE, sizeof(MSS_1_LATE), STATUS, sizeof(STATUS), split);
    if (!s_client) {
        printf("FAIL: the connection is gone\n");
        return 1;
    }
    if (s_client->mss != mss) {
        printf("FAIL: the peer resized the connection to %u\n", s_client->mss);
        return 1;
    }
    printf("[4] still up, mss %u, writes failed %d\n", s_client->mss, s_writes_failed);
    /* The same request without the option is an ordinary retransmission: the
     * device must still answer it. */
    peer_send(0x18, C_ISN + 1, sn, 8000, NO_MSS, sizeof(NO_MSS), STATUS, sizeof(STATUS), 0);
    if (s_rx_bytes < HELLO_LEN + REPLY_LEN) {
        printf("FAIL: the hello and the status reply didn't follow (%u bytes out)\n", s_rx_bytes);
        return 1;
    }
    printf("[5] hello and status reply out: %u bytes\n", s_rx_bytes);
    return 0;
}

/* No MSS option: the peer opens a window small enough that lwIP would build
 * segments shorter than the hello already queued (tcp_out.c sizes a segment
 * with MIN(pcb->mss, snd_wnd_max / 2), and snd_wnd_max only grows). */
static int attack_window(void)
{
    printf("[1] SYN, MSS 1460, window 0\n");
    u32_t sn = handshake(MSS_1460, sizeof(MSS_1460), 0);
    if (!s_client) {
        printf("FAIL: no connection\n");
        return 2;
    }
    printf("[2] hello queued; %d segments out\n", s_rx_count);
    printf("[3] established ACK/PSH, no options, window 100, and the status request\n");
    peer_send(0x18, C_ISN + 1, sn, 100, NULL, 0, STATUS, sizeof(STATUS), 0);
    if (!s_client) {
        printf("FAIL: the connection is gone\n");
        return 1;
    }
    printf("[4] still up, mss %u, writes failed %d\n", s_client->mss, s_writes_failed);
    /* A window that leaves room: everything queued goes out. */
    peer_send(0x10, C_ISN + 1 + sizeof(STATUS), sn, 8000, NULL, 0, NULL, 0, 0);
    if (s_rx_bytes < HELLO_LEN + REPLY_LEN) {
        printf("FAIL: the hello and the status reply didn't follow (%u bytes out)\n", s_rx_bytes);
        return 1;
    }
    printf("[5] hello and status reply out: %u bytes\n", s_rx_bytes);
    return 0;
}

/* A window that clears the queued bytes but not the room lwIP preallocated
 * with them (pcb->unsent_oversize; ESP-IDF builds with
 * LWIP_NETIF_TX_SINGLE_PBUF, so every queued write has some). */
static int attack_oversize(void)
{
    printf("[1] SYN, MSS 1460, window 0\n");
    u32_t sn = handshake(MSS_1460, sizeof(MSS_1460), 0);
    if (!s_client) {
        printf("FAIL: no connection\n");
        return 2;
    }
    printf("[2] hello queued; %d segments out\n", s_rx_count);
    printf("[3] established ACK/PSH, no options, window 1000, and the status request\n");
    peer_send(0x18, C_ISN + 1, sn, 1000, NULL, 0, STATUS, sizeof(STATUS), 0);
    if (!s_client) {
        printf("FAIL: the connection is gone\n");
        return 1;
    }
    printf("[4] still up, mss %u, writes failed %d\n", s_client->mss, s_writes_failed);
    peer_send(0x10, C_ISN + 1 + sizeof(STATUS), sn, 8000, NULL, 0, NULL, 0, 0);
    if (s_rx_bytes < HELLO_LEN + REPLY_LEN) {
        printf("FAIL: the hello and the status reply didn't follow (%u bytes out)\n", s_rx_bytes);
        return 1;
    }
    printf("[5] hello and status reply out: %u bytes\n", s_rx_bytes);
    return 0;
}

/* A window update on its own, with no data: the queued hello must go out, as
 * it does without the guard. */
static int drain(void)
{
    printf("[1] SYN, MSS 1460, window 0\n");
    u32_t sn = handshake(MSS_1460, sizeof(MSS_1460), 0);
    printf("[2] hello queued; %u bytes out\n", s_rx_bytes);
    printf("[3] window update to 512, nothing else\n");
    peer_send(0x10, C_ISN + 1, sn, 512, NULL, 0, NULL, 0, 0);
    if (s_rx_bytes < HELLO_LEN) {
        printf("FAIL: the hello stayed queued (%u bytes out)\n", s_rx_bytes);
        return 1;
    }
    printf("[4] hello out: %u bytes\n", s_rx_bytes);
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "attack";
    ip4_addr_t ip, mask, gw;
    ip4addr_aton(DEV_IP, &ip);
    ip4addr_aton("255.255.255.0", &mask);
    ip4addr_aton("192.168.5.1", &gw);

    lwip_init();
    netif_add(&s_nif, &ip, &mask, &gw, NULL, dev_netif_init, ip4_input);
    netif_set_default(&s_nif);
    netif_set_link_up(&s_nif);
    netif_set_up(&s_nif);
    struct tcp_pcb *l = tcp_new();
    tcp_bind(l, IP_ADDR_ANY, VIDEO_PORT);
    l = tcp_listen(l);
    tcp_accept(l, on_accept);
    printf("device %s:%d up, TCP_MSS %u, peer %s\n", DEV_IP, VIDEO_PORT, (unsigned)TCP_MSS, PEER_IP);

    if (!strcmp(mode, "attack")) {
        return attack(0);
    }
    if (!strcmp(mode, "attack-split")) {
        return attack(1);
    }
    if (!strcmp(mode, "attack-window")) {
        return attack_window();
    }
    if (!strcmp(mode, "attack-oversize")) {
        return attack_oversize();
    }
    if (!strcmp(mode, "drain")) {
        return drain();
    }
    if (!strcmp(mode, "normal")) {
        printf("[1] SYN, MSS 1460, window 8000\n");
        u32_t sn = handshake(MSS_1460, sizeof(MSS_1460), 8000);
        printf("[2] hello out: %d segments, largest %u bytes\n", s_rx_count, s_rx_maxlen);
        peer_send(0x18, C_ISN + 1, sn, 8000, NULL, 0, STATUS, sizeof(STATUS), 0);
        if (s_rx_bytes != HELLO_LEN + REPLY_LEN) {
            printf("FAIL: hello + status reply are %u bytes, not %u\n", s_rx_bytes,
                   (unsigned)(HELLO_LEN + REPLY_LEN));
            return 1;
        }
        printf("[3] status answered; %u bytes out\n", s_rx_bytes);
        return 0;
    }
    if (!strcmp(mode, "synmss")) {
        s_hello_len = SYNMSS_LEN;
        printf("[1] SYN, MSS 536, window 8000\n");
        handshake(MSS_536, sizeof(MSS_536), 8000);
        printf("[2] %u bytes out in %d segments, largest %u\n", (unsigned)SYNMSS_LEN, s_rx_count,
               s_rx_maxlen);
        if (s_rx_maxlen == 0 || s_rx_maxlen > 536) {
            printf("FAIL: a segment the SYN's MSS doesn't allow\n");
            return 1;
        }
        return 0;
    }
    printf("unknown case %s\n", mode);
    return 2;
}
