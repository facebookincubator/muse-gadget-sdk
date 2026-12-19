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
 * Muse chat turns on boards without PSRAM (CONFIG_MUSE_VOICE_SESSION=n). There's no room
 * for a second TLS and Noise connection or for MP3 decoding, so turns ride
 * Home Link's own session (muse_link_req_*) and replies are text only:
 * A live POST /chat/subscribe receives NDJSON replies while POST /chat/stream
 * uploads the note. Both use the existing device token and Link connection.
 * Lines are parsed without cJSON; bounded buffers keep internal RAM use small.
 */
#include "muse_chat.h"
#include "muse_chat_priv.h"
#include "muse_text.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "muse_link.h"
#include "muse_wifi.h"
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#include "muse_review.h"
#endif

static const char *TAG = "muse_chat_link";

#define MIC_RATE 16000
#define STAGE_BYTES 1536                /* PCM per body chunk: 2 KB of base64, 48 ms */
#define CHUNK_BYTES (STAGE_BYTES / 3 * 4)
#define ACK_MAX 2048
#define ROW_MAX 12288                   /* maximum subscription line gathered across frames */
#define TEXT_MAX 1024                   /* reply text kept for the captions */
#define EV_TEXT 72
/* A reply frame bigger than this board's session buffers: the session
 * reconnects, and the reply is in the Muse app. */
#define TOO_LONG "REPLY TOO LONG: SEE MUSE APP"
#define SEND_WAIT_MS 200               /* the press queues the pre-roll all at once */
#define SETTLE_US 3000000               /* quiet after a reply before the turn ends */
#define REPLY_TIMEOUT_US 60000000
#define READ_CHARS_PER_S 14             /* caption scroll, about speaking pace */


/* A reply being received on Link's session task, read by the voice task once done. */
typedef struct {
    uint32_t gen;       /* bumped per request; frames of older ones are dropped */
    int status;         /* HTTP status, -1 if the request died */
    bool done;
    bool overflow;
    size_t len;
    size_t cap;         /* fixed note ACK buffer; 0: subscription line, gathered only if split */
    char *body;
} rx_t;

/* A subscription event, decoded without allocating a JSON tree. */
typedef struct {
    char type[16];
    bool ready;         /* display_text_ready */
    bool clipped;       /* text was clipped at TEXT_MAX - 1 */
    bool emptied;       /* an empty display_text: its public view emptied on purpose */
    bool widgets;       /* its text was only widget references: a reply with nothing to show here */
    bool persisted;     /* the message's row (upserted by id), not a live done event standing in for one */
    bool fresh;         /* a final whose message wasn't queued before (s_queued): dropped unshown, it leaves it */
    uint64_t seq;
    char event[24];
    char msg[80];
    char reply_to[80];
    char after[80];     /* a reply naming no request: the user row it followed (its stream's, at its start) */
    char text[TEXT_MAX];
} row_t;

enum { RX_NOTE, RX_SUB, RX_COUNT };

typedef enum { T_IDLE, T_TALKING, T_ACK, T_REPLY } phase_t;

typedef struct {
    char text[EV_TEXT];
    muse_chat_ev_t type;
} ev_t;

static SemaphoreHandle_t s_rx_lock;
static rx_t s_rx[RX_COUNT];
static int64_t s_stream[RX_COUNT];      /* open request per slot, 0 none */
static QueueHandle_t s_events;
/* Subscription callback state, always under s_rx_lock. Keep the two newest
 * completed messages until the voice task drains them, including before ACK. */
static row_t s_row, s_delta, s_pending[2];
static unsigned s_pending_count;
/* Receive side, under s_rx_lock: the latest messages whose text went to the voice task and wasn't taken back since
 * (it shows the same latest LINK_IDS, so an emptied row of any it shows is passed on), and the latest emptied on
 * purpose and not given text since (their pieces don't count). */
#define LINK_IDS 8
#define LINK_QUEUED (LINK_IDS + 2)   /* the ones shown, and the two finals that can wait to be */
static char s_queued[LINK_QUEUED][80], s_gone[LINK_IDS][80];
/* The latest messages whose final went to the voice task, a widget-only one too (s_queued has only those with text):
 * their late pieces don't count, and one waiting goes if its row then names another request or is emptied. */
static char s_finals[LINK_QUEUED][80];
/* Take-backs waiting for the voice task, apart from the finals' queue so none is pushed out by others. */
static char s_retract[LINK_IDS][80];
static unsigned s_retract_count;

/* A list of n ids, the newest last. */
static bool ids_in(char (*ids)[80], unsigned n, const char *id)
{
    for (unsigned i = 0; i < n; i++) {
        if (!strcmp(ids[i], id)) return true;
    }
    return false;
}

/* The newest of ids, the oldest dropped; already there, it stays where it is. */
static void ids_add(char (*ids)[80], unsigned n, const char *id)
{
    if (ids_in(ids, n, id)) return;
    memmove(ids[0], ids[1], sizeof(ids[0]) * (n - 1));
    strlcpy(ids[n - 1], id, sizeof(ids[0]));
}

/* Drops id, the older ones moving up after it: the slot it frees is the next to go. */
static void ids_remove(char (*ids)[80], unsigned n, const char *id)
{
    for (unsigned i = n; i-- > 0;) {
        if (!strcmp(ids[i], id)) {
            memmove(ids[1], ids[0], sizeof(ids[0]) * i);
            ids[0][0] = '\0';
            return;
        }
    }
}
/* Each list by its own size. */
#define id_in(ids, id) ids_in((ids), sizeof(ids) / sizeof((ids)[0]), (id))
#define id_add(ids, id) ids_add((ids), sizeof(ids) / sizeof((ids)[0]), (id))
#define id_remove(ids, id) ids_remove((ids), sizeof(ids) / sizeof((ids)[0]), (id))
/* Rows are numbered in the chat's order, apart from live events, and Muse's row keeps the number
 * it took when it started, so a newer user row can come first: each of the three keeps its own. */
static uint64_t s_last_seq, s_last_user_seq, s_last_reply_seq;
static bool s_early_evicted, s_skipped_big;
/* The newest user row (any, before the ACK names it): a reply naming no request after another message's row may
 * be its answer. */
static char s_user_row[80];
static char s_note_id[80], s_parent_id[80]; /* ACK IDs shared under s_rx_lock */
static muse_chat_rejected_t s_rejected;   /* under s_rx_lock */
/* The last replies naming no request taken for another message's: so are their pieces. */
static char s_declined[4][80];
static unsigned s_declines;
/* The last reply rows that named a request, as many as are shown: a later event of the same message naming none
 * names it too. */
static struct {
    char msg[80], reply_to[80];
} s_named[LINK_IDS];
static unsigned s_nameds;
/* Streams a newer one replaced, with the request each named and the user row each followed: their later pieces keep
 * them, and the ACK judges the ones naming no request too. */
static struct {
    char msg[80], after[80], reply_to[80];
} s_displaced[2];
static unsigned s_displaces;

static bool declined(const char *msg)
{
    for (int i = 0; i < 4; i++) {
        if (!strcmp(msg, s_declined[i])) return true;
    }
    return false;
}

/* The last replies taken for the note, as many as are shown: a later row of one naming no request is still ours (its
 * withdrawal too). */
static char s_owned[LINK_IDS][80];

static bool owned(const char *msg)
{
    return msg[0] && id_in(s_owned, msg);
}

static bool own(const char *msg)
{
    if (msg[0]) id_add(s_owned, msg);
    return true;
}

static void decline(const char *msg)
{
    strlcpy(s_declined[s_declines++ % 4], msg, sizeof(s_declined[0]));
}

/* Voice task only. */
static struct {
    phase_t phase;
    uint8_t *stage;                     /* PCM waiting for the next chunk */
    size_t stage_len;
    char *chunk;
    char note_id[80], parent_id[80], seen[LINK_IDS][80];
    size_t seen_from[LINK_IDS], seen_to[LINK_IDS];   /* each shown message's span in text, its separator included */
    unsigned seen_count;
    int64_t t_end, t_reply, t_show;
    bool quiet;   /* replied with widget references only: nothing shown yet */
    bool heard, replied;
    bool after_note;
    char error[EV_TEXT];                /* why the turn failed, repeated at the release */
    char text[TEXT_MAX];
    char shown[EV_TEXT];
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    uint32_t review;                    /* this turn's identity for reply review */
#endif
} s_turn;

/* ---- Subscription rows, read in place ---- */

typedef struct {
    const char *p, *end;
} scan_t;

static void skip_ws(scan_t *s)
{
    while (s->p < s->end && (*s->p == ' ' || *s->p == '\n' || *s->p == '\r' || *s->p == '\t')) {
        s->p++;
    }
}

static bool expect(scan_t *s, char c)
{
    skip_ws(s);
    if (s->p < s->end && *s->p == c) {
        s->p++;
        return true;
    }
    return false;
}

static int hex4(const char *p)
{
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v = v << 4 | (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                      : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0);
    }
    return v;
}

/* Reads the string at s->p into out (may be NULL), cut to fit on a character boundary. */
static bool read_string(scan_t *s, char *out, size_t cap, bool *was_clipped)
{
    if (s->p >= s->end || *s->p != '"') {
        return false;
    }
    size_t n = 0;
    bool clipped = false;
    for (s->p++; s->p < s->end && *s->p != '"'; s->p++) {
        char buf[4];
        size_t len = 1;
        buf[0] = *s->p;
        if (*s->p == '\\' && ++s->p < s->end) {
            switch (*s->p) {
            case 'n': buf[0] = '\n'; break;
            case 't': buf[0] = ' '; break;
            case 'r': buf[0] = ' '; break;
            case 'b': case 'f': buf[0] = ' '; break;
            case 'u': {
                if (s->end - s->p < 5) {
                    return false;
                }
                uint32_t c = hex4(s->p + 1);
                s->p += 4;
                if (c >= 0xD800 && c < 0xDC00) {
                    if (s->end - s->p < 7 || s->p[1] != '\\' || s->p[2] != 'u') return false;
                    uint32_t low = hex4(s->p + 3);
                    if (low < 0xDC00 || low > 0xDFFF) return false;
                    c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                    s->p += 6;
                } else if (c >= 0xDC00 && c <= 0xDFFF) {
                    return false;
                }
                if (c < 0x80) {
                    buf[0] = (char)c;
                } else if (c < 0x800) {
                    buf[0] = (char)(0xC0 | c >> 6);
                    buf[1] = (char)(0x80 | (c & 63));
                    len = 2;
                } else if (c < 0x10000) {
                    buf[0] = (char)(0xE0 | c >> 12);
                    buf[1] = (char)(0x80 | (c >> 6 & 63));
                    buf[2] = (char)(0x80 | (c & 63));
                    len = 3;
                } else {
                    buf[0] = (char)(0xF0 | c >> 18);
                    buf[1] = (char)(0x80 | (c >> 12 & 63));
                    buf[2] = (char)(0x80 | (c >> 6 & 63));
                    buf[3] = (char)(0x80 | (c & 63));
                    len = 4;
                }
                break;
            }
            default: buf[0] = *s->p; break;   /* \" \\ \/ */
            }
        }
        if (out && !clipped && n + len < cap) {
            memcpy(out + n, buf, len);
            n += len;
        } else if (out) {
            clipped = true;
        }
    }
    if (out && cap) {
        if (clipped && n) {
            size_t start = n - 1;
            while (start && ((unsigned char)out[start] & 0xC0) == 0x80) start--;
            unsigned char lead = (unsigned char)out[start];
            size_t need = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
            if (n - start < need) n = start;
        }
        out[n] = '\0';
    }
    if (was_clipped && clipped) {
        *was_clipped = true;
    }
    if (s->p >= s->end) {
        return false;
    }
    s->p++;
    return true;
}

static bool skip_value(scan_t *s);
static bool read_field(scan_t *s, char *out, size_t cap);

/* Reads a message id at s into out, cut to fit: the id it's known by whichever form names it (muse_chat_message_key();
 * the canonical prefix alone stays as it is), so both forms of a long id are cut alike. Anything else is skipped. */
static bool read_id(scan_t *s, char *out, size_t cap)
{
    char id[80 + sizeof(MUSE_CHAT_ROW_PREFIX) - 1];
    if (s->p >= s->end || *s->p != '"') {
        return skip_value(s);
    }
    if (!read_field(s, id, sizeof(id))) {
        return false;
    }
    const char *key = muse_chat_message_key(id);
    strlcpy(out, key ? key : id, cap);
    return true;
}

/* Reads the object at s, calling field() for each member with s at its value; field() steps over the value. */
static bool each_member(scan_t *s, bool (*field)(scan_t *s, const char *key, void *ctx), void *ctx)
{
    if (!expect(s, '{')) {
        return false;
    }
    if (expect(s, '}')) {
        return true;
    }
    do {
        char key[16];
        skip_ws(s);
        if (s->p >= s->end || *s->p != '"' || !read_field(s, key, sizeof(key)) || !expect(s, ':')) {
            return false;   /* a key that isn't a string: not an object this reads */
        }
        skip_ws(s);
        if (!field(s, key, ctx)) {
            return false;
        }
    } while (expect(s, ','));
    return expect(s, '}');
}

/* A transcript text block: its type and recipient, and where its text is. */
typedef struct {
    char type[8], to[16];
    scan_t text;
} block_t;

static bool block_field(scan_t *s, const char *key, void *ctx)
{
    block_t *b = ctx;
    bool string = s->p < s->end && *s->p == '"';
    if (string && !strcmp(key, "type")) return read_field(s, b->type, sizeof(b->type));
    if (string && !strcmp(key, "recipient")) return read_field(s, b->to, sizeof(b->to));
    if (string && !strcmp(key, "text")) b->text = *s;
    return skip_value(s);
}

/* A row's content list (at s): its reply text blocks, never commentary, one line each, into out (NULL: only checks
 * it can be read). False when it isn't a list, which says nothing. */
static bool read_blocks(scan_t s, char *out, size_t cap, bool *was_clipped)
{
    if (!expect(&s, '[')) {
        return false;
    }
    if (out) out[0] = '\0';
    if (expect(&s, ']')) {
        return true;
    }
    do {
        block_t b = {0};
        skip_ws(&s);
        if (s.p < s.end && *s.p != '{' ? !skip_value(&s) : !each_member(&s, block_field, &b)) {
            return false;
        }
        if (!out || strcmp(b.type, "text") || !b.text.p || !strcasecmp(b.to, "commentary")) continue;
        size_t used = strlen(out);
        bool separated = used && used + 1 < cap;
        if (separated) {
            out[used++] = '\n';
        }
        if (b.text.p < b.text.end && *b.text.p == '"') {
            read_string(&b.text, out + used, cap - used, was_clipped);   /* read once already */
        }
        if (separated && !out[used]) {
            out[used - 1] = '\0';   /* an empty block adds nothing */
        }
    } while (expect(&s, ','));
    return expect(&s, ']');
}

/* One transcript row: its role and id, and where its content is. */
typedef struct {
    char role[16], id[80];
    scan_t content;
} trow_t;

static bool trow_field(scan_t *s, const char *key, void *ctx)
{
    trow_t *t = ctx;
    bool string = s->p < s->end && *s->p == '"';
    if (string && !strcmp(key, "role")) return read_field(s, t->role, sizeof(t->role));
    if (string && !strcmp(key, "id")) return read_id(s, t->id, sizeof(t->id));
    if (!strcmp(key, "content")) t->content = *s;
    return skip_value(s);
}

typedef struct {
    const char *msg;
    bool found;         /* the message's own row: the last one counts */
    scan_t content;     /* its content, if it has any */
} transcript_t;

static bool transcript_field(scan_t *s, const char *key, void *ctx)
{
    transcript_t *t = ctx;
    if (strcmp(key, "messages") || s->p >= s->end || *s->p != '[') return skip_value(s);
    s->p++;
    if (expect(s, ']')) return true;
    do {
        trow_t row = {0};
        skip_ws(s);
        if (s->p < s->end && *s->p != '{' ? !skip_value(s) : !each_member(s, trow_field, &row)) {
            return false;
        }
        /* Only the message's own row (either form of its id names it), even one with no reply text, so another
         * message's text is never read in its place. */
        if (!strcmp(row.role, "assistant") && muse_chat_message_key(row.id) && !strcmp(row.id, t->msg)) {
            t->found = true;
            t->content = row.content;
        }
    } while (expect(s, ','));
    return expect(s, ']');
}

/* The transcript at s for r's message: a transcript string as it is, else its own row's reply text ("" for a row with
 * none: emptied on purpose). False, with r->text as it was, when there's no row of the message it can read. */
static bool read_transcript(scan_t s, row_t *r)
{
    skip_ws(&s);
    if (s.p < s.end && *s.p == '"') {
        r->clipped = false;
        return read_string(&s, r->text, sizeof(r->text), &r->clipped);
    }
    transcript_t t = { .msg = r->msg };
    if (s.p >= s.end || *s.p != '{' || !each_member(&s, transcript_field, &t) || !t.found || !t.content.p ||
        !read_blocks(t.content, NULL, 0, NULL)) {
        return false;   /* no row of the message it can read */
    }
    r->clipped = false;
    return read_blocks(t.content, r->text, sizeof(r->text), &r->clipped);
}

/* Steps over one value: a string, number, literal, or a whole object or array. */
static bool skip_value(scan_t *s)
{
    int depth = 0;
    skip_ws(s);
    while (s->p < s->end) {
        char c = *s->p;
        if (c == '"') {
            if (!read_string(s, NULL, 0, NULL)) {
                return false;
            }
        } else if (c == '{' || c == '[') {
            depth++;
            s->p++;
        } else if (c == '}' || c == ']') {
            if (!depth) {
                return true;
            }
            depth--;
            s->p++;
        } else if (c == ',' && !depth) {
            return true;
        } else {
            s->p++;
        }
        if (!depth && (c == '"' || c == '}' || c == ']')) {
            return true;
        }
    }
    return false;
}

/* Reads a string member's value into out; anything else (null) is skipped. */
static bool read_field(scan_t *s, char *out, size_t cap)
{
    skip_ws(s);
    return s->p < s->end && *s->p == '"' ? read_string(s, out, cap, NULL) : skip_value(s);
}

static bool parse_row(scan_t *s, row_t *r, scan_t *payload, bool strip_widgets)
{
    if (!expect(s, '{')) {
        return false;
    }
    if (expect(s, '}')) {
        return true;
    }
    unsigned text_rank = 0;
    bool have_id = false, have_parent = false;
    scan_t transcript = {0};
    do {
        char key[24];
        skip_ws(s);
        if (!read_string(s, key, sizeof(key), NULL) || !expect(s, ':')) {
            return false;
        }
        skip_ws(s);
        bool ok;
        bool string = s->p < s->end && *s->p == '"';
        if (payload && !strcmp(key, "payload")) {
            *payload = *s;
            ok = skip_value(s);
        } else if (payload && !strcmp(key, "type")) {
            ok = read_field(s, r->type, sizeof(r->type));
        } else if (payload && !strcmp(key, "seq")) {
            for (r->seq = 0; s->p < s->end && *s->p >= '0' && *s->p <= '9'; s->p++) {
                r->seq = r->seq * 10 + (*s->p - '0');
            }
            ok = skip_value(s);
        } else if (!strcmp(key, "display_text_ready")) {
            r->ready = s->p < s->end && *s->p == 't';
            ok = skip_value(s);
        } else if (!strcmp(key, "transcript")) {
            transcript = *s;
            ok = skip_value(s);
        } else if (payload && (!strcmp(key, "event_name") || !strcmp(key, "event"))) {
            ok = read_field(s, r->event, sizeof(r->event));
        } else if (!strcmp(key, "message_id") || (!have_id && !strcmp(key, "id"))) {
            ok = read_id(s, r->msg, sizeof(r->msg));
            have_id |= string && !strcmp(key, "message_id");
        } else if (!strcmp(key, "reply_to_message_id") || (!have_parent && !strcmp(key, "parent_message_id"))) {
            ok = read_id(s, r->reply_to, sizeof(r->reply_to));
            have_parent |= string && !strcmp(key, "reply_to_message_id");
        } else if (!strcmp(key, "display_text") || !strcmp(key, "content") || !strcmp(key, "text")) {
            unsigned rank = !strcmp(key, "display_text") ? 3 : !strcmp(key, "content") ? 2 : 1;
            if (string && rank >= text_rank) {
                r->clipped = false;
                ok = read_string(s, r->text, sizeof(r->text), &r->clipped);
                if (rank > text_rank) text_rank = rank;
                if (ok) {
                    if (rank == 3) r->emptied = !r->text[0];   /* emptied on purpose: the raw value, as on PSRAM */
                    r->widgets = false;
                    if (strip_widgets && r->text[0]) {
                        muse_text_strip_widgets(r->text, r->clipped);
                        r->widgets = !r->text[0];
                    }
                }
            } else {
                ok = skip_value(s);
            }
        } else {
            ok = skip_value(s);
        }
        if (!ok) {
            return false;
        }
    } while (expect(s, ','));
    if (!expect(s, '}')) {
        return false;
    }
    /* A reply without display_text: the transcript says; content stands in only when it has no row for the message. */
    bool final = !strcmp(r->event, "message.assistant") || !strcmp(r->event, "delta.message_done");
    if (transcript.p && text_rank < 3 && final && read_transcript(transcript, r)) {
        r->emptied = !r->text[0];
        r->widgets = false;
        if (strip_widgets && r->text[0]) {
            muse_text_strip_widgets(r->text, r->clipped);
            r->widgets = !r->text[0];
        }
    }
    return true;
}

static bool parse_event(const char *data, size_t len)
{
    scan_t scan = { data, data + len }, payload = {0};
    memset(&s_row, 0, sizeof(s_row));
    s_row.ready = true;
    if (!parse_row(&scan, &s_row, &payload, false)) return false;
    skip_ws(&scan);
    if (scan.p != scan.end || strcmp(s_row.type, "event")) return false;
    bool strip = !strcmp(s_row.event, "message.assistant") || !strcmp(s_row.event, "delta.message_done");
    if (strip && s_row.text[0]) {
        muse_text_strip_widgets(s_row.text, s_row.clipped);
        s_row.widgets = !s_row.text[0];
    }
    return !payload.p || parse_row(&payload, &s_row, NULL, strip);
}

static bool ours(const char *msg)
{
    return !strcmp(msg, s_note_id) || !strcmp(msg, s_parent_id);
}

static bool related(const row_t *row)
{
    if (!strcmp(row->event, "message.user")) {
        return !s_note_id[0] || ours(row->msg);
    }
    if (muse_chat_is_rejected(&s_rejected, row->msg)) return false;
    if (!s_note_id[0]) return true;
    if (!row->reply_to[0]) {
        if (owned(row->msg)) return true;
        /* After another message's row: maybe its answer. Not rejected: a row naming the note still is ours. */
        if (declined(row->msg)) return false;
        if (row->after[0] && !ours(row->after)) {
            decline(row->msg);
            return false;
        }
        /* After overflow, parentless events must match a correlated delta. */
        bool ok = !s_rejected.overflow || (!strcmp(row->msg, s_delta.msg) && s_delta.reply_to[0]
            && (!strcmp(s_delta.reply_to, s_note_id) || !strcmp(s_delta.reply_to, s_parent_id)));
        return ok && own(row->msg);
    }
    if (!strcmp(row->reply_to, s_note_id) || !strcmp(row->reply_to, s_parent_id)) return own(row->msg);
    muse_chat_reject(&s_rejected, row->msg);
    return false;
}

/* Append whole UTF-8 characters even when the caption is already nearly full.
 * Returns true if text was clipped to fit cap. */
static bool text_append(char *out, size_t cap, const char *text)
{
    size_t used = strlen(out), n = strlen(text);
    bool clipped = false;
    if (n >= cap - used) {
        clipped = true;
        n = cap - used - 1;
        while (n && ((unsigned char)text[n] & 0xc0) == 0x80) n--;
    }
    memcpy(out + used, text, n);
    out[used + n] = 0;
    return clipped;
}

/* Its final went to the voice task (with text or widgets only). */
static bool finished(const char *msg)
{
    return id_in(s_queued, msg) || id_in(s_finals, msg);
}

/* Called with the receive lock held; never waits on the voice task. */
/* A message whose final went to the voice task: that final goes if it's still waiting, and the voice task takes back
 * whatever it showed of it. */
static void take_back(const char *msg)
{
    bool shown = id_in(s_queued, msg);   /* text of it: a widget-only final showed nothing to take back */
    id_remove(s_queued, msg);   /* taken back: not shown any more */
    id_remove(s_finals, msg);
    for (unsigned i = 0; i < s_pending_count; i++) {
        if (!strcmp(s_pending[i].msg, msg)) {
            bool fresh = s_pending[i].fresh;
            memmove(&s_pending[i], &s_pending[i + 1], (s_pending_count - i - 1) * sizeof(s_pending[0]));
            s_pending_count--;
            if (fresh) return;   /* never shown: nothing for the voice task to take back */
            break;
        }
    }
    if (!shown) return;   /* nor is there for a widget-only final */
    for (unsigned i = 0; i < s_retract_count; i++) {
        if (!strcmp(s_retract[i], msg)) return;
    }
    if (s_retract_count == LINK_IDS) {
        memmove(s_retract[0], s_retract[1], sizeof(s_retract[0]) * (LINK_IDS - 1));
        s_retract_count--;
    }
    strlcpy(s_retract[s_retract_count++], msg, sizeof(s_retract[0]));
}

static void subscription_event(void)
{
    bool full = !strcmp(s_row.event, "message.assistant");
    bool user = !strcmp(s_row.event, "message.user");
    uint64_t *last = user ? &s_last_user_seq : full ? &s_last_reply_seq : &s_last_seq;
    if (s_row.seq && s_row.seq <= *last) return;
    if (s_row.seq) *last = s_row.seq;
    if (!muse_chat_message_key(s_row.msg)) return;   /* names no message (the canonical prefix alone names none) */
    if (!strcmp(s_row.reply_to, s_row.msg)) {
        /* A piece naming its own message as its parent continues one already taken (streaming, or its final went to
         * the voice task, a widget-only one too); otherwise it's skipped, and the message's later events decide whose
         * it is. */
        if (strcmp(s_delta.msg, s_row.msg) && !finished(s_row.msg)) return;
        s_row.reply_to[0] = '\0';
    }
    bool append = !strcmp(s_row.event, "delta.text_append");
    bool start = !strcmp(s_row.event, "delta.message_start");
    bool done = !strcmp(s_row.event, "delta.message_done");
    if ((!append && !start && !done && !full && !user) || !s_row.msg[0]) return;
    if (user) {
        strlcpy(s_user_row, s_row.msg, sizeof(s_user_row));
    } else {
        /* A stream's pieces carry its start's request, and one naming none is judged (against the ACK, when it
         * comes) by the user row before its start. */
        bool streaming = !strcmp(s_row.msg, s_delta.msg);
        if (streaming && !s_row.reply_to[0]) strlcpy(s_row.reply_to, s_delta.reply_to, sizeof(s_row.reply_to));
        for (unsigned i = 0; !s_row.reply_to[0] && i < LINK_IDS; i++) {   /* the request its row named, a textless one too */
            if (!strcmp(s_row.msg, s_named[i].msg)) strlcpy(s_row.reply_to, s_named[i].reply_to, sizeof(s_row.reply_to));
        }
        if (!strcmp(s_row.event, "message.assistant") && s_row.reply_to[0]) {
            bool known = false;
            for (unsigned i = 0; i < LINK_IDS; i++) known |= !strcmp(s_row.msg, s_named[i].msg);
            if (!known) {
                unsigned n = s_nameds++ % LINK_IDS;
                strlcpy(s_named[n].msg, s_row.msg, sizeof(s_named[n].msg));
                strlcpy(s_named[n].reply_to, s_row.reply_to, sizeof(s_named[n].reply_to));
            }
        }
        const char *after = streaming ? s_delta.after : s_user_row;
        for (int i = 0; !streaming && s_row.msg[0] && i < 2; i++) {
            if (!strcmp(s_row.msg, s_displaced[i].msg)) {   /* a stream a newer one replaced */
                after = s_displaced[i].after;
                if (!s_row.reply_to[0]) strlcpy(s_row.reply_to, s_displaced[i].reply_to, sizeof(s_row.reply_to));
            }
        }
        strlcpy(s_row.after, after, sizeof(s_row.after));
    }
    if (!related(&s_row)) {
        /* Taken for the note before, it names another request now: what went to the voice task of it goes too. */
        if (!user && muse_chat_is_rejected(&s_rejected, s_row.msg) && finished(s_row.msg)) take_back(s_row.msg);
        return;
    }
    /* Emptied on purpose, or its final already went to the voice task: its pieces don't count (nor touch the one
     * streaming). */
    if ((start || append) && (id_in(s_gone, s_row.msg) || finished(s_row.msg))) return;
    if (start || append) {
        if (strcmp(s_delta.msg, s_row.msg)) {
            if (s_delta.msg[0]) {
                unsigned d = s_displaces++ % 2;
                strlcpy(s_displaced[d].msg, s_delta.msg, sizeof(s_displaced[d].msg));
                strlcpy(s_displaced[d].after, s_delta.after, sizeof(s_displaced[d].after));
                strlcpy(s_displaced[d].reply_to, s_delta.reply_to, sizeof(s_displaced[d].reply_to));
            }
            memset(&s_delta, 0, sizeof(s_delta));
            strlcpy(s_delta.msg, s_row.msg, sizeof(s_delta.msg));
            strlcpy(s_delta.after, s_row.after, sizeof(s_delta.after));
        }
        if (s_row.reply_to[0]) strlcpy(s_delta.reply_to, s_row.reply_to, sizeof(s_delta.reply_to));
        if (append && !s_delta.emptied && !s_delta.clipped) {   /* not after its row emptied it, or after a clip */
            if (text_append(s_delta.text, sizeof(s_delta.text), s_row.text) || s_row.clipped) {
                s_delta.clipped = true;
            }
        }
        return;
    }
    if (!done && !s_row.ready) return;
    /* Once its final went to the voice task, only the message's row changes it: a live done after is a stale copy
     * (after a widget-only final too, unless it brings text). */
    if (done && (id_in(s_queued, s_row.msg) || (id_in(s_finals, s_row.msg) && !s_row.text[0]))) return;
    if (s_row.emptied && !user) {
        id_add(s_gone, s_row.msg);
    } else if (full && s_row.text[0]) {
        id_remove(s_gone, s_row.msg);   /* given text again */
    }
    if (done && id_in(s_gone, s_row.msg)) {   /* what streamed of it before it was emptied */
        s_row.text[0] = '\0';
        s_row.widgets = false;   /* nor is a widget-only done of it a reply */
    }
    /* The message's row with text (or widgets) of its own: it outranks a live done, and other text replaces what was
     * shown. */
    s_row.persisted = full && (s_row.text[0] || s_row.widgets);
    bool said = s_row.text[0] || s_row.widgets;   /* text/widgets of its own, not what streamed standing in for it */
    if (!strcmp(s_row.msg, s_delta.msg)) {
        /* What streamed, unless its row emptied it on purpose: then never, not even for a later done event. */
        if (s_row.emptied) {
            s_delta.text[0] = '\0';
            s_delta.emptied = true;
        }
        /* A widget-only row of a message already queued keeps what that showed: what streamed is older. */
        if (!s_row.text[0] && !id_in(s_gone, s_row.msg) && !(s_row.persisted && id_in(s_queued, s_row.msg))) {
            bool streamed = s_delta.text[0];
            strlcpy(s_row.text, s_delta.text, sizeof(s_row.text));
            if (!user && s_row.text[0]) {
                muse_text_strip_widgets(s_row.text, s_delta.clipped);
            }
            if (streamed) s_row.widgets = !s_row.text[0];
        }
        if (!s_row.reply_to[0]) strlcpy(s_row.reply_to, s_delta.reply_to, sizeof(s_row.reply_to));
    }
    if (!related(&s_row)) return;
    if (!s_row.text[0] && !(s_row.widgets && !user)) {
        /* Nothing to show. An emptied row of a message whose final went to the voice task: that final goes if it's
         * still waiting, and the voice task takes back whatever it showed of it. */
        if (s_row.emptied && !user && finished(s_row.msg)) take_back(s_row.msg);
        return;
    }
    s_row.fresh = !user && s_row.text[0] && !id_in(s_queued, s_row.msg);
    if (!user) strlcpy(s_row.event, "message.assistant", sizeof(s_row.event));
    s_row.ready = true;
    /* Coalesce the done event and persisted full message, including before ACK: a live done never replaces the
     * message's row. */
    for (unsigned i = 0; i < s_pending_count; i++) {
        if (!strcmp(s_pending[i].msg, s_row.msg)) {
            s_row.fresh |= s_pending[i].fresh;
            /* A row outranks a live done; a final standing in with what streamed never replaces one with text. */
            if (s_row.persisted || (!s_pending[i].persisted && (said || !s_pending[i].text[0]))) {
                if (!s_row.text[0] && s_pending[i].text[0]) {   /* widgets only: the text it has waiting stays */
                    strlcpy(s_row.text, s_pending[i].text, sizeof(s_row.text));
                    s_row.clipped = s_pending[i].clipped;
                    s_row.widgets = false;
                }
                if (!s_row.reply_to[0]) {   /* nor does a row without a parent drop the one its message had */
                    strlcpy(s_row.reply_to, s_pending[i].reply_to, sizeof(s_row.reply_to));
                }
                if (!s_row.after[0]) {
                    strlcpy(s_row.after, s_pending[i].after, sizeof(s_row.after));
                }
                s_pending[i] = s_row;
                if (!user && s_row.text[0]) id_add(s_queued, s_row.msg);
                if (!user) id_add(s_finals, s_row.msg);
            } else if (!s_pending[i].text[0] && s_row.text[0]) {
                /* Its row had only widgets: this done's text shows, with the row's parent. */
                strlcpy(s_pending[i].text, s_row.text, sizeof(s_pending[i].text));
                s_pending[i].clipped = s_row.clipped;
                s_pending[i].widgets = false;
                s_pending[i].fresh |= s_row.fresh;
                if (!s_pending[i].reply_to[0]) {
                    strlcpy(s_pending[i].reply_to, s_row.reply_to, sizeof(s_pending[i].reply_to));
                }
                if (!s_pending[i].after[0]) {
                    strlcpy(s_pending[i].after, s_row.after, sizeof(s_pending[i].after));
                }
                if (!user) id_add(s_queued, s_row.msg);
            }
            return;
        }
    }
    /* Keep the two newest finals if the voice task has not drained the queue.
     * Before ACK they are provisional: unrelated traffic must not fail a turn
     * or grow memory without bound. Remember eviction for a useful timeout. */
    if (s_pending_count == 2) {
        if (!s_note_id[0]) s_early_evicted = true;
        if (s_pending[0].fresh) id_remove(s_queued, s_pending[0].msg);   /* never shown */
        if (!id_in(s_queued, s_pending[0].msg)) id_remove(s_finals, s_pending[0].msg);   /* nor reached the voice task */
        s_pending[0] = s_pending[1];
        s_pending_count--;
    }
    if (!user && s_row.text[0]) id_add(s_queued, s_row.msg);   /* only messages with text can be taken back */
    if (!user) id_add(s_finals, s_row.msg);
    s_pending[s_pending_count++] = s_row;
}

/* Parse complete lines in Link's buffer; gather only a line split across frames.
 * An oversized line is skipped through its newline, so later events still work. */
static void row_data(rx_t *rx, const uint8_t *data, size_t len, bool end)
{
    if (rx->status != 200) return;
    while (len) {
        const uint8_t *newline = memchr(data, '\n', len);
        size_t n = newline ? (size_t)(newline - data) : len;
        if (!rx->overflow) {
            if (n > ROW_MAX - rx->len) {
                rx->overflow = s_skipped_big = true;
            } else if (!rx->body && newline) {
                if (parse_event((const char *)data, n)) subscription_event();
            } else if (n) {
                char *grown = realloc(rx->body, rx->len + n);
                if (!grown) {
                    rx->overflow = s_skipped_big = true;
                } else {
                    rx->body = grown;
                    memcpy(rx->body + rx->len, data, n);
                    rx->len += n;
                }
            }
        }
        if (rx->overflow) {
            free(rx->body);
            rx->body = NULL;
            rx->len = 0;
        }
        if (newline) {
            if (rx->body && !rx->overflow && parse_event(rx->body, rx->len)) subscription_event();
            free(rx->body);
            rx->body = NULL;
            rx->len = 0;
            rx->overflow = false;
            n++;
        }
        data += n;
        len -= n;
    }
    if (end) {
        if (rx->len && !rx->overflow && parse_event(rx->body, rx->len)) subscription_event();
        free(rx->body);
        rx->body = NULL;
        rx->len = 0;
    }
}

static void rx_clear(rx_t *rx)
{
    rx->status = 0;
    rx->done = rx->overflow = false;
    rx->len = 0;
    if (!rx->cap) {
        free(rx->body);
        rx->body = NULL;
        s_skipped_big = false;
        s_pending_count = 0;
        s_last_seq = s_last_user_seq = s_last_reply_seq = 0;
        s_early_evicted = false;
        s_user_row[0] = 0;
        s_note_id[0] = s_parent_id[0] = 0;
        memset(s_declined, 0, sizeof(s_declined));
        memset(s_owned, 0, sizeof(s_owned));
        memset(s_named, 0, sizeof(s_named));
        memset(s_displaced, 0, sizeof(s_displaced));
        memset(&s_rejected, 0, sizeof(s_rejected));
        memset(&s_delta, 0, sizeof(s_delta));
        memset(s_queued, 0, sizeof(s_queued));
        memset(s_finals, 0, sizeof(s_finals));
        memset(s_gone, 0, sizeof(s_gone));
        s_retract_count = 0;
    }
}

static void on_frame(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
    uintptr_t token = (uintptr_t)ctx;
    rx_t *rx = &s_rx[token & 1];
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    if ((uint32_t)(token >> 1) == rx->gen && !rx->done) {
        if (status) {
            rx->status = status;
        }
        if (!rx->cap) {
            row_data(rx, data, len, end && status >= 0);
        } else if (len && rx->len + len >= rx->cap) {
            rx->overflow = true;
        } else if (len) {
            memcpy(rx->body + rx->len, data, len);
            rx->len += len;
            rx->body[rx->len] = '\0';
        }
        rx->done = end || status < 0;
    }
    xSemaphoreGive(s_rx_lock);
}

/* Starts a request whose reply lands in slot `slot`. False if Link's session is down. */
static bool request(int slot, const char *verb, const char *path, bool json, bool end_body)
{
    char req_id[40];
    snprintf(req_id, sizeof(req_id), "muse-%08" PRIx32 "-%08" PRIx32, esp_random(), esp_random());
    const char *headers[] = { "x-request-id", req_id, "x-app-id", "hatch-web",
                              json ? "Content-Type" : NULL, "application/json",
                              "Accept", slot == RX_SUB ? "application/x-ndjson" : "application/json", NULL };
    rx_t *rx = &s_rx[slot];
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    rx->gen++;
    rx_clear(rx);
    if (rx->cap) {
        rx->body[0] = '\0';
    }
    uintptr_t token = (uintptr_t)rx->gen << 1 | slot;
    xSemaphoreGive(s_rx_lock);
    s_stream[slot] = muse_link_req_open(verb, path, headers, end_body, on_frame, (void *)token);
    return s_stream[slot] != 0;
}

/* Drops slot `slot`'s request, if any, and whatever of its reply is still coming. */
static void drop(int slot)
{
    if (s_stream[slot]) {
        muse_link_req_cancel(s_stream[slot]);
        s_stream[slot] = 0;
    }
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    s_rx[slot].gen++;
    rx_clear(&s_rx[slot]);
    xSemaphoreGive(s_rx_lock);
}

/* True once slot `slot`'s reply is complete (or the request died). */
static bool received(int slot)
{
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    bool done = s_stream[slot] && s_rx[slot].done;
    xSemaphoreGive(s_rx_lock);
    if (done) {
        s_stream[slot] = 0;
    }
    return done;
}

static void emit(muse_chat_ev_t type, const char *text)
{
    ev_t ev = { .type = type };
    strlcpy(ev.text, text ? text : "", sizeof(ev.text));
    xQueueSend(s_events, &ev, 0);
}

static void end_turn(void)
{
    drop(RX_NOTE);
    drop(RX_SUB);
    free(s_turn.stage);
    free(s_turn.chunk);
    s_turn.stage = NULL;
    s_turn.chunk = NULL;
    s_turn.phase = T_IDLE;
}

static void fail(const char *why)
{
    ESP_LOGW(TAG, "turn failed: %s", why);
    end_turn();
    strlcpy(s_turn.error, why, sizeof(s_turn.error));
    emit(MUSE_CHAT_EV_ERROR, why);
}

/* ---- The note ---- */

/* Sends the staged PCM as one body chunk; whole chunks are a multiple of 3 bytes, so only the last pads. */
static bool send_stage(bool last)
{
    size_t n = muse_chat_base64(s_turn.stage, s_turn.stage_len, (char *)s_turn.chunk);
    if (last) {
        memcpy(s_turn.chunk + n, MUSE_CHAT_NOTE_TAIL, sizeof(MUSE_CHAT_NOTE_TAIL) - 1);
        n += sizeof(MUSE_CHAT_NOTE_TAIL) - 1;
    }
    s_turn.stage_len = 0;
    return muse_link_req_send(s_stream[RX_NOTE], s_turn.chunk, n, last, SEND_WAIT_MS);
}

/* ---- The reply ---- */

static void on_ack(void)
{
    rx_t *rx = &s_rx[RX_NOTE];
    if (rx->status != 200 || rx->overflow) {
        ESP_LOGW(TAG, "chat/stream: %d", rx->status);
        fail(rx->status == MUSE_LINK_REQ_TOO_LARGE ? TOO_LONG
             : rx->status < 0 ? "LOST CONNECTION TO MUSE" : "MUSE DIDN'T TAKE IT");
        return;
    }
    cJSON *root = cJSON_Parse(rx->body);
    cJSON *result = cJSON_GetObjectItem(root, "result");
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_IsObject(result) ? result : root, "message_id"));
    strlcpy(s_turn.note_id, id ? id : "", sizeof(s_turn.note_id));
    const char *parent = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_IsObject(result) ? result : root, "reply_to_message_id"));
    strlcpy(s_turn.parent_id, parent ? parent : "", sizeof(s_turn.parent_id));
    cJSON_Delete(root);
    if (!s_turn.note_id[0]) {
        ESP_LOGW(TAG, "chat/stream ack without a message id");
        fail("MUSE DIDN'T TAKE IT");
        return;
    }
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    strlcpy(s_note_id, s_turn.note_id, sizeof(s_note_id));
    strlcpy(s_parent_id, s_turn.parent_id, sizeof(s_parent_id));
    for (int i = 0; i < 2; i++) {   /* first: a finished row of one is judged by its decline too */
        if (s_displaced[i].msg[0] && !s_displaced[i].reply_to[0] && s_displaced[i].after[0] &&
            !ours(s_displaced[i].after)) {
            decline(s_displaced[i].msg);
        }
    }
    unsigned kept = 0;
    for (unsigned i = 0; i < s_pending_count; i++) {
        if (related(&s_pending[i])) {
            s_pending[kept++] = s_pending[i];
        } else {
            if (s_pending[i].fresh) id_remove(s_queued, s_pending[i].msg);   /* never shown */
            if (!id_in(s_queued, s_pending[i].msg)) id_remove(s_finals, s_pending[i].msg);
        }
    }
    s_pending_count = kept;
    if (!related(&s_delta)) memset(&s_delta, 0, sizeof(s_delta));
    xSemaphoreGive(s_rx_lock);
    s_turn.phase = T_REPLY;
    emit(MUSE_CHAT_EV_SENT, NULL);
}

static size_t read_at(int64_t now);

/* The reply's text from `from` to `to` became `add` bytes: reading carries on at the same text when what changed was
 * behind it, and goes back to read a correction it had passed (READ_CHARS_PER_S, from the start of what changed). */
static void text_moved(size_t from, size_t to, size_t add)
{
    if (!s_turn.replied) return;
    int64_t now = esp_timer_get_time();
    size_t at = read_at(now);
    if (at <= from) return;
    size_t next = add || at < to ? from : at - (to - from);
    s_turn.t_show = now - ((int64_t)next * 1000000 + READ_CHARS_PER_S - 1) / READ_CHARS_PER_S;
}

/* Shown message k's text leaves the reply, with its separator, and the message is forgotten. */
static void forget_seen(unsigned k)
{
    size_t len = strlen(s_turn.text), from = s_turn.seen_from[k], to = s_turn.seen_to[k];
    if (from > to || to > len) from = to = len;   /* no span it can find: nothing of the reply goes */
    if (!from && to < len && s_turn.text[to] == ' ') to++;   /* first: the next one's separator goes instead */
    text_moved(from, to, 0);
    memmove(s_turn.text + from, s_turn.text + to, len - to + 1);
    size_t cut = to - from;
    for (unsigned j = k + 1; j < s_turn.seen_count; j++) {
        /* What follows moves back by what went (the next one's separator, when the first went with the one after). */
        s_turn.seen_from[j - 1] = s_turn.seen_from[j] > cut ? s_turn.seen_from[j] - cut : 0;
        s_turn.seen_to[j - 1] = s_turn.seen_to[j] > cut ? s_turn.seen_to[j] - cut : 0;
        memcpy(s_turn.seen[j - 1], s_turn.seen[j], sizeof(s_turn.seen[0]));
    }
    s_turn.seen_count--;
}

/* Other text for shown message k (rows are upserted by id): in place of what it showed, the rest as it was. A
 * correction longer than the room left is cut on a character. */
static void replace_seen(unsigned k, const char *text)
{
    size_t len = strlen(s_turn.text), to = s_turn.seen_to[k];
    size_t from = s_turn.seen_from[k] + (s_turn.seen_from[k] ? 1 : 0);   /* after its separator */
    if (from > to || to > len) return;
    size_t add = strlen(text), room = TEXT_MAX - 1 - (len - (to - from));
    if (add > room) {
        add = room;
        while (add && ((unsigned char)text[add] & 0xc0) == 0x80) add--;
    }
    text_moved(from, to, add);
    memmove(s_turn.text + from + add, s_turn.text + to, len - to + 1);
    memcpy(s_turn.text + from, text, add);
    for (unsigned j = k + 1; j < s_turn.seen_count; j++) {
        s_turn.seen_from[j] = s_turn.seen_from[j] - to + from + add;
        s_turn.seen_to[j] = s_turn.seen_to[j] - to + from + add;
    }
    s_turn.seen_to[k] = from + add;
}

/* A shown message emptied on purpose by its row: its text leaves the reply (and the review copy), and the caption
 * shows what's left, or nothing. Every message whose text the reply holds is known apart (the latest LINK_IDS). */
static void retract(const char *msg)
{
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    muse_review_drop(msg);
#endif
    for (unsigned k = 0; k < s_turn.seen_count; k++) {
        if (strcmp(msg, s_turn.seen[k])) continue;
        if (s_turn.seen_from[k] > s_turn.seen_to[k] || s_turn.seen_to[k] > strlen(s_turn.text)) return;
        ESP_LOGI(TAG, "reply %s emptied by its row: %u chars taken back", msg,
                 (unsigned)(s_turn.seen_to[k] - s_turn.seen_from[k]));
        forget_seen(k);
        s_turn.shown[0] = '\0';
        if (!s_turn.text[0]) emit(MUSE_CHAT_EV_REPLY, "");
        return;
    }
}

/* Handles a completed subscription row on the voice task. */
static void on_row(row_t *r)
{
    if (!strcmp(r->event, "message.user")) {
        s_turn.after_note = !strcmp(r->msg, s_turn.note_id) || !strcmp(r->msg, s_turn.parent_id);
    }
    if (s_turn.after_note && !strcmp(r->event, "message.user")) {
        /* The row reads "<transcript>\n[file:audio/wav ...]", or "[Voice note]" before transcription. */
        char *heard = r->text;   /* the voice task owns this dequeued row */
        char *att = strstr(heard, "\n[file:");
        if (att) {
            *att = '\0';
        }
        if (heard[0] && strcmp(heard, "[Voice note]") && !s_turn.heard) {
            char line[EV_TEXT];
            muse_chat_tail_words(heard, line, sizeof(line));
            emit(MUSE_CHAT_EV_HEARD, line);
            s_turn.heard = true;
        }
        return;
    }
    /* Explicit parents must match the ACK. Unparented live replies follow the note. */
    if (strcmp(r->event, "message.assistant")
        || (r->reply_to[0] && strcmp(r->reply_to, s_turn.note_id) && strcmp(r->reply_to, s_turn.parent_id))) {
        return;
    }
    if (!r->ready) {
        return;
    }
    if (r->emptied && !r->text[0]) {
        retract(r->msg);
        return;
    }
    for (unsigned i = 0; i < s_turn.seen_count; i++) {
        if (strcmp(r->msg, s_turn.seen[i])) continue;
        size_t from = s_turn.seen_from[i] + (s_turn.seen_from[i] ? 1 : 0), to = s_turn.seen_to[i];
        if (!r->text[0] || !r->persisted ||
            (from <= to && to - from == strlen(r->text) && !strncmp(s_turn.text + from, r->text, to - from))) {
            return;   /* the same text again, or a live done's stand-in after what was shown */
        }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
        muse_review_drop(r->msg);
        muse_review_store_reply(s_turn.review, r->msg, r->text, false);
#endif
        replace_seen(i, r->text);   /* other text for it (rows are upserted by id): in place of what was shown */
        ESP_LOGI(TAG, "reply %s replaced by its row", r->msg);
        s_turn.shown[0] = '\0';
        s_turn.t_reply = esp_timer_get_time();
        return;
    }
    if (r->text[0]) {
        if (s_turn.seen_count == LINK_IDS) {
            /* The oldest message's text goes with it (whatever the reply holds can be taken back): not shown now. */
            xSemaphoreTake(s_rx_lock, portMAX_DELAY);
            id_remove(s_queued, s_turn.seen[0]);
            xSemaphoreGive(s_rx_lock);
            forget_seen(0);
        }
        size_t at = strlen(s_turn.text);
        if (s_turn.text[0]) text_append(s_turn.text, sizeof(s_turn.text), " ");
        size_t from = strlen(s_turn.text);
        text_append(s_turn.text, sizeof(s_turn.text), r->text);
        bool shown = strlen(s_turn.text) != from;
        if (!shown) {
            s_turn.text[at] = '\0';   /* none of it fit (the reply is full): not shown, so nothing to take back */
        } else {
            s_turn.seen_from[s_turn.seen_count] = at;
            s_turn.seen_to[s_turn.seen_count] = strlen(s_turn.text);
            strlcpy(s_turn.seen[s_turn.seen_count++], r->msg, sizeof(s_turn.seen[0]));
        }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
        shown = true;   /* the review copy keeps it either way: its take-back counts */
        muse_review_drop(r->msg);   /* a reply kept before (one that didn't fit, given again) is kept once */
        muse_review_store_reply(s_turn.review, r->msg, r->text, false);
#endif
        /* Its take-back counts while it's shown, whatever came and went while it waited (a ninth evicting it). */
        xSemaphoreTake(s_rx_lock, portMAX_DELAY);
        if (shown) {
            id_add(s_queued, r->msg);
        } else {
            id_remove(s_queued, r->msg);
        }
        xSemaphoreGive(s_rx_lock);
        ESP_LOGI(TAG, "reply after %.2fs: %.80s", (esp_timer_get_time() - s_turn.t_end) / 1e6, r->text);
        if (!s_turn.replied || s_turn.quiet) {
            s_turn.t_show = esp_timer_get_time();   /* the reading clock starts at the first text shown */
        }
        s_turn.replied = true;
        s_turn.quiet = false;
        s_turn.t_reply = esp_timer_get_time();
    } else if (r->widgets) {
        /* A reply carried only by widgets (shown on the phone): the turn has its answer, with nothing to show
         * here, and settles as any other. */
        if (!s_turn.replied) s_turn.quiet = true;
        s_turn.replied = true;
        s_turn.t_reply = esp_timer_get_time();
    }
    return;
}

static void subscription_error(int status)
{
    if (status == 403) fail("MUSE REPLY ACCESS DENIED (403)");
    else if (status == 401) fail("MUSE REPLY AUTH REQUIRED (401)");
    else if (status == MUSE_LINK_REQ_TOO_LARGE) fail(TOO_LONG);
    else if (status <= 0 || status == 200) fail("LOST CONNECTION TO MUSE");
    else {
        char why[EV_TEXT];
        snprintf(why, sizeof(why), "MUSE REPLY ERROR (HTTP %d)", status);
        fail(why);
    }
}

/* How far through the reply reading has got. */
static size_t read_at(int64_t now)
{
    return (size_t)((now - s_turn.t_show) * READ_CHARS_PER_S / 1000000);
}

/* Scrolls the reply through the caption at reading pace; true once it's all been shown. */
static bool scroll(int64_t now)
{
    size_t len = strlen(s_turn.text);
    if (!len) return true;   /* its only reply emptied */
    size_t at = read_at(now);
    char line[EV_TEXT];
    if (muse_chat_caption_at(s_turn.text, at < len ? at : len - 1, line, sizeof(line))
        && strcmp(line, s_turn.shown)) {
        strlcpy(s_turn.shown, line, sizeof(s_turn.shown));
        emit(MUSE_CHAT_EV_REPLY, line);
    }
    return at >= len;
}

/* Moves the turn along; runs on the voice task each time it asks for events. */
static void pump(void)
{
    int64_t now = esp_timer_get_time();
    if (s_turn.phase == T_ACK && received(RX_NOTE)) {
        on_ack();
    }
    if (s_turn.phase == T_IDLE) return;
    /* Preserve early events until the POST ACK supplies the note IDs. */
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    int status = s_rx[RX_SUB].status;
    bool closed = s_rx[RX_SUB].done;
    bool early_evicted = s_early_evicted;
    bool skipped_big = s_skipped_big;
    xSemaphoreGive(s_rx_lock);
    if (status < 0 || status >= 400) {
        subscription_error(status);
        return;
    }
    if (s_turn.phase == T_REPLY) {
        /* Take-backs and finals taken together, take-backs first: a final for the same message after one is its
         * text again (an emptied row drops a waiting final of its message, so the one left came after it). */
        static char retract_ids[LINK_IDS][80];   /* voice task only */
        static row_t finals[2];   /* avoid a large stack frame */
        for (;;) {
            xSemaphoreTake(s_rx_lock, portMAX_DELAY);
            unsigned retracts = s_retract_count, count = s_pending_count;
            memcpy(retract_ids, s_retract, sizeof(retract_ids[0]) * retracts);
            memcpy(finals, s_pending, sizeof(finals[0]) * count);
            s_retract_count = s_pending_count = 0;
            xSemaphoreGive(s_rx_lock);
            if (!retracts && !count) break;
            for (unsigned i = 0; i < retracts; i++) retract(retract_ids[i]);
            for (unsigned i = 0; i < count; i++) on_row(&finals[i]);
        }
        if (closed && !s_turn.replied) {
            subscription_error(status);
            return;
        }
    }
    if (s_turn.phase != T_REPLY) {
        if (s_turn.phase == T_ACK && now - s_turn.t_end > REPLY_TIMEOUT_US) {
            fail("NO REPLY FROM MUSE");
        }
        return;
    }
    if (s_turn.replied) {
        if (scroll(now) && now - s_turn.t_reply > SETTLE_US) {
            end_turn();
            emit(MUSE_CHAT_EV_DONE, NULL);
        }
    } else if (now - s_turn.t_end > REPLY_TIMEOUT_US) {
        fail(skipped_big ? "REPLY TOO LONG" : early_evicted ? "REPLY BUFFER LIMIT - TRY AGAIN" : "NO REPLY FROM MUSE");
    }
}

/* ---- Public ---- */

void muse_chat_start(void)
{
    s_rx_lock = xSemaphoreCreateMutex();
    s_events = xQueueCreate(8, sizeof(ev_t));
    static char ack[ACK_MAX];
    s_rx[RX_NOTE].body = ack;
    s_rx[RX_NOTE].cap = sizeof(ack);
}

void muse_chat_status(muse_chat_status_t *out)
{
    out->vm_id[0] = '\0';   /* Home Link picks the VM */
    if (!muse_link_vm_linked()) {
        out->state = MUSE_CHAT_NOT_SET;
        strlcpy(out->detail, "Pair in the Muse app", sizeof(out->detail));
    } else if (!muse_wifi_connected()) {
        out->state = MUSE_CHAT_OFFLINE;
        strlcpy(out->detail, "Waiting for Wi-Fi", sizeof(out->detail));
    } else if (muse_link_req_ready()) {
        out->state = MUSE_CHAT_REACHABLE;
        strlcpy(out->detail, "Through Home Link, text replies", sizeof(out->detail));
    } else {
        out->state = MUSE_CHAT_TESTING;
        strlcpy(out->detail, "Connecting...", sizeof(out->detail));
    }
}

void muse_chat_test(void)
{
}

void muse_chat_keep_json_hooks(void)
{
    /* Nothing to keep: this backend installs no cJSON hooks of its own. */
}

void muse_chat_config_changed(void)
{
}

void muse_chat_set_resting(bool resting)
{
    (void)resting;   /* Link's session does the polling */
}

const char *muse_chat_state_name(muse_chat_state_t state)
{
    switch (state) {
    case MUSE_CHAT_NOT_SET: return "Not set up";
    case MUSE_CHAT_OFFLINE: return "Offline";
    case MUSE_CHAT_UNTESTED: return "Saved";
    case MUSE_CHAT_TESTING: return "Connecting";
    case MUSE_CHAT_REACHABLE: return "Connected";
    case MUSE_CHAT_UNREACHABLE: return "Can't connect";
    }
    return "";
}

bool muse_chat_ready(void)
{
    return s_events && muse_link_vm_linked() && muse_wifi_connected() && muse_link_req_ready();
}

/* muse_chat_turn_guard(): here the note goes up on the voice task as it's recorded, and the guard is asked before
 * each part, as Muse's session does. */
static bool (*s_guard)(void);

void muse_chat_turn_guard(bool (*wanted)(void))
{
    s_guard = wanted;
}

static bool guard_says_no(void)
{
    if (!s_guard || s_guard()) return false;
    fail("LISTENING TURNED OFF");
    return true;
}

void muse_chat_turn_begin(void)
{
    s_guard = NULL;
    end_turn();
    xQueueReset(s_events);
    memset(&s_turn, 0, sizeof(s_turn));
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    s_turn.review = muse_review_turn();
#endif
    s_turn.stage = malloc(STAGE_BYTES);
    s_turn.chunk = malloc(CHUNK_BYTES + sizeof(MUSE_CHAT_NOTE_TAIL));
    if (!s_turn.stage || !s_turn.chunk) {
        fail("OUT OF MEMORY");
        return;
    }
    char head[MUSE_NOTE_HEAD_MAX];   /* names the node (muse_chat_priv.h) */
    size_t head_len = muse_note_head(head, sizeof(head), muse_chat_node_id());
    if (!head_len || !request(RX_NOTE, "POST", "/chat/stream", true, false)
        || !muse_link_req_send(s_stream[RX_NOTE], head, head_len, false, SEND_WAIT_MS)) {
        fail("CAN'T REACH MUSE");
        return;
    }
    muse_chat_wav_header(s_turn.stage, MIC_RATE);
    s_turn.stage_len = MUSE_CHAT_WAV_HEADER;
    s_turn.phase = T_TALKING;
}

void muse_chat_turn_audio(const int16_t *pcm, size_t frames)
{
    const uint8_t *p = (const uint8_t *)pcm;
    size_t n = frames * 2;
    while (s_turn.phase == T_TALKING && n) {
        size_t take = STAGE_BYTES - s_turn.stage_len < n ? STAGE_BYTES - s_turn.stage_len : n;
        memcpy(s_turn.stage + s_turn.stage_len, p, take);
        s_turn.stage_len += take;
        p += take;
        n -= take;
        if (s_turn.stage_len == STAGE_BYTES && !guard_says_no() && !send_stage(false)) {
            fail("CAN'T KEEP UP");
        }
    }
}

void muse_chat_turn_end(void)
{
    if (s_turn.phase != T_TALKING) {
        /* Failed while recording: that error went to the recording caption. */
        emit(MUSE_CHAT_EV_ERROR, s_turn.error[0] ? s_turn.error : "CAN'T REACH MUSE");
        return;
    }
    if (guard_says_no()) {
        return;
    }
    /* Subscribe only after recording: keep inbound reply traffic out of the
     * real-time audio upload. Queue it before the note's final body chunk. */
    if (!request(RX_SUB, "POST", "/chat/subscribe", true, false)
        || !muse_link_req_send(s_stream[RX_SUB], "{}", 2, true, SEND_WAIT_MS)) {
        fail("CAN'T SUBSCRIBE TO MUSE");
        return;
    }
    if (!send_stage(true)) {
        fail("CAN'T KEEP UP");
        return;
    }
    free(s_turn.stage);
    free(s_turn.chunk);
    s_turn.stage = NULL;
    s_turn.chunk = NULL;
    s_turn.t_end = esp_timer_get_time();
    s_turn.phase = T_ACK;
}

void muse_chat_turn_cancel(void)
{
    end_turn();
    xQueueReset(s_events);
}

bool muse_chat_incoming(void)
{
    return false;   /* replies come on the turn's own session */
}

muse_chat_ev_t muse_chat_turn_event(char *text, size_t cap)
{
    pump();
    ev_t ev;
    if (xQueueReceive(s_events, &ev, 0) != pdTRUE) {
        return MUSE_CHAT_EV_NONE;
    }
    strlcpy(text, ev.text, cap);
    return ev.type;
}

bool muse_chat_turn_caption(size_t played, char *out, size_t cap)
{
    (void)played;   /* no speech: the reply's page follows the reading pace */
    size_t len = strlen(s_turn.text);
    if (s_turn.phase == T_REPLY && s_turn.replied && !len && cap) {
        out[0] = '\0';   /* what it showed was taken back: nothing, should the emptied event not get through */
        return true;
    }
    if (s_turn.phase != T_REPLY || !s_turn.replied || !len) {
        return false;
    }
    size_t at = read_at(esp_timer_get_time());
    return muse_chat_caption_at(s_turn.text, at < len ? at : len - 1, out, cap);
}

float muse_turn_progress(size_t played, int *message)
{
    (void)played;
    if (message) *message = -1;
    return 0;
}

size_t muse_chat_turn_read(int16_t *pcm, size_t frames, int wait_ms)
{
    (void)pcm;
    (void)frames;
    if (wait_ms > 0) {
        vTaskDelay(pdMS_TO_TICKS(wait_ms) ? pdMS_TO_TICKS(wait_ms) : 1);
    }
    return 0;
}

size_t muse_chat_mp3_selftest(int16_t **pcm)
{
    *pcm = NULL;
    return 0;
}
