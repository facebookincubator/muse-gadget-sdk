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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Talking to Muse.
 *
 * Muse holds one HTTP-over-Noise connection to its VM (the transport
 * Home Link uses) and runs each push-to-talk turn over it, entirely on the VM:
 *   speech -> POST /api/voice/dictation (streamed 24 kHz PCM, NDJSON transcripts)
 *   text   -> POST /chat/stream, reply events on POST /chat/subscribe
 *   reply  -> text, shown at reading pace (start_tts in muse_chat_session.cpp
 *             is where a TTS API of your own would plug in)
 *
 * Credentials: a device token, exchanged through the Muse API for the VM's own
 * token. If the account API rejects it and a VM ID is set, the token is tried
 * as that VM's token directly.
 *
 * Without CONFIG_MUSE_VOICE_SESSION (no PSRAM) the same API is backed by
 * muse_chat_link.c: the note rides Home Link's session to its paired VM and
 * replies come back as text only (no audio from turn_read). Captions retain
 * up to 1,023 UTF-8 bytes; at most two completed messages await processing.
 * Bursts can omit older messages; subscription lines above 12 KiB are skipped.
 * Use the Muse app for the full conversation.
 */

typedef enum {
    MUSE_CHAT_NOT_SET,       /* no token */
    MUSE_CHAT_OFFLINE,       /* configured, no Wi-Fi */
    MUSE_CHAT_UNTESTED,
    MUSE_CHAT_TESTING,
    MUSE_CHAT_REACHABLE,     /* connected to the VM */
    MUSE_CHAT_UNREACHABLE,
} muse_chat_state_t;

typedef struct {
    muse_chat_state_t state;
    char detail[48];
    char vm_id[64];     /* the VM it last connected to; empty before that */
} muse_chat_status_t;

/* Starts the connection task; it connects once Wi-Fi is up. The voice session installs cJSON's hooks (its PSRAM
 * allocator) unless the host called muse_chat_keep_json_hooks first; the Link backend installs none. */
void muse_chat_start(void);
/* Before muse_chat_start: the host keeps the cJSON hooks it installed itself, before any thread used cJSON (a free
 * that wipes each block, say); muse_chat_start then leaves them (cJSON_InitHooks is not safe beside JSON work). */
void muse_chat_keep_json_hooks(void);

/* The session task connects once Wi-Fi is up, and again whenever a turn needs it. */
void muse_chat_status(muse_chat_status_t *out);
/* (Re)connects to the VM and reports the result in the status. */
void muse_chat_test(void);
/* Call when host/VM/token change: forgets the last result and the connection. */
void muse_chat_config_changed(void);
const char *muse_chat_state_name(muse_chat_state_t state);
/* Screen off, voice idle: check the connection less often. */
void muse_chat_set_resting(bool resting);

/* ---- Push-to-talk turns (voice task only) ---- */

/* Token set and Wi-Fi up: a press can start a turn. */
bool muse_chat_ready(void);

/* Press: connects if needed and starts streaming speech to the VM. */
void muse_chat_turn_begin(void);
/* 16 kHz mono speech, in order, from press to release. */
void muse_chat_turn_audio(const int16_t *pcm, size_t frames);
/* Release: no more audio; the reply follows. */
void muse_chat_turn_end(void);
/* Abandons the turn (tap, or barge-in during the reply). */
void muse_chat_turn_cancel(void);

/* For the note muse_chat_turn_begin() just started (call it after that): `wanted`, NULL for none, is asked on
 * Muse's session task before each part of the note goes up. Once it answers false the note stops there, its request
 * reset, and the turn ends with an error. A hands-free note's is whether listening is still on, so turning it off
 * stops a note already uploading. */
void muse_chat_turn_guard(bool (*wanted)(void));

/*
 * Dictation into a text field (CONFIG_MUSE_DICTATION_FIELD): a turn that only
 * transcribes. Speech goes to /api/voice/dictation (whatever the voice-note
 * mode is) through muse_chat_turn_audio() and muse_chat_turn_end(); nothing
 * is sent to the chat. While it runs, MUSE_CHAT_EV_HEARD says the transcript
 * changed (its text is only the caption's tail: read the whole transcript with
 * muse_dictation_text()); MUSE_CHAT_EV_DONE ends it with the final
 * transcript in place, MUSE_CHAT_EV_ERROR if it failed. Events can be lost
 * if they aren't read; the transcript's final flag is what counts. Cancel with
 * muse_chat_turn_cancel(). One turn at a time: not during a voice turn.
 * False if the session couldn't take it (its queue stayed full): nothing
 * starts, and the last transcript is gone. Also false, with nothing started
 * and the last transcript kept, on a locked gadget (muse_passcode_locked())
 * and while a pairing confirmation waits for its press (MUSE_LINK_CONFIRM):
 * the gates every way of talking to Muse has. The mic is the caller's: a
 * board with a mute switch keeps a muted mic's audio out of
 * muse_chat_turn_audio(). Voice task only, like
 * muse_chat_turn_begin().
 */
bool muse_dictate_begin(void);
/* The dictation's whole transcript so far (cumulative: it replaces what came
 * before; up to 1023 bytes, later speech isn't added), cut to cap-1 bytes on a
 * character boundary. Returns a sequence number that changes with each new
 * transcript, and when a dictation starts (it starts empty) or a settings
 * change clears it (0: never written); *final: this is the final one. A
 * cancelled dictation's transcript stays as it was. Locking destroys it: the
 * lock wipes it where it engages (muse_dictation_locked), a read on a locked
 * gadget gets nothing and wipes what was kept, and unlocking brings none of
 * it back. Any thread. */
uint32_t muse_dictation_text(char *out, size_t cap, bool *final);
/* The gadget locked: clears the kept transcript and ends its ownership, so a
 * line still on its way publishes nothing. The passcode lock calls it where
 * it engages (muse_passcode_platform_locked); any task. */
void muse_dictation_locked(void);

/*
 * Photo with voice notes (CONFIG_MUSE_PHOTO_NOTES): sends a photo with a
 * voice note being recorded. Once the note's audio has gone, the photo
 * follows as an image item in the same request, so Muse gets them as one
 * message. `note` is muse_chat_note_id() from when the note started.
 * `jpeg_base64` is a malloc'd base64 JPEG of up to MUSE_CHAT_PHOTO_MAX bytes;
 * this takes ownership and frees it in every case, as soon as it has gone up
 * or been dropped. Call it before muse_chat_turn_end(): a photo for a note
 * whose end has gone, or that was cancelled or followed by another press, is
 * dropped. False if it can't be queued (not a base64 JPEG, too large, or no
 * voice session).
 */
#define MUSE_CHAT_PHOTO_MAX (256u * 1024u)
bool muse_chat_attach_jpeg(char *jpeg_base64, size_t len, uint32_t note);
/* The note muse_chat_turn_begin() just started (voice task). */
uint32_t muse_chat_note_id(void);

typedef enum {
    MUSE_CHAT_EV_NONE,
    MUSE_CHAT_EV_HEARD,    /* transcript so far (partial while talking, then final) */
    MUSE_CHAT_EV_REPLY,    /* reply text so far */
    MUSE_CHAT_EV_DONE,     /* turn ended; empty text = complete, nonempty text = incomplete reason;
                            * drain remaining audio after either outcome */
    MUSE_CHAT_EV_ERROR,    /* turn failed; text says why */
    MUSE_CHAT_EV_SENT,     /* the VM has acknowledged the note */
} muse_chat_ev_t;

/* Non-blocking; copies the event's text. Events of cancelled turns are dropped. */
muse_chat_ev_t muse_chat_turn_event(char *text, size_t cap);

/* What a voice note's failed turn means for the note (CONFIG_MUSE_RESEND_NOTES). */
typedef enum {
    MUSE_CHAT_FAIL_NONE,      /* no failure reported */
    MUSE_CHAT_FAIL_RETRY,     /* Muse never had all of it: worth sending again */
    MUSE_CHAT_FAIL_REFUSED,   /* Muse answered that it won't take it */
    MUSE_CHAT_FAIL_UNKNOWN,   /* all of it went up, unacknowledged: Muse may have it */
} muse_chat_fail_t;

/*
 * The failure that the last MUSE_CHAT_EV_ERROR muse_chat_turn_event()
 * returned since muse_chat_turn_begin() reported, or MUSE_CHAT_FAIL_NONE
 * (CONFIG_MUSE_RESEND_NOTES only). Voice task only.
 */
muse_chat_fail_t muse_chat_turn_failure(void);

/*
 * For the voice task, while idle. True once a reply has come for a request
 * whose turn ended before it (Muse said it was still working, and the turn
 * said so and let go); it then starts that reply's turn, to be played like any
 * reply (muse_chat_turn_event and the rest), though nobody pressed anything.
 */
bool muse_chat_incoming(void);
/* A late reply or an options turn muse_chat_incoming() would take, left for it. Any task. */
bool muse_chat_reply_waiting(void);

/*
 * The page of reply text holding what's being said after `played` frames of
 * reply speech (sized by muse_state_page), or before the speech its opening
 * page. False until there's reply text to page.
 */
bool muse_chat_turn_caption(size_t played, char *out, size_t cap);

/* Approximate progress at the same playback cursor as captions, 0..1.
 * message receives the current message index, or -1 before playback. Values
 * may be revised as duration becomes known; the voice task stabilizes them.
 * 1 means this message has drained; the ring caps at 99% until the whole
 * turn succeeds. Voice task only.
 * Link-only builds return 0 and -1 (their paging is unchanged). */
float muse_turn_progress(size_t played, int *message);

/*
 * For a caption font whose letters differ in width: pages also wrap each line
 * to width_px, measuring it with glyph_px (a glyph's advance in pixels,
 * kerned towards the next one, 0 at the line's end) as the label will, so no
 * line wraps again on screen and a page holds exactly its lines. Every reply
 * is measured: one with CJK or accented letters also keeps to their font's
 * page (muse_state_page), but its pages without any show in this font. A
 * NULL glyph_px turns it off. Set before any reply is paged; the full UI sets
 * it again when the speaker switches its reply layout, and pages after that
 * use the new width.
 */
void muse_chat_set_caption_px(int width_px, int (*glyph_px)(uint32_t letter, uint32_t next));

/* Reply speech as 16 kHz mono. Waits up to wait_ms for some; returns frames read. */
size_t muse_chat_turn_read(int16_t *pcm, size_t frames, int wait_ms);

/* Bench test: decodes a built-in MP3 to 16 kHz; caller frees *pcm. Returns frames. */
size_t muse_chat_mp3_selftest(int16_t **pcm);
/* An MP3 in memory to 16 kHz mono, at most max_frames samples, skipping 8 kHz frames; *truncated (may be
 * NULL): samples were left out, past max_frames or after 32 KB without a frame (64 KB in all). Returns frames.
 * *pcm NULL: out of memory; else the caller frees it, and 0 frames means it isn't MP3. deadline_us
 * (0: none) stops it between frames, cut. Blocks. */
size_t muse_chat_mp3_decode(const uint8_t *mp3, size_t len, size_t max_frames, int16_t **pcm, bool *truncated,
                            int64_t deadline_us);

/*
 * As muse_chat_turn_audio, for a note recorded before the turn began: takes
 * what fits of it, waiting up to wait_ms for room if not all of it does, and
 * returns the frames taken (CONFIG_MUSE_VOICE_SESSION only).
 */
size_t muse_chat_turn_audio_wait(const int16_t *pcm, size_t frames, int wait_ms);

/* ---- Typed turns from the serial console (CONFIG_MUSE_VOICE_SESSION only) ---- */

/*
 * Sends typed text to the chat. The reply isn't spoken or captioned: it goes to
 * the console as it streams in, however long it is, one line per piece:
 *   @chat {"seq":N,"type":TYPE,...}
 * TYPE is "sent" (bytes), "busy" (on: the agent is working), "text" (msg, text),
 * "message_done" (msg, bytes), "done" (messages, complete) or "error" (text).
 * tools/muse/chat.py reads them. Takes `text` (malloc'd) and frees it. A voice
 * press ends a typed turn; a typed turn is refused while a voice turn runs.
 */
void muse_chat_text_turn(char *text);
#if CONFIG_MUSE_BOARD_WXM_WG1200
/* As muse_chat_text_turn, and also drives the on-screen THINKING/SPEAKING
 * avatar and paged reply captions on the WG1200 touchscreen. */
void muse_chat_ui_text_turn(char *text);
#endif
void muse_chat_text_cancel(void);

/*
 * Prints one "@chat" line per call (more if `text` is long): the type, then the
 * printf-style `fields` (JSON members, or NULL), then `text` escaped (or none).
 */
void muse_chat_console(const char *type, const char *text, const char *fields, ...)
    __attribute__((format(printf, 3, 4)));
/* Undoes the escapes in a line typed at the console (\n \r \t \\) in place; returns the length. */
size_t muse_chat_unescape(char *s);

#ifdef __cplusplus
}
#endif
