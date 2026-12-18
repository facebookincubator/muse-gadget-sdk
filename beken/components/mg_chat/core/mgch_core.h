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
 * Chat and voice notes over the gadget's own VM session (docs/wifi.md), as the ESP32 Home Link's Muse chat
 * session (components/muse/muse_chat_session.cpp, VOICE_NOTE): a push-to-talk press over Wi-Fi goes to the agent's
 * chat as a voice note, the way the phone app sends them (POST /chat/stream: the gadget's node id at the top level,
 * an empty message, a WAV file item, base64), streamed while it's recorded; a typed turn posts text. The reply
 * comes as events on the long-lived POST /chat/subscribe stream (NDJSON: delta.message_start / text_append /
 * message_done, message.assistant, agent.status), bound to this turn's message by the ack's ids; it is text, shown
 * at reading pace (Muse doesn't speak gadget replies). Which text a reply shows follows the shared
 * protocols/test-vectors/reply-text-v1.json, as the ESP32 and Linux clients do: display_text, else the transcript (a
 * string, or the message's own row but commentary), else a non-empty content; once done, only its row changes it; a
 * message id and its "assistant-msg-<id>" form name one message. A turn settles once every message is done and
 * nothing came for MGCH_SETTLE_MS.
 *
 * Portable C over cJSON: the board gives it the daemon requests (mgc_req_open's) and the clock, forwards each
 * request's frames to mgch_on_frame, and serializes every call.
 */
#ifndef MGCH_CORE_H
#define MGCH_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGCH_RATE 16000                       /* the note's PCM: 16 kHz mono 16-bit (the mic's) */
#define MGCH_NOTE_MAX_BYTES (MGCH_RATE * 2 * 20)   /* 20 s (NOTE_MAX_BYTES; Muse stops at 15) */
#define MGCH_NOTE_MIN_BYTES (MGCH_RATE * 2 * 3 / 10)   /* 0.3 s: shorter is "didn't catch that" */
#define MGCH_PART_RAW 6144                    /* staged PCM that base64s to one 8 KB body chunk */
#define MGCH_LINE_MAX (16 * 1024)             /* one NDJSON line / the chat ack */
#define MGCH_MSGS_MAX 8
#define MGCH_TEXT_MAX 2048                    /* a reply message's text kept for the eyes */
#define MGCH_ACK_MS 15000                     /* the note's release -> the chat/stream ack */
#define MGCH_REPLY_MS 60000                   /* chat posted -> the first assistant message */
#define MGCH_TEXT_REPLY_MS (5 * 60 * 1000)    /* a typed turn: agents can work a while */
#define MGCH_SETTLE_MS 3000                   /* a quiet stretch that ends a turn */
#define MGCH_BUSY_HOLD_MS 20000               /* a busy agent keeps it open this long */
#define MGCH_TURN_CAP_MS (180 * 1000)
#define MGCH_SUB_IDLE_MS (10 * 60 * 1000)     /* the subscription closes this long after the last turn */
#define MGCH_WAV_HEADER 44

/* What the board shows (mgch_ops_t.event). */
typedef enum {
	MGCH_EV_SENT = 1,   /* the note (or text) went and the VM took it (the ack) */
	MGCH_EV_REPLY,      /* reply text came: text is the message so far (MGCH_TEXT_MAX at most); or a shown message
			     * turned out another turn's: text is the reply left to show ("" none) */
	MGCH_EV_DONE,       /* the turn settled: text is the last message's whole text ("" none) */
	MGCH_EV_ERROR,      /* the turn failed: text says why, for a caption ("CAN'T REACH MUSE" ...) */
} mgch_ev_t;

typedef struct {
	void *ctx;
	uint32_t (*now_ms)(void *ctx);
	/* A daemon request (mgc_req_open): headers name, value ... NULL; body (may be NULL) sent whole with end when
	 * end is true. The request's id, 0 refused. Its frames come back through mgch_on_frame with that id. */
	int64_t (*open)(void *ctx, const char *verb, const char *path, const char *const *headers, const char *body,
			bool end);
	bool (*send)(void *ctx, int64_t id, const void *data, size_t len, bool end);
	void (*cancel)(void *ctx, int64_t id);
	const char *(*node_id)(void *ctx);   /* "gadget-xxxxxx" (link.register's) */
	void (*event)(void *ctx, mgch_ev_t ev, const char *text);
	void (*log)(void *ctx, char level, const char *line);
	void *(*alloc)(size_t n);
	void (*release)(void *p);
	uint32_t (*random32)(void *ctx);   /* for the requests' x-request-id; NULL: the clock and a count */
} mgch_ops_t;

void mgch_init(const mgch_ops_t *ops);
/* A voice note: begin at the press (opens the chat request and the subscription), audio as the mic gives it
 * (16 kHz mono; false once the note holds MGCH_NOTE_MAX_BYTES, the rest dropped, or the turn failed: the caller
 * ends the turn), end at the release: keep false (a tap, a cancel) drops it. begin is false when no request could
 * open (the board says why: mgch's error event). */
bool mgch_note_begin(void);
bool mgch_note_audio(const int16_t *pcm, size_t n);
void mgch_note_end(bool keep);
/* A typed turn (the console's chat word): false if it couldn't start. */
bool mgch_text(const char *text);
/* Ends any turn in progress (no event). */
void mgch_cancel(void);
/* A request's frame (mgc_req_open's cb): status (the head's), data, end; status < 0 ended it. */
void mgch_on_frame(int64_t id, int status, const uint8_t *data, size_t len, bool end);
/* The clock: timeouts, the settle, the subscription's idle close. Every 100 ms or so. */
void mgch_tick(void);
bool mgch_busy(void);   /* a turn runs */
/* A status line: the phase, the turn's counts, the subscription. */
size_t mgch_status(char *out, size_t cap);

/* The note's pieces (also for the host test): the body's head for node (the JSON up to the base64; 0 if it doesn't fit
 * or names no node), its tail, a streaming WAV header (unknown length: the server reads to the end), base64 (4 chars
 * per 3 bytes, padded). */
size_t mgch_note_head(char *out, size_t cap, const char *node);
#define MGCH_NOTE_TAIL "\"}]}"
void mgch_wav_header(uint8_t h[MGCH_WAV_HEADER], uint32_t rate);
size_t mgch_base64(const uint8_t *in, size_t n, char *out);
/* The page of text for the eyes' caption starting at byte *at (about cap - 1 chars, broken at a space), a word less
 * until fits says the eyes show it whole (fits NULL: any page does), advancing *at past it; false at the end. */
bool mgch_page(const char *text, size_t *at, char *out, size_t cap, bool (*fits)(const char *page));

#ifdef __cplusplus
}
#endif

#endif
