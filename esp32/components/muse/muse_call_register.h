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

/*
 * A voice call's hold on the device's commands. Muse takes the device that registered on a call's own connection as
 * the calling device: it reads that registration once, when it admits the call (POST /api/gadget/voice/calls), to
 * list the device's commands for the call, and Muse's commands during the call go there. The voice session's call
 * runs on its own connection, not Link's, so before the call starts the session opens POST /api/gadget/control there
 * and sends Link's own link.register (same node, commands and metadata), and waits for the answer, at most
 * MUSE_CR_REGISTER_WAIT_US from the start's first link.register: registered then, the call lists the device's
 * commands. While the call runs it answers the link.invoke frames that come there.
 *
 * Muse keeps the newest registration of a node, says nothing to the connection it took the node from, and drops the
 * node with the stream or connection that holds it. So, both ways:
 *  - Link's own session is never told it lost the node, and needs to do nothing about it: its stream stays open, and
 *    a command Muse sent it before the call registered is still answered there (Muse takes a command's answer from
 *    any of the device's connections, once).
 *  - When the call ends, Link's own session registers again (hand_back), retried while it isn't answered (at most
 *    MUSE_CR_HANDBACK_TRIES, MUSE_CR_HANDBACK_TRY_US apart); once it is, the control stream stays open
 *    MUSE_CR_LINGER_US more, for a command Muse sent here before Link took the node back, then closes.
 *  - When the call's control stream or connection goes first, Link's own session registers again at once, with the
 *    same retries (the node is offline until it does). An answer none of which went on the call's stream goes
 *    through Link's own session (forward); one part of which may have gone goes nowhere else.
 *  - A call that starts while Link is still taking the last call's commands back registers at once, on the same
 *    stream; if Link's registration is answered after it, the call registers again.
 * Registration failing, refused or unanswered never stops the call: it goes on with the commands on Link's session.
 *
 * The platform owns the commands (muse_call_register_set_platform), in a build with
 * CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER. Without the option (as on every board here, and in any build that doesn't
 * define it), none of this is built and calls don't register, as without a platform. This file is the protocol half, with no ESP-IDF in it (tests/test_muse_call_register.py); the
 * session's half is in muse_chat_session.cpp.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_CR_ID_MAX 40
#define MUSE_CR_MSG_MAX (64 * 1024)                  /* the largest control message taken on the call's connection */
#define MUSE_CR_REGISTER_WAIT_US (1500 * 1000LL)     /* link.register answered by then, or the call goes on without */
#define MUSE_CR_HANDBACK_TRIES 3                     /* Link's own link.register again: asked at most this often ... */
#define MUSE_CR_HANDBACK_TRY_US (1000 * 1000LL)      /* ... this far apart, while unanswered */
#define MUSE_CR_LINGER_US (500 * 1000LL)             /* the control stream open this long after Link took the node back */

/* The platform's half. Each returned string is malloc'd JSON (one whole control message), freed by the caller. Called
 * on the voice session's task. */
typedef struct {
    /* Link's link.register, with its "id" copied to id, for the voice session's server (host) and VM (vm_id); NULL
     * when Link isn't registered there (another server, VM or account, not paired, Link down): the call doesn't
     * register. Compare both: on a full-UI board the server, VM and token can be set by hand. */
    char *(*message)(const char *host, const char *vm_id, char id[MUSE_CR_ID_MAX]);
    /* One link.invoke (json, len) that came on the call's connection: its link.result, or NULL when it answers later
     * (later()) or nothing is to be sent. */
    char *(*invoke)(const char *json, size_t len);
    /* A later answer to a command that came on the call's connection, or NULL. Once the call has let go of the
     * commands (hand_back), the platform sends later answers through Link's own session instead: none come here. */
    char *(*later)(void);
    /* The call let go of the commands: Link's own session registers again. false: it can't now (it's down; it
     * registers when it reconnects). *seq is for handed_back(). Asked again while unanswered (MUSE_CR_HANDBACK_TRIES). */
    bool (*hand_back)(unsigned *seq);
    bool (*handed_back)(unsigned seq);
    /* An answer (one link.result) the call's connection couldn't carry: Link's own session sends it. false: it can't
     * (the answer is lost). May be NULL. */
    bool (*forward)(const char *json);
    /* Link's own fresh registrations so far (a reconnect): one during the call took the node back, so the call
     * registers again. */
    unsigned (*link_registrations)(void);
} muse_call_register_platform_t;

/* Once, before the session starts (the platform's own storage: kept, not copied). */
void muse_call_register_set_platform(const muse_call_register_platform_t *platform);
const muse_call_register_platform_t *muse_call_register_platform(void);

typedef enum {
    MUSE_CR_NONE,         /* not registered on the call's connection */
    MUSE_CR_SENT,         /* sent, unanswered: the call waits for it, up to MUSE_CR_REGISTER_WAIT_US */
    MUSE_CR_OWNS,         /* accepted: the device's commands come on the call's connection */
    MUSE_CR_UNANSWERED,   /* no answer in time: the call went on (a late answer may still come) */
    MUSE_CR_REFUSED,      /* refused, or couldn't be sent: the call goes on, the commands stay with Link */
    MUSE_CR_HANDING_BACK, /* the call is over: Link registers again, then (MUSE_CR_LINGER_US on) the stream closes */
} muse_cr_state_t;

/* The node is, or may be, registered on the call's connection: Link must take it back. */
bool muse_cr_held(muse_cr_state_t st);
/* Whether a call waiting on this registration may be placed now. */
bool muse_cr_settled(muse_cr_state_t st, int64_t sent_us, int64_t now_us);
/* An answer to the link.register (accepted or not); a late one after the call let go changes nothing. */
muse_cr_state_t muse_cr_answered(muse_cr_state_t st, bool accepted);
/* SENT past MUSE_CR_REGISTER_WAIT_US: UNANSWERED. */
muse_cr_state_t muse_cr_poll(muse_cr_state_t st, int64_t sent_us, int64_t now_us);

/* Link's own session taking the node back (hand_back), with its retries. */
typedef struct {
    bool active;      /* asked, not answered yet */
    unsigned seq;     /* for handed_back() */
    int tries;        /* asked this often */
    int64_t next_us;  /* asked again then, unanswered */
} muse_cr_handback_t;

typedef enum {
    MUSE_CR_HB_WAITING,   /* asked, unanswered: poll again */
    MUSE_CR_HB_DONE,      /* Link owns the node again */
    MUSE_CR_HB_DOWN,      /* Link is down: it registers when it reconnects */
    MUSE_CR_HB_GAVE_UP,   /* unanswered after MUSE_CR_HANDBACK_TRIES */
} muse_cr_hb_t;

/* Asks Link to take the node back (again from the first try, when it's already asking). */
muse_cr_hb_t muse_cr_handback_start(muse_cr_handback_t *h, const muse_call_register_platform_t *p, int64_t now_us);
/* Whether it has, asking again when a try went unanswered. Not active: DONE. */
muse_cr_hb_t muse_cr_handback_poll(muse_cr_handback_t *h, const muse_call_register_platform_t *p, int64_t now_us);
/* Asks no more (a new call took the node): the ask out is still watched, DONE if answered, GAVE_UP when its try
 * ends. */
void muse_cr_handback_last(muse_cr_handback_t *h);

typedef enum {
    MUSE_CR_ANSWER_NONE,   /* nothing sent (no answer, or lost) */
    MUSE_CR_ANSWER_CALL,   /* on the call's control stream */
    MUSE_CR_ANSWER_LINK,   /* through Link's own session (forward) */
} muse_cr_answer_t;

/* How one message went on the call's control stream. */
typedef enum {
    MUSE_CR_SEND_OK,       /* all of it */
    MUSE_CR_SEND_UNSENT,   /* none of it */
    MUSE_CR_SEND_BROKEN,   /* part of it may have gone: the stream is no use any more */
} muse_cr_send_t;

/* Sends one answer (link.result) to a command that came on the call's connection: on the call's control stream
 * (send(ctx, json)) while it's open, else through Link's own session if none of it went on the stream. Muse takes
 * one answer from any of the device's connections, so it goes at most once: never through Link after part of it may
 * have gone on the stream. */
muse_cr_answer_t muse_cr_answer(const muse_call_register_platform_t *p, const char *json, bool stream_open,
                                muse_cr_send_t (*send)(void *ctx, const char *json), void *ctx);

typedef enum {
    MUSE_CR_MSG_OTHER,      /* nothing for the call (an unknown message, a result for someone else) */
    MUSE_CR_MSG_ACCEPTED,   /* the link.register's answer: accepted */
    MUSE_CR_MSG_REFUSED,    /* the link.register's answer: refused */
    MUSE_CR_MSG_INVOKE,     /* a link.invoke: the platform answers it */
    MUSE_CR_MSG_UNPAIRED,   /* link.unpaired / node.unpaired: Link's session hears it and handles it */
    MUSE_CR_MSG_BAD,        /* not a JSON object */
} muse_cr_msg_t;

/* What one control message is. reg_id: the link.register in flight ("" none). An answer is refused when it carries an
 * "error" that isn't null or false, or "ok": false (as Link's own session reads its register answer). code (may be
 * NULL) gets a refusal's error code, printable ASCII, cut to code_cap. */
muse_cr_msg_t muse_cr_classify(const char *json, size_t len, const char *reg_id, char *code, size_t code_cap);

/* The control stream's framing: each message a little-endian u32 length, then that much JSON. */
typedef struct {
    uint8_t *buf;
    size_t len, cap;
    bool stopped;   /* fn asked for no more messages */
} muse_cr_decoder_t;

/* Feeds stream bytes, calling fn for each whole message (a zero-length one is skipped). fn returns false to stop: no
 * more messages are read, of these bytes or any fed later, until muse_cr_decoder_reset. fn must not reset or free
 * the decoder itself (stop, then reset once muse_cr_feed returns). false: a message over MUSE_CR_MSG_MAX, or no
 * memory (the stream is no use any more). */
bool muse_cr_feed(muse_cr_decoder_t *d, const uint8_t *data, size_t len,
                  bool (*fn)(void *ctx, const char *json, size_t len), void *ctx);
void muse_cr_decoder_reset(muse_cr_decoder_t *d);   /* frees its buffer, and reads again */

/* One message framed for the stream (malloc'd, *out_len bytes), or NULL. */
uint8_t *muse_cr_frame(const char *json, size_t *out_len);

#ifdef __cplusplus
}
#endif
