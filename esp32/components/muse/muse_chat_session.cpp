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
 * The Muse chat session: one HTTP-over-Noise connection to the VM (the transport
 * Home Link uses: TLS, WebSocket upgrade on /v1/noise, Noise handshake, then
 * multiplexed request streams), and the push-to-talk turns that run over it.
 *
 * A turn:
 *   1. POST /api/voice/dictation, request body left open; the mic is streamed
 *      up as 24 kHz PCM16 while the button is held, then half-closed. The VM
 *      answers with NDJSON transcripts (cumulative partials, then a final).
 *   2. POST /chat/stream with the transcript. The reply arrives as events on
 *      the connection's long-lived POST /chat/subscribe stream: one or more
 *      assistant messages, each delta.message_start / text_append / message_done.
 *   3. Each finished message is shown at reading pace (see start_tts to
 *      speak it with a TTS API of your own; Muse doesn't speak gadget replies).
 * A turn has no explicit end event; it settles once every
 * message is done and nothing has arrived for a few seconds.
 *
 * Everything network-side runs on one task. The voice task talks to it through
 * a command queue, a stream buffer of mic audio, an event queue (captions) and
 * a stream buffer of reply audio. A generation number tags each turn so that
 * events and audio of a cancelled turn are dropped.
 *
 * With CONFIG_MUSE_PHOTO_NOTES, a voice note can carry a photo taken at the
 * press (muse_chat_attach_jpeg): after the release it goes up as an image item
 * after the note's audio, in the same request, so Muse gets one message.
 *
 * A typed turn (muse_chat_text_turn, from the serial console) skips steps 1
 * and 3: the text goes to /chat/stream and the reply streams back to the
 * console as "@chat" lines instead of to the voice task.
 *
 * A realtime voice call (CONFIG_MUSE_REALTIME_VOICE, muse_voice_call.cpp)
 * runs on the same connection and task, on streams of its own (K_CALL,
 * K_END_CALL); this file only hands it their frames and polls it. With
 * CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER and a platform that sets the hooks,
 * the device registers on this connection before a call starts (K_CONTROL,
 * muse_call_register.h), so that Muse takes it as the calling device.
 */

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <strings.h>

#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "network_proxy_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

extern "C" {
#include "cJSON.h"
#include "minimp3.h"
#include "muse_account_api.h"
#include "muse_link.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_wifi.h"
}
#include "muse_chat_priv.h"
#include "muse_options.h"
#include "muse_tts.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_DICTATION_FIELD
#include "muse_link.h"
#include "muse_passcode.h"
#endif
#if CONFIG_MUSE_REALTIME_VOICE
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
#include "muse_call_register.h"
#endif
#include "muse_voice_call_priv.h"
#endif
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
#include "muse_review.h"
#endif
#if CONFIG_MUSE_RESEND_NOTES
#include "muse_resend.h"
#endif

#include "noise_device_key_attestation.h"
#include "noise_device_key_auth.h"
#include "noise_device_key_handshake.h"
#include "noise_device_key_time.h"

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/InitiatorHandshake.h>
#include <xplat/noise/core/PsaCryptoBackend.h>
#include <xplat/noise/core/ServiceCodec.h>

using namespace musegadgets::noise::core;

static const char *TAG = "muse_chat_session";

#define NOISE_PATH "/v1/noise"
#define NOISE_PORT 443
#define IO_TIMEOUT_US (15 * 1000000LL)

#define MIC_RATE 16000
#define DICT_RATE 24000
#define DICT_CHUNK_BYTES 8192              /* ~170 ms at 24 kHz */
#define SCRATCH (64 * 1024)                /* inbound frames reassemble up to this */
#define NDJSON_LINE_MAX (16 * 1024)               /* one NDJSON line / the chat ack */
#define SUB_LINE_MAX (256 * 1024)          /* an event line grows its buffer up to this */
#define CHAT_PART (16 * 1024)              /* one body chunk of a long typed message */
#if CONFIG_MUSE_VOICE_SESSION_COMPACT_BUFFERS       /* 2 MB of PSRAM: see its Kconfig help */
#define MP3_BUF (128 * 1024)
#define IN_BYTES (MIC_RATE * 2 * 2)        /* 2 s of mic backlog while connecting */
#define OUT_BYTES (MIC_RATE * 2 * 1)       /* 1 s of decoded reply */
#else
#define MP3_BUF (512 * 1024)
#define IN_BYTES (MIC_RATE * 2 * 8)        /* 8 s of mic backlog while connecting */
#define OUT_BYTES (MIC_RATE * 2 * 2)       /* 2 s of decoded reply */
#endif
#define MP3_HOLD (1441 + 4)               /* the largest MP3 frame and the next header */
#define MP3_POLL_ROOM (SCRATCH + 8192)     /* stop reading the socket below this much MP3 room */
static_assert(MP3_BUF > MP3_POLL_ROOM + MP3_HOLD, "reads would stall with the MP3 buffer empty");
#define MP3_DECODE_PRIORITY 2              /* a whole file (muse_chat_mp3_decode): below the session tasks' 5 */
#define MP3_DECODE_SLICE_US 20000          /* then it gives up the core for a tick */
#define MP3_DECODE_WINDOW (16 * 1024)      /* per call: any frame and the next headers, and a bound on its search */
/* A window with no frame in it: the next starts this far back, so a frame it cut off (a free-format one is found
 * from three headers up to 2304 bytes apart) is whole in the next. */
#define MP3_DECODE_BACKUP (2 * 2304 + 8)
#define MP3_DECODE_JUNK_MAX (32 * 1024)    /* searched since the last frame decoded: no more */
#define MP3_DECODE_JUNK_TOTAL (64 * 1024)  /* nor in all: a file's whole search stays bounded */
#define EV_TEXT 72
#define CAPTION_TEXT 1024                  /* a message's text, for captions timed to its speech */
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
#define TEXT_MAX (32 * 1024)               /* the whole reply, kept for later review, in PSRAM */
#else
#define TEXT_MAX CAPTION_TEXT
#endif
/* The part of a message's kept text the automatic captions pace and show. */
#define CAPTION_LEN(text) strnlen((text), CAPTION_TEXT - 1)
#define SPEECH_CHARS_PER_S 14              /* until the speech's length is known */
#define TEXT_CHARS_PER_S 16                /* speaker off: reading pace, a little over speech */
#define TEXT_HOLD_S 2                      /* speaker off: how long a message's last lines stay up */

#define PING_US (20 * 1000000LL)
#define DEAD_US (60 * 1000000LL)           /* nothing from the server, pongs included */
#define PROBE_IDLE_US (5 * 1000000LL)      /* a turn on a connection this quiet pings it first */
#define PROBE_US (2 * 1000000LL)           /* ... and replaces it if nothing comes back this soon */
#define IDLE_CLOSE_US (10 * 60 * 1000000LL)
#define AUTO_RETRY_MIN_US (5 * 1000000LL)  /* connecting without a turn, after a failure */
#define AUTO_RETRY_MAX_US (120 * 1000000LL)
#define FINAL_TIMEOUT_US (15 * 1000000LL)  /* release -> final transcript */
#define REPLY_TIMEOUT_US (60 * 1000000LL)  /* chat posted -> first assistant message */
#define TURN_CAP_US (180 * 1000000LL)
#define SETTLE_US (3 * 1000000LL)          /* quiet period that ends a turn */
#define BUSY_HOLD_US (20 * 1000000LL)      /* how long a busy agent keeps it open */
#define TEXT_REPLY_TIMEOUT_US (5 * 60 * 1000000LL)   /* typed turns: agents can work a while */
#define TEXT_TURN_CAP_US (15 * 60 * 1000000LL)
#define TEXT_BUSY_HOLD_US (5 * 60 * 1000000LL)
#define DETACH_US (20 * 1000000LL)         /* acked, Muse working, no reply yet: say so, and free the device */
#define PENDING_US (30 * 60 * 1000000LL)   /* how long a detached request's reply is waited for */
#define PENDING_IDLE_US (10 * 1000000LL)   /* ... once Muse no longer says it's working */
/*
 * The VM's streaming dictation has no ASR behind it right now, so each press
 * goes to the chat as a voice note, the way the phone app sends them, and the
 * server transcribes it. Set to 0 to stream to /api/voice/dictation instead.
 */
#define VOICE_NOTE 1
#define NOTE_MAX_BYTES (MIC_RATE * 2 * 20) /* 20 s of 16 kHz PCM; Muse stops at 15 */
#define NOTE_PART_BYTES (DICT_CHUNK_BYTES / 4 * 3)   /* staged PCM that base64s to one body chunk */

#define MAX_MSGS 8

/* ---- Voice task <-> session task ---- */

enum cmd_type_t : uint8_t {
    CMD_CONNECT, CMD_FORGET, CMD_BEGIN, CMD_END, CMD_CANCEL, CMD_TEXT,
#if CONFIG_MUSE_BOARD_WXM_WG1200
    CMD_UI_TEXT,
#endif
    CMD_TEXT_CANCEL, CMD_WAKE, CMD_INCOMING, CMD_OPTION,
#if CONFIG_MUSE_PHOTO_NOTES
    CMD_PHOTO,
#endif
#if CONFIG_MUSE_DICTATION_FIELD
    CMD_DICTATE,
#endif
};

struct cmd_t {
    cmd_type_t type;
    uint32_t gen;
    char *text;              /* CMD_TEXT: malloc'd, freed by the session task; CMD_PHOTO: its base64 */
#if CONFIG_MUSE_PHOTO_NOTES
    size_t len = 0;          /* CMD_PHOTO: the base64's length */
#endif
};

struct ev_t {
    muse_chat_ev_t type;
    uint32_t gen;
    char text[EV_TEXT];
#if CONFIG_MUSE_RESEND_NOTES
    muse_chat_fail_t fail;   /* MUSE_CHAT_EV_ERROR: what it means for the note */
#endif
};

static QueueHandle_t s_cmds, s_events;
static StreamBufferHandle_t s_in, s_out;
static std::atomic<uint32_t> s_gen{0};
/* The guard of the note muse_chat_turn_begin() started (muse_chat_turn_guard), NULL for none. */
static std::atomic<bool (*)(void)> s_turn_guard{nullptr};
static std::atomic<bool> s_resting{false};

/* ---- Connection ---- */

struct conn_t {
    esp_tls_t *tls;
    PsaCryptoBackend *crypto;
    ClientSession *session;
    uint8_t *ws, *rx, *tf, *sr, *svc, *env;   /* PSRAM scratch */
    int64_t next_id;
    int64_t sub_id;
    int64_t last_rx_us, last_ping_us, last_use_us;
};

static conn_t s_conn;
static bool s_connected;
static muse_account_vm_t s_vm;       /* cached per-VM credentials */
static bool s_vm_direct;           /* s_vm.vm_token is the device token itself */
/* How to authenticate on s_vm: a keyed device's VM gets the device-key
 * handshake (the same driver as the control session), never the keyless
 * one. Holds the device key while s_vm is cached; forget_vm() wipes it. */
static muse_device_auth_t s_vm_auth;
static uint16_t s_close_code;      /* code of the last WebSocket close frame */
/* Constant false without device-key auth (main's Kconfig), so such a build
 * links no device-key handshake. */
static bool vm_keyed(void)
{
#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH
    return s_vm_auth.mode == MUSE_DEVICE_AUTH_KEYED;
#else
    return false;
#endif
}
/* Where s_vm's credential may go: the provisioned server for device credentials,
 * the Muse setting only for a token entered in Muse. Set with s_vm. */
static char s_host[(MUSE_DEVICE_HOST_MAX > MUSE_HOST_MAX ? MUSE_DEVICE_HOST_MAX : MUSE_HOST_MAX) + 1];
/* When to connect without a turn asking: once Wi-Fi is up, again with backoff
 * if that fails or the connection drops, not after an idle close. */
static int64_t s_auto_next_us;
static int64_t s_auto_backoff_us = AUTO_RETRY_MIN_US;

/* ---- Streams on the connection ---- */

enum kind_t : uint8_t { K_NONE, K_SUB, K_DICT, K_CHAT, K_TTS, K_CALL, K_END_CALL, K_OPTION_STATE, K_CONTROL };

struct stream_t {
    int64_t id;
    kind_t kind;
    int status;
    int msg;                 /* K_TTS: index into the turn's messages */
    char *line;              /* NDJSON line / buffered body */
    size_t cap;              /* line's size: NDJSON_LINE_MAX, grown for a long event line, then shrunk back */
    size_t len;
    bool overflow;
};

#define MAX_STREAMS 6
static stream_t s_streams[MAX_STREAMS];

/* ---- The current turn ---- */

enum phase_t : uint8_t { P_IDLE, P_LISTEN, P_WAIT_FINAL, P_WAIT_REPLY };

enum tts_t : uint8_t { TTS_NONE, TTS_QUEUED, TTS_ACTIVE, TTS_FINISHED };

struct msg_t {
    char id[80];
    size_t len;              /* reply text length so far */
    size_t console_bytes;    /* raw text sent to the typed chat reader */
    uint8_t marker_prefix;   /* potential opening delimiter held across deltas */
    bool inside_marker, closing_bracket;
    char tail[128];          /* its last characters, for the caption */
    bool done;
    bool emptied;            /* its final emptied it on purpose: nothing streamed after counts */
    bool given;              /* a final gave it text (a typed turn keeps that apart from len) */
    bool foreign;            /* taken for ours, it named another's request later: not this note's reply */
    /* Bound before the ack: the request a piece of it named, else the user row it followed (judged at the ack). */
    char named[80], after[80];
    tts_t tts;
    uint32_t pcm_start;      /* where its speech starts in the reply audio */
    uint32_t pcm_frames;     /* estimated duration, refined as MP3 completes */
    uint32_t pcm_end;        /* final queued cursor, including the caption hold */
};

struct resampler_t {
    uint32_t step;           /* Q16 input samples per output sample */
    uint32_t pos;
    int16_t prev;
};

struct turn_t {
    phase_t phase;
    uint32_t gen;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
    uint32_t review;         /* this turn's identity for reply review (typed turns all have gen 0) */
#endif
    bool text;               /* typed at the console: the reply goes there, unspoken */
#if CONFIG_MUSE_DICTATION_FIELD
    bool dictate;            /* dictation into a field: the transcript is the result, no chat */
    bool dict_error;         /* its stream reported an error */
    bool dict_full;          /* its transcript is full: nothing more is added */
    char dict_committed[1024];   /* its finals so far: the transcript without the partial */
#endif
#if CONFIG_MUSE_BOARD_WXM_WG1200
    bool ui_text;            /* also drive on-screen THINKING/SPEAKING captions */
    int64_t pace_us;
#endif
    bool end_requested, end_sent, chat_posted, acked;
    /* The newest user row seen this turn, compared with ours once the ack names them: a reply naming no request
     * after another message's row may be its answer. */
    char user_row[80];
    int64_t dict_id, chat_id;
    int64_t start_us, end_sent_us, chat_us, last_event_us, last_content_us;
    uint64_t sent24;         /* 24 kHz frames sent to dictation */
    resampler_t up;
    uint8_t *chunk;          /* DICT_CHUNK_BYTES, plus the note's tail */
    size_t chunk_len;
    uint8_t *note;           /* NOTE_PART_BYTES of 16 kHz PCM waiting for base64 */
    size_t note_len;
    size_t pcm_bytes;        /* the note so far */
    size_t body_sent;
#if CONFIG_MUSE_RESEND_NOTES
    bool note_up;            /* the note's last body chunk went out */
    int note_status;         /* the note request's HTTP status, 0 before one */
#endif
    char *texts;             /* MAX_MSGS * TEXT_MAX: each message's text */
    uint32_t pcm_out;        /* reply audio frames handed to the voice task */
    char committed[512];     /* finals that arrived before the half-close */
    char partial[512];
    char user_ids[2][80];
    muse_chat_rejected_t rejected;
    muse_chat_rejected_t declined;   /* replies naming no request taken for another message's: so are their pieces */
    /* Reply events after a user row before the ack, held until it says whose that row is (take_ack). */
    struct cJSON *held[16];
    char held_after[16][80];   /* the user row each followed */
    int nheld;
    msg_t msgs[MAX_MSGS];
    int nmsgs;
    bool agent_busy;
    /* TTS */
    int tts_msg;             /* message being fetched (or shown, speaker off), or -1 */
    bool silent;             /* speaker off: tts_msg is paced by silence, not fetched */
    bool spoken;             /* tts_msg's MP3 comes from the muse_tts.h provider */
    bool taken_back;         /* the reply shown was emptied with nothing in its place: the caption shows nothing */
    uint8_t *mp3;            /* MP3_BUF */
    size_t mp3_len;
    bool mp3_ended;
    mp3dec_t dec;
    resampler_t down;
    int kbps;
    int down_rate;
    bool detached;           /* the reply is slow: a notice is said, the turn ends, the reply starts another */
    bool incoming;           /* plays a reply to a request that outlived its turn */
#if CONFIG_MUSE_PHOTO_NOTES
    char *photo;             /* base64 JPEG to send after the note's audio, freed once sent or dropped */
    size_t photo_len;
#endif
};

/*
 * A request Muse was still working on when its turn ended (turn_detach,
 * pending_arm). Live deltas name no request, so its reply is known by the
 * message row that names it (reply_to_message_id). That row is held until the
 * voice task is idle and asks for it (muse_chat_incoming), then played as a
 * turn of its own (incoming_play). Forgotten once played, once Muse stops
 * saying it's working (unless a row is held), or PENDING_US after it was armed.
 */
struct pending_t {
    bool active;
    bool busy;                   /* Muse's last word: still working */
    int64_t armed_us, status_us; /* when it was armed, and Muse's last status */
    char ids[2][80];             /* the request, as the ack named it */
    char played[MAX_MSGS][80];   /* its messages already played */
    int nplayed;
    char emptied[MAX_MSGS][80];  /* its messages emptied on purpose: not played, but replies to them are its own */
    int nemptied;
    struct cJSON *replies;       /* its rows, held for the voice task (an array, at most MAX_MSGS) */
};

/* 10 KB, most of it the MP3 decoder: in PSRAM on boards that let static data go
 * there (the AIPI), so Wi-Fi setup and TLS have the internal RAM. */
EXT_RAM_BSS_ATTR static turn_t s_turn;
EXT_RAM_BSS_ATTR static pending_t s_pending;
static muse_options_t *s_option_send, *s_option_save;
static bool s_option_sending;
static int64_t s_option_state_us;
#if CONFIG_MUSE_DICTATION_FIELD
static size_t whole_chars(const char *s, size_t n);

/* Dictation's transcript (muse_dictation_text): written by the session task, read from any thread, under a lock. It
 * belongs to one dictation (its turn's gen), and only that one's lines change it: muse_dictate_begin() hands it to the
 * new dictation and muse_chat_forget() to none, at once, so a line already on its way from the last dictation (or
 * account) is dropped. Never logged. */
#include <mutex>
static std::mutex s_dict_lock;
static uint32_t s_dict_owner;   /* the dictation's gen; 0: none */
static uint32_t s_dict_n;       /* transcripts published (the number readers see) */
static char s_dict_text[1024];
static bool s_dict_final;

static void dict_publish(uint32_t gen, const char *text, bool final)
{
    std::lock_guard<std::mutex> hold(s_dict_lock);
    if (gen != s_dict_owner) {
        return;
    }
    strlcpy(s_dict_text, text ? text : "", sizeof(s_dict_text));
    s_dict_final = final;
    s_dict_n++;
}

/* The last transcript published becomes the final one. */
static void dict_settle(uint32_t gen)
{
    std::lock_guard<std::mutex> hold(s_dict_lock);
    if (gen != s_dict_owner) {
        return;
    }
    s_dict_final = true;
    s_dict_n++;
}

/* The turn number when settings last changed (muse_chat_forget): a dictation asked for at or before it is
 * the last account's, and never starts. */
static std::atomic<uint32_t> s_forget_gen{0};

static bool dictation_current(uint32_t gen)
{
    return gen == s_gen.load() && gen > s_forget_gen.load();
}

/* Stops every dictation changing the transcript, which stays as it is (a cancel). Any thread. */
static void dict_release(void)
{
    std::lock_guard<std::mutex> hold(s_dict_lock);
    s_dict_owner = 0;
}

/* muse_dictate_begin()'s number, and the transcript handed to it, in one step with a settings change's (dict_forget):
 * a dictation either comes after the change and owns its transcript, or before it and never starts. */
static uint32_t dict_begin(void)
{
    std::lock_guard<std::mutex> hold(s_dict_lock);
    uint32_t gen = ++s_gen;
    s_dict_owner = gen;
    s_dict_text[0] = '\0';
    s_dict_final = false;
    s_dict_n++;
    return gen;
}

static void dict_forget(void)
{
    std::lock_guard<std::mutex> hold(s_dict_lock);
    s_forget_gen = s_gen.load();   /* a dictation asked for before this never opens on the next account */
    s_dict_owner = 0;              /* nor is the last account's transcript readable, or changed */
    s_dict_text[0] = '\0';
    s_dict_final = false;
    s_dict_n++;
}

/* The gadget locked: what was dictated is gone, not hidden. The transcript goes and its
 * ownership ends, so a line still on its way publishes nothing; a dictation after the unlock
 * starts empty as always. The lock calls it where it engages (muse_passcode_platform_locked);
 * safe from any task. */
extern "C" void muse_dictation_locked(void)
{
    std::lock_guard<std::mutex> hold(s_dict_lock);
    if (!s_dict_owner && !s_dict_text[0] && !s_dict_final) {
        return;
    }
    s_dict_owner = 0;
    s_dict_text[0] = '\0';
    s_dict_final = false;
    s_dict_n++;
}
#endif

static std::atomic<bool> s_incoming{false};   /* a reply is held: muse_chat_incoming() */
static std::atomic<bool> s_incoming_used{false};   /* a voice task plays them (the Voice PE's doesn't) */

/* Turn milestones, logged together when the turn ends. */
enum mark_t : uint8_t { M_RELEASE, M_SENT, M_ACK, M_TEXT, M_DONE, M_TTS, M_MP3, M_AUDIO, M_COUNT };
static const char *const MARK_NAMES[M_COUNT] = { "release", "sent", "ack", "text", "done", "tts", "mp3", "audio" };
static int64_t s_marks[M_COUNT];
static char s_reply_shown[EV_TEXT];   /* the pre-speech caption last sent */
#if CONFIG_MUSE_BOARD_WXM_WG1200
#define SENT_PAGE_S 8                 /* how long each page of a touchscreen turn's prompt stays up */
static char *s_sent;                  /* "SENT: <prompt>" of a touchscreen turn, shown until the reply */
static int s_sent_slot;               /* the SENT_PAGE_S period whose page is up, -1 before the first */
#endif

static void mark(mark_t m);
static void tts_cancel(void);   /* muse_tts.h: drops the provider's request in flight */
static bool open_note(void);
static void log_marks(void);
static int16_t *s_pcm;       /* MINIMP3_MAX_SAMPLES_PER_FRAME */
static int16_t *s_pcm16;     /* resampled output */
static int64_t s_last_seq;
static int64_t s_last_row_seq;   /* message rows are numbered in the chat's own order, apart from live events */
static int64_t s_last_user_seq;  /* ...and user rows on their own: a newer user row can come before Muse's */

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void mark(mark_t m)
{
    if (!s_marks[m]) {
        s_marks[m] = now_us();
    }
}

static void log_marks(void)
{
    char line[160];
    int n = 0;
    for (int i = M_SENT; i < M_COUNT && n < (int)sizeof(line); i++) {
        if (s_marks[M_RELEASE] && s_marks[i]) {
            n += snprintf(line + n, sizeof(line) - n, " %s +%d", MARK_NAMES[i],
                          (int)((s_marks[i] - s_marks[M_RELEASE]) / 1000));
        }
    }
    ESP_LOGI(TAG, "timing (ms after release):%s", n ? line : " none");
}

static void *psram_alloc(size_t n)
{
    return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

static void *json_alloc(size_t n)
{
    return psram_alloc(n);
}

/* cJSON's allocator: the PSRAM one above, unless the host keeps its own (muse_chat_keep_json_hooks, muse_chat.h). */
static bool s_keep_json_hooks;

extern "C" void muse_chat_keep_json_hooks(void)
{
    s_keep_json_hooks = true;
}

static void json_hooks_install(void)
{
    if (s_keep_json_hooks) {
        return;
    }
    cJSON_Hooks hooks = { json_alloc, heap_caps_free };
    cJSON_InitHooks(&hooks);
}

/* ---- Events to the voice task ---- */

static void emit(muse_chat_ev_t type, const char *text)
{
    if (s_turn.text) {
        return;   /* typed turns report to the console instead */
    }
    ev_t ev = {};
    ev.type = type;
    ev.gen = s_turn.gen;
    if (type == MUSE_CHAT_EV_HEARD) {
        muse_chat_tail_words(text ? text : "", ev.text, sizeof(ev.text));
    } else if (text) {
        strlcpy(ev.text, text, sizeof(ev.text));
    }
#if CONFIG_MUSE_RESEND_NOTES
    if (type == MUSE_CHAT_EV_ERROR) {
        ev.fail = muse_resend_failure(s_turn.note_status, s_turn.note_up);
    }
#endif
    /* Captions are lossy; the end of a turn, and whether the note got there, must get through. */
    TickType_t wait = (type == MUSE_CHAT_EV_DONE || type == MUSE_CHAT_EV_ERROR || type == MUSE_CHAT_EV_SENT)
                          ? pdMS_TO_TICKS(200)
                          : 0;
    xQueueSend(s_events, &ev, wait);
}

/* ---- TLS / WebSocket (from Link's main/noise_control.cpp) ---- */

/* BLE-only builds (CONFIG_MUSE_GADGET_BLE_STANDALONE): Wi-Fi never starts, so
 * this session never connects (ensure_connected stops at muse_wifi_connected())
 * and no TLS connection exists. kNoNet says so to the compiler, which keeps
 * TLS, HTTP and the IP stack out of the image (about 300 KB on the
 * ESP-Mosaico); the session's task and its state behave as before. */
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
static constexpr bool kNoNet = true;
#else
static constexpr bool kNoNet = false;
#endif

/* Writes all of len by `by` (now_us() time; 0: IO_TIMEOUT_US from now, ordinary session traffic). */
static bool write_all(esp_tls_t *tls, const void *buf, size_t len, int64_t by = 0)
{
    if (kNoNet) {
        return false;
    }
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    int64_t deadline = by ? by : now_us() + IO_TIMEOUT_US;
    while (len) {
        if (now_us() >= deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_write(tls, p, len);
        if (n > 0) {
            p += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            ESP_LOGW(TAG, "tls write: %d (errno %d)", (int)n, errno);
            return false;
        }
    }
    return true;
}

/* Reads exactly len bytes by `by` (as write_all: 0 waits up to the I/O timeout). */
static bool read_all(esp_tls_t *tls, uint8_t *buf, size_t len, int64_t by = 0)
{
    if (kNoNet) {
        return false;
    }
    int64_t deadline = by ? by : now_us() + IO_TIMEOUT_US;
    while (len) {
        if (now_us() >= deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_read(tls, buf, len);
        if (n > 0) {
            buf += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            return false;
        }
    }
    return true;
}

static bool ws_send_binary(esp_tls_t *tls, const uint8_t *payload, size_t len)
{
    uint8_t hdr[14];
    size_t hl;
    hdr[0] = 0x82;   /* FIN | binary */
    if (len < 126) {
        hdr[1] = 0x80 | len;
        hl = 2;
    } else if (len <= 65535) {
        hdr[1] = 0x80 | 126;
        hdr[2] = len >> 8;
        hdr[3] = len & 0xff;
        hl = 4;
    } else {
        hdr[1] = 0x80 | 127;
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint64_t)len >> (56 - 8 * i);
        }
        hl = 10;
    }
    uint32_t key = esp_random();
    memcpy(hdr + hl, &key, 4);
    hl += 4;
    if (!write_all(tls, hdr, hl)) {
        return false;
    }
    const uint8_t *mk = reinterpret_cast<const uint8_t *>(&key);
    uint8_t chunk[512];
    for (size_t off = 0; off < len;) {
        size_t n = len - off < sizeof(chunk) ? len - off : sizeof(chunk);
        for (size_t i = 0; i < n; i++) {
            chunk[i] = payload[off + i] ^ mk[(off + i) & 3];
        }
        if (!write_all(tls, chunk, n)) {
            return false;
        }
        off += n;
    }
    return true;
}

static bool ws_send_ping(esp_tls_t *tls, int64_t by = 0)
{
    uint8_t frame[6] = { 0x89, 0x80 };
    uint32_t key = esp_random();
    memcpy(frame + 2, &key, 4);
    return write_all(tls, frame, sizeof(frame), by);
}

/*
 * Reads one WebSocket frame. With `wait` false, returns -2 at once if nothing
 * is pending. Returns the payload length, -3 for a ping/pong (answered here),
 * 0 when the peer closed, NOISE_DEVICE_KEY_WS_RECV_CLOSED for a close frame (its code in
 * s_close_code), -1 on error. Its reads and a pong's write end by `by`, as
 * read_all's (0: the I/O timeout each).
 */
static ssize_t ws_recv(esp_tls_t *tls, uint8_t *buf, size_t cap, bool wait, int64_t by = 0)
{
    if (kNoNet) {
        return -1;
    }
    uint8_t hdr[2];
    int64_t deadline = by ? by : now_us() + IO_TIMEOUT_US;
    for (;;) {
        ssize_t n = esp_tls_conn_read(tls, hdr, 1);
        if (n == 1) {
            break;
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (!wait) {
                return -2;
            }
            if (now_us() >= deadline) {
                return -1;
            }
            vTaskDelay(1);
            continue;
        }
        return n == 0 ? 0 : -1;
    }
    if (!read_all(tls, hdr + 1, 1, by)) {
        return -1;
    }
    uint8_t opcode = hdr[0] & 0x0f;
    bool masked = hdr[1] & 0x80;
    uint64_t plen = hdr[1] & 0x7f;
    uint8_t ext[8];
    if (plen == 126) {
        if (!read_all(tls, ext, 2, by)) {
            return -1;
        }
        plen = (ext[0] << 8) | ext[1];
    } else if (plen == 127) {
        if (!read_all(tls, ext, 8, by)) {
            return -1;
        }
        plen = 0;
        for (int i = 0; i < 8; i++) {
            plen = (plen << 8) | ext[i];
        }
    }
    uint8_t mask[4] = { 0 };
    if (masked && !read_all(tls, mask, 4, by)) {
        return -1;
    }
    if (plen > cap) {
        ESP_LOGE(TAG, "WS frame too large: %llu", (unsigned long long)plen);
        return -1;
    }
    /* RFC 6455 §5.5: control frames carry at most 125 bytes, and a pong's
     * 7-bit length couldn't echo more. Fail the connection, as Link does. */
    if (opcode >= 0x8 && plen > 125) {
        ESP_LOGE(TAG, "WS control frame too large: %llu", (unsigned long long)plen);
        return -1;
    }
    if (!read_all(tls, buf, plen, by)) {
        return -1;
    }
    if (masked) {
        for (size_t i = 0; i < plen; i++) {
            buf[i] ^= mask[i & 3];
        }
    }
    if (opcode == 0x8) {
        s_close_code = noise_device_key_ws_close_code(buf, plen);
        ESP_LOGW(TAG, "WS close frame: code %u", (unsigned)s_close_code);
        return NOISE_DEVICE_KEY_WS_RECV_CLOSED;
    }
    if (opcode == 0x9) {
        /* A pong cut short leaves half a frame on the connection: that fails it, as any failed write does. */
        uint8_t pong[6] = { 0x8A, (uint8_t)(0x80 | plen), 0, 0, 0, 0 };   /* mask key 0 */
        if (!write_all(tls, pong, sizeof(pong), by) || (plen && !write_all(tls, buf, plen, by))) {
            return -1;
        }
        return -3;
    }
    if (opcode == 0xA) {
        return -3;
    }
    return (ssize_t)plen;
}

/* Query escaping as Link's main/noise_upgrade.h: keeps RFC 3986 unreserved plus !~*'(). */
static void query_escape(const char *in, char *out, size_t cap)
{
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char c = *in;
        if (isalnum(c) || strchr("-_.!~*'()", c)) {
            out[o++] = c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = '\0';
}

/* Returns the HTTP status of the upgrade (101 on success), or 0. */
static int ws_upgrade(esp_tls_t *tls, const char *vm_id, const char *token)
{
    if (kNoNet) {
        return 0;
    }
    char id[3 * 128 + 1];
    query_escape(vm_id, id, sizeof(id));
    /* The VM takes the app identity of every request on this connection from
     * the upgrade's app_id (it drops a per-request x-app-id), and voice calls
     * need one. */
    char app[3 * 64 + 16] = "";
#if CONFIG_MUSE_REALTIME_VOICE
    if (CONFIG_MUSE_REALTIME_VOICE_APP_ID[0]) {
        strcpy(app, "&app_id=");
        query_escape(CONFIG_MUSE_REALTIME_VOICE_APP_ID, app + 8, sizeof(app) - 8);
    }
#endif
    size_t cap = 512 + strlen(id) + strlen(app) + strlen(token) + strlen(s_host);
    char *req = static_cast<char *>(malloc(cap));
    if (!req) {
        return 0;
    }
    int len = snprintf(req, cap,
                       "GET " NOISE_PATH "?vm_id=%s%s HTTP/1.1\r\n"
                       "Host: %s\r\n"
                       "Authorization: Bearer %s\r\n"
                       "Upgrade: websocket\r\n"
                       "Connection: Upgrade\r\n"
                       "Sec-WebSocket-Version: 13\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                       "\r\n",
                       id, app, s_host, token);
    bool sent = write_all(tls, req, len);
    free(req);
    if (!sent) {
        return 0;
    }
    /* Edge error responses carry a ~1.4 KB Proxy-Status header. */
    const size_t kCap = 4096;
    char *hdr = static_cast<char *>(malloc(kCap));
    if (!hdr) {
        return 0;
    }
    size_t have = 0;
    int status = 0;
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (now_us() < deadline && have < kCap) {
        ssize_t n = esp_tls_conn_read(tls, hdr + have, kCap - have);
        if (n > 0) {
            size_t from = have >= 3 ? have - 3 : 0;
            have += n;
            bool end = false;
            for (size_t i = from; i + 3 < have; i++) {
                if (!memcmp(hdr + i, "\r\n\r\n", 4)) {
                    end = true;
                    break;
                }
            }
            if (end) {
                break;
            }
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            break;
        }
    }
    /* The status line's 3 digits, from the bytes read only: hdr has no NUL
     * and a response can fill all of it (as Link's noise_upgrade_status_code,
     * main/noise_upgrade.h). */
    const char *code = hdr + 9;
    if (have >= 12 && !memcmp(hdr, "HTTP/", 5) && code[0] >= '0' && code[0] <= '9' && code[1] >= '0' &&
        code[1] <= '9' && code[2] >= '0' && code[2] <= '9') {
        status = (code[0] - '0') * 100 + (code[1] - '0') * 10 + (code[2] - '0');
    }
    free(hdr);
    return status;
}

static bool noise_handshake(conn_t *c)
{
    ByteSpan out(c->ws, ClientSession::kMaxOutboundWebSocketPayloadSize);
    auto m1 = c->session->WriteHandshakeMessage1(out);
    if (!m1.ok() || !ws_send_binary(c->tls, c->ws, m1.size())) {
        ESP_LOGE(TAG, "handshake msg1 failed");
        return false;
    }
    ssize_t n = ws_recv(c->tls, c->rx, SCRATCH, true);
    if (n <= 0) {
        ESP_LOGE(TAG, "handshake msg2 not received (%d)", (int)n);
        return false;
    }
    uint8_t extra[256];
    size_t extra_len = 0;
    Status st = c->session->ReadHandshakeMessage2(ConstByteSpan(c->rx, n), ByteSpan(extra, sizeof(extra)), extra_len);
    if (!st.ok()) {
        ESP_LOGE(TAG, "handshake msg2: %s", st.str());
        return false;
    }
    /* The owner's msg3 payload is an empty protobuf; the bearer header authenticated us. */
    auto m3 = c->session->WriteHandshakeMessage3(ConstByteSpan(), out);
    if (!m3.ok() || !ws_send_binary(c->tls, c->ws, m3.size())) {
        ESP_LOGE(TAG, "handshake msg3 failed");
        return false;
    }
    return c->session->isEstablished();
}

/* ---- Device-key handshake (shared with the control session) ---- */

static bool device_ws_send(void *ctx, const uint8_t *data, size_t len)
{
    return ws_send_binary(static_cast<conn_t *>(ctx)->tls, data, len);
}

static int device_ws_recv(void *ctx, uint8_t *buf, size_t cap, uint16_t *close_code)
{
    ssize_t n = -3;
    /* ws_recv() answers pings itself and reports them; keep waiting for msg2. */
    for (int control = 0; n == -3 && control < 8; control++) {
        n = ws_recv(static_cast<conn_t *>(ctx)->tls, buf, cap, true);
    }
    if (n > 0) {
        return (int)n;
    }
    if (n == 0 || n == NOISE_DEVICE_KEY_WS_RECV_CLOSED) {
        *close_code = n == 0 ? 0 : s_close_code;
        return NOISE_DEVICE_KEY_WS_RECV_CLOSED;
    }
    return NOISE_DEVICE_KEY_WS_RECV_FAILED;
}

static bool device_trusted_now(void *ctx, uint64_t *now_unix_s)
{
    (void)ctx;
    return noise_device_key_time_trusted_now(now_unix_s) == NOISE_DEVICE_KEY_TIME_TRUSTED;
}

/* What the settings screen shows for a device-key failure (fits err[48]). */
static const char *device_auth_error(noise_device_key_auth_result_t result)
{
    switch (result) {
    case NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN:
    case NOISE_DEVICE_KEY_AUTH_KEY_REVOKED:
    case NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE:
        return "Device needs pairing again";
    case NOISE_DEVICE_KEY_AUTH_STORE_LOCKED:
        return "VM locked: unlock it in the app";
    case NOISE_DEVICE_KEY_AUTH_REJECTED:
        return "VM refused this device";
    case NOISE_DEVICE_KEY_AUTH_UNAVAILABLE:
        return "VM device auth unavailable";
    case NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH:
    case NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID:
        return "VM failed the device-key check";
    case NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED:
        return "VM attestation failed";
    case NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED:
        return "Waiting for network time";
    case NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR:
        return "Device-side error, retrying";
    default:
        return "Noise handshake failed";
    }
}

static noise_device_key_auth_result_t device_handshake(conn_t *c, noise_device_key_handshake_outcome_t *outcome)
{
    noise_device_key_io_t io = { c, device_ws_send, device_ws_recv };
    noise_device_key_handshake_params_t params = {};
    params.device_key = s_vm_auth.key;
    params.key_id = s_vm_auth.key_id;
#if CONFIG_HOMEHUB_DEV_SKIP_ATTESTATION
    params.require_attestation = false;
    if (s_vm_auth.attested) {
        ESP_LOGW(TAG, "dev build: SKIPPING attestation");
    }
#else
    params.require_attestation = s_vm_auth.attested;
#endif
    params.trusted_now = device_trusted_now;
#if NOISE_DEVICE_KEY_ATTESTATION
    params.verify_attestation = noise_device_key_attestation_verify_on_worker;
#endif
    params.monotonic_us = now_us;
    params.msg_buf = c->rx;
    params.msg_buf_cap = SCRATCH;
    params.max_msg2_payload = SCRATCH - InitiatorHandshake::kMinMessage2Size;
    params.alloc = psram_alloc;
    params.free = heap_caps_free;
    noise_device_key_auth_result_t result = noise_device_key_handshake(*c->crypto, *c->session, io, params, outcome);
    if (result == NOISE_DEVICE_KEY_AUTH_OK && outcome->authenticated_unix_s) {
        noise_device_key_time_note_authenticated(outcome->authenticated_unix_s);
    }
    ESP_LOGI(TAG, "device-key handshake: %s (%s)", noise_device_key_auth_result_name(result),
             outcome->detail ? outcome->detail : "");
    return result;
}

/* wrote (may be NULL): set once a whole frame of it has gone on the socket (a frame cut short delivers nothing). */
static bool flush_outbound(conn_t *c, bool *wrote = nullptr)
{
    while (c->session->HasOutboundWebSocketPayload()) {
        auto r = c->session->WriteNextOutboundWebSocketPayload(
            ByteSpan(c->ws, ClientSession::kMaxOutboundWebSocketPayloadSize));
        if (!r.ok()) {
            ESP_LOGE(TAG, "send prepare failed: %s", r.status().str());
            return false;
        }
        if (!ws_send_binary(c->tls, c->ws, r.size())) {
            ESP_LOGE(TAG, "send failed (%u bytes)", (unsigned)r.size());
            return false;
        }
        if (wrote) {
            *wrote = true;
        }
    }
    c->last_use_us = now_us();
    return true;
}

/* ---- Streams ---- */

static stream_t *find_stream(int64_t id)
{
    for (auto &s : s_streams) {
        if (s.kind != K_NONE && s.id == id) {
            return &s;
        }
    }
    return nullptr;
}

/* A handler may end a stream and a new one may take its slot. */
static bool alive(const stream_t *s, int64_t id)
{
    return s->kind != K_NONE && s->id == id;
}

/* A long event line doubles its buffer (feed_lines()); between lines it goes
 * back to NDJSON_LINE_MAX, so one long reply doesn't hold PSRAM until reboot.
 * Only when empty: a shrink that fails keeps the larger buffer. */
static void shrink_line(stream_t *s)
{
    if (s->len || s->cap <= NDJSON_LINE_MAX) {
        return;
    }
    char *small = static_cast<char *>(heap_caps_realloc(s->line, NDJSON_LINE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (small) {
        s->line = small;
        s->cap = NDJSON_LINE_MAX;
    }
}

static void close_stream(stream_t *s)
{
    if (s) {
        s->kind = K_NONE;
    }
}

static bool send_reset(int64_t id)
{
    if (!s_connected || id <= 0) {
        return true;
    }
    close_stream(find_stream(id));
    ResetView rv{ ResetCode::Cancelled, StringView("cancelled") };
    auto r = s_conn.session->StartOutboundReset(ServiceType::Daemon, id, rv, ByteSpan(s_conn.svc, SCRATCH),
                                                ByteSpan(s_conn.env, SCRATCH));
    return r.ok() && flush_outbound(&s_conn);
}

/* Opens a request stream. Returns its id, or 0 if the connection failed. */
static int64_t open_stream(kind_t kind, const char *verb, const char *path, const char *content_type,
                           const char *accept, const char *body, bool end_body)
{
    stream_t *slot = nullptr;
    for (auto &s : s_streams) {
        if (s.kind == K_NONE) {
            slot = &s;
            break;
        }
    }
    if (!slot) {
        ESP_LOGE(TAG, "no free stream slot");
        return 0;
    }
    char req_id[40];
    snprintf(req_id, sizeof(req_id), "muse-%08lx-%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    HeaderView hdrs[4];
    size_t nh = 0;
    hdrs[nh++] = { StringView("x-request-id"), StringView(req_id) };
    hdrs[nh++] = { StringView("x-app-id"), StringView("hatch-web") };
    if (content_type) {
        hdrs[nh++] = { StringView("Content-Type"), StringView(content_type) };
    }
    if (accept) {
        hdrs[nh++] = { StringView("accept"), StringView(accept) };
    }
    int64_t id = s_conn.next_id++;
    ApplicationRequestView req;
    req.verb = StringView(verb);
    req.path = StringView(path);
    req.headers = Span<const HeaderView>(hdrs, nh);
    req.body = body ? ConstByteSpan(reinterpret_cast<const uint8_t *>(body), strlen(body)) : ConstByteSpan();
    req.end_body = end_body;
    auto r = s_conn.session->StartOutboundApplicationRequest(ServiceType::Daemon, id, req,
                                                             ByteSpan(s_conn.svc, SCRATCH),
                                                             ByteSpan(s_conn.env, SCRATCH));
    if (!r.ok()) {
        ESP_LOGE(TAG, "%s %s: %s", verb, path, r.status().str());
        return 0;
    }
    if (!flush_outbound(&s_conn)) {
        return 0;
    }
    slot->id = id;
    slot->kind = kind;
    slot->status = 0;
    slot->msg = -1;
    slot->len = 0;
    slot->overflow = false;
    shrink_line(slot);   /* a stream ended inside a long line's handler kept its buffer */
    ESP_LOGI(TAG, "stream %lld: %s %s", (long long)id, verb, path);
    return id;
}

static bool send_body(int64_t id, const uint8_t *data, size_t len, bool end_body)
{
    BodyChunkView chunk{ ConstByteSpan(data, len), end_body };
    auto r = s_conn.session->StartOutboundBodyChunk(ServiceType::Daemon, id, chunk, ByteSpan(s_conn.svc, SCRATCH),
                                                    ByteSpan(s_conn.env, SCRATCH));
    if (!r.ok()) {
        ESP_LOGE(TAG, "body chunk: %s", r.status().str());
        return false;
    }
    return flush_outbound(&s_conn);
}

/* ---- Connect / disconnect ---- */

#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
static void cr_connection_gone(void);
static bool cr_stream_end(stream_t *s, bool ok);
static void cr_data(ConstByteSpan data);
static bool cr_send_failed(void);
#endif

static void disconnect(const char *why)
{
    muse_options_disconnected();
    s_option_sending = false;
    if (!kNoNet && s_conn.tls) {
        ESP_LOGI(TAG, "disconnect: %s", why);
        esp_tls_conn_destroy(s_conn.tls);
    }
    if (s_conn.session) {
        s_conn.session->~ClientSession();
        heap_caps_free(s_conn.session);
    }
    if (s_conn.crypto) {
        s_conn.crypto->~PsaCryptoBackend();
        heap_caps_free(s_conn.crypto);
    }
    uint8_t *bufs[] = { s_conn.ws, s_conn.rx, s_conn.tf, s_conn.sr, s_conn.svc, s_conn.env };
    for (uint8_t *b : bufs) {
        heap_caps_free(b);
    }
    s_conn = conn_t{};
    for (auto &s : s_streams) {
        s.kind = K_NONE;
        s.len = 0;
        shrink_line(&s);   /* not held while disconnected */
    }
    s_connected = false;
    muse_state_set_presence(MUSE_PRESENCE_UNKNOWN, nullptr);   /* not known again until the next subscribe */
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
    cr_connection_gone();
#endif
#if CONFIG_MUSE_REALTIME_VOICE
    muse_voice_call_disconnected();
#endif
}

static void forget_vm(void)
{
    free(s_vm.vm_token);
    s_vm = muse_account_vm_t{};
    s_vm_direct = false;
    memset(&s_vm_auth, 0, sizeof(s_vm_auth));
    s_host[0] = '\0';
}

/* Fills s_vm from the account API (or the token itself). */
static bool resolve_vm(char *err, size_t err_cap)
{
    if (s_vm.vm_token) {
        return true;
    }
    char want[MUSE_VM_MAX + 1];
    muse_settings_vm_id(want);
    if (!muse_settings_device_token_len()) {
        /* No token of our own: use the device's Muse account and device key,
         * when it has one, on the server the device was provisioned with. The
         * Muse server setting never receives the device's bearer. */
        bool found = muse_link_vm_credentials(want, s_vm.vm_id, sizeof(s_vm.vm_id), s_vm.vm_name,
                                        sizeof(s_vm.vm_name), &s_vm.vm_token, s_host,
                                        sizeof(s_host), &s_vm_auth);
        if (found && !s_host[0]) {
            found = false;
        }
        if (found && s_vm_auth.mode != MUSE_DEVICE_AUTH_UNUSABLE) {
            ESP_LOGI(TAG, "VM %s (%s) via device account, %s", s_vm.vm_id, s_vm.vm_name,
                     s_vm_auth.mode == MUSE_DEVICE_AUTH_KEYED ? "device key" : "keyless");
            return true;
        }
        bool unusable = s_vm_auth.mode == MUSE_DEVICE_AUTH_UNUSABLE;
        forget_vm();
        if (unusable) {
            strlcpy(err, device_auth_error(NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE), err_cap);
        } else {
            strlcpy(err, muse_link_vm_linked() ? "Can't reach Muse's server" : "Not paired", err_cap);
        }
        return false;
    }
    char *token = static_cast<char *>(malloc(MUSE_TOKEN_MAX + 1));
    if (!token) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    /* Muse's own token goes to Muse's own server setting. */
    char host[MUSE_HOST_MAX + 1];
    muse_settings_server_host(host);
    strlcpy(s_host, host[0] ? host : "hatch.metaaivm.com", sizeof(s_host));
    muse_settings_device_token(token);
    int rc = muse_account_api_find_vm(token, want, &s_vm);
    if (rc == 0) {
        ESP_LOGI(TAG, "VM %s (%s)", s_vm.vm_id, s_vm.vm_name);
        free(token);
        return true;
    }
    if (want[0]) {
        /* Not a device token (or the API is down): try it as the VM's own token. */
        ESP_LOGW(TAG, "account API %s; using the token for VM %s directly",
                 rc == MUSE_ACCOUNT_API_AUTH ? "rejected the token" : "failed", want);
        strlcpy(s_vm.vm_id, want, sizeof(s_vm.vm_id));
        s_vm.vm_token = token;
        s_vm_direct = true;
        return true;
    }
    free(token);
    strlcpy(err, rc == MUSE_ACCOUNT_API_AUTH ? "Token rejected" : "Can't reach Muse's server", err_cap);
    return false;
}

static bool open_subscription(void)
{
    s_last_seq = s_last_row_seq = s_last_user_seq = 0;
    s_conn.sub_id = open_stream(K_SUB, "POST", "/chat/subscribe", "application/json", "application/x-ndjson", "{}",
                                true);
    return s_conn.sub_id != 0;
}

#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
/* TLS session resumption for the voice session's WebSocket, as Link's own
 * (main/noise_control.cpp, CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS): a
 * reconnect offers the last session, and an edge that kept it resumes (no
 * certificate chain, no ECDHE); one it doesn't resume falls back to a full
 * handshake, verified against the same CA bundle. Kept per host.
 * Session-task-owned. */
static esp_tls_client_session_t *s_tls_session;
static char *s_tls_session_host;

static void tls_resume_forget(void)
{
    if (s_tls_session) {
        esp_tls_free_client_session(s_tls_session);
    }
    free(s_tls_session_host);
    s_tls_session = nullptr;
    s_tls_session_host = nullptr;
}

static void tls_resume_offer(esp_tls_cfg_t &cfg)
{
    if (s_tls_session && (!s_tls_session_host || strcmp(s_tls_session_host, s_host) != 0)) {
        tls_resume_forget();
    }
    cfg.client_session = s_tls_session;
}

static void tls_resume_keep(esp_tls_t *tls)
{
    esp_tls_client_session_t *fresh = esp_tls_get_client_session(tls);
    char *copy = fresh ? strdup(s_host) : nullptr;
    if (!copy) {
        if (fresh) {
            esp_tls_free_client_session(fresh);
        }
        tls_resume_forget();
        return;
    }
    tls_resume_forget();
    s_tls_session = fresh;
    s_tls_session_host = copy;
}
#endif

static bool connect_once(char *err, size_t err_cap, int *http_status)
{
    *http_status = 0;
    if (kNoNet) {
        return false;
    }
#if !CONFIG_HOMEHUB_DEV_SKIP_ATTESTATION
    /* As the control session does: without trusted time the attestation
     * check would fail anyway, so don't make the VM produce one. */
    if (vm_keyed() && s_vm_auth.attested
        && noise_device_key_time_trusted_now(nullptr) != NOISE_DEVICE_KEY_TIME_TRUSTED) {
        strlcpy(err, device_auth_error(NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED), err_cap);
        return false;
    }
#endif
    if (!s_host[0]) {
        strlcpy(err, "No Muse server", err_cap);
        return false;
    }
    conn_t &c = s_conn;
    c.tls = esp_tls_init();
    if (!c.tls) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    esp_tls_cfg_t cfg = {};
    cfg.crt_bundle_attach = esp_crt_bundle_attach;   // a fallback full handshake verifies as always
    cfg.timeout_ms = 15000;
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
    tls_resume_offer(cfg);
#endif
    int64_t t0 = now_us();
    if (network_proxy_tls_connect(s_host, strlen(s_host), NOISE_PORT, &cfg, c.tls) != 1) {
        snprintf(err, err_cap, "Can't reach %s", s_host);
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
        tls_resume_forget();   // never retry with a session that may be what failed
#endif
        return false;
    }
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
    ESP_LOGI(TAG, "TLS in %lld ms%s", (long long)((now_us() - t0) / 1000),
             cfg.client_session ? ", last session offered" : "");
    tls_resume_keep(c.tls);
#endif
    int64_t t_tls = now_us();
    int status = ws_upgrade(c.tls, s_vm.vm_id, s_vm.vm_token);
    int64_t t_upgrade = now_us();
    *http_status = status;
    if (status != 101) {
        ESP_LOGW(TAG, "upgrade rejected: HTTP %d", status);
        if (status == 401 || status == 403) {
            strlcpy(err, "VM refused the token", err_cap);
        } else {
            snprintf(err, err_cap, "VM connect failed (HTTP %d)", status);
        }
        return false;
    }
    void *mem = psram_alloc(sizeof(PsaCryptoBackend));
    c.crypto = mem ? new (mem) PsaCryptoBackend() : nullptr;
    mem = c.crypto ? psram_alloc(sizeof(ClientSession)) : nullptr;
    c.session = mem ? new (mem) ClientSession(*c.crypto) : nullptr;
    c.ws = static_cast<uint8_t *>(psram_alloc(ClientSession::kMaxOutboundWebSocketPayloadSize));
    c.rx = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.tf = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.sr = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.svc = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.env = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    if (!c.session || !c.ws || !c.rx || !c.tf || !c.sr || !c.svc || !c.env) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    if (vm_keyed()) {
        noise_device_key_handshake_outcome_t outcome = {};
        noise_device_key_auth_result_t result = device_handshake(&c, &outcome);
        if (result != NOISE_DEVICE_KEY_AUTH_OK) {
            strlcpy(err, device_auth_error(result), err_cap);
            return false;
        }
    } else if (s_vm_auth.mode != MUSE_DEVICE_AUTH_KEYLESS) {
        strlcpy(err, device_auth_error(NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE), err_cap);
        return false;
    } else if (!noise_handshake(&c)) {
        strlcpy(err, "Noise handshake failed", err_cap);
        return false;
    }
    int64_t t_noise = now_us();
    int fd = -1;
    if (esp_tls_get_conn_sockfd(c.tls, &fd) != ESP_OK || fd < 0) {
        strlcpy(err, "Socket error", err_cap);
        return false;
    }
    lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    c.next_id = 1;
    c.last_rx_us = c.last_ping_us = c.last_use_us = now_us();
    s_connected = true;
    if (!open_subscription()) {
        strlcpy(err, "Subscribe failed", err_cap);
        return false;
    }
    ESP_LOGI(TAG, "connected to VM %s in %d ms (tls %d, upgrade %d, noise %d, subscribe %d)",
             s_vm.vm_id, (int)((now_us() - t0) / 1000), (int)((t_tls - t0) / 1000),
             (int)((t_upgrade - t_tls) / 1000), (int)((t_noise - t_upgrade) / 1000),
             (int)((now_us() - t_noise) / 1000));
    return true;
}

/* Whether s_conn still answers; if not, it is dropped. Below poll_socket(). */
static bool connection_answers(void);

static bool ensure_connected(void)
{
    if (s_connected && connection_answers()) {
        return true;
    }
    if (kNoNet || !muse_chat_configured() || !muse_wifi_connected()) {
        return false;
    }
    muse_chat_report(MUSE_CHAT_TESTING, "Connecting...");
    char err[48] = "";
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!resolve_vm(err, sizeof(err))) {
            break;
        }
        int status;
        if (connect_once(err, sizeof(err), &status)) {
            /* The settings page shows the VM in its VM ID row. */
            muse_chat_report_vm(s_vm.vm_id);
            muse_chat_report(MUSE_CHAT_REACHABLE, "");
            return true;
        }
        disconnect(err);
        /* A refused VM token may just be stale: fetch a fresh one once. */
        if ((status == 401 || status == 403) && !s_vm_direct) {
            forget_vm();
            continue;
        }
        break;
    }
    ESP_LOGW(TAG, "connect failed: %s", err);
    muse_chat_report(MUSE_CHAT_UNREACHABLE, err);
    return false;
}

/* ---- Resampling ---- */

static void resampler_init(resampler_t *r, int in_rate, int out_rate)
{
    r->step = (uint32_t)(((uint64_t)in_rate << 16) / out_rate);
    r->pos = 0;
    r->prev = 0;
}

/* Linear interpolation; state carries across calls. out must hold n*out/in + 2. */
static size_t resample(resampler_t *r, const int16_t *in, size_t n, int16_t *out)
{
    size_t o = 0;
    if (!n) {
        return 0;
    }
    /* Position 0 is the previous call's last sample, k is in[k-1]. */
    while ((r->pos >> 16) < n) {
        size_t i = r->pos >> 16;
        int32_t a = i ? in[i - 1] : r->prev;
        int32_t b = in[i];
        /* (b - a) spans 17 bits and the fraction 16, so the product needs 64. */
        out[o++] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * (int64_t)(r->pos & 0xffff)) >> 16));
        r->pos += r->step;
    }
    r->pos -= n << 16;
    r->prev = in[n - 1];
    return o;
}

/* ---- Turn: dictation ---- */

static void turn_reset_streams(void)
{
    send_reset(s_turn.dict_id);
    send_reset(s_turn.chat_id);
    for (auto &s : s_streams) {
        if (s.kind == K_TTS) {
            send_reset(s.id);
        }
    }
}

static void turn_finish(void)
{
    if (s_option_sending) {
        muse_options_result(s_option_send->generation, MUSE_OPTIONS_UNCERTAIN, false,
                            "Check the Muse app before answering again.");
        s_option_sending = false;
    }
    turn_reset_streams();
    for (int i = 0; i < s_turn.nheld; i++) {   /* a turn ended before its ack: what waited for it goes */
        cJSON_Delete(s_turn.held[i]);
    }
    s_turn.nheld = 0;
    s_turn.phase = P_IDLE;
    s_turn.dict_id = s_turn.chat_id = 0;
    s_turn.tts_msg = -1;
    s_turn.silent = false;
    tts_cancel();
    s_turn.mp3_len = 0;
#if CONFIG_MUSE_PHOTO_NOTES
    free(s_turn.photo);   /* never sent: the note was cancelled, failed or replaced */
    s_turn.photo = nullptr;
#endif
}

static void turn_fail(const char *why)
{
    if (s_option_sending) {
        muse_options_result(s_option_send->generation, MUSE_OPTIONS_UNCERTAIN, false,
                            "Check the Muse app before answering again.");
        s_option_sending = false;
    }
    ESP_LOGW(TAG, "turn failed: %s", why);
    if (s_turn.text) {
        muse_chat_console("error", why, nullptr);
    }
#if CONFIG_MUSE_BOARD_WXM_WG1200
    if (s_turn.ui_text) {
        muse_state_set_progress(0);
        muse_state_set_mode(MUSE_MODE_IDLE);
        (void)muse_state_set_caption_owned("%s", why);   /* a turn's outcome: research never covers it */
    }
#endif
    emit(MUSE_CHAT_EV_ERROR, why);
    turn_finish();
}

/* Ends the turn once its reply is in; `complete` is false when it was cut off. */
static void turn_done(bool complete)
{
    if (s_turn.text) {
        muse_chat_console("done", nullptr, "\"messages\":%d,\"complete\":%s", s_turn.nmsgs,
                           complete ? "true" : "false");
    }
#if CONFIG_MUSE_BOARD_WXM_WG1200
    if (s_turn.ui_text) {
        muse_state_set_progress(0);
        muse_state_set_mode(MUSE_MODE_IDLE);
        muse_state_set_caption("%s", "");
    }
#endif
    emit(MUSE_CHAT_EV_DONE, complete ? nullptr : "REPLY INCOMPLETE");
    turn_finish();
}

/* Ends any turn in progress and starts a fresh one. False if Hatch can't be reached. */
static bool turn_start(uint32_t gen, bool text
#if CONFIG_MUSE_BOARD_WXM_WG1200
                       , bool ui_text = false, const char *prompt_text = nullptr
#endif
)
{
    if (s_turn.phase != P_IDLE) {
        if (s_turn.text) {
            turn_fail("INTERRUPTED");
        } else {
            turn_finish();
        }
    }
    uint8_t *chunk = s_turn.chunk, *mp3 = s_turn.mp3, *note = s_turn.note;
    char *texts = s_turn.texts;
    for (int i = 0; i < s_turn.nheld; i++) {
        cJSON_Delete(s_turn.held[i]);
    }
    s_turn = turn_t{};
    s_turn.chunk = chunk;
    s_turn.mp3 = mp3;
    s_turn.note = note;
    s_turn.texts = texts;
    s_turn.gen = gen;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
    s_turn.review = muse_review_turn();
#endif
    s_turn.text = text;
#if CONFIG_MUSE_BOARD_WXM_WG1200
    s_turn.ui_text = ui_text;
#endif
    s_turn.tts_msg = -1;
    memset(s_marks, 0, sizeof(s_marks));
    s_reply_shown[0] = '\0';
    s_turn.start_us = now_us();
    resampler_init(&s_turn.up, MIC_RATE, DICT_RATE);
#if CONFIG_MUSE_BOARD_WXM_WG1200
    free(s_sent);
    s_sent = nullptr;
    s_sent_slot = -1;
    if (ui_text) {
        if (prompt_text && prompt_text[0]) {
            /* The whole prompt, however long: its pages take turns on screen. */
            size_t n = strlen(prompt_text) + sizeof("SENT: ");
            s_sent = static_cast<char *>(psram_alloc(n));
            if (s_sent) {
                snprintf(s_sent, n, "SENT: %s", prompt_text);
            }
        }
        muse_state_set_asleep(false);
        muse_state_poke();
        muse_state_set_progress(0);
        muse_state_set_mode(MUSE_MODE_THINKING);
        char page[MUSE_CAPTION_MAX];
        if (s_sent && muse_chat_caption_at(s_sent, 0, page, sizeof(page)) && page[0]) {
            strlcpy(s_reply_shown, page, sizeof(s_reply_shown));
            muse_state_set_caption("%s", page);
        } else {
            muse_state_set_caption(s_connected ? "ASKING MUSE..." : "CONNECTING TO MUSE...");
        }
    }
#endif
    if (!ensure_connected()) {
        turn_fail(muse_chat_configured() ? "CAN'T REACH MUSE" : "MUSE NOT SET UP");
        return false;
    }
    return true;
}

static void turn_begin(uint32_t gen)
{
    if (!turn_start(gen, false)) {
        return;
    }
    if (VOICE_NOTE) {
        char node[MUSE_NOTE_HEAD_MAX];
        if (!muse_chat_node_field(node, sizeof(node), muse_chat_node_id())) {
            /* No node to name: nothing went out, so the turn fails and the connection (and a question waiting for
             * its answer) stays. */
            turn_fail("CAN'T REACH MUSE");
            return;
        }
        if (!open_note()) {
            disconnect("chat open failed");
            turn_fail("CAN'T REACH MUSE");
            return;
        }
        s_turn.phase = P_LISTEN;
        return;
    }
    char path[64];
    snprintf(path, sizeof(path), "/api/voice/dictation?sample_rate_hz=%d", DICT_RATE);
    s_turn.dict_id = open_stream(K_DICT, "POST", path, nullptr, "application/x-ndjson", nullptr, false);
    if (!s_turn.dict_id) {
        disconnect("dictation open failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.phase = P_LISTEN;
}

/* Moves mic audio to the dictation stream, paced like a live mic. */
static bool pump_mic(void)
{
    static int16_t in[MIC_RATE / 50];
    static int16_t up[MIC_RATE / 50 * DICT_RATE / MIC_RATE + 4];
    for (;;) {
        /* Never run more than a second ahead of real time: the ASR upstream drops floods. */
        double elapsed = (now_us() - s_turn.start_us) / 1e6;
        if ((s_turn.sent24 + DICT_CHUNK_BYTES / 2) / (double)DICT_RATE > 1.0 + 1.5 * elapsed) {
            return true;   /* ahead of real time: the rest waits for the next poll (nothing failed) */
        }
        if (s_turn.gen != s_gen.load()) {
            return true;   /* a cancel or the next turn was asked for: the mic's audio is no longer this turn's */
        }
        size_t got = xStreamBufferReceive(s_in, in, sizeof(in), 0) / sizeof(int16_t);
        if (!got) {
            break;
        }
        if (s_turn.gen != s_gen.load()) {
            return true;   /* asked for meanwhile: what it read may be the next turn's, and goes nowhere */
        }
        size_t n = resample(&s_turn.up, in, got, up);
        const uint8_t *p = reinterpret_cast<const uint8_t *>(up);
        size_t bytes = n * sizeof(int16_t);
        while (bytes) {
            size_t take = DICT_CHUNK_BYTES - s_turn.chunk_len < bytes ? DICT_CHUNK_BYTES - s_turn.chunk_len : bytes;
            memcpy(s_turn.chunk + s_turn.chunk_len, p, take);
            s_turn.chunk_len += take;
            p += take;
            bytes -= take;
            if (s_turn.chunk_len == DICT_CHUNK_BYTES) {
                if (!send_body(s_turn.dict_id, s_turn.chunk, DICT_CHUNK_BYTES, false)) {
                    return false;
                }
                s_turn.sent24 += DICT_CHUNK_BYTES / 2;
                s_turn.chunk_len = 0;
            }
        }
    }
    if (s_turn.end_requested && !s_turn.end_sent) {
        if (s_turn.chunk_len && !send_body(s_turn.dict_id, s_turn.chunk, s_turn.chunk_len, false)) {
            return false;
        }
        s_turn.sent24 += s_turn.chunk_len / 2;
        s_turn.chunk_len = 0;
        if (!send_body(s_turn.dict_id, nullptr, 0, true)) {
            return false;
        }
        s_turn.end_sent = true;
        s_turn.end_sent_us = now_us();
        s_turn.phase = P_WAIT_FINAL;
        ESP_LOGI(TAG, "sent %.2fs of speech", (double)s_turn.sent24 / DICT_RATE);
    }
    return true;
}

/* ---- Turn: voice note ---- */

/* Base64-encodes the staged PCM into one body chunk; `last` pads and closes the request. */
static bool send_note_part(bool last)
{
    char *o = reinterpret_cast<char *>(s_turn.chunk);
    o += muse_chat_base64(s_turn.note, s_turn.note_len, o);
    if (last) {
        memcpy(o, MUSE_CHAT_NOTE_TAIL, sizeof(MUSE_CHAT_NOTE_TAIL) - 1);
        o += sizeof(MUSE_CHAT_NOTE_TAIL) - 1;
    }
    size_t n = o - reinterpret_cast<char *>(s_turn.chunk);
    s_turn.body_sent += n;
    s_turn.note_len = 0;
    return send_body(s_turn.chat_id, s_turn.chunk, n, last);
}

/*
 * Opens the chat request at the press and streams the note while it's
 * recorded, so only the last chunk goes out after the release. The length
 * isn't known until the end, so the WAV header gives the streaming "unknown"
 * size and the server reads to the end of the data.
 */
static bool open_note(void)
{
    char head[MUSE_NOTE_HEAD_MAX];   /* names the node (muse_chat_priv.h) */
    size_t head_len = muse_note_head(head, sizeof(head), muse_chat_node_id());
    if (!head_len) {
        return false;
    }
    s_turn.chat_id = open_stream(K_CHAT, "POST", "/chat/stream", "application/json", nullptr, nullptr, false);
    if (!s_turn.chat_id) {
        return false;
    }
    s_turn.body_sent = head_len;
    if (!send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(head), head_len, false)) {
        return false;
    }
    muse_chat_wav_header(s_turn.note, MIC_RATE);
    s_turn.note_len = MUSE_CHAT_WAV_HEADER;
    return true;
}

#if CONFIG_MUSE_PHOTO_NOTES
/*
 * Ends the note's request with its photo, an image item after the audio
 * (the audio's last part has gone without the tail). The pieces come straight
 * from the photo and the constant framing, never through s_turn.chunk. A press
 * or cancel during the upload (the generation moves) resets the request
 * before its last piece, so Muse never gets the note, as for a cancel while
 * recording, and the press doesn't wait for the rest. False only if a send
 * failed.
 */
static bool send_note_photo(void)
{
    char *photo = s_turn.photo;
    size_t len = s_turn.photo_len;
    s_turn.photo = nullptr;
    bool cancelled = s_gen.load() != s_turn.gen;
    bool ok = cancelled || send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(MUSE_CHAT_PHOTO_HEAD),
                                     sizeof(MUSE_CHAT_PHOTO_HEAD) - 1, false);
    for (size_t off = 0; ok && !cancelled && off < len; off += CHAT_PART) {
        cancelled = s_gen.load() != s_turn.gen;
        size_t n = len - off < CHAT_PART ? len - off : CHAT_PART;
        ok = cancelled || send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(photo) + off, n, false);
    }
    free(photo);   /* nothing keeps the photo past its upload */
    cancelled = cancelled || s_gen.load() != s_turn.gen;
    if (ok && cancelled) {
        ESP_LOGI(TAG, "photo upload cancelled");
        turn_finish();   /* resets the half-sent request */
        return true;
    }
    s_turn.body_sent += sizeof(MUSE_CHAT_PHOTO_HEAD) - 1 + len + sizeof(MUSE_CHAT_PHOTO_TAIL) - 1;
    return ok && send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(MUSE_CHAT_PHOTO_TAIL),
                           sizeof(MUSE_CHAT_PHOTO_TAIL) - 1, true);
}

/* Keeps a photo for the voice note its press is recording, until the end goes up; else drops it. */
static void photo_attach(char *photo, size_t len, uint32_t gen)
{
    if (gen != s_gen.load() || gen != s_turn.gen || s_turn.text || s_turn.phase != P_LISTEN || s_turn.photo) {
        ESP_LOGW(TAG, "photo dropped: no voice note to go with");
        free(photo);
        return;
    }
    s_turn.photo = photo;
    s_turn.photo_len = len;
}
#endif

/* Whether the note may send its next part: false once it's cancelled (the generation moves: a press, a mute, the next
 * turn) or its guard says no (muse_chat_turn_guard: a hands-free note's listening turned off). It stops there, and
 * its request is reset (by that cancel's command, or here for the guard), so Muse never gets the note, even with
 * parts still queued behind a slow upload. */
static bool note_goes_on(void)
{
    if (s_gen.load() != s_turn.gen) {
        return false;   /* cancelled, or the next turn asked for: the mic's audio is no longer this note's, and that
                         * turn's own command ends this one */
    }
    bool (*wanted)(void) = s_turn_guard.load();
    if (wanted && !wanted()) {
        turn_fail("LISTENING TURNED OFF");   /* the voice task hears why its note ended */
        return false;
    }
    return true;
}

/* Moves the mic into the note request; on release, sends the rest and waits for the reply. */
static bool record_note(void)
{
    for (;;) {
        if (!note_goes_on()) {
            return true;
        }
        size_t room = NOTE_PART_BYTES - s_turn.note_len;
        size_t left = NOTE_MAX_BYTES - s_turn.pcm_bytes;
        room = (room < left ? room : left) & ~(size_t)1;
        size_t got = room ? xStreamBufferReceive(s_in, s_turn.note + s_turn.note_len, room, 0) : 0;
        if (!got) {
            break;
        }
        if (!note_goes_on()) {
            return true;   /* asked for meanwhile, or listening turned off: what it just read may be the next
                            * turn's (or nobody's), and goes nowhere */
        }
        s_turn.note_len += got;
        s_turn.pcm_bytes += got;
        if (s_turn.note_len == NOTE_PART_BYTES && !send_note_part(false)) {
            return false;
        }
    }
    if (!s_turn.end_requested && s_turn.pcm_bytes < NOTE_MAX_BYTES) {
        return true;
    }
    if (!note_goes_on()) {
        return true;
    }
    mark(M_RELEASE);
    double secs = (double)s_turn.pcm_bytes / (MIC_RATE * 2);
    if (secs < 0.3) {
        turn_fail("DIDN'T CATCH THAT");   /* resets the half-sent request */
        return true;
    }
#if CONFIG_MUSE_PHOTO_NOTES
    if (s_turn.photo) {
        if ((s_turn.note_len && !send_note_part(false)) || !send_note_photo()) {
            return false;
        }
        if (s_turn.phase == P_IDLE) {
            return true;   /* cancelled during the photo */
        }
    } else
#endif
    if (!send_note_part(true)) {
        return false;
    }
#if CONFIG_MUSE_RESEND_NOTES
    s_turn.note_up = true;   /* from here Muse may have it, ack or not */
#endif
    ESP_LOGI(TAG, "voice note: %.2fs, %u byte request", secs, (unsigned)s_turn.body_sent);
    mark(M_SENT);
    s_turn.chat_posted = true;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
    return true;
}

/*
 * Posts `text` to the chat and waits for the reply. A long message goes up in
 * parts, since each frame has to fit SCRATCH. A spoken turn names the device
 * (MUSE_CHAT_SPOKEN_DEVICE); a typed one doesn't.
 */
/* A picker answer that never went out: ready to give again, never "check the Muse app". */
static void option_unsent(const char *why)
{
    if (!s_option_sending) return;
    muse_options_result(s_option_send->generation, MUSE_OPTIONS_READY, false, why);
    s_option_sending = false;
}

static void send_chat(const char *text, const char *modality, bool spoken, cJSON *provided = nullptr)
{
    s_turn.chat_posted = true;
    /* The gadget's node at the top level, never chat_context (muse_chat_priv.h); none (""): no turn goes. */
    const char *node = muse_chat_node_id();
    if (!node || !node[0]) {
        cJSON_Delete(provided);
        option_unsent("Muse isn't reachable yet. Try again.");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    cJSON *body = provided ? provided : cJSON_CreateObject();
    if (!body || !cJSON_AddStringToObject(body, "node_id", node)) {   // never a body without its node
        cJSON_Delete(body);
        option_unsent("Out of memory. Try again.");
        turn_fail("OUT OF MEMORY");
        return;
    }
    if (!provided) {
        cJSON_AddStringToObject(body, "message", text);
        cJSON_AddStringToObject(body, "output_modality", modality);
    }
    if (spoken) {
        cJSON_AddStringToObject(body, "device", MUSE_CHAT_SPOKEN_DEVICE);
    }
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    size_t len = json ? strlen(json) : 0;
    bool whole = len <= CHAT_PART;
    s_turn.chat_id = json ? open_stream(K_CHAT, "POST", "/chat/stream", "application/json", nullptr,
                                        whole ? json : nullptr, whole) : 0;
    bool ok = s_turn.chat_id != 0;
    for (size_t off = 0; ok && !whole && off < len; off += CHAT_PART) {
        size_t n = len - off < CHAT_PART ? len - off : CHAT_PART;
        ok = send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(json) + off, n, off + n == len);
    }
    cJSON_free(json);
    if (!ok) {
        disconnect("chat/stream failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.body_sent = len;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
}

static void post_chat(const char *text)
{
    if (s_turn.chat_posted) {
        return;
    }
    s_turn.chat_posted = true;
    send_reset(s_turn.dict_id);
    s_turn.dict_id = 0;
    while (*text == ' ') {
        text++;
    }
    if (!*text) {
        turn_fail("DIDN'T CATCH THAT");
        return;
    }
    ESP_LOGI(TAG, "heard: \"%s\"", text);
    emit(MUSE_CHAT_EV_HEARD, text);
    send_chat(text, "text", true);
}

/* A typed turn: the text goes straight to the chat. */
#if CONFIG_MUSE_BOARD_WXM_WG1200
static void text_begin(const char *text, bool ui_text = false)
{
    if (!turn_start(0, true, ui_text, text)) {
        return;
    }
    ESP_LOGI(TAG, "typed turn: %u bytes (ui=%d)", (unsigned)strlen(text), (int)ui_text);
    send_chat(text, "text", false);
    if (s_turn.phase == P_WAIT_REPLY) {
        mark(M_SENT);
        muse_chat_console("sent", nullptr, "\"bytes\":%u", (unsigned)strlen(text));
        if (s_turn.ui_text) {
            muse_state_set_mode(MUSE_MODE_THINKING);
            char page[MUSE_CAPTION_MAX];
            if (s_sent && muse_chat_caption_at(s_sent, 0, page, sizeof(page)) && page[0]) {
                strlcpy(s_reply_shown, page, sizeof(s_reply_shown));
                muse_state_set_caption("%s", page);
            } else {
                muse_state_set_caption("WAITING FOR MUSE...");
            }
        }
    }
}
#else
static void text_begin(const char *text)
{
    if (!turn_start(0, true)) {
        return;
    }
    ESP_LOGI(TAG, "typed turn: %u bytes", (unsigned)strlen(text));
    send_chat(text, "text", false);
    if (s_turn.phase == P_WAIT_REPLY) {
        mark(M_SENT);
        muse_chat_console("sent", nullptr, "\"bytes\":%u", (unsigned)strlen(text));
    }
}
#endif

#if CONFIG_MUSE_DICTATION_FIELD
/* A dictation's transcript lines (dictate_begin): each cumulative transcript is published, finals are kept as
 * segments, and the turn ends with the stream (on_dictation_end); nothing goes to the chat. The transcript keeps its
 * first 1023 bytes, in whole characters: once a final fills it, nothing more is added. */
static void on_dictate_line(cJSON *line, const char *type, const char *text)
{
    char heard[sizeof(s_turn.dict_committed)];
    if (!strcmp(type, "partial") && text) {
        if (s_turn.dict_full) {
            return;
        }
        if (snprintf(heard, sizeof(heard), "%s%s%s", s_turn.dict_committed, s_turn.dict_committed[0] ? " " : "",
                     text) >= (int)sizeof(heard)) {
            heard[whole_chars(heard, strlen(heard))] = '\0';
        }
        dict_publish(s_turn.gen, heard, false);
        emit(MUSE_CHAT_EV_HEARD, heard);
    } else if (!strcmp(type, "final")) {
        if (s_turn.dict_full) {
            return;
        }
        if (snprintf(heard, sizeof(heard), "%s%s%s", s_turn.dict_committed,
                     s_turn.dict_committed[0] && text && text[0] ? " " : "", text ? text : "") >= (int)sizeof(heard)) {
            heard[whole_chars(heard, strlen(heard))] = '\0';
            s_turn.dict_full = true;
        }
        /* kept: a segment's final can come after the half-close, and more may follow until the stream ends */
        strlcpy(s_turn.dict_committed, heard, sizeof(s_turn.dict_committed));
        dict_publish(s_turn.gen, heard, false);
        emit(MUSE_CHAT_EV_HEARD, heard);
    } else if (!strcmp(type, "error")) {
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(line, "code"));
        ESP_LOGW(TAG, "dictation: error %s", code ? code : "(no code)");   /* the code only: its message may quote speech */
        s_turn.dict_error = true;   /* the dictation fails when its stream ends */
    }
}
#endif

static void on_dictation_line(cJSON *line)
{
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(line, "type"));
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(line, "text"));
    if (!type) {
        return;
    }
#if CONFIG_MUSE_DICTATION_FIELD
    if (s_turn.dictate) {
        on_dictate_line(line, type, text);
        return;
    }
#endif
    char heard[1024];
    if (!strcmp(type, "partial") && text) {
        strlcpy(s_turn.partial, text, sizeof(s_turn.partial));
        snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] ? " " : "", text);
        emit(MUSE_CHAT_EV_HEARD, heard);
    } else if (!strcmp(type, "final")) {
        snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] && text ? " " : "",
                 text ? text : "");
        s_turn.partial[0] = '\0';
        if (s_turn.end_sent) {
            post_chat(heard);
        } else {
            /* A mid-utterance segment; the rest follows. */
            strlcpy(s_turn.committed, heard, sizeof(s_turn.committed));
            emit(MUSE_CHAT_EV_HEARD, heard);
        }
    } else if (!strcmp(type, "error")) {
        char *s = cJSON_PrintUnformatted(line);
        ESP_LOGW(TAG, "dictation: %s", s ? s : "error");
        cJSON_free(s);
    }
}

static void on_dictation_end(bool ok)
{
#if CONFIG_MUSE_DICTATION_FIELD
    bool timed_out = false;
    if (s_turn.dictate && find_stream(s_turn.dict_id)) {
        send_reset(s_turn.dict_id);   /* timed out: the stream's late lines must not reach the next turn */
        timed_out = true;
    }
#endif
    s_turn.dict_id = 0;
    if (s_turn.chat_posted || s_turn.phase == P_IDLE) {
        return;
    }
    if (!s_turn.end_sent) {
        turn_fail(ok ? "MUSE STOPPED LISTENING" : "MUSE COULDN'T LISTEN");
        return;
    }
#if CONFIG_MUSE_DICTATION_FIELD
    if (s_turn.dictate) {
        if (!ok || s_turn.dict_error || timed_out) {
            turn_fail("MUSE COULDN'T LISTEN");   /* the transcript so far stays readable, not final */
            return;
        }
        /* the last transcript is the final one */
        s_turn.chat_posted = true;
        dict_settle(s_turn.gen);
        ESP_LOGI(TAG, "dictation: done");
        emit(MUSE_CHAT_EV_DONE, nullptr);
        turn_finish();
        return;
    }
#endif
    char heard[1024];
    snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] ? " " : "", s_turn.partial);
    post_chat(heard);
}

/* ---- Turn: reply ---- */

/* Message id, if it is this turn's: another's slot, kept only for its index, never matches (as a parent either). */
static int find_msg(const char *id)
{
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (!strcmp(s_turn.msgs[i].id, id)) {
            return s_turn.msgs[i].foreign ? -1 : i;
        }
    }
    return -1;
}

/* Message id's slot, another's kept for its index (foreign) too. */
static int find_slot(const char *id)
{
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (!strcmp(s_turn.msgs[i].id, id)) {
            return i;
        }
    }
    return -1;
}

static bool is_user_id(const char *id)
{
    return id && id[0] && (!strcmp(id, s_turn.user_ids[0]) || !strcmp(id, s_turn.user_ids[1]));
}

static bool id_listed(const char (*ids)[80], int n, const char *id)
{
    for (int i = 0; i < n; i++) {
        if (!strcmp(id, ids[i])) {
            return true;
        }
    }
    return false;
}

/* Adds id to a list of the latest MAX_MSGS. */
static void id_remember(char (*ids)[80], int *n, const char *id)
{
    if (id_listed(ids, *n, id)) {
        return;
    }
    if (*n == MAX_MSGS) {
        memmove(ids[0], ids[1], sizeof(ids[0]) * (MAX_MSGS - 1));
        (*n)--;
    }
    strlcpy(ids[(*n)++], id, sizeof(ids[0]));
}

static bool pending_played(const char *id)
{
    return id_listed(s_pending.played, s_pending.nplayed, id);
}

/* The request's message id counts as played (the latest MAX_MSGS): never announced, and still its own. */
static void pending_remember_played(const char *id)
{
    id_remember(s_pending.played, &s_pending.nplayed, id);
}

static bool pending_emptied(const char *id)
{
    return id_listed(s_pending.emptied, s_pending.nemptied, id);
}

/* Messages emptied on purpose and not given text again by a row since (the latest MAX_MSGS), whatever turn they were
 * in: a late live event of one never brings its text back to a picker. */
static char s_withdrawn[MAX_MSGS][80];
static int s_nwithdrawn;

static void withdrawn_forget(const char *id)
{
    for (int i = 0; i < s_nwithdrawn; i++) {
        if (!strcmp(id, s_withdrawn[i])) {
            memmove(s_withdrawn[i], s_withdrawn[i + 1], sizeof(s_withdrawn[0]) * (size_t)(s_nwithdrawn - i - 1));
            s_nwithdrawn--;
            return;
        }
    }
}

static const char *parent_id(cJSON *payload)
{
    const char *parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "reply_to_message_id"));
    if (!parent) parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "parent_message_id"));
    const char *key = muse_chat_message_key(parent);   /* one message whichever form names it */
    return key ? key : parent;
}

/* Once the ack names our message, replies to anything else are someone else's
 * (a late turn's request includes the messages its earlier turns played). */
static bool foreign_parent(const char *parent)
{
    return parent && parent[0] && s_turn.acked && !is_user_id(parent) && find_msg(parent) < 0 &&
           !(s_turn.incoming && (pending_played(parent) || pending_emptied(parent)));
}

/* The user row `id` is another message's. Known once the ack names ours. */
static bool foreign_row(const char *id)
{
    return id[0] && s_turn.acked && s_turn.user_ids[0][0] && !is_user_id(id);
}

/* The message `id` if it belongs to this turn, binding it on first sight; else -1. */
static void empty_done_message(int i);


static int bind_msg(const char *id, cJSON *payload)
{
    if (muse_chat_is_rejected(&s_turn.rejected, id)) {
        return -1;
    }
    const char *parent = parent_id(payload);
    int i = find_msg(id);
    if (i < 0 && parent && !strcmp(parent, id)) {
        /* A piece naming its own message as its parent continues one already bound; otherwise it's skipped (not
         * rejected), and the message's later events decide whose it is. */
        return -1;
    }
    if (parent && !strcmp(parent, id)) {
        parent = nullptr;   /* continuing one bound: it names no request */
    }
    if (i >= 0 && parent && parent[0] && !s_turn.acked && !s_turn.msgs[i].named[0]) {
        strlcpy(s_turn.msgs[i].named, parent, sizeof(s_turn.msgs[i].named));
    }
    if (i >= 0 && foreign_parent(parent)) {
        /* Taken for ours while it named no request, it names another's now: what it showed goes, and no more of
         * it binds. */
        msg_t &m = s_turn.msgs[i];
        ESP_LOGI(TAG, "message %s names another request: not this note's reply", m.id);
        empty_done_message(i);   /* its slot stays (a typed reader keeps its index), counted for nothing */
        m.done = m.foreign = true;
        muse_chat_reject(&s_turn.rejected, id);
        return -1;
    }
    if (i >= 0 || s_turn.phase != P_WAIT_REPLY) {
        return i;
    }
    int f = find_slot(id);
    if (f >= 0) {
        /* Another's by the ack, its slot kept: a later event naming our message makes it ours after all (declined, not
         * rejected), and nothing else binds to it. */
        if (!parent || !parent[0] || foreign_parent(parent)) {
            return -1;
        }
        s_turn.msgs[f].foreign = false;
        return f;
    }
    if (s_turn.incoming && pending_played(id)) {
        return -1;   /* its row, after its turn played it */
    }
    if (foreign_parent(parent)) {
        muse_chat_reject(&s_turn.rejected, id);
        return -1;
    }
    bool parentless = !parent || !parent[0];
    if (parentless && s_turn.rejected.overflow) {
        return -1;
    }
    if (parentless && muse_chat_is_rejected(&s_turn.declined, id)) {
        return -1;
    }
    if (parentless && foreign_row(s_turn.user_row)) {
        muse_chat_reject(&s_turn.declined, id);
        return -1;   /* not rejected: a later event naming our message still makes it ours */
    }
    if (s_turn.nmsgs == MAX_MSGS) {
        return -1;
    }
    msg_t &m = s_turn.msgs[s_turn.nmsgs];
    m = msg_t{};
    strlcpy(m.id, id, sizeof(m.id));
    if (!s_turn.acked) {   /* judged when the ack comes (take_ack) */
        if (parentless) {
            strlcpy(m.after, s_turn.user_row, sizeof(m.after));
        } else {
            strlcpy(m.named, parent, sizeof(m.named));
        }
    }
    return s_turn.nmsgs++;
}

/* Bound before the ack: by what the ack says, another message's reply. */
static bool foreign_msg(const msg_t &m)
{
    if (m.named[0]) {
        return !is_user_id(m.named) && find_msg(m.named) < 0;
    }
    return foreign_row(m.after);
}

static void on_message(const char *event, cJSON *payload, cJSON *line);
static const char *msg_id(cJSON *payload, cJSON *event);

/* The ack of our message: its ids. A reply bound before it that turns out to be another message's goes,
 * with the rest of it, while nothing of it has shown: the last ones only, so no message moves. */
static void take_ack(cJSON *obj)
{
    const char *keys[] = { "message_id", "reply_to_message_id" };
    for (int k = 0; k < 2; k++) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(obj, keys[k]));
        if (id) {
            strlcpy(s_turn.user_ids[k], id, sizeof(s_turn.user_ids[k]));
        }
    }
    s_turn.acked = true;
    for (int i = 0; i < s_turn.nmsgs; i++) {   /* in order: a reply to one that is another's is another's too */
        msg_t &m = s_turn.msgs[i];
        if (m.foreign || !foreign_msg(m) || m.len || m.tts != TTS_NONE) {
            continue;   /* (a finished row of another's with nothing in it goes too) */
        }
        muse_chat_reject(&s_turn.declined, m.id);   /* declined, so a row naming ours still binds */
        m.foreign = true;   /* its slot stays: a typed turn's console reader keeps every index it was given */
    }
    int n = s_turn.nheld;
    s_turn.nheld = 0;
    char newest[sizeof(s_turn.user_row)];
    strlcpy(newest, s_turn.user_row, sizeof(newest));
    for (int i = 0; i < n; i++) {   /* in order, each judged by the user row it followed */
        cJSON *line = s_turn.held[i];
        cJSON *payload = cJSON_GetObjectItem(line, "payload");
        payload = payload ? payload : line;
        const char *event = cJSON_GetStringValue(cJSON_GetObjectItem(line, "event")) ?: "";
        const char *id = msg_id(payload, line);
        int m = id ? find_msg(id) : -1;
        /* A finished row that came meanwhile has the whole of it, unless it had no text (emptied on purpose aside);
         * the pieces of one declined (another's, or one that didn't fit) go, while its row naming ours still binds. */
        bool whole = m >= 0 && s_turn.msgs[m].done && (s_turn.msgs[m].len || s_turn.msgs[m].emptied);
        bool piece = strcmp(event, "message.assistant") != 0;   /* a row is an upsert: it always replays */
        if (!(piece && whole) && !(piece && id && muse_chat_is_rejected(&s_turn.declined, id))) {
            strlcpy(s_turn.user_row, s_turn.held_after[i], sizeof(s_turn.user_row));
            on_message(event, payload, line);
        }
        cJSON_Delete(line);
    }
    strlcpy(s_turn.user_row, newest, sizeof(s_turn.user_row));
}

/* The first n bytes of s without a UTF-8 character cut short at their end. */
static size_t whole_chars(const char *s, size_t n)
{
    size_t lead = n;
    while (lead && n - lead < 3 && ((unsigned char)s[lead - 1] & 0xc0) == 0x80) {
        lead--;
    }
    if (!lead) {
        return n;
    }
    unsigned char c = (unsigned char)s[lead - 1];
    size_t need = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
    return c >= 0xc0 && n - (lead - 1) < need ? lead - 1 : n;
}

static void append_visible(msg_t &m, const char *text, size_t add)
{
    if (s_turn.texts) {
        char *full = s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX;
        if (!m.len) {
            full[0] = '\0';
        }
        /* What fits, ending on a whole character (a cut one shows as a box).
         * Once some is left out nothing more is added, or the rest of the
         * reply would join on after the gap. */
        size_t used = strlen(full);
        if (used == m.len) {
            size_t take = add < TEXT_MAX - 1 - used ? add : TEXT_MAX - 1 - used;
            memcpy(full + used, text, take);
            full[take < add ? whole_chars(full, used + take) : used + take] = '\0';
        }
    }
    m.len += add;
    size_t have = strlen(m.tail);
    if (add >= sizeof(m.tail) - 1) {
        memcpy(m.tail, text + add - (sizeof(m.tail) - 1), sizeof(m.tail) - 1);
        m.tail[sizeof(m.tail) - 1] = 0;
        return;
    }
    if (have + add >= sizeof(m.tail)) {
        size_t drop = have + add - (sizeof(m.tail) - 1);
        memmove(m.tail, m.tail + drop, have - drop + 1);
    }
    have = strlen(m.tail);
    memcpy(m.tail + have, text, add);
    m.tail[have + add] = 0;
}

static constexpr char widget_open[] = "[[hatch_widget:";

/* Only visible spans enter the caption buffer, its fallback tail and its timing. */
static void append_text(msg_t &m, const char *p)
{
    while (*p) {
        if (m.inside_marker) {
            bool end = m.closing_bracket && *p == ']';
            m.closing_bracket = *p++ == ']';
            if (end) m.inside_marker = m.closing_bracket = false;
        } else if (*p == widget_open[m.marker_prefix]) {
            p++;
            if (++m.marker_prefix == sizeof(widget_open) - 1) {
                m.marker_prefix = 0;
                m.inside_marker = true;
            }
        } else if (m.marker_prefix) {
            /* In "[[[", the last two brackets can still open a marker. */
            if (m.marker_prefix == 2 && *p == '[') {
                append_visible(m, widget_open, 1);
                p++;
            } else {
                append_visible(m, widget_open, m.marker_prefix);
                m.marker_prefix = 0;
            }
        } else {
            size_t n = strcspn(p, "[");
            append_visible(m, p, n);
            p += n;
        }
    }
}

#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
static void remove_widget_marker(char *text)
{
    static const char marker[] = "[[hatch_widget:";
    char *start;
    while ((start = strstr(text, marker))) {
        char *end = strstr(start + sizeof(marker) - 1, "]]");
        if (end) {
            memmove(start, end + 2, strlen(end + 2) + 1);
        } else {
            *start = '\0';
        }
    }
    size_t n = strlen(text);
    while (n && (text[n - 1] == ' ' || text[n - 1] == '\t' || text[n - 1] == '\r' || text[n - 1] == '\n')) {
        text[--n] = '\0';
    }
}

#endif

/*
 * Shows a reply that hasn't started speaking: its opening lines, which the
 * speech starts with, so they can be read while the audio is on its way.
 * The spoken captions carry on from there.
 */
static void show_reply_start(const msg_t &m)
{
    if (!m.len) return;
    char line[EV_TEXT];
    if (s_turn.texts) {
        if (!muse_chat_caption_at(s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX, 0, line, sizeof(line))) {
            return;
        }
    } else {
        muse_chat_tail_words(m.tail, line, sizeof(line));
    }
    if (strcmp(line, s_reply_shown) != 0) {
        strlcpy(s_reply_shown, line, sizeof(s_reply_shown));
        emit(MUSE_CHAT_EV_REPLY, line);
    }
}

#if CONFIG_MUSE_BOARD_WXM_WG1200
/* Updates the on-screen reply page for a WG1200 touchscreen text turn. */
static void show_ui_reply_page(void)
{
    if (!s_turn.ui_text) {
        return;
    }
    char page[MUSE_CAPTION_MAX];
    if (muse_chat_turn_caption(s_turn.pcm_out, page, sizeof(page)) && page[0]) {
        if (muse_state_mode(nullptr) != MUSE_MODE_SPEAKING) {
            muse_state_set_mode(MUSE_MODE_SPEAKING);
        }
        if (strcmp(page, s_reply_shown) != 0) {
            strlcpy(s_reply_shown, page, sizeof(s_reply_shown));
            muse_state_set_caption("%s", page);
        }
    }
}
#endif

/* Message i's public view was emptied on purpose: nothing of what streamed is
 * kept to be shown, spoken or stored, and a caption showing it goes. */
static void forget_reply_text(int i)
{
    msg_t &m = s_turn.msgs[i];
    m.len = 0;
    m.tail[0] = '\0';
    m.marker_prefix = 0;
    m.inside_marker = m.closing_bracket = false;
    if (s_turn.texts) {
        s_turn.texts[i * TEXT_MAX] = '\0';
    }
    if (!s_reply_shown[0]) {
        return;
    }
    s_reply_shown[0] = '\0';
#if CONFIG_MUSE_BOARD_WXM_WG1200
    if (s_turn.ui_text) {
        muse_state_set_caption("%s", "");
        show_ui_reply_page();   /* another message's page, if one has text */
        return;
    }
#endif
    for (int j = 0; j < s_turn.nmsgs; j++) {
        if (s_turn.msgs[j].len) {
            show_reply_start(s_turn.msgs[j]);   /* the next one's opening in its place */
            return;
        }
    }
    s_turn.taken_back = true;   /* the voice task's caption lookup says so too, should this event not get through */
    emit(MUSE_CHAT_EV_REPLY, "");
}

/* Its final emptied message i after its first one didn't (a later row: rows are updated by id): its text goes from
 * the caption, the speech not yet started, the console reader and the review page. */
static void empty_done_message(int i)
{
    msg_t &m = s_turn.msgs[i];
    if (m.emptied) {
        return;
    }
    ESP_LOGI(TAG, "message %s emptied by a later row: dropping %u chars", m.id, (unsigned)m.len);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
    muse_review_drop(m.id);
#endif
    forget_reply_text(i);
    m.emptied = true;
    if (m.tts == TTS_QUEUED) {
        m.tts = TTS_NONE;
    } else if (m.tts == TTS_ACTIVE && s_turn.tts_msg == i) {
        if (s_turn.silent) {
            m.pcm_frames = 0;   /* its caption's pacing ends: nothing is left to read */
        } else if (s_turn.spoken) {
            /* Retracted mid-speech: the provider's fetch stops and what it buffered goes;
             * what already reached the speaker plays out, and the message ends there. A
             * row restoring text later speaks afresh (start() is a new request), never
             * the old audio. */
            tts_cancel();
            s_turn.mp3_len = 0;
            s_turn.mp3_ended = false;
            m.pcm_end = s_turn.pcm_out;
            m.pcm_frames = s_turn.pcm_out - m.pcm_start;
            m.tts = TTS_FINISHED;
            s_turn.tts_msg = -1;
        }
    }
    if (s_turn.text) {
        muse_chat_console("final", "", "\"msg\":%d", i);   /* after its message_done: in place of its text */
        muse_chat_console("message_done", nullptr, "\"msg\":%d,\"bytes\":0", i);
    }
}

/* row: final_text is a message row's (persisted, upserted by id), not a live done event's. */
static void message_done(int i, const char *final_text, bool row = false)
{
    msg_t &m = s_turn.msgs[i];
    bool emptied = final_text && !final_text[0];
    if (m.done) {
        if (emptied && row) {
            empty_done_message(i);   /* its row says so (a live done after it is a stale copy) */
        } else if ((m.emptied || (!m.given && !m.len && !m.marker_prefix && !m.inside_marker)) && row && final_text &&
                   final_text[0]) {
            /* Given text again, or its first (its done event carried none): rows are upserted by id, so it finishes
             * with it, as if it had come whole. */
            ESP_LOGI(TAG, "message %s given text by a later row", m.id);
            m.done = m.emptied = m.given = false;
            m.console_bytes = 0;
            if (m.tts == TTS_FINISHED) {
                m.tts = TTS_NONE;   /* shown again, at its own pace */
            }
            message_done(i, final_text, true);
            if (m.tts == TTS_ACTIVE && s_turn.silent && s_turn.tts_msg == i) {
                /* Still in its old pacing slot: a fresh one for this text, from now. */
                size_t shown = s_turn.texts ? CAPTION_LEN(s_turn.texts + i * TEXT_MAX) : m.len;
                m.pcm_start = s_turn.pcm_out;
                m.pcm_frames = (uint32_t)(shown * MIC_RATE / TEXT_CHARS_PER_S);
            }
        }
        return;
    }
    if (emptied) {
        if (m.len || m.marker_prefix || m.inside_marker) {
            ESP_LOGI(TAG, "message %s emptied by its final: dropping %u streamed chars", m.id, (unsigned)m.len);
            forget_reply_text(i);
        }
        m.emptied = true;
    }
    if (!s_turn.text && !m.len && !m.marker_prefix && !m.inside_marker && final_text && *final_text) {
        append_text(m, final_text);
    }
    m.given = m.given || (final_text && final_text[0]);
    if (m.marker_prefix) {
        append_visible(m, widget_open, m.marker_prefix);
        m.marker_prefix = 0;
    }
    m.done = true;
    mark(M_DONE);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
    /* Keep complete final text, rather than the 1 KB automatic-caption copy.
     * turn_detach()'s own "working on it" notice isn't an answer: keep the last one. */
    const char *review = final_text && final_text[0] ? final_text
        : m.len && s_turn.texts ? s_turn.texts + i * TEXT_MAX : nullptr;
    bool review_truncated = !(final_text && final_text[0]) && review && m.len > strlen(review);
    if (strcmp(m.id, "local-notice")) {
        char *visible = nullptr;
        if (review && strstr(review, "[[hatch_widget:")) {
            visible = static_cast<char *>(psram_alloc(strlen(review) + 1));
            if (visible) {
                strlcpy(visible, review, strlen(review) + 1);
                remove_widget_marker(visible);
            }
            if (visible) {
                review = visible;
            } else {
                review = m.len && s_turn.texts ? s_turn.texts + i * TEXT_MAX : nullptr;
                review_truncated = true;
            }
        }
        muse_review_store_reply(s_turn.review, m.id, review, review_truncated);
        free(visible);
    }
#endif
    if (s_turn.text) {
        /* The whole text if the pieces didn't add up to it (a line skipped, say): the reader uses it instead. */
        size_t n = m.console_bytes;
#if CONFIG_MUSE_BOARD_WXM_WG1200
        if (s_turn.ui_text && !m.len && final_text && final_text[0]) {
            append_text(m, final_text);
            n = strlen(final_text);
            muse_chat_console("final", final_text, "\"msg\":%d", i);
        } else
#endif
        if (final_text && final_text[0] && strlen(final_text) != n) {
            n = strlen(final_text);
            muse_chat_console("final", final_text, "\"msg\":%d", i);
        } else if (emptied && n) {
            n = 0;
            muse_chat_console("final", "", "\"msg\":%d", i);   /* the reader drops what streamed too */
        }
#if CONFIG_MUSE_BOARD_WXM_WG1200
        if (s_turn.ui_text && m.len && m.tts == TTS_NONE) {
            m.tts = TTS_QUEUED;
            show_ui_reply_page();
        }
#endif
        muse_chat_console("message_done", nullptr, "\"msg\":%d,\"bytes\":%u", i, (unsigned)n);
        ESP_LOGI(TAG, "message %s done (%u chars)", m.id, (unsigned)n);
        return;
    }
    if (m.len && m.tts == TTS_NONE) {
        m.tts = TTS_QUEUED;
    }
    ESP_LOGI(TAG, "message %s done (%u chars)", m.id, (unsigned)m.len);
}

/* A piece of message i's text, shown. */
static void add_reply_text(int i, const char *text)
{
    msg_t &m = s_turn.msgs[i];
    mark(M_TEXT);
    append_text(m, text);
    show_reply_start(m);   /* ignored once the speech starts */
}

/* The event's message id as Muse sent it (a picker's answer names its message so). */
static const char *wire_msg_id(cJSON *payload, cJSON *event)
{
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "message_id"));
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(event, "message_id"));
    }
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "id"));
    }
    return id && id[0] ? id : nullptr;
}

/* The message the event is about, by the id it's known by whichever form names it (muse_chat_message_key()). */
static const char *msg_id(cJSON *payload, cJSON *event)
{
    return muse_chat_message_key(wire_msg_id(payload, event));
}

/* True for Muse's status events, updating *busy when they say. */
static bool agent_status(const char *event, cJSON *payload, bool *busy)
{
    if (strcmp(event, "agent.status") && strcmp(event, "task.status")) {
        return false;
    }
    const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "activity_code"));
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "status"));
    if (code) {
        *busy = code[0] && strcmp(code, "online") && strcmp(code, "idle");
    } else if (status) {
        *busy = status[0] && strcmp(status, "completed") && strcmp(status, "failed");
    }
    return true;
}

static void pending_clear(void)
{
    s_pending.active = false;
    cJSON_Delete(s_pending.replies);
    s_pending.replies = nullptr;
    s_incoming = false;
}

/* A row of the request already held (sent again, updated). */
static bool pending_held(const char *id)
{
    cJSON *row;
    cJSON_ArrayForEach(row, s_pending.replies) {
        if (!strcmp(id, msg_id(row, nullptr) ?: "")) {
            return true;
        }
    }
    return false;
}

static const char *reply_text(cJSON *payload, const char *id, char **owned);

/* A held row whose message a later row emptied on purpose (rows are updated by id), whatever runs meanwhile: it never
 * plays, and its id stays the request's (a reply to it is still one), as a played message's does. */
static void pending_retract(const char *event, cJSON *payload, cJSON *line)
{
    const char *id = strcmp(event, "message.assistant") ? nullptr : msg_id(payload, line);
    if (!id || !pending_held(id) || cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready"))) {
        return;   /* a row not ready yet says nothing of its text */
    }
    char *owned;
    const char *text = reply_text(payload, id, &owned);
    bool emptied = text && !text[0];
    free(owned);
    if (!emptied) {
        return;
    }
    int i = 0;
    cJSON *row;
    cJSON_ArrayForEach(row, s_pending.replies) {
        if (!strcmp(id, msg_id(row, nullptr) ?: "")) {
            cJSON_DeleteItemFromArray(s_pending.replies, i);
            break;
        }
        i++;
    }
    id_remember(s_pending.emptied, &s_pending.nemptied, id);
    ESP_LOGI(TAG, "held reply %s emptied by its row: it won't play", id);
    if (!cJSON_GetArraySize(s_pending.replies)) {
        cJSON_Delete(s_pending.replies);   /* nothing waiting to play: no wake for it */
        s_pending.replies = nullptr;
        s_incoming = false;
    }
}

/* A transcript block that is reply text: not commentary, which isn't shown. */
static bool reply_block(cJSON *block)
{
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(block, "type"));
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(block, "text"));
    const char *to = cJSON_GetStringValue(cJSON_GetObjectItem(block, "recipient"));
    return type && !strcmp(type, "text") && text && text[0] && !(to && !strcasecmp(to, "commentary"));
}

/* The transcript's assistant message with this id (the last, should it have two), even one with no reply text,
 * so another message isn't read in its place. Only when its messages carry no
 * ids: the last one with reply text. */
static cJSON *reply_row(cJSON *rows, const char *id)
{
    cJSON *row, *block, *last = nullptr, *own_row = nullptr;
    bool ids = false;
    cJSON_ArrayForEach(row, rows) {
        const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(row, "role"));
        if (!role || strcmp(role, "assistant")) continue;
        const char *own = cJSON_GetStringValue(cJSON_GetObjectItem(row, "id"));
        if (own && own[0]) {
            ids = true;
            own = muse_chat_message_key(own);   /* id is one too */
            if (id && own && !strcmp(own, id)) {
                own_row = row;
                continue;
            }
        }
        bool text = false;
        cJSON_ArrayForEach(block, cJSON_GetObjectItem(row, "content")) {
            text = text || reply_block(block);
        }
        if (text) last = row;
    }
    return own_row ? own_row : ids ? nullptr : last;
}

/* The transcript's text for message id: a transcript string as it is, else its own entry's reply text, whole (a
 * message keeps what it holds of it; release it with free()), "" for an entry with none; nullptr when it has no entry
 * for the message, or no memory for its text (*entry says which). */
static const char *transcript_text(cJSON *transcript, const char *id, char **owned, bool *entry)
{
    *entry = false;
    if (cJSON_IsString(transcript)) return transcript->valuestring;
    cJSON *rows = cJSON_GetObjectItem(transcript, "messages");
    cJSON *row = cJSON_IsArray(rows) ? reply_row(rows, id) : nullptr;
    cJSON *content = row ? cJSON_GetObjectItem(row, "content") : nullptr;
    if (!cJSON_IsArray(content)) return nullptr;   /* no entry it can read */
    *entry = true;
    size_t need = 0;
    cJSON *block;
    cJSON_ArrayForEach(block, content) {
        if (reply_block(block)) need += strlen(cJSON_GetStringValue(cJSON_GetObjectItem(block, "text"))) + 1;
    }
    if (!need) return "";
    *owned = static_cast<char *>(psram_alloc(need));
    if (!*owned) return nullptr;
    size_t used = 0;
    cJSON_ArrayForEach(block, content) {
        if (!reply_block(block)) continue;
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(block, "text"));
        if (used) (*owned)[used++] = '\n';
        size_t n = strlen(text);
        memcpy(*owned + used, text, n);
        used += n;
    }
    (*owned)[used] = '\0';
    return *owned;
}

/* A finished message's text, or nullptr when the row doesn't say. An empty
 * display_text or transcript is its public view emptied on purpose (Muse reads
 * unmarked commentary back with an empty display_text; a retraction, a reduced
 * answer): "", never other text in its place. Without display_text, the
 * transcript (canonical rows can carry their text only there), whole however
 * long, never content in its place (content can carry what the row keeps
 * out); content only when the transcript has no row for it.
 * Release *owned with free(). */
static const char *reply_text(cJSON *payload, const char *id, char **owned)
{
    *owned = nullptr;
    cJSON *display = cJSON_GetObjectItem(payload, "display_text");
    if (cJSON_IsString(display)) return display->valuestring;
    bool entry;
    const char *text = transcript_text(cJSON_GetObjectItem(payload, "transcript"), id, owned, &entry);
    if (text || entry) return text;   /* its entry's text, whole; with no memory for it, the row doesn't say */
    const char *content = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
    return content && content[0] ? content : nullptr;
}

/* With no turn running: Muse's status, and the reply of a request still waiting on it. */
static void pending_event(const char *event, cJSON *payload, cJSON *line)
{
    if (!s_pending.active) {
        return;
    }
    const char *parent = parent_id(payload);
    /* The request, or one of its messages (a reply to a reply). */
    bool ours = parent && parent[0] &&
                (!strcmp(parent, s_pending.ids[0]) || !strcmp(parent, s_pending.ids[1]) || pending_played(parent) ||
                 pending_held(parent) || pending_emptied(parent));
    bool status = !strcmp(event, "agent.status") || !strcmp(event, "task.status");
    if (status && parent && parent[0] && !ours) {
        return;   /* another request's status */
    }
    if (agent_status(event, payload, &s_pending.busy)) {
        s_pending.status_us = now_us();
        return;
    }
    if (strcmp(event, "message.assistant")) {
        return;   /* only the finished row names the request */
    }
    const char *id = msg_id(payload, line);
    /* An id too long for a turn's message couldn't be played as itself. */
    if (!ours || !id || strlen(id) >= sizeof(msg_t::id) || pending_played(id) ||
        cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready"))) {
        return;
    }
    if (pending_held(id) || cJSON_GetArraySize(s_pending.replies) >= MAX_MSGS) {
        return;
    }
    char *owned;
    const char *text = reply_text(payload, id, &owned);
    if (text && !text[0]) {
        id_remember(s_pending.emptied, &s_pending.nemptied, id);   /* a reply to it is still the request's */
    }
    if (!text || !text[0]) {
        free(owned);
        return;
    }
    if (!s_pending.replies) {
        s_pending.replies = cJSON_CreateArray();
    }
    /* Only what playing it needs, and no more text than a turn keeps. */
    size_t n = whole_chars(text, strnlen(text, TEXT_MAX - 1));
    char *kept = static_cast<char *>(psram_alloc(n + 1));
    if (kept) {
        memcpy(kept, text, n);
        kept[n] = '\0';
    }
    cJSON *row = cJSON_CreateObject();
    if (!kept || !row || !cJSON_AddStringToObject(row, "message_id", id) ||
        !cJSON_AddStringToObject(row, "reply_to_message_id", parent) ||
        !cJSON_AddStringToObject(row, "display_text", kept)) {
        cJSON_Delete(row);
        row = nullptr;
    }
    free(kept);
    free(owned);
    if (row && cJSON_AddItemToArray(s_pending.replies, row)) {
        ESP_LOGI(TAG, "the reply to a request that outlived its turn has come: holding it for the voice task");
        s_incoming = true;
    } else {
        cJSON_Delete(row);
        if (!cJSON_GetArraySize(s_pending.replies)) {
            cJSON_Delete(s_pending.replies);   /* nothing held: no empty array for the voice task to wake for */
            s_pending.replies = nullptr;
        }
    }
}

/*
 * Remembers the request that just ended its turn, and what it played, to
 * announce the rest. Again after one of its late turns: the same request,
 * still timed from the first, and what played before stays played (the
 * latest MAX_MSGS).
 */
static void pending_arm(void)
{
    bool same = s_turn.incoming && !memcmp(s_pending.ids, s_turn.user_ids, sizeof(s_pending.ids));
    if (!same) {
        memcpy(s_pending.ids, s_turn.user_ids, sizeof(s_pending.ids));
        s_pending.nplayed = s_pending.nemptied = 0;
        s_pending.armed_us = now_us();
    }
    for (int i = 0; i < s_turn.nmsgs; i++) {
        const msg_t &m = s_turn.msgs[i];
        if (m.foreign) {
            continue;   /* another's, its slot kept for its index: no reply to it is this request's */
        }
        if (m.emptied || (!m.len && !m.given)) {
            id_remember(s_pending.emptied, &s_pending.nemptied, m.id);   /* never played (no text): a row may fill it */
        } else {
            pending_remember_played(m.id);
        }
    }
    s_pending.active = s_pending.ids[0][0] || s_pending.ids[1][0];
    s_pending.busy = s_turn.agent_busy;
    s_pending.status_us = now_us();
}

/*
 * Forgets the request once Muse has stopped working on it for a while, unless
 * a row is held that the voice task hasn't taken yet (resting), and in any
 * case PENDING_US after it was armed.
 */
static void pending_expire(int64_t t)
{
    bool idle = !s_pending.busy && !s_pending.replies && t - s_pending.status_us > PENDING_IDLE_US;
    if (s_pending.active && (idle || t - s_pending.armed_us > PENDING_US)) {
        ESP_LOGI(TAG, "no longer waiting for a late reply");
        pending_clear();
    }
}

/*
 * The reply is slow (a long answer, a document): rather than wait on it, say
 * so as a message of the turn, which ends once that's said, and remember the
 * request. If the reply comes first, it follows the notice as usual.
 */
static void turn_detach(void)
{
    if (s_turn.nmsgs == MAX_MSGS) {
        return;
    }
    ESP_LOGI(TAG, "no reply after %d s: telling the user, and waiting in the background", (int)(DETACH_US / 1000000));
    char notice[128];
    strlcpy(notice, "Muse is working on it. I'll tell you when it's done.", sizeof(notice));
    int i = s_turn.nmsgs++;
    s_turn.msgs[i] = msg_t{};
    strlcpy(s_turn.msgs[i].id, "local-notice", sizeof(s_turn.msgs[i].id));
    s_turn.detached = true;
    s_turn.last_event_us = s_turn.last_content_us = now_us();
    add_reply_text(i, notice);
    message_done(i, nullptr);
}

static void on_message(const char *event, cJSON *payload, cJSON *line);

/* The voice task is idle and ready for the held rows: a turn of their own, that nobody pressed for. */
static void incoming_play(uint32_t gen)
{
    pending_expire(now_us());   /* held through a disconnect or a long rest: maybe too late now */
    cJSON *replies = s_pending.replies;
    bool any = cJSON_GetArraySize(replies) > 0;   /* none when the rows held were emptied since the wake */
    s_pending.replies = nullptr;
    s_incoming = false;   /* all of them play here */
    if (!turn_start(gen, false)) {
        cJSON_Delete(replies);   /* the reply stays in the app */
        return;
    }
    memcpy(s_turn.user_ids, s_pending.ids, sizeof(s_turn.user_ids));
    s_turn.phase = P_WAIT_REPLY;
    s_turn.chat_posted = s_turn.acked = s_turn.incoming = true;
    s_turn.agent_busy = s_pending.busy;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    if (any) {
        s_pending.active = false;   /* delivered; the turn arms it again if Muse is still working */
    }
    /* Each row was matched to its request when held, which may be an earlier one
     * than s_pending's now (a press came first): bind it under that request. */
    cJSON *row;
    cJSON_ArrayForEach(row, replies) {
        const char *parent = parent_id(row);
        strlcpy(s_turn.user_ids[1], parent ? parent : "", sizeof(s_turn.user_ids[1]));
        on_message("message.assistant", row, nullptr);
    }
    memcpy(s_turn.user_ids, s_pending.ids, sizeof(s_turn.user_ids));
    cJSON_Delete(replies);
    if (!s_turn.nmsgs) {
        turn_fail("");   /* forgotten meanwhile: end the voice task's wait quietly */
    }
}

static void on_event(cJSON *line)
{
    if (strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(line, "type")) ?: "", "event") != 0) {
        return;   /* the subscription ack */
    }
    const char *event = cJSON_GetStringValue(cJSON_GetObjectItem(line, "event")) ?: "";
    if (!strcmp(event, "message.user")) {
        cJSON *payload = cJSON_GetObjectItem(line, "payload");
        /* On its own counter: its seq on either of the others would hide a later reply's events. A replay
         * isn't the newest row. */
        cJSON *seq = cJSON_GetObjectItem(line, "seq");
        int64_t v = cJSON_IsNumber(seq) ? (int64_t)seq->valuedouble : 0;
        if (v > 0 && v <= s_last_user_seq) {
            return;
        }
        s_last_user_seq = v > s_last_user_seq ? v : s_last_user_seq;
        const char *id = msg_id(payload, line);
        if (s_turn.phase != P_IDLE) {   /* one while the note is still recorded counts too */
            strlcpy(s_turn.user_row, id ? id : "", sizeof(s_turn.user_row));
        }
        return;
    }
    cJSON *seq = cJSON_GetObjectItem(line, "seq");
    if (cJSON_IsNumber(seq)) {
        int64_t &last = strcmp(event, "message.assistant") ? s_last_seq : s_last_row_seq;
        int64_t v = (int64_t)seq->valuedouble;
        if (v > 0 && v <= last) {
            return;
        }
        last = v > last ? v : last;
    }
    cJSON *payload = cJSON_GetObjectItem(line, "payload");
    if (!strcmp(event, "agent.status") && !cJSON_IsTrue(cJSON_GetObjectItem(payload, "is_thread"))) {
        /* The main chat's status, whoever asked: the face shows it while idle.
         * Older servers send only "status", where a finished run is idle too
         * (as agent_status() reads it). */
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "activity_code"));
        if (!code) {
            code = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "status"));
            if (code && (!strcmp(code, "completed") || !strcmp(code, "failed"))) {
                code = "idle";
            }
        }
        muse_presence_t presence = muse_presence_from_code(code);
        if (presence != MUSE_PRESENCE_UNKNOWN) {
            muse_state_set_presence(presence, cJSON_GetStringValue(cJSON_GetObjectItem(payload, "activity_text")));
        }
    }
    if (!strcmp(event, "widget.state_updated")) {
        muse_options_receive(payload);
        return;
    }
    if (!strcmp(event, "message.assistant") || !strcmp(event, "delta.message_done")) {
        const char *id = msg_id(payload, line);
        int i = s_turn.phase == P_WAIT_REPLY && id ? find_msg(id) : -1;
        bool row = !strcmp(event, "message.assistant");
        /* A live done after the message is done is a stale copy: only its row changes the picker it shows. */
        bool stale = !row && i >= 0 && s_turn.msgs[i].done && muse_options_asks(id);
        bool ready = !cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready"));
        /* Done events can carry widgets without repeating the streamed text, unless they empty it on purpose. */
        char *owned = nullptr;
        const char *final_text = id && ready && (i >= 0 || row) ? reply_text(payload, id, &owned) : nullptr;
        bool emptied = final_text && !final_text[0], given = final_text && final_text[0];
        free(owned);
        final_text = nullptr;   /* it may have been owned */
        if (emptied && (row || i < 0 || !s_turn.msgs[i].done)) {   /* after it's done, only its row says so */
            id_remember(s_withdrawn, &s_nwithdrawn, id);
        } else if (row && given) {
            withdrawn_forget(id);   /* given text again */
        }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
        if (emptied && row) {
            muse_review_drop(id);   /* also a message of a turn that ended: the reply kept for review */
        }
#endif
        /* Emptied by this event, or before and not given text again by a row since: its text is no question. */
        bool withdrawn = id && id_listed(s_withdrawn, s_nwithdrawn, id);
        const char *text = i >= 0 && !withdrawn && s_turn.msgs[i].len && s_turn.texts ? s_turn.texts + i * TEXT_MAX
                                                                                      : nullptr;
        /* A picker needs a message it names (never the canonical prefix alone). */
        if (id && !stale && muse_options_receive_message(payload, wire_msg_id(payload, line), text) && s_turn.text) {
            /* Serial diagnostics expose only widget data, never credentials. */
            char *widgets = cJSON_PrintUnformatted(cJSON_GetObjectItem(payload, "widgets"));
            if (widgets) {
                muse_chat_console("options", widgets, nullptr);
                cJSON_free(widgets);
            }
        }
        if (withdrawn && id) {
            muse_options_message_emptied(id);   /* a question from its text goes, whether the row repeats widgets or not */
        }
    }
    pending_retract(event, payload, line);
    if (s_turn.phase == P_IDLE) {
        pending_event(event, payload, line);
        return;
    }
    if (s_turn.phase != P_WAIT_REPLY) {
        return;
    }
    bool was = s_turn.agent_busy;
    if (agent_status(event, payload, &s_turn.agent_busy)) {
        if (s_turn.text && s_turn.agent_busy != was) {
            muse_chat_console("busy", nullptr, "\"on\":%s", s_turn.agent_busy ? "true" : "false");
        }
        if (!s_turn.detached) {   /* told and done: a stream of status mustn't keep it open */
            s_turn.last_event_us = now_us();
        }
        return;
    }
    on_message(event, payload, line);
}

/* A message event of the turn's reply, from the subscription or held (incoming_play). */
/* Whether pieces of message id wait for the ack. */
static bool held_has(const char *id)
{
    for (int i = 0; i < s_turn.nheld; i++) {
        cJSON *line = s_turn.held[i];
        cJSON *payload = cJSON_GetObjectItem(line, "payload");
        const char *held = msg_id(payload ? payload : line, line);
        if (held && !strcmp(held, id)) {
            return true;
        }
    }
    return false;
}

static void on_message(const char *event, cJSON *payload, cJSON *line)
{
    bool start = !strcmp(event, "delta.message_start");
    bool append = !strcmp(event, "delta.text_append");
    bool done = !strcmp(event, "delta.message_done");
    bool full = !strcmp(event, "message.assistant");
    if (!start && !append && !done && !full) {
        return;
    }
    const char *id = msg_id(payload, line);
    /* A live event of a message emptied on purpose in an earlier turn doesn't make it this turn's reply; only its row
     * with text again does. */
    if (!full && id && find_msg(id) < 0 && id_listed(s_withdrawn, s_nwithdrawn, id)) {
        return;
    }
    /* A late turn missed the start of anything that was already streaming: it takes that from its finished row. */
    if (s_turn.incoming && (append || done) && id && find_msg(id) < 0) {
        return;
    }
    /* After a user row and before the ack nobody knows whose that row is, and a reply's pieces would show at once:
     * they wait for the ack (take_ack), or go if too many. A finished row stands on its own, unless pieces of its
     * message wait: then it waits behind them, so they replay into it in order; one still streaming
     * (display_text_ready false) is a piece like the rest. A message bound already goes on as it was. */
    bool finished = full && !cJSON_IsFalse(cJSON_GetObjectItem(payload, "display_text_ready"));
    int max = (int)(sizeof(s_turn.held) / sizeof(s_turn.held[0]));
    if (id && (!finished || (held_has(id) && s_turn.nheld < max)) && find_msg(id) < 0 && !s_turn.acked &&
        s_turn.user_row[0] && s_turn.phase == P_WAIT_REPLY) {
        cJSON *copy = s_turn.nheld < max ? cJSON_Duplicate(line, true) : nullptr;
        if (copy) {
            strlcpy(s_turn.held_after[s_turn.nheld], s_turn.user_row, sizeof(s_turn.held_after[0]));
            s_turn.held[s_turn.nheld++] = copy;
        } else {
            muse_chat_reject(&s_turn.declined, id);   /* its finished row naming ours still binds */
        }
        return;
    }
    int i = id ? bind_msg(id, payload) : -1;
    if (i < 0) {
        return;
    }
    s_turn.last_event_us = s_turn.last_content_us = now_us();
    msg_t &m = s_turn.msgs[i];
    if (append && (m.emptied || m.done)) {
        return;   /* finished, or emptied on purpose: a straggling piece adds nothing */
    }
    if (append) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "text"));
        if (text && text[0] && s_turn.text) {
            mark(M_TEXT);
            /* Retain typed text too: a later widget may need its question. */
            append_text(m, text);
            m.console_bytes += strlen(text);
            muse_chat_console("text", text, "\"msg\":%d", i);
#if CONFIG_MUSE_BOARD_WXM_WG1200
            if (s_turn.ui_text) {
                show_ui_reply_page();
            }
#endif
        } else if (text && text[0]) {
            add_reply_text(i, text);
        }
    } else if (done || full) {
        cJSON *ready = cJSON_GetObjectItem(payload, "display_text_ready");
        if (done || !cJSON_IsFalse(ready)) {
            char *owned;
            const char *text = reply_text(payload, id, &owned);
            message_done(i, text, full);
            free(owned);
        }
    }
}

static void on_chat_ack(stream_t *s)
{
    s->line[s->len] = '\0';
    cJSON *root = cJSON_Parse(s->line);
    cJSON *result = cJSON_GetObjectItem(root, "result");
    take_ack(cJSON_IsObject(result) ? result : root);
    mark(M_ACK);
    ESP_LOGI(TAG, "chat/stream ack: user message %s", s_turn.user_ids[0]);
    cJSON_Delete(root);
    if (s_option_sending) {
        if (!s_turn.user_ids[0][0]) {
            muse_options_result(s_option_send->generation, MUSE_OPTIONS_UNCERTAIN, false,
                                "No acknowledgement. Check the Muse app.");
            s_option_sending = false;
            return;
        }
        s_option_sending = false;
        *s_option_save = *s_option_send;
        muse_options_result(s_option_save->generation, MUSE_OPTIONS_SELECTED, false, "Answer sent. Saving selection...");
        char mutation[40];
        uint32_t a = esp_random(), b = esp_random(), c = esp_random(), d = esp_random();
        snprintf(mutation, sizeof(mutation), "%08lx-%04lx-4%03lx-8%03lx-%04lx%08lx",
                 (unsigned long)a, (unsigned long)(b >> 16), (unsigned long)(b & 0xfff),
                 (unsigned long)(c & 0xfff), (unsigned long)(c >> 16), (unsigned long)d);
        cJSON *body = muse_options_state_body(s_option_save, mutation);
        char *json = body ? cJSON_PrintUnformatted(body) : nullptr;
        cJSON_Delete(body);
        bool sent = json && open_stream(K_OPTION_STATE, "POST", "/widgets/state", "application/json",
                                         "application/json", json, true);
        cJSON_free(json);
        s_option_state_us = now_us();
        if (!sent) muse_options_result(s_option_save->generation, MUSE_OPTIONS_SELECTED, false,
                                       "Answer sent. Selection could not be saved.");
    }
    emit(MUSE_CHAT_EV_SENT, nullptr);
}

/* ---- Turn: speech ---- */

#if CONFIG_MUSE_BOARD_WXM_WG1200
static bool has_reply_text(void)
{
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (s_turn.msgs[i].len > 0) {
            return true;
        }
    }
    return false;
}
#endif

/* ---- Speaking replies (muse_tts.h) ---- */

static std::atomic<const muse_tts_provider_t *> s_tts{nullptr};

extern "C" void muse_tts_set_provider(const muse_tts_provider_t *provider)
{
    if (provider && (!provider->start || !provider->read || !provider->state || !provider->cancel)) {
        ESP_LOGE(TAG, "TTS provider is missing a function: replies stay text");
        provider = nullptr;
    }
    s_tts.store(provider);
}

/* Asks the provider to speak message i. True if it took it: the MP3 state is
 * reset for decode(), which tts_pump() feeds. */
static bool tts_speak(int i)
{
    const muse_tts_provider_t *tts = s_tts.load();
    const char *text = s_turn.texts ? s_turn.texts + i * TEXT_MAX : nullptr;
    s_turn.spoken = false;
    if (!tts || !text || !text[0] || !tts->start(text)) {
        return false;
    }
    s_turn.msgs[i].pcm_frames = 0;
    s_turn.spoken = true;
    s_turn.silent = false;
    s_turn.mp3_len = 0;
    s_turn.mp3_ended = false;
    s_turn.kbps = 0;
    s_turn.down_rate = 0;
    mp3dec_init(&s_turn.dec);
    return true;
}

/* Drops the provider's request in flight, if it's speaking one. */
static void tts_cancel(void)
{
    const muse_tts_provider_t *tts = s_tts.load();
    if (s_turn.spoken && tts) {
        tts->cancel();
    }
    s_turn.spoken = false;
}

/* Speaker off (or not spoken): message i is shown in silence, paced to the
 * text kept. A reply longer than CAPTION_TEXT shows what was kept at reading
 * pace, not stretched over the whole reply's time (the Watcher keeps the rest
 * for review). */
static void pace_shown(msg_t &m, int i)
{
    size_t shown = s_turn.texts ? CAPTION_LEN(s_turn.texts + i * TEXT_MAX) : m.len;
    m.pcm_frames = (uint32_t)(shown * MIC_RATE / TEXT_CHARS_PER_S);
    s_turn.silent = true;
#if CONFIG_MUSE_BOARD_WXM_WG1200
    s_turn.pace_us = now_us();
#endif
}

/* Moves the provider's MP3 into s_turn.mp3, leaving MP3_POLL_ROOM free like
 * the socket path. If it fails before any audio, the message falls back to
 * silence at reading pace, so the captions still show and the turn ends. */
static void tts_pump(void)
{
    const muse_tts_provider_t *tts = s_tts.load();
    if (!tts || s_turn.mp3_ended) {
        return;
    }
    muse_tts_state_t st = tts->state();   /* before draining: see muse_tts.h */
    size_t got = 0, n;
    while (s_turn.mp3_len + MP3_POLL_ROOM < MP3_BUF &&
           (n = tts->read(s_turn.mp3 + s_turn.mp3_len, MP3_BUF - MP3_POLL_ROOM - s_turn.mp3_len)) > 0) {
        s_turn.mp3_len += n;
        got += n;
    }
    if (got) {
        mark(M_MP3);
    }
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    if (st == MUSE_TTS_FAILED && !s_turn.mp3_len && s_turn.pcm_out == m.pcm_start) {
        ESP_LOGW(TAG, "speech failed; showing message %s without it", m.id);
        s_turn.spoken = false;
        pace_shown(m, s_turn.tts_msg);
        return;
    }
    bool drained = s_turn.mp3_len + MP3_POLL_ROOM < MP3_BUF;   /* stopped on an empty read, not a full buffer */
    if (st != MUSE_TTS_RUNNING && drained) {
        s_turn.mp3_ended = true;   /* decode() drains the rest, then finishes */
    }
}

static void start_tts(void)
{
    if (s_turn.tts_msg >= 0) {
        return;
    }
#if CONFIG_MUSE_BOARD_WXM_WG1200
    if (s_turn.ui_text && !has_reply_text() && s_sent && s_turn.chat_us > 0) {
        /* The prompt's pages take turns until the reply starts: it's there to
         * check what went out, not to be read at speaking pace. */
        int64_t elapsed_us = now_us() - s_turn.chat_us;
        int slot = elapsed_us > 0 ? (int)(elapsed_us / (SENT_PAGE_S * 1000000LL)) : 0;
        if (slot != s_sent_slot) {
            s_sent_slot = slot;
            char page[MUSE_CAPTION_MAX];
            int pages = muse_chat_caption_page(s_sent, 0, page, sizeof(page));
            if (pages > 1 && slot % pages) {
                muse_chat_caption_page(s_sent, slot % pages, page, sizeof(page));
            }
            if (page[0]) {
                strlcpy(s_reply_shown, page, sizeof(s_reply_shown));
                muse_state_set_caption("%s", page);
            }
        }
        return;
    }
#endif
    for (int i = 0; i < s_turn.nmsgs; i++) {
        msg_t &m = s_turn.msgs[i];
        if (m.tts != TTS_QUEUED) {
            continue;
        }
        /*
         * Replies are text. With a muse_tts.h provider set, the message is
         * spoken: decode() plays the provider's MP3 at the speaker's volume,
         * captions following, and finishes the message once it's drained.
         * Otherwise, or if the provider declines, silence in place of speech
         * paces the captions and ends the turn.
         */
        m.pcm_start = s_turn.pcm_out;
        m.tts = TTS_ACTIVE;
        s_turn.tts_msg = i;
        /* Speech is the voice session's: a typed (or on-screen) turn's reply has no
         * task draining its audio, so the provider is never asked for it. */
        bool voiced = !s_turn.text;
#if CONFIG_MUSE_BOARD_WXM_WG1200
        voiced = voiced && !s_turn.ui_text;
#endif
        if (voiced && tts_speak(i)) {
            ESP_LOGI(TAG, "speaking message %s (%u chars)", m.id, (unsigned)m.len);
        } else {
            pace_shown(m, i);
            ESP_LOGI(TAG, "showing message %s (%u chars)", m.id, (unsigned)m.len);
        }
#if CONFIG_MUSE_BOARD_WXM_WG1200
        if (s_turn.ui_text) {
            show_ui_reply_page();
        } else {
            show_reply_start(m);
        }
#else
        show_reply_start(m);
#endif
        return;
    }
}

static void tts_data(const uint8_t *data, size_t len)
{
    if (s_turn.mp3_len + len > MP3_BUF) {
        ESP_LOGW(TAG, "MP3 buffer full, dropping %u bytes", (unsigned)len);
        len = MP3_BUF - s_turn.mp3_len;
    }
    mark(M_MP3);
    memcpy(s_turn.mp3 + s_turn.mp3_len, data, len);
    s_turn.mp3_len += len;
}

static void tts_end(stream_t *s, bool ok)
{
    int i = s->msg;
    close_stream(s);
    if (i < 0 || i != s_turn.tts_msg) {
        return;
    }
    if (ok) {
        s_turn.mp3_ended = true;   /* decode() drains the rest, then finishes */
    } else {
        s_turn.msgs[i].tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
    }
}

/* Speaker off: queues the shown message's silence while the reply buffer has room. */
static void pace_silently(void)
{
    static const int16_t zeros[256] = {};
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    uint32_t end = m.pcm_start + m.pcm_frames + TEXT_HOLD_S * MIC_RATE;
#if CONFIG_MUSE_BOARD_WXM_WG1200
    if (s_turn.ui_text) {
        int64_t now = now_us();
        int64_t dt_us = now - s_turn.pace_us;
        if (dt_us > 0) {
            uint32_t adv = (uint32_t)(dt_us * MIC_RATE / 1000000LL);
            if (adv > 0) {
                s_turn.pcm_out += adv;
                s_turn.pace_us = now;
            }
        }
        show_ui_reply_page();
        if (s_turn.pcm_out >= end) {
            m.pcm_end = s_turn.pcm_out;
            m.tts = TTS_FINISHED;
            s_turn.tts_msg = -1;
            s_turn.silent = false;
        }
        return;
    }
#endif
    while (s_turn.pcm_out < end && xStreamBufferSpacesAvailable(s_out) >= sizeof(zeros)) {
        uint32_t n = end - s_turn.pcm_out < 256 ? end - s_turn.pcm_out : 256;
        xStreamBufferSend(s_out, zeros, n * sizeof(int16_t), 0);
        s_turn.pcm_out += n;
    }
    if (s_turn.pcm_out >= end) {
        m.pcm_end = s_turn.pcm_out;
        m.tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
        s_turn.silent = false;
    }
}

/* Decodes buffered MP3 while the reply buffer has room. */
static void decode(void)
{
    if (s_turn.tts_msg < 0) {
        return;
    }
    if (s_turn.spoken) {
        tts_pump();
    }
    if (s_turn.silent) {
        pace_silently();
        return;
    }
    /*
     * minimp3 only takes a frame once it can see the next one's header. Given
     * less, it resets and says to skip all of it, which drops speech and clicks.
     * So until the stream ends, leave the last MP3_HOLD bytes for more to arrive.
     */
    size_t hold = s_turn.mp3_ended ? 0 : MP3_HOLD;
    size_t off = 0;
    while (s_turn.mp3_len - off > hold &&
           xStreamBufferSpacesAvailable(s_out) >= (MINIMP3_MAX_SAMPLES_PER_FRAME / 2 + 8) * sizeof(int16_t)) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(&s_turn.dec, s_turn.mp3 + off, s_turn.mp3_len - off, s_pcm, &info);
        if (!info.frame_bytes) {
            if (s_turn.mp3_ended) {
                off = s_turn.mp3_len;   /* trailing junk */
            }
            break;
        }
        off += info.frame_bytes;
        if (!samples) {
            continue;
        }
        if (info.channels == 2) {
            for (int k = 0; k < samples; k++) {
                s_pcm[k] = (s_pcm[2 * k] + s_pcm[2 * k + 1]) / 2;
            }
        }
        if (s_turn.down_rate != info.hz) {
            ESP_LOGI(TAG, "reply audio: %d Hz, %d ch, %d kbps", info.hz, info.channels, info.bitrate_kbps);
            s_turn.down_rate = info.hz;
            resampler_init(&s_turn.down, info.hz, MIC_RATE);
        }
        size_t n = resample(&s_turn.down, s_pcm, samples, s_pcm16);
        if (s_turn.gen == s_gen.load()) {
            mark(M_AUDIO);
            xStreamBufferSend(s_out, s_pcm16, n * sizeof(int16_t), 0);
        }
        s_turn.pcm_out += n;
        s_turn.kbps = info.bitrate_kbps;
    }
    if (off) {
        memmove(s_turn.mp3, s_turn.mp3 + off, s_turn.mp3_len - off);
        s_turn.mp3_len -= off;
    }
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    if (s_turn.mp3_ended && s_turn.kbps > 0) {
        /* All of it is here: what's decoded plus what the bitrate says the rest holds. */
        uint32_t rest = (uint32_t)((uint64_t)s_turn.mp3_len * 8 * MIC_RATE / (s_turn.kbps * 1000));
        m.pcm_frames = s_turn.pcm_out - m.pcm_start + rest;
    }
    if (s_turn.mp3_ended && !s_turn.mp3_len) {
        if (s_turn.spoken && s_turn.pcm_out == m.pcm_start && !m.emptied) {
            /* The whole fetch decoded to no audio (metadata only, a truncated first
             * frame): the message is shown in silence at reading pace, as when the
             * provider declined, so its captions still show and the turn ends. */
            ESP_LOGW(TAG, "speech made no audio; showing message %s without it", m.id);
            s_turn.spoken = false;
            pace_shown(m, s_turn.tts_msg);
            return;
        }
        m.pcm_end = s_turn.pcm_out;
        m.pcm_frames = s_turn.pcm_out - m.pcm_start;
        m.tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
    }
}

/* Ends the turn once the reply is complete and spoken, or on timeouts. */
static void check_turn(void)
{
    int64_t t = now_us();
    if (s_turn.phase == P_WAIT_FINAL && t - s_turn.end_sent_us > FINAL_TIMEOUT_US) {
        on_dictation_end(true);
        return;
    }
    if (s_turn.phase != P_WAIT_REPLY) {
        return;
    }
    bool text = s_turn.text;
    int ours = 0;   /* messages that are this note's reply (not another's taken for it first) */
    for (int i = 0; i < s_turn.nmsgs; i++) {
        ours += !s_turn.msgs[i].foreign;
    }
    bool complete = ours > 0;
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (s_turn.msgs[i].foreign) {
            continue;
        }
        if (!s_turn.msgs[i].done || s_turn.msgs[i].tts == TTS_QUEUED || s_turn.msgs[i].tts == TTS_ACTIVE) {
            complete = false;
            break;
        }
    }
    if (t - s_turn.start_us > (text ? TEXT_TURN_CAP_US : TURN_CAP_US)) {
        ESP_LOGW(TAG, "turn hit the time cap");
        /* A voice turn that waited out the cap on a busy agent got no reply at all. */
        if (!text && !ours) {
            turn_fail("NO REPLY FROM MUSE");
            return;
        }
        /* Finished only if every message is, and the agent isn't still working. */
        turn_done(complete && !s_turn.agent_busy);
        return;
    }
    if (!ours) {
        /* Muse says it's still on it: say so, and play its reply when it comes. */
        if (!text && s_turn.acked && s_turn.agent_busy && s_incoming_used && t - s_turn.chat_us > DETACH_US) {
            turn_detach();
            return;
        }
        /* Wait as long as the agent says it's working; the turn cap still applies. */
        if (t - s_turn.chat_us > (text ? TEXT_REPLY_TIMEOUT_US : REPLY_TIMEOUT_US) && !s_turn.agent_busy) {
            turn_fail("NO REPLY FROM MUSE");
        }
        return;
    }
    if (!complete) {
        return;
    }
    if (t - s_turn.last_event_us < SETTLE_US) {
        return;
    }
    if (s_turn.agent_busy && !s_turn.detached && t - s_turn.last_content_us < (text ? TEXT_BUSY_HOLD_US : BUSY_HOLD_US)) {
        return;
    }
    ESP_LOGI(TAG, "turn done: %d message(s) in %.1fs", s_turn.nmsgs, (t - s_turn.start_us) / 1e6);
    log_marks();
    /* Still working (or told so): its next message comes in the background. */
    bool more = !text && s_incoming_used && (s_turn.detached || s_turn.agent_busy);
    turn_done(true);
    if (more) {
        pending_arm();
    }
}

/* ---- Inbound dispatch ---- */

/* Splits NDJSON; calls fn for each complete line. */
static void feed_lines(stream_t *s, const uint8_t *data, size_t len, void (*fn)(cJSON *))
{
    int64_t id = s->id;
    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (ch != '\n') {
            if (s->len == s->cap - 1 && !s->overflow && s->cap < SUB_LINE_MAX) {
                /* A long reply's done event carries its whole text. */
                char *grown = static_cast<char *>(heap_caps_realloc(s->line, s->cap * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (grown) {
                    s->line = grown;
                    s->cap *= 2;
                }
            }
            if (s->len < s->cap - 1) {
                s->line[s->len++] = ch;
            } else {
                s->overflow = true;
            }
            continue;
        }
        if (s->overflow) {
            ESP_LOGW(TAG, "stream %lld: skipped a line over %u bytes", (long long)s->id, (unsigned)s->cap);
        } else if (s->len) {
            cJSON *j = cJSON_ParseWithLength(s->line, s->len);
            if (j) {
                fn(j);
                cJSON_Delete(j);
            }
        }
        if (!alive(s, id)) {
            return;   /* fn ended the stream */
        }
        s->len = 0;
        s->overflow = false;
        shrink_line(s);
    }
}

static void stream_data(stream_t *s, ConstByteSpan data)
{
    if (data.empty()) {
        return;
    }
    switch (s->kind) {
    case K_SUB:
        feed_lines(s, data.data(), data.size(), on_event);
        break;
    case K_DICT:
        feed_lines(s, data.data(), data.size(), on_dictation_line);
        break;
    case K_CHAT:
    case K_OPTION_STATE: {
        size_t take = data.size() < s->cap - 1 - s->len ? data.size() : s->cap - 1 - s->len;
        if (take < data.size()) s->overflow = true;
        memcpy(s->line + s->len, data.data(), take);
        s->len += take;
        break;
    }
    case K_TTS:
        if (s->msg == s_turn.tts_msg) {
            tts_data(data.data(), data.size());
        }
        break;
#if CONFIG_MUSE_REALTIME_VOICE
    case K_CALL:
    case K_END_CALL:
        muse_voice_call_data(s->id, data.data(), data.size());
        break;
#endif
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
    case K_CONTROL:
        cr_data(data);
        break;
#endif
    default:
        break;
    }
}

#if CONFIG_MUSE_DICTATION_FIELD
/* A dictation's stream ended: its transcript stands only after a 2xx answer. */
static void dict_stream_end(const stream_t *s, bool ok)
{
    on_dictation_end(ok && s->status / 100 == 2);
}
#endif

/* Returns false when the connection has to go. */
static bool stream_end(stream_t *s, bool ok)
{
    switch (s->kind) {
    case K_SUB:
        ESP_LOGW(TAG, "subscription ended");
        return false;
    case K_DICT:
        close_stream(s);
#if CONFIG_MUSE_DICTATION_FIELD
        if (s_turn.dictate) {
            dict_stream_end(s, ok);
            break;
        }
#endif
        on_dictation_end(ok);
        break;
    case K_CHAT:
        if (ok) {
            on_chat_ack(s);
        }
        close_stream(s);
        s_turn.chat_id = 0;
        if (!ok) {
#if CONFIG_MUSE_RESEND_NOTES
            s_turn.note_status = s->status;
#endif
            turn_fail("MUSE DIDN'T TAKE IT");
        }
        break;
    case K_TTS:
        tts_end(s, ok);
        break;
    case K_OPTION_STATE: {
        s->line[s->len] = '\0';
        cJSON *response = cJSON_Parse(s->line);
        bool saved = ok && !s->overflow && muse_options_state_response(s_option_save, response);
        muse_options_result(s_option_save->generation, MUSE_OPTIONS_SELECTED, saved,
                            saved ? "" : "Answer sent. Check selection in the Muse app.");
        cJSON_Delete(response);
        close_stream(s);
        break;
    }
#if CONFIG_MUSE_REALTIME_VOICE
    case K_CALL:
    case K_END_CALL: {
        int64_t id = s->id;
        int status = s->status;
        close_stream(s);
        muse_voice_call_stream_end(id, ok, status);
        break;
    }
#endif
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
    case K_CONTROL:
        return cr_stream_end(s, ok);
#endif
    default:
        break;
    }
    return true;
}

static bool on_http_error(stream_t *s, const ApplicationResponseView &resp)
{
    char body[160];
    size_t n = resp.body.size() < sizeof(body) - 1 ? resp.body.size() : sizeof(body) - 1;
    memcpy(body, resp.body.data(), n);
    body[n] = '\0';
    ESP_LOGW(TAG, "stream %lld: HTTP %d %s", (long long)s->id, (int)resp.status, body);
    return stream_end(s, false);
}

static bool on_frame(const DecodedServiceFrame &f)
{
    stream_t *s = find_stream(f.stream_id);
    if (!s) {
        return true;
    }
    switch (f.kind) {
    case ServiceFrameKind::Response:
        s->status = f.response.status;
        if (f.response.status >= 400) {
            return on_http_error(s, f.response);
        }
#if CONFIG_MUSE_REALTIME_VOICE
        if (s->kind == K_CALL) {
            const char *date = nullptr;
            size_t date_len = 0;
            for (size_t i = 0; i < f.response.headers.size(); i++) {
                const HeaderView &h = f.response.headers[i];
                if (h.key.size() == 4 && !strncasecmp(h.key.data(), "date", 4)) {
                    date = h.value.data();
                    date_len = h.value.size();
                }
            }
            muse_voice_call_head(s->id, f.response.status, date, date_len);
        }
#endif
        stream_data(s, f.response.body);
        if (f.response.end_body && alive(s, f.stream_id)) {
            return stream_end(s, true);
        }
        break;
    case ServiceFrameKind::BodyChunk:
        stream_data(s, f.body_chunk.data);
        if (f.body_chunk.end_body && alive(s, f.stream_id)) {
            return stream_end(s, true);
        }
        break;
    case ServiceFrameKind::Reset:
        ESP_LOGW(TAG, "stream %lld reset: %.*s", (long long)f.stream_id, (int)f.reset.reason.size(),
                 f.reset.reason.data());
        return stream_end(s, false);
    default:
        break;
    }
    return true;
}

/* A device-auth close (4403/4410/4503...) that ended the connection; reported
 * by drop_connection(). Never erases the device key. */
static noise_device_key_auth_result_t s_device_close = NOISE_DEVICE_KEY_AUTH_OK;

/* Whether reading the socket waits for local room: TCP pushes back on the VM. */
static bool reads_held(void)
{
    /* The MP3 buffer is nearly full. */
    if (s_turn.tts_msg >= 0 && MP3_BUF - s_turn.mp3_len < MP3_POLL_ROOM) {
        return true;
    }
#if CONFIG_MUSE_REALTIME_VOICE
    if (muse_voice_call_rx_full()) {
        return true;   /* the voice task is behind on the call's audio */
    }
#endif
    return false;
}

/* Handles whatever the server sent (a close behind a pong included, before a turn uses the connection); a frame
 * begun is read to its end by `by` (0: the I/O timeout). Returns false if the connection failed. */
static bool poll_socket(int64_t by = 0)
{
    static HeaderView hdrs[16];
    for (int budget = 0; budget < 8; budget++) {
        if (reads_held()) {
            return true;
        }
        ssize_t n = ws_recv(s_conn.tls, s_conn.rx, SCRATCH, false, by);
        if (n == -2) {
            return true;
        }
        if (n == NOISE_DEVICE_KEY_WS_RECV_CLOSED) {
            if (vm_keyed()) {
                s_device_close = noise_device_key_auth_result_for_close_code(s_close_code);
            }
            ESP_LOGW(TAG, "server closed the connection (code %u)", (unsigned)s_close_code);
            return false;
        }
        if (n == 0 || n == -1) {
            ESP_LOGW(TAG, "%s", n ? "receive error" : "server closed the connection");
            return false;
        }
        s_conn.last_rx_us = now_us();
        if (n == -3) {
            continue;
        }
        auto in = s_conn.session->ProcessInboundWebSocketPayload(ConstByteSpan(s_conn.rx, n),
                                                                 ByteSpan(s_conn.tf, SCRATCH),
                                                                 ByteSpan(s_conn.sr, SCRATCH),
                                                                 Span<HeaderView>(hdrs, 16));
        if (!in.ok()) {
            ESP_LOGW(TAG, "inbound frame: %s", in.status.str());
            return false;
        }
        if (in.frame_status == InboundFrameStatus::Complete && !on_frame(in.frame)) {
            return false;
        }
        if (!s_connected) {
            return false;   /* a handler hit a send failure */
        }
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
        if (cr_send_failed()) {
            return false;   /* (the call's control stream did: nothing more on this connection) */
        }
#endif
    }
    return true;
}

#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
/* ---- A call's hold on the device's commands (muse_call_register.h) ---- */

#define CR_CHUNK (8 * 1024)   /* a control message goes up in body chunks of at most this */

static struct {
    muse_cr_state_t st;
    int64_t ctrl_id;               /* POST /api/gadget/control on this connection (K_CONTROL), 0 none */
    char reg_id[MUSE_CR_ID_MAX];   /* the link.register in flight; cleared by its answer, so a repeat is nothing */
    bool superseded;               /* one sent here was replaced unanswered: its answer is never known */
    int64_t sent_us;
    unsigned link_regs;            /* Link's own registrations when it was sent (one since took the node back) */
    bool may_hold;                 /* a link.register on this stream may hold the node: Link takes it back first */
    int regs;                      /* link.registers on this stream since it last held nothing */
    uint32_t gen;                  /* the call start it registers for */
    bool asked;                    /* that start has sent its link.register on this connection */
    int64_t wait_from;             /* that start's first link.register: it waits MUSE_CR_REGISTER_WAIT_US from then */
    muse_cr_handback_t hb;         /* Link taking the node back (the call's end, or its stream or connection gone) */
    int64_t linger_until;          /* handed back: the control stream closes then (0: not yet handed back) */
    bool close_pending;            /* the control stream closes once the message being read returns */
    bool drop;                     /* a send on the connection failed: it's dropped before anything else uses it */
    bool unreachable;              /* the start's connection failed: placing it doesn't try again */
    muse_cr_decoder_t dec;
} s_cr;

/* The control stream may hold the node: a link.register on it Muse took, or may yet (still unanswered, or replaced
 * before its answer). */
static bool cr_holds(void)
{
    return s_cr.may_hold || s_cr.reg_id[0] || s_cr.superseded;
}

static bool cr_send_failed(void)
{
    return s_cr.drop;
}

/* One control message on the stream. Once part of one may have gone and the rest can't, the stream is no use
 * (it closes) and, when the connection failed, neither is that (it's dropped), as after any failed send. */
static muse_cr_send_t cr_send(const char *json)
{
    if (s_cr.drop) {
        return MUSE_CR_SEND_UNSENT;   /* (a send on this connection failed: nothing more goes on it) */
    }
    size_t len = 0;
    uint8_t *framed = muse_cr_frame(json, &len);
    if (!framed) {
        return MUSE_CR_SEND_UNSENT;
    }
    muse_cr_send_t sent = MUSE_CR_SEND_OK;
    for (size_t off = 0; off < len; off += CR_CHUNK) {
        size_t n = len - off < CR_CHUNK ? len - off : CR_CHUNK;
        BodyChunkView chunk{ ConstByteSpan(framed + off, n), false };
        auto r = s_conn.session->StartOutboundBodyChunk(ServiceType::Gadget, s_cr.ctrl_id, chunk,
                                                        ByteSpan(s_conn.svc, SCRATCH), ByteSpan(s_conn.env, SCRATCH));
        if (!r.ok()) {
            sent = off ? MUSE_CR_SEND_BROKEN : MUSE_CR_SEND_UNSENT;
            break;
        }
        bool wrote = false;
        if (!flush_outbound(&s_conn, &wrote)) {
            s_cr.drop = true;
            sent = off || wrote ? MUSE_CR_SEND_BROKEN : MUSE_CR_SEND_UNSENT;
            break;
        }
    }
    free(framed);
    if (sent == MUSE_CR_SEND_BROKEN) {
        s_cr.close_pending = true;
    }
    return sent;
}

static muse_cr_send_t cr_send_answer(void *, const char *json)
{
    return cr_send(json);
}

/* The control stream is gone: its slot, its bytes and its state (Link taking the node back goes on: s_cr.hb). */
static void cr_forget(void)
{
    close_stream(find_stream(s_cr.ctrl_id));
    s_cr.ctrl_id = 0;
    s_cr.st = MUSE_CR_NONE;
    s_cr.reg_id[0] = '\0';
    s_cr.superseded = false;
    s_cr.may_hold = false;
    s_cr.regs = 0;
    s_cr.linger_until = 0;
    s_cr.close_pending = false;
    muse_cr_decoder_reset(&s_cr.dec);
}

/* The call is done with the control stream (Link holds the node again, or never let go of it). */
static void cr_close(void)
{
    if (s_cr.ctrl_id && s_connected && !s_cr.drop) {
        int64_t id = s_cr.ctrl_id;
        close_stream(find_stream(id));
        ResetView rv{ ResetCode::Cancelled, StringView("call ended") };
        auto r = s_conn.session->StartOutboundReset(ServiceType::Gadget, id, rv, ByteSpan(s_conn.svc, SCRATCH),
                                                    ByteSpan(s_conn.env, SCRATCH));
        if (r.ok() && !flush_outbound(&s_conn)) {
            s_cr.drop = true;
        }
    }
    cr_forget();
}

/* Asks Link's own session to take the node back (the call's end, or its stream or connection gone). false: Link is
 * down (it registers when it reconnects), nothing to wait for. */
static bool cr_hand_back(const char *why)
{
    if (muse_cr_handback_start(&s_cr.hb, muse_call_register_platform(), now_us()) == MUSE_CR_HB_DOWN) {
        ESP_LOGI(TAG, "call: %s: Link is down; it takes the commands back when it registers", why);
        return false;
    }
    ESP_LOGI(TAG, "call: %s: Link takes the commands back", why);
    return true;
}

/* Sends Link's link.register on this connection (opening its control stream first). false: none sent, and the call
 * goes on without. */
static bool cr_register(bool again)
{
    const muse_call_register_platform_t *p = muse_call_register_platform();
    char id[MUSE_CR_ID_MAX] = "";
    char *json = p->message(s_host, s_vm.vm_id, id);   /* (the server as well: host, VM and token can be set by hand) */
    if (!json) {
        return false;
    }
    bool ok = true;
    if (!s_cr.ctrl_id) {
        stream_t *slot = nullptr;
        for (auto &st : s_streams) {
            if (st.kind == K_NONE) {
                slot = &st;
                break;
            }
        }
        ok = false;
        int64_t sid = s_conn.next_id++;
        if (slot) {
            ApplicationRequestView req;
            req.verb = StringView("POST");
            req.path = StringView("/api/gadget/control");
            req.end_body = false;
            auto r = s_conn.session->StartOutboundApplicationRequest(ServiceType::Gadget, sid, req,
                                                                     ByteSpan(s_conn.svc, SCRATCH),
                                                                     ByteSpan(s_conn.env, SCRATCH));
            ok = r.ok() && flush_outbound(&s_conn);
            s_cr.drop |= r.ok() && !ok;
        }
        if (ok) {
            /* Taken as open_stream() takes a slot: its line buffer, allocated once, stays with it. */
            slot->id = sid;
            slot->kind = K_CONTROL;
            slot->status = 0;
            slot->msg = -1;
            slot->len = 0;
            slot->overflow = false;
            shrink_line(slot);
            s_cr.ctrl_id = sid;
        }
    }
    size_t len = strlen(json);
    unsigned link_regs = p->link_registrations ? p->link_registrations() : 0;   /* (one during the send shows) */
    muse_cr_send_t sent = ok ? cr_send(json) : MUSE_CR_SEND_UNSENT;
    free(json);
    if (sent != MUSE_CR_SEND_OK) {
        ESP_LOGW(TAG, "call: couldn't send link.register: the call goes on, the commands stay with Link");
        s_cr.st = MUSE_CR_REFUSED;
        s_cr.may_hold |= sent == MUSE_CR_SEND_BROKEN;   /* (it may all have gone: the stream's close hands it back) */
        return false;
    }
    s_cr.superseded |= s_cr.reg_id[0] != '\0';   /* (the one before, unanswered, may still be taken) */
    strlcpy(s_cr.reg_id, id, sizeof(s_cr.reg_id));
    s_cr.st = MUSE_CR_SENT;
    s_cr.sent_us = now_us();
    if (!s_cr.wait_from) {
        s_cr.wait_from = s_cr.sent_us;   /* the start's wait runs from its first link.register */
    }
    s_cr.linger_until = 0;
    s_cr.link_regs = link_regs;
    s_cr.may_hold = true;
    s_cr.regs++;
    ESP_LOGI(TAG, "call: sent link.register on the voice call's connection (%u bytes)%s", (unsigned)len,
             again ? ", again" : "");
    return true;
}

/* The call no longer holds the commands: Link's own session registers again, then the control stream closes (or at
 * once, when the stream holds nothing or Link can't). */
static void cr_let_go(const char *why)
{
    if (!cr_holds()) {
        cr_close();
        return;
    }
    s_cr.st = MUSE_CR_HANDING_BACK;
    s_cr.linger_until = 0;
    if (!cr_hand_back(why)) {
        cr_close();
    }
}

/* A close asked for while a message was read, or after a broken send: never inside muse_cr_feed. */
static void cr_close_pending(void)
{
    bool held = cr_holds();
    cr_close();
    if (held) {
        cr_hand_back("the call's control stream closed");   /* (afresh: an earlier ask may predate this stream's) */
    }
}

/* One message on the control stream; false: read no more of it (it closes). */
static bool cr_message(void *, const char *json, size_t len)
{
    if (s_cr.close_pending || s_cr.drop) {
        return false;
    }
    const muse_call_register_platform_t *p = muse_call_register_platform();
    char code[48];
    muse_cr_msg_t kind = muse_cr_classify(json, len, s_cr.reg_id, code, sizeof(code));
    switch (kind) {
    case MUSE_CR_MSG_ACCEPTED:
    case MUSE_CR_MSG_REFUSED: {
        bool accepted = kind == MUSE_CR_MSG_ACCEPTED;
        muse_cr_state_t was = s_cr.st;
        s_cr.reg_id[0] = '\0';   /* answered: the same answer again is nothing to this call */
        s_cr.st = muse_cr_answered(was, accepted);
        if (!accepted && s_cr.regs <= 1) {
            s_cr.may_hold = false;   /* the stream's only link.register, refused: it holds nothing */
        }
        if (was == MUSE_CR_HANDING_BACK && accepted) {
            /* Muse took this registration after Link's own again, maybe: Link registers once more, so it's the last */
            ESP_LOGI(TAG, "call: link.register accepted after the call let go");
            s_cr.linger_until = 0;
            if (!cr_hand_back("a late registration")) {
                s_cr.may_hold = false;   /* (Link registers when it reconnects) */
                s_cr.close_pending = true;
            }
        } else if (s_cr.st == was) {
            ESP_LOGI(TAG, "call: link.register %s%s", accepted ? "accepted" : "refused",
                     was == MUSE_CR_HANDING_BACK ? " after the call let go" : " (no longer waited for)");
        } else if (accepted) {
            ESP_LOGI(TAG, "call: registered on the voice call's connection%s: Muse's commands for the call come here",
                     was == MUSE_CR_UNANSWERED ? " (late)" : "");
        } else {
            ESP_LOGW(TAG, "call: link.register refused (%s): the call goes on, the commands stay with Link",
                     code[0] ? code : "no code");
        }
        break;
    }
    case MUSE_CR_MSG_INVOKE: {
        char *result = p->invoke ? p->invoke(json, len) : nullptr;
        if (result && muse_cr_answer(p, result, s_cr.ctrl_id != 0, cr_send_answer, nullptr) == MUSE_CR_ANSWER_NONE) {
            ESP_LOGW(TAG, "call: couldn't send a command's result");
        }
        free(result);
        break;
    }
    case MUSE_CR_MSG_UNPAIRED:
        ESP_LOGW(TAG, "call: the Muse removed this device; Link handles it");
        break;
    default:
        break;
    }
    return !s_cr.close_pending && !s_cr.drop;   /* (nothing more is read on a stream or connection that failed) */
}

static void cr_data(ConstByteSpan data)
{
    if (!s_cr.close_pending && !s_cr.drop &&
        !muse_cr_feed(&s_cr.dec, data.data(), data.size(), cr_message, nullptr)) {
        /* closing it drops the node from this connection: Link registers again */
        ESP_LOGW(TAG, "call: a control message too large: the call's control stream closes");
        s_cr.close_pending = true;
    }
    if (s_cr.close_pending) {
        cr_close_pending();
    }
}

/* The VM ended (or refused) the control stream: it dropped the node from this connection with it. */
static bool cr_stream_end(stream_t *s, bool ok)
{
    (void)s;
    bool held = cr_holds();
    bool waiting = s_cr.st == MUSE_CR_SENT;
    cr_forget();
    if (held) {
        ESP_LOGW(TAG, "call: the call's control stream %s", ok ? "closed" : "failed");
        cr_hand_back("the control stream went");   /* (afresh: an earlier ask may predate this stream's) */
    }
    if (waiting) {
        s_cr.st = MUSE_CR_REFUSED;   /* the call it waited for goes on */
        ESP_LOGW(TAG, "call: link.register refused (control stream): the call goes on, the commands stay with Link");
    }
    return true;
}

/* (from disconnect()) The connection is gone, and the node with it if it held it: Link registers again at once. */
static void cr_connection_gone(void)
{
    const muse_call_register_platform_t *p = muse_call_register_platform();
    bool held = p && cr_holds();
    s_cr.ctrl_id = 0;   /* (its slot went with the others) */
    s_cr.st = MUSE_CR_NONE;
    s_cr.reg_id[0] = '\0';
    s_cr.superseded = false;
    s_cr.may_hold = false;
    s_cr.regs = 0;
    s_cr.linger_until = 0;
    s_cr.close_pending = false;
    s_cr.drop = false;
    s_cr.asked = false;   /* a start still waiting registers again on the next connection */
    muse_cr_decoder_reset(&s_cr.dec);
    if (held) {
        cr_hand_back("the connection went during the call");   /* (afresh, as above) */
    }
}

/* Link registered on its own session after the call's registration went (it reconnected): the call registers again,
 * so it's the newest (an unanswered one too; its wait doesn't restart). */
static void cr_follow_link(const muse_call_register_platform_t *p)
{
    if (muse_cr_held(s_cr.st) && p->link_registrations && p->link_registrations() != s_cr.link_regs) {
        ESP_LOGI(TAG, "call: Link registered again during the call: registering again on the call's connection");
        cr_register(true);
    }
}

/* Each pass, connected or not: Link taking the node back (its retries), and, once it has, the control stream's last
 * moments. */
static void cr_handback_poll(void)
{
    const muse_call_register_platform_t *p = muse_call_register_platform();
    if (!p) {
        return;
    }
    int64_t t = now_us();
    if (s_cr.hb.active) {
        int tries = s_cr.hb.tries;
        switch (muse_cr_handback_poll(&s_cr.hb, p, t)) {
        case MUSE_CR_HB_DONE:
            if (s_cr.st == MUSE_CR_HANDING_BACK) {
                s_cr.may_hold = false;   /* Link's registration is the newest */
                s_cr.regs = s_cr.reg_id[0] ? 1 : 0;   /* (bar one here still unanswered: cr_holds) */
                if (s_cr.ctrl_id) {
                    /* a command Muse sent here before Link took the node back is still on its way: answered here */
                    ESP_LOGI(TAG, "call: Link owns the commands again; the call's control stream closes in %d ms",
                             (int)(MUSE_CR_LINGER_US / 1000));
                    s_cr.linger_until = t + MUSE_CR_LINGER_US;
                } else {
                    ESP_LOGI(TAG, "call: Link owns the commands again");
                    cr_close();
                }
            } else if (s_cr.ctrl_id && muse_cr_held(s_cr.st)) {
                ESP_LOGI(TAG, "call: Link took the last call's commands back after this call registered: again");
                cr_register(true);
            } else {
                ESP_LOGI(TAG, "call: Link owns the commands again");
            }
            break;
        case MUSE_CR_HB_DOWN:
            ESP_LOGI(TAG, "call: Link went down; it takes the commands back when it registers");
            if (s_cr.st == MUSE_CR_HANDING_BACK) {
                cr_close();
            }
            break;
        case MUSE_CR_HB_GAVE_UP:
            ESP_LOGW(TAG, "call: Link's link.register not answered in %d tries", MUSE_CR_HANDBACK_TRIES);
            if (s_cr.st == MUSE_CR_HANDING_BACK) {
                cr_close();
            }
            break;
        case MUSE_CR_HB_WAITING:
            if (s_cr.hb.tries != tries) {
                ESP_LOGW(TAG, "call: Link's link.register not answered: asking again (%d of %d)", s_cr.hb.tries,
                         MUSE_CR_HANDBACK_TRIES);
            }
            break;
        }
    }
    if (s_cr.st == MUSE_CR_HANDING_BACK && s_cr.linger_until && t >= s_cr.linger_until) {
        bool held = cr_holds();   /* (a link.register here still unanswered: Muse may take it after Link's) */
        cr_close();
        if (held) {
            cr_hand_back("the call's control stream closed with its link.register unanswered");
        }
    }
}

static void cr_poll_once(const muse_call_register_platform_t *p)
{
    if (s_cr.drop) {
        return;
    }
    if (s_cr.close_pending) {
        cr_close_pending();
    }
    if (!s_cr.ctrl_id && s_cr.st == MUSE_CR_NONE) {
        return;
    }
    int64_t t = now_us();
    /* (not before the start's own wait: a call that replaced one waits from its own start) */
    muse_cr_state_t st = muse_cr_poll(s_cr.st, s_cr.wait_from > s_cr.sent_us ? s_cr.wait_from : s_cr.sent_us, t);
    if (st != s_cr.st) {
        s_cr.st = st;
        ESP_LOGW(TAG, "call: link.register not answered in %d ms: the call goes on, the commands stay with Link",
                 (int)(MUSE_CR_REGISTER_WAIT_US / 1000));
    }
    if (s_cr.st == MUSE_CR_HANDING_BACK) {
        return;   /* (cr_handback_poll) */
    }
    if (!muse_voice_call_busy()) {
        cr_let_go("the call ended");
        return;
    }
    cr_follow_link(p);
    for (char *later; s_cr.ctrl_id && !s_cr.close_pending && p->later && (later = p->later());) {
        muse_cr_answer_t went = muse_cr_answer(p, later, true, cr_send_answer, nullptr);
        free(later);
        if (went != MUSE_CR_ANSWER_CALL) {
            ESP_LOGW(TAG, "call: couldn't send a later result%s", went == MUSE_CR_ANSWER_LINK ? ": Link sent it" : "");
            break;
        }
    }
}

/* Each pass, connected: the wait's bound, Link taking the node back meanwhile, later results, the call's end.
 * false: a send on the connection failed, this pass or earlier: drop it before anything else uses it. */
static bool cr_poll(void)
{
    const muse_call_register_platform_t *p = muse_call_register_platform();
    if (!p) {
        return true;
    }
    cr_poll_once(p);
    bool ok = !s_cr.drop;
    s_cr.drop = false;
    return ok;
}
#endif

/* ---- Task ---- */

static void drop_connection(const char *why)
{
    bool in_turn = s_turn.phase != P_IDLE;
    noise_device_key_auth_result_t device = s_device_close;
    s_device_close = NOISE_DEVICE_KEY_AUTH_OK;
    disconnect(why);
    s_auto_next_us = now_us() + s_auto_backoff_us;
    if (in_turn) {
        turn_fail("LOST CONNECTION TO MUSE");
    }
    if (device != NOISE_DEVICE_KEY_AUTH_OK && device != NOISE_DEVICE_KEY_AUTH_CLOSED) {
        /* 4403 also covers a stale bearer: fetch fresh credentials next time. */
        if (device == NOISE_DEVICE_KEY_AUTH_REJECTED) {
            forget_vm();
        }
        muse_chat_report(MUSE_CHAT_UNREACHABLE, device_auth_error(device));
        return;
    }
    muse_chat_report(MUSE_CHAT_UNTESTED, "");
}

/*
 * A connection the network forgot while idle (a phone hotspot or carrier NAT
 * that drops quiet flows, a roam) still looks connected: a turn on it stalls
 * until a send times out or DEAD_US passes, and fails. Before a turn or a call
 * uses one that has been silent PROBE_IDLE_US, it's pinged; nothing back within
 * PROBE_US and it's replaced. The probe's own I/O ends by then too: a ping the
 * socket won't take, or a frame that starts and stalls, would otherwise hold
 * it for the session's 15 s I/O timeout. The mic fills the turn's backlog
 * meanwhile. Not while reads wait for local room: the silence is ours, not the
 * network's.
 */
static bool connection_answers(void)
{
    int64_t sent = now_us();
    if (sent - s_conn.last_rx_us < PROBE_IDLE_US || reads_held()) {
        return true;
    }
    s_conn.last_ping_us = sent;
    int64_t by = sent + PROBE_US;
    bool pinged = ws_send_ping(s_conn.tls, by), ok = pinged;
    while (ok && now_us() < by) {
        ok = poll_socket(by) && s_connected;
        if (ok && s_conn.last_rx_us >= sent) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_connected) {
        drop_connection(!pinged ? "ping failed" : ok ? "no answer to a ping" : "receive failed");
    }
    return false;
}

/* A realtime call is starting, running or ending. */
static bool call_busy(void)
{
#if CONFIG_MUSE_REALTIME_VOICE
    return muse_voice_call_busy();
#else
    return false;
#endif
}

#if CONFIG_MUSE_DICTATION_FIELD
/* Dictation into a field: the streaming dictation request whatever VOICE_NOTE says, and the transcript is the result
 * (on_dictation_line). */
static void dictate_begin(uint32_t gen)
{
    if (!turn_start(gen, false)) {
        return;
    }
    s_turn.dictate = true;
    char path[64];
    snprintf(path, sizeof(path), "/api/voice/dictation?sample_rate_hz=%d", DICT_RATE);
    s_turn.dict_id = open_stream(K_DICT, "POST", path, nullptr, "application/x-ndjson", nullptr, false);
    if (!s_turn.dict_id) {
        disconnect("dictation open failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.phase = P_LISTEN;
}

/* What carries a listening turn's mic audio: a voice note, or the dictation stream, which a dictation into a field
 * always uses. None once a cancel or another turn's start has been asked for (s_gen moved on): the mic's buffer then
 * holds the next turn's audio, which never goes to this turn's request. */
static bool listen_pump(void)
{
    if (s_turn.gen != s_gen.load()) {
        return true;
    }
    return VOICE_NOTE && !s_turn.dictate ? record_note() : pump_mic();
}

/* CMD_DICTATE: starts the dictation if it is still the one asked for last and not from before a settings change;
 * one from before it ends with an error, so its caller isn't left waiting. */
static void dictate_cmd(uint32_t gen)
{
    if (dictation_current(gen)) {
        dictate_begin(gen);
    } else if (gen == s_gen.load() && s_turn.phase == P_IDLE) {
        s_turn.gen = gen;
        s_turn.text = false;   /* (a typed turn's flag would send the error to the console) */
        emit(MUSE_CHAT_EV_ERROR, "SETTINGS CHANGED");
    }
}
#endif

static void handle(const cmd_t &cmd)
{
    switch (cmd.type) {
    case CMD_CONNECT:
        if (s_turn.phase == P_IDLE && !call_busy()) {
            disconnect("reconnect requested");
            ensure_connected();
        }
        break;
    case CMD_FORGET:
        muse_options_clear();
        if (s_turn.phase != P_IDLE) {
            turn_fail("SETTINGS CHANGED");
        }
        disconnect("settings changed");
        pending_clear();
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER || CONFIG_MUSE_LATEST_REPLY
        /* A reply the old session stored before this ran (one held back, then let through) goes with it: the turns
         * it took are before the floor this sets. */
        muse_review_forget();
#endif
        forget_vm();
        s_auto_next_us = 0;
        s_auto_backoff_us = AUTO_RETRY_MIN_US;
        break;
    case CMD_BEGIN:
        if (cmd.gen == s_gen.load()) {
            turn_begin(cmd.gen);
        }
        break;
#if CONFIG_MUSE_DICTATION_FIELD
    case CMD_DICTATE:
        dictate_cmd(cmd.gen);
        break;
#endif
    case CMD_END:
        if (cmd.gen == s_turn.gen && !s_turn.text && s_turn.phase == P_LISTEN) {
            s_turn.end_requested = true;
        }
        break;
    case CMD_CANCEL:
        if (cmd.gen == s_turn.gen && !s_turn.text && s_turn.phase != P_IDLE) {
            ESP_LOGI(TAG, "turn cancelled");
            turn_finish();
        }
        break;
    case CMD_TEXT:
#if CONFIG_MUSE_BOARD_WXM_WG1200
    case CMD_UI_TEXT:
#endif
        if (s_turn.phase != P_IDLE && !s_turn.text) {
            muse_chat_console("error", "BUSY WITH A VOICE TURN", nullptr);
        } else {
#if CONFIG_MUSE_BOARD_WXM_WG1200
            text_begin(cmd.text, cmd.type == CMD_UI_TEXT);
#else
            text_begin(cmd.text);
#endif
        }
        free(cmd.text);
        break;
    case CMD_TEXT_CANCEL:
        if (s_turn.text && s_turn.phase != P_IDLE) {
            turn_fail("CANCELLED");
        }
        break;
    case CMD_WAKE:   /* only ends chat_task's resting wait */
        break;
#if CONFIG_MUSE_PHOTO_NOTES
    case CMD_PHOTO:
        photo_attach(cmd.text, cmd.len, cmd.gen);
        break;
#endif
    case CMD_INCOMING:
        if (cmd.gen != s_gen.load()) {
            break;   /* a press came first: the rows stay held, offered again once idle */
        }
        if (s_turn.phase != P_IDLE) {
            /* A typed turn has the session: end the voice task's wait, and offer them after it. */
            ev_t ev = {};
            ev.type = MUSE_CHAT_EV_ERROR;
            ev.gen = cmd.gen;
            xQueueSend(s_events, &ev, pdMS_TO_TICKS(200));
            break;
        }
        incoming_play(cmd.gen);
        break;
    case CMD_OPTION: {
        if (!s_option_send) s_option_send = static_cast<muse_options_t *>(psram_alloc(sizeof(*s_option_send)));
        if (!s_option_save) s_option_save = static_cast<muse_options_t *>(psram_alloc(sizeof(*s_option_save)));
        if (!s_option_send || !s_option_save) {
            muse_options_t q;
            if (muse_options_snapshot(&q)) muse_options_result(q.generation, MUSE_OPTIONS_READY, false, "Out of memory. Try again.");
            ev_t ev = {}; ev.type = MUSE_CHAT_EV_ERROR; ev.gen = cmd.gen;
            xQueueSend(s_events, &ev, 0);
            break;
        }
        if (!muse_options_take(s_option_send)) {
            ev_t ev = {};
            ev.type = MUSE_CHAT_EV_ERROR;
            ev.gen = cmd.gen;
            xQueueSend(s_events, &ev, 0);
            break;
        }
        bool saving = false;
        for (const auto &stream : s_streams) if (stream.kind == K_OPTION_STATE) saving = true;
        if (cmd.gen != s_gen.load() || s_turn.phase != P_IDLE || call_busy() || saving) {
            muse_options_result(s_option_send->generation, MUSE_OPTIONS_READY, false, "Muse is busy. Try again.");
            ev_t ev = {};
            ev.type = MUSE_CHAT_EV_ERROR;
            ev.gen = cmd.gen;
            xQueueSend(s_events, &ev, 0);
            break;
        }
        if (!s_connected) {
            muse_options_result(s_option_send->generation, MUSE_OPTIONS_STALE, false, "Reconnect and continue in the Muse app.");
            ev_t ev = {};
            ev.type = MUSE_CHAT_EV_ERROR;
            ev.gen = cmd.gen;
            xQueueSend(s_events, &ev, 0);
            break;
        }
        if (!turn_start(cmd.gen, false)) {
            muse_options_result(s_option_send->generation, MUSE_OPTIONS_STALE, false, "Reconnect and continue in the Muse app.");
            break;
        }
        /* While turn_start() checked the connection, the question may have
         * changed: the phone answered it, or the connection was gone and was
         * replaced (what Muse said meanwhile never arrived, so
         * muse_options_disconnected() said to check the Muse app). Or a press
         * came, as when Muse is busy. Then the answer isn't sent. */
        muse_options_t now;
        bool changed = !muse_options_snapshot(&now) || now.generation != s_option_send->generation ||
                       now.status != MUSE_OPTIONS_SENDING;
        if (changed || cmd.gen != s_gen.load()) {
            if (!changed) {
                muse_options_result(s_option_send->generation, MUSE_OPTIONS_READY, false, "Muse is busy. Try again.");
            }
            ev_t ev = {};
            ev.type = MUSE_CHAT_EV_ERROR;
            ev.gen = cmd.gen;
            if (changed && now.status == MUSE_OPTIONS_UNCERTAIN) {
                strlcpy(ev.text, "LOST CONNECTION TO MUSE", sizeof(ev.text));
            }
            xQueueSend(s_events, &ev, 0);
            break;
        }
        char interaction[40];
        uint32_t a = esp_random(), b = esp_random(), c = esp_random(), d = esp_random();
        snprintf(interaction, sizeof(interaction), "%08lx-%04lx-4%03lx-8%03lx-%04lx%08lx",
                 (unsigned long)a, (unsigned long)(b >> 16), (unsigned long)(b & 0xfff),
                 (unsigned long)(c & 0xfff), (unsigned long)(c >> 16), (unsigned long)d);
        cJSON *body = muse_options_chat_body(s_option_send, interaction);
        if (!body) {
            muse_options_result(s_option_send->generation, MUSE_OPTIONS_READY, false, "Out of memory. Try again.");
            turn_fail("OUT OF MEMORY");
            break;
        }
        s_option_sending = true;
        send_chat(s_option_send->labels[s_option_send->selected], "text", false, body);
        break;
    }
    }
}

static void chat_task(void *arg)
{
    (void)arg;
    for (;;) {
        cmd_t cmd;
        /* Resting, the socket's keepalive (PING_US) needs no quicker polls.
         * Resting unconnected, Wi-Fi may nap (muse_wifi_nap): wait for a
         * turn or for waking (CMD_WAKE) instead of watching it. A call
         * wakes it too. */
        int wait_ms = call_busy() ? 2
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
                      : s_cr.hb.active || s_cr.linger_until ? 20   /* (Link taking a call's commands back) */
#endif
                      : !s_connected ? (s_resting ? -1 : 200)
                      : s_turn.phase != P_IDLE ? 2
                      : s_resting ? 500 : 20;
        TickType_t wait = wait_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(wait_ms);
        if (xQueueReceive(s_cmds, &cmd, wait) == pdTRUE) {
            handle(cmd);
            while (xQueueReceive(s_cmds, &cmd, 0) == pdTRUE) {
                handle(cmd);
            }
        }
#if CONFIG_MUSE_REALTIME_VOICE
        if (!muse_voice_call_poll()) {
            drop_connection("call send failed");
            continue;
        }
#endif
        pending_expire(now_us());   /* connected or not */
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
        cr_handback_poll();   /* connected or not */
#endif
        if (!s_connected) {
            if (!muse_wifi_connected()) {
                s_auto_next_us = 0;
                s_auto_backoff_us = AUTO_RETRY_MIN_US;
            } else if (muse_chat_configured() && now_us() >= s_auto_next_us) {
                if (ensure_connected()) {
                    s_auto_next_us = INT64_MAX;   /* until it drops */
                    s_auto_backoff_us = AUTO_RETRY_MIN_US;
                } else {
                    s_auto_next_us = now_us() + s_auto_backoff_us;
                    s_auto_backoff_us = s_auto_backoff_us * 2 < AUTO_RETRY_MAX_US ? s_auto_backoff_us * 2
                                                                                   : AUTO_RETRY_MAX_US;
                }
            }
            continue;
        }

        /* Resting, Wi-Fi may nap; don't wait for the server to go quiet. */
        if (s_resting && !muse_wifi_connected()) {
            drop_connection("Wi-Fi down");
            continue;
        }
        if (!poll_socket()) {
            drop_connection("receive failed");
            continue;
        }
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
        if (!cr_poll()) {
            drop_connection("call control send failed");
            continue;
        }
#endif
        bool sent = true;
        if (s_turn.phase == P_LISTEN) {
#if CONFIG_MUSE_DICTATION_FIELD
            sent = listen_pump();
#else
            sent = VOICE_NOTE ? record_note() : pump_mic();
#endif
        }
        if (!sent) {
            drop_connection("send failed");
            continue;
        }
        if (s_turn.phase == P_WAIT_REPLY) {
            start_tts();
            decode();
        }
        if (!s_connected) {
            continue;
        }
        check_turn();
        for (auto &stream : s_streams) {
            if (stream.kind == K_OPTION_STATE && now_us() - s_option_state_us > 15000000) {
                muse_options_result(s_option_save->generation, MUSE_OPTIONS_SELECTED, false,
                                    "Answer sent. Saving selection timed out.");
                send_reset(stream.id);
            }
        }
        if (s_turn.phase == P_IDLE && cJSON_GetArraySize(s_pending.replies)) {
            s_incoming = true;   /* held rows not played yet (a press or a typed turn came first) */
        }

        int64_t t = now_us();
        if (t - s_conn.last_rx_us > DEAD_US) {
            drop_connection("server went quiet");
        } else if (s_turn.phase == P_IDLE && !call_busy() && !s_pending.active && !muse_options_waiting() && t - s_conn.last_use_us > IDLE_CLOSE_US) {
            disconnect("idle");
            muse_chat_report(MUSE_CHAT_UNTESTED, "");
            s_auto_next_us = INT64_MAX;   /* the next turn connects */
        } else if (t - s_conn.last_ping_us > PING_US) {
            s_conn.last_ping_us = t;
            if (!ws_send_ping(s_conn.tls)) {
                drop_connection("ping failed");
            }
        }
    }
}

/* ---- Public API ---- */

static void post(cmd_type_t type, uint32_t gen)
{
    if (s_cmds) {
        cmd_t cmd{ type, gen, nullptr };
        xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(100));
    }
}

static void drain_out(void)
{
    static int16_t junk[256];
    while (xStreamBufferReceive(s_out, junk, sizeof(junk), 0)) {
    }
}

extern "C" void muse_chat_start(void)
{
    if (s_cmds) {
        return;
    }
    json_hooks_install();
    /* Keep the command/event queues out of internal DRAM, which Wi-Fi, BLE and
     * mbedTLS can exhaust: when the allocation failed here chat_task never
     * started and every turn was silently dropped. Fall back to internal RAM
     * on parts without usable PSRAM. */
    s_cmds = xQueueCreateWithCaps(16, sizeof(cmd_t), MALLOC_CAP_SPIRAM);
    if (!s_cmds) {
        s_cmds = xQueueCreate(16, sizeof(cmd_t));
    }
    s_events = xQueueCreateWithCaps(16, sizeof(ev_t), MALLOC_CAP_SPIRAM);
    if (!s_events) {
        s_events = xQueueCreate(16, sizeof(ev_t));
    }
    /* A byte over: a stream buffer made with caps keeps one back (FreeRTOS's
     * static buffers do), and with an odd room left, a send that fills it stops
     * halfway through a sample. */
    s_in = xStreamBufferCreateWithCaps(IN_BYTES + 1, 1, MALLOC_CAP_SPIRAM);
    s_out = xStreamBufferCreateWithCaps(OUT_BYTES, 1, MALLOC_CAP_SPIRAM);
    s_turn.chunk = static_cast<uint8_t *>(psram_alloc(DICT_CHUNK_BYTES + sizeof(MUSE_CHAT_NOTE_TAIL)));
    s_turn.mp3 = static_cast<uint8_t *>(psram_alloc(MP3_BUF));
    s_turn.note = VOICE_NOTE ? static_cast<uint8_t *>(psram_alloc(NOTE_PART_BYTES)) : nullptr;
#if CONFIG_MUSE_LATEST_REPLY
    s_turn.texts = static_cast<char *>(heap_caps_malloc(MAX_MSGS * TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_turn.texts) {
        ESP_LOGW(TAG, "latest reply receiver allocation failed");
        muse_review_unavailable();
    }
#else
    s_turn.texts = static_cast<char *>(psram_alloc(MAX_MSGS * TEXT_MAX));   /* captions just stay untimed without it */
#endif
    s_pcm = static_cast<int16_t *>(psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t)));
    s_pcm16 = static_cast<int16_t *>(psram_alloc((MINIMP3_MAX_SAMPLES_PER_FRAME + 8) * sizeof(int16_t)));
    bool lines = true;
    for (auto &s : s_streams) {
        s.line = static_cast<char *>(psram_alloc(NDJSON_LINE_MAX));
        s.cap = NDJSON_LINE_MAX;
        if (!s.line) lines = false;
    }
    s_turn.tts_msg = -1;
#if CONFIG_MUSE_REALTIME_VOICE
    muse_voice_call_init();   /* calls stay unavailable if it fails; notes still work */
#endif
    /* Stack in PSRAM: TLS, Noise and the MP3 decoder (~16 KB of scratch) all run here. */
    if (!s_cmds || !s_events || !s_in || !s_out || !s_turn.chunk || !s_turn.mp3 || (VOICE_NOTE && !s_turn.note) || !s_pcm || !s_pcm16 ||
        !lines ||
        xTaskCreatePinnedToCoreWithCaps(chat_task, "muse_chat", 48 * 1024, nullptr, 5, nullptr, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "start failed");
        for (auto &s : s_streams) {   /* only the task uses these */
            heap_caps_free(s.line);
            s.line = nullptr;
        }
    }
}

extern "C" void muse_chat_connect(void)
{
    post(CMD_CONNECT, 0);
}

extern "C" void muse_chat_forget(void)
{
#if CONFIG_MUSE_DICTATION_FIELD
    dict_forget();
#endif
    post(CMD_FORGET, 0);
}

extern "C" bool muse_chat_ready(void)
{
    return s_cmds && muse_chat_configured() && muse_wifi_connected();
}

#if CONFIG_MUSE_RESEND_NOTES
static muse_chat_fail_t s_last_fail;   /* voice task: muse_chat_turn_failure() */

extern "C" muse_chat_fail_t muse_chat_turn_failure(void)
{
    return s_last_fail;
}
#endif

extern "C" void muse_chat_turn_begin(void)
{
#if CONFIG_MUSE_RESEND_NOTES
    s_last_fail = MUSE_CHAT_FAIL_NONE;
#endif
    s_turn_guard = nullptr;   /* each note's own: a saved one's resend has none */
    uint32_t gen = ++s_gen;
    xStreamBufferReset(s_in);
    drain_out();
    post(CMD_BEGIN, gen);
}

#if CONFIG_MUSE_DICTATION_FIELD
extern "C" bool muse_dictate_begin(void)
{
    /* The gates every way of talking to Muse has (a talk press: muse_input.c; hands-free and
     * calls: muse_voice.c): never on a locked gadget — asked as a press asks it, the dark
     * screen's five-minute deadline applied first — and never while the pairing confirmation
     * waits for a press, which must not double as a dictation's start. The mic itself is the
     * caller's (muse_chat_turn_audio): a board with a mute switch keeps a muted mic's audio
     * out (AGENTS.md, "Dictation into a text field"). */
    if (muse_passcode_locked_at_press() || muse_link_state() == MUSE_LINK_CONFIRM) {
        return false;
    }
    s_turn_guard = nullptr;   /* each note's own (muse_chat_turn_guard): never a dictation's to obey */
    uint32_t gen = dict_begin();   /* from here on, never the last dictation's transcript */
    xStreamBufferReset(s_in);
    drain_out();
    cmd_t cmd{ CMD_DICTATE, gen, nullptr };
    return s_cmds && xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(100)) == pdTRUE;
}

extern "C" uint32_t muse_dictation_text(char *out, size_t cap, bool *final)
{
    std::lock_guard<std::mutex> hold(s_dict_lock);
    if (muse_passcode_locked() && (s_dict_owner || s_dict_text[0] || s_dict_final)) {
        /* Locked, what was dictated is gone, not hidden: unlocking brings none of it back, and a
         * line still on its way can't either (the lock is read where it's asked, as a press's is). */
        s_dict_owner = 0;
        s_dict_text[0] = '\0';
        s_dict_final = false;
        s_dict_n++;
    }
    if (cap) {
        size_t n = strnlen(s_dict_text, sizeof(s_dict_text) - 1);
        size_t k = n < cap - 1 ? n : cap - 1;
        while (k > 0 && k < n && (static_cast<unsigned char>(s_dict_text[k]) & 0xC0) == 0x80) {
            k--;   /* a whole character */
        }
        memcpy(out, s_dict_text, k);
        out[k] = '\0';
    }
    if (final) {
        *final = s_dict_final;
    }
    return s_dict_n;
}
#endif

extern "C" void muse_chat_turn_audio(const int16_t *pcm, size_t frames)
{
    size_t bytes = frames * sizeof(int16_t);
    if (xStreamBufferSend(s_in, pcm, bytes, 0) != bytes) {
        ESP_LOGW(TAG, "mic backlog full, dropped audio");
    }
}

/* Both ends move whole frames, and the buffer holds a whole number of them (see
 * its creation), so a send that fills it never splits one. */
extern "C" size_t muse_chat_turn_audio_wait(const int16_t *pcm, size_t frames, int wait_ms)
{
    return xStreamBufferSend(s_in, pcm, frames * sizeof(int16_t), pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

extern "C" void muse_chat_turn_end(void)
{
    post(CMD_END, s_gen.load());
}

extern "C" void muse_chat_turn_guard(bool (*wanted)(void))
{
    s_turn_guard = wanted;
}

extern "C" void muse_chat_turn_cancel(void)
{
#if CONFIG_MUSE_DICTATION_FIELD
    dict_release();   /* a cancelled dictation's lines on their way can't finish its transcript */
#endif
    uint32_t gen = s_gen.load();
    ++s_gen;
    post(CMD_CANCEL, gen);
    drain_out();
}

extern "C" void muse_chat_set_resting(bool resting)
{
    if (s_resting.exchange(resting) && !resting) {
        post(CMD_WAKE, 0);
    }
}

#if CONFIG_MUSE_REALTIME_VOICE
/* ---- For the realtime call (muse_voice_call_priv.h), on this task ---- */

/* The call sizes its reply-buffer headroom by the largest frame body. */
static_assert(SCRATCH <= MUSE_SESSION_FRAME_MAX, "inbound frames outgrew the call's reply headroom");

extern "C" int64_t muse_session_call_open(bool media, const char *path, const char *content_type, const char *body,
                                          bool end_body)
{
    if (!s_connected) {
        return 0;
    }
    return open_stream(media ? K_CALL : K_END_CALL, "POST", path, content_type,
                       media ? "application/x-ndjson" : "application/json", body, end_body);
}

extern "C" bool muse_session_call_send(int64_t id, const uint8_t *data, size_t len, bool end_body)
{
    if (!s_connected) {
        return false;
    }
    if (!find_stream(id)) {
        return true;   /* the stream already ended: nothing to send it */
    }
    return send_body(id, data, len, end_body);
}

extern "C" void muse_session_call_reset(int64_t id)
{
    send_reset(id);
}

extern "C" bool muse_session_call_connect(void)
{
#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
    if (s_cr.unreachable) {
        s_cr.unreachable = false;   /* (muse_session_call_register() just tried for this start) */
        return false;
    }
#endif
    return ensure_connected();
}

extern "C" void muse_session_call_wake(void)
{
    if (s_cmds) {
        cmd_t cmd{ CMD_WAKE, 0, nullptr };
        xQueueSend(s_cmds, &cmd, 0);   /* never waits: a full queue wakes the session anyway */
    }
}

#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER
extern "C" bool muse_session_call_register(uint32_t gen)
{
    const muse_call_register_platform_t *p = muse_call_register_platform();
    if (!p || !p->message || muse_settings_device_token_len()) {
        return false;   /* (a Muse token of the person's own: not Link's account, so not its device) */
    }
    if (s_cr.gen != gen) {
        s_cr.gen = gen;
        s_cr.asked = false;
        s_cr.wait_from = 0;
        if (s_cr.st == MUSE_CR_OWNS || s_cr.st == MUSE_CR_SENT) {
            /* A call that replaced one: its connection is checked now, so placing the call doesn't replace it */
            if (!ensure_connected()) {
                s_cr.unreachable = true;   /* (begin_call() says so, without connecting again) */
                return false;
            }
            if (s_cr.st == MUSE_CR_OWNS || s_cr.st == MUSE_CR_SENT) {
                /* still registered here, or the answer on its way (waited for from now) */
                s_cr.asked = true;
                s_cr.wait_from = s_cr.st == MUSE_CR_SENT ? now_us() : 0;
            }
        }
    }
    if (!s_cr.asked && s_cr.st == MUSE_CR_HANDING_BACK) {
        /* Link still taking the last call's commands back: this call takes them at once, on the same stream, and
         * Link isn't asked again (the ask out is still watched) */
        s_cr.st = MUSE_CR_NONE;
        s_cr.linger_until = 0;
        muse_cr_handback_last(&s_cr.hb);
    }
    /* Link registering after this call did (the last call's hand-back answered late, or a reconnect): it registers
     * again before it's placed. A hand-back already answered is done with before this call registers. */
    cr_handback_poll();
    cr_follow_link(p);
    if (s_cr.drop) {
        s_cr.drop = false;
        drop_connection("call control send failed");   /* (the start registers again on the next connection) */
    }
    bool late = s_cr.wait_from && now_us() - s_cr.wait_from > MUSE_CR_REGISTER_WAIT_US;
    if (!s_cr.asked && !late) {
        if (!ensure_connected()) {
            s_cr.unreachable = true;   /* (begin_call() says so, without connecting again) */
            return false;
        }
        if (s_cr.wait_from && now_us() - s_cr.wait_from > MUSE_CR_REGISTER_WAIT_US) {
            return false;   /* reconnected after the wait: placed on this connection as it is */
        }
        s_cr.asked = true;
        if (!cr_register(false)) {
            if (s_cr.drop && !s_cr.wait_from) {
                s_cr.wait_from = now_us();   /* (a send that failed: the retry is bounded too) */
            }
            return s_cr.drop;   /* none sent: placed; a send that failed: again on the next connection */
        }
        muse_cr_handback_last(&s_cr.hb);   /* (one for a lost connection: this call takes the node instead) */
    }
    return !muse_cr_settled(s_cr.st, s_cr.wait_from, now_us());
}
#endif
#endif

extern "C" void muse_chat_text_turn(char *text)
{
    cmd_t cmd{ CMD_TEXT, 0, text };
    if (!s_cmds || !muse_chat_configured()) {
        muse_chat_console("error", "MUSE NOT SET UP", nullptr);
        free(text);
    } else if (xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
        muse_chat_console("error", "BUSY", nullptr);
        free(text);
    }
}

#if CONFIG_MUSE_BOARD_WXM_WG1200
extern "C" void muse_chat_ui_text_turn(char *text)
{
    cmd_t cmd{ CMD_UI_TEXT, 0, text };
    if (!s_cmds || !muse_chat_configured()) {
        muse_chat_console("error", "MUSE NOT SET UP", nullptr);
        muse_state_set_asleep(false);
        muse_state_set_mode(MUSE_MODE_ERROR);
        muse_state_set_caption("MUSE NOT SET UP");
        free(text);
    } else if (xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
        muse_chat_console("error", "BUSY", nullptr);
        free(text);
    }
}
#endif

extern "C" void muse_chat_text_cancel(void)
{
    post(CMD_TEXT_CANCEL, 0);
}

#if CONFIG_MUSE_PHOTO_NOTES
extern "C" uint32_t muse_chat_note_id(void)
{
    return s_gen.load();   /* muse_chat_turn_begin() moved it for the note */
}

extern "C" bool muse_chat_attach_jpeg(char *jpeg_base64, size_t len, uint32_t note)
{
    if (!s_cmds || len > MUSE_CHAT_PHOTO_MAX || !muse_chat_is_jpeg_base64(jpeg_base64, len)) {
        free(jpeg_base64);
        return false;
    }
    cmd_t cmd{ CMD_PHOTO, note, jpeg_base64, len };
    if (xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
        free(jpeg_base64);
        return false;
    }
    return true;
}
#endif

extern "C" bool muse_chat_incoming(void)
{
    s_incoming_used = true;
    if (muse_options_pending()) {
        uint32_t gen = ++s_gen;
        drain_out();
        post(CMD_OPTION, gen);
        return true;
    }
    if (!s_incoming.exchange(false)) {
        return false;
    }
    /* A turn of its own, numbered here like a press's, so a press that follows replaces it. */
    uint32_t gen = ++s_gen;
    drain_out();
    post(CMD_INCOMING, gen);
    return true;
}

extern "C" bool muse_chat_reply_waiting(void)
{
    return muse_options_pending() || s_incoming.load();
}

extern "C" muse_chat_ev_t muse_chat_turn_event(char *text, size_t cap)
{
    ev_t ev;
    while (xQueueReceive(s_events, &ev, 0) == pdTRUE) {
        if (ev.gen == s_gen.load()) {
            strlcpy(text, ev.text, cap);
#if CONFIG_MUSE_RESEND_NOTES
            if (ev.type == MUSE_CHAT_EV_ERROR) {
                s_last_fail = ev.fail;
            }
#endif
            return ev.type;
        }
    }
    return MUSE_CHAT_EV_NONE;
}

/* Both caption paging and the rim follow the message at the playback cursor. */
static int reply_message_at(size_t played)
{
    /* The one that started last by then: a message paced again (given text after another started) comes after it. */
    int message = -1;
    for (int i = 0; i < s_turn.nmsgs; i++) {
        const msg_t &m = s_turn.msgs[i];
        if (m.tts >= TTS_ACTIVE && m.len && m.pcm_start <= played &&
            (message < 0 || m.pcm_start >= s_turn.msgs[message].pcm_start)) {
            message = i;
        }
    }
    return message;
}

static uint32_t reply_frames(const msg_t &m, size_t caption_len)
{
    return m.pcm_frames ? m.pcm_frames : (uint32_t)((uint64_t)caption_len * MIC_RATE / SPEECH_CHARS_PER_S);
}

extern "C" float muse_turn_progress(size_t played, int *message)
{
    int i = reply_message_at(played);
    if (message) *message = i;
    if (i < 0) return 0;
    const msg_t &m = s_turn.msgs[i];
    size_t len = s_turn.texts ? CAPTION_LEN(s_turn.texts + i * TEXT_MAX) : m.len;
    uint32_t frames = reply_frames(m, len);
    if (!frames) return 0;
    size_t elapsed = played - m.pcm_start;
    bool complete = m.tts == TTS_FINISHED && m.pcm_end && played >= m.pcm_end;
    if (complete) return 1;
    float fraction = (float)elapsed / frames;
    return fraction < 0.99f ? fraction : 0.99f;
}

extern "C" bool muse_chat_turn_caption(size_t played, char *out, size_t cap)
{
    if (!s_turn.texts) return false;
    int i = reply_message_at(played);
    const msg_t *m = i >= 0 ? &s_turn.msgs[i] : nullptr;
    const char *text = i >= 0 ? s_turn.texts + i * TEXT_MAX : nullptr;
    if (!m) {
        /* Nothing said yet: the reply's opening page, to read while the speech is on its way. */
        for (int i = 0; i < s_turn.nmsgs && s_turn.texts; i++) {
            if (s_turn.msgs[i].len) {
                return muse_chat_caption_at(s_turn.texts + i * TEXT_MAX, 0, out, cap);
            }
        }
        if (s_turn.taken_back && cap) {
            out[0] = '\0';   /* the reply shown was taken back: nothing in its place */
            return true;
        }
        return false;
    }
    size_t len = CAPTION_LEN(text);
    uint32_t frames = reply_frames(*m, len);
    size_t at = frames ? (size_t)((uint64_t)(played - m->pcm_start) * len / frames) : 0;
    if (at >= len) {
        at = len ? len - 1 : 0;
    }

    return muse_chat_caption_at(text, at, out, cap);
}

extern "C" size_t muse_chat_turn_read(int16_t *pcm, size_t frames, int wait_ms)
{
    return xStreamBufferReceive(s_out, pcm, frames * sizeof(int16_t), pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

/* An ID3v2 tag at p: its whole size (header, body and a v2.4 footer), else 0. */
static size_t id3v2_size(const uint8_t *p, size_t len)
{
    if (len < 10 || memcmp(p, "ID3", 3) || p[3] < 2 || p[3] > 4 || p[4] || ((p[6] | p[7] | p[8] | p[9]) & 0x80)) {
        return 0;
    }
    size_t n = 10 + ((size_t)p[6] << 21 | (size_t)p[7] << 14 | (size_t)p[8] << 7 | p[9]) +
               (p[3] == 4 && (p[5] & 0x10) ? 10 : 0);
    return n < len ? n : len;
}

/* Where the next ID3v2 tag at or after from starts, else len. */
static size_t id3v2_next(const uint8_t *p, size_t from, size_t len)
{
    for (const uint8_t *q = p + from; q < p + len;) {
        q = (const uint8_t *)memchr(q, 'I', p + len - q);
        if (!q) {
            break;
        }
        if (id3v2_size(q, p + len - q)) {
            return q - p;
        }
        q++;
    }
    return len;
}

/* Decodes an MP3 in memory to MIC_RATE mono, at most cap samples, resampled as
 * a reply is; 8 kHz frames are skipped. *truncated: samples were left out, past
 * cap or past MP3_DECODE_JUNK_MAX (or _TOTAL) without a frame. *pcm_out NULL:
 * out of memory. Otherwise the caller frees it, and 0 samples means it isn't MP3. */
static size_t mp3_decode_buf(const uint8_t *mp3_start, size_t len, size_t cap, int16_t **pcm_out, bool *truncated,
                             int64_t deadline_us = 0)
{
    *pcm_out = nullptr;
    *truncated = false;
    if (cap > SIZE_MAX / sizeof(int16_t)) {
        return 0;   /* more samples than memory holds: its size would wrap */
    }
    if (len >= 128 && !memcmp(mp3_start + len - 128, "TAG", 3)) {
        len -= 128;   /* an ID3v1 tag at the end: not audio, and it hides the last frame's end */
    }
    mp3dec_t *dec = (mp3dec_t *)psram_alloc(sizeof(mp3dec_t));
    int16_t *pcm = (int16_t *)psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
    /* One frame resampled: never more than a stereo frame's count, and resample()'s 2. */
    int16_t *frame = (int16_t *)psram_alloc((MINIMP3_MAX_SAMPLES_PER_FRAME + 2) * sizeof(int16_t));
    int16_t *out = (int16_t *)psram_alloc((cap ? cap : 1) * sizeof(int16_t));
    if (!dec || !pcm || !frame || !out) {
        free(dec);
        free(pcm);
        free(frame);
        free(out);
        return 0;
    }
    mp3dec_init(dec);
    resampler_t rs;
    int rate = 0, frames = 0, skipped = 0;
    size_t off = 0, n = 0, gap = 0, junk = 0;
    /* The next tag: the search stops at it, so a frame just before it is taken as filling what's left (minimp3
     * takes one only if a header or the end follows), and the tag is skipped by its size, not searched. */
    size_t tag_at = id3v2_next(mp3_start, 0, len);
    int64_t t0 = now_us(), slice = t0;
    /* Bytes that produced no samples, searched or in a frame: past either limit the rest isn't searched. */
    auto no_samples = [&](size_t bytes) {
        gap += bytes;
        junk += bytes;
        return (*truncated = gap > MP3_DECODE_JUNK_MAX || junk > MP3_DECODE_JUNK_TOTAL);
    };
    while (off < len && !*truncated) {
        int64_t now = now_us();
        if (deadline_us && now >= deadline_us) {
            *truncated = true;
            break;
        }
        /* Without this a long file holds core 0 from the idle task and everything below this priority. */
        if (now - slice >= MP3_DECODE_SLICE_US) {
            vTaskDelay(1);
            slice = now_us();
        }
        if (off == tag_at) {
            off += id3v2_size(mp3_start + off, len - off);
            tag_at = id3v2_next(mp3_start, off, len);
            continue;
        }
        size_t limit = tag_at;
        int window = limit - off < MP3_DECODE_WINDOW ? (int)(limit - off) : MP3_DECODE_WINDOW;
        mp3dec_frame_info_t info;
        /* The header alone first: 8 kHz (MPEG-2.5) frames are skipped, never decoded (sound.play asks
         * for 11 kHz or more). */
        int found = mp3dec_decode_frame(dec, mp3_start + off, window, nullptr, &info);
        if (!info.frame_bytes) {
            break;
        }
        size_t step = info.frame_bytes;
        if (!found && step == (size_t)window && window == MP3_DECODE_WINDOW && off + window < limit) {
            step = window - MP3_DECODE_BACKUP;
        }
        size_t searched = found ? (size_t)info.frame_offset : step;
        if (no_samples(searched)) {
            break;
        }
        off += searched;   /* what's before the frame is searched once */
        if (!found) {
            continue;
        }
        if (info.hz == 8000) {
            skipped++;
            size_t bytes = info.frame_bytes - info.frame_offset;
            off += bytes;
            if (no_samples(bytes)) {
                break;
            }
            continue;
        }
        window = limit - off < MP3_DECODE_WINDOW ? (int)(limit - off) : MP3_DECODE_WINDOW;
        int samples = mp3dec_decode_frame(dec, mp3_start + off, window, pcm, &info);
        if (!info.frame_bytes) {
            break;
        }
        off += info.frame_bytes;
        if (!samples) {   /* a frame minimp3 refuses, an MP2 one included */
            if (no_samples(info.frame_bytes)) {
                break;
            }
            continue;
        }
        gap = 0;
        frames++;
        if (info.channels == 2) {
            for (int k = 0; k < samples; k++) {
                pcm[k] = (pcm[2 * k] + pcm[2 * k + 1]) / 2;
            }
        }
        if (rate != info.hz) {
            rate = info.hz;
            resampler_init(&rs, info.hz, MIC_RATE);
        }
        size_t got = resample(&rs, pcm, samples, frame);
        if (got > cap - n) {
            got = cap - n;
            *truncated = true;
        }
        memcpy(out + n, frame, got * sizeof(int16_t));
        n += got;
    }
    ESP_LOGI(TAG, "mp3 decode: %u bytes, %d frames at %d Hz (%d at 8 kHz skipped) -> %u samples (%.2f s%s) in %lld ms",
             (unsigned)len, frames, rate, skipped, (unsigned)n, n / (double)MIC_RATE, *truncated ? ", cut" : "",
             (now_us() - t0) / 1000);
    free(dec);
    free(pcm);
    free(frame);
    if (n && n < cap) {
        int16_t *fit = (int16_t *)heap_caps_realloc(out, n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (fit) {
            out = fit;
        }
    }
    *pcm_out = out;
    return n;
}

struct decode_t {
    TaskHandle_t caller;
    const uint8_t *mp3;
    size_t len, cap;
    int16_t *pcm;
    size_t n;
    bool truncated;
    int64_t deadline_us;
};

/* minimp3 wants ~16 KB of stack, more than its callers have: a task of its
 * own, its stack in PSRAM, below the network's priority. */
extern "C" size_t muse_chat_mp3_decode(const uint8_t *mp3, size_t len, size_t max_frames, int16_t **pcm_out,
                                       bool *truncated, int64_t deadline_us)
{
    decode_t d = { xTaskGetCurrentTaskHandle(), mp3, len, max_frames, nullptr, 0, false, deadline_us };
    *pcm_out = nullptr;
    if (truncated) {
        *truncated = false;
    }
    auto body = [](void *arg) {
        auto *d = (decode_t *)arg;
        d->n = mp3_decode_buf(d->mp3, d->len, d->cap, &d->pcm, &d->truncated, d->deadline_us);
        xTaskNotifyGive(d->caller);
        vTaskSuspend(NULL);   /* the caller deletes it, which frees the PSRAM stack */
    };
    TaskHandle_t task;
    if (xTaskCreatePinnedToCoreWithCaps(body, "mp3_decode", 32 * 1024, &d, MP3_DECODE_PRIORITY, &task, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return 0;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    vTaskDeleteWithCaps(task);
    *pcm_out = d.pcm;
    if (truncated) {
        *truncated = d.truncated;
    }
    return d.n;
}

/* Bench test: decodes the embedded test_reply.mp3 exactly as a reply is decoded. */
extern "C" size_t muse_chat_mp3_selftest(int16_t **pcm_out)
{
    extern const uint8_t mp3_start[] asm("_binary_test_reply_mp3_start");
    extern const uint8_t mp3_end[] asm("_binary_test_reply_mp3_end");
    return muse_chat_mp3_decode(mp3_start, (size_t)(mp3_end - mp3_start), MIC_RATE * 10, pcm_out, nullptr, 0);
}
