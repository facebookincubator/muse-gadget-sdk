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

#pragma once

// lwIP builds each new segment with MIN(pcb->mss, snd_wnd_max / 2), falling
// back to pcb->mss when it has never seen a window, and never rebuilds what is
// already queued. tcp_write() then asserts that the queued tail still fits:
//
//     LWIP_ASSERT("mss_local is too small", mss_local >= last_unsent->len + optlen)
//
// ESP-IDF keeps lwIP's assertions on (CONFIG_LWIP_ESP_LWIP_ASSERT) and routes
// a failure to the panic handler, so a peer that lowers that size under
// queued output reboots the chip. Both inputs to it come from the peer:
//
// - the maximum-segment-size option, which lwIP's parser takes from any
//   segment (core/tcp_in.c, tcp_parseopt: the window-scale and timestamp
//   options are guarded by `flags & TCP_SYN`, MSS is not), though RFC 9293
//   3.7.1 allows it only in the initial connection request;
// - the advertised window, through snd_wnd_max / 2: a peer whose handshake
//   advertised no window at all gets segments sized by pcb->mss, and its
//   first small window then sizes them below what is already queued. The
//   second assertion a few lines on ("inconsistent oversize vs. space") goes
//   the same way, over the room lwIP preallocated with that queued tail
//   (pcb->unsent_oversize; ESP-IDF builds with LWIP_NETIF_TX_SINGLE_PBUF, so
//   a queued write always has some).
//
// Any peer that can reach an open port can do either, with no authentication
// of ours: the Wi-Fi video port (muse_video_wifi.c, TCP 7766) writes its hello
// as soon as a LAN peer connects, so there is output of ours to shrink
// underneath. So, before lwIP reads either field:
//
// - a segment carrying the option outside a handshake is refused outright;
//   nothing a conformant peer sends looks like that;
// - a window that would size new segments below the queued tail leaves
//   snd_wnd_max where sizing already is. snd_wnd_max feeds nothing but
//   tcp_write()'s mss_local, so the peer's window itself still governs what
//   the gadget sends, byte for byte: queued output drains on the peer's
//   window as it always did, and only lwIP's own "don't build segments
//   bigger than half the largest window" heuristic is held back, exactly as
//   it already is before any window arrives.
//
// tests/test_lwip_tcp_options.py runs both against ESP-IDF's own lwIP.

#include <stdbool.h>
#include <stdint.h>
#include "lwip/def.h"
#include "lwip/err.h"
#include "lwip/pbuf.h"
#include "lwip/prot/tcp.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h"

#if LWIP_TCP

#define TCP_RESIZE_OPT_EOL 0x00
#define TCP_RESIZE_OPT_NOP 0x01
#define TCP_RESIZE_OPT_MSS 0x02

// The options are the first opt1len bytes after the header, then the rest at
// opt2 (lwIP splits them when a packet arrives in more than one pbuf).
static inline uint8_t tcp_resize_opt_byte(const struct tcp_hdr *hdr, u16_t opt1len,
                                          const u8_t *opt2, u16_t i) {
    return i < opt1len ? ((const u8_t *)(hdr + 1))[i] : opt2[i - opt1len];
}

static inline bool tcp_resize_has_mss(const struct tcp_hdr *hdr, u16_t optlen, u16_t opt1len,
                                      const u8_t *opt2) {
    u16_t i = 0;
    while (i < optlen) {
        u8_t kind = tcp_resize_opt_byte(hdr, opt1len, opt2, i);
        if (kind == TCP_RESIZE_OPT_EOL) return false;   // where lwIP's parser stops too
        if (kind == TCP_RESIZE_OPT_NOP) { i++; continue; }
        if ((u16_t)(i + 1) >= optlen) return false;     // a kind with no length: lwIP reads no further
        if (kind == TCP_RESIZE_OPT_MSS) return true;
        u8_t len = tcp_resize_opt_byte(hdr, opt1len, opt2, (u16_t)(i + 1));
        if (len < 2 || (u16_t)(i + len) > optlen) return false;   // malformed: lwIP gives up too
        i = (u16_t)(i + len);
    }
    return false;
}

// The size tcp_write() needs to keep: the tail of the unsent queue, the
// options that segment carries, and the room preallocated past it
// (LWIP_TCP_OPT_LENGTH_SEGMENT is tcp_out.c's own, and adds only the
// output-option hook, which the firmware doesn't install). This is the size
// lwIP built that tail with, so pcb->mss is never below it.
static inline u16_t tcp_resize_queued_tail(const struct tcp_pcb *pcb) {
    const struct tcp_seg *last = pcb->unsent;
    if (last == NULL) return 0;
    while (last->next != NULL) last = last->next;
    u16_t len = (u16_t)(last->len + LWIP_TCP_OPT_LENGTH(last->flags));
#if TCP_OVERSIZE
    len = (u16_t)(len + pcb->unsent_oversize);
#endif
    return len;
}

// ERR_OK lets lwIP have the segment; anything else drops it.
static inline err_t tcp_resize_guard_input(struct tcp_pcb *pcb, struct tcp_hdr *hdr, u16_t optlen,
                                           u16_t opt1len, u8_t *opt2, struct pbuf *p) {
    (void)p;
    if (pcb->state == LISTEN) return ERR_OK;   // a listening pcb is a smaller struct, and a SYN's
                                               // options and window are the handshake's own
    u8_t flags = TCPH_FLAGS(hdr);
    if (flags & TCP_SYN) return ERR_OK;
    if (optlen && tcp_resize_has_mss(hdr, optlen, opt1len, opt2)) return ERR_VAL;
    tcpwnd_size_t wnd = SND_WND_SCALE(pcb, hdr->wnd);
    if (wnd > pcb->snd_wnd_max) {
        tcpwnd_size_t keep = (tcpwnd_size_t)(tcp_resize_queued_tail(pcb) * 2);
        if (pcb->snd_wnd_max < keep) {
            pcb->snd_wnd_max = keep;   /* sizing only; snd_wnd is untouched */
        }
    }
    return ERR_OK;
}

#define LWIP_HOOK_TCP_INPACKET_PCB(pcb, hdr, optlen, opt1len, opt2, p)                             \
    tcp_resize_guard_input(pcb, hdr, optlen, opt1len, opt2, p)

#endif /* LWIP_TCP */
