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
 * The reply's playback task: decodes the client's stream (mg_play, filled by
 * the protocol core from BLE writes) to the speaker. It pops about 10 ms of
 * whole frames at a time under mg_lock, decodes outside it and writes 10 ms
 * chunks; aitoy_audio_speaker_write blocks at the speaker's pace, which
 * paces the loop. Silence while prebuffering, concealment for a gap, the
 * drift trim and gap repay, the barge-in pause at a talk press's
 * touch-down (the speaker cleared at once and its samples kept for a tap's
 * resume), flushes (the decoder starts over), and the stream's end played
 * out before stop_streaming. The ESP32 player's loop (mg_ble.c) on this
 * board's speaker.
 */
#include <stdlib.h>
#include <string.h>

#include <os/mem.h>
#include <os/os.h>
#include <components/log.h>

#include "mg_ble_priv.h"
#include "mg_bk.h"
#include "mg_play.h"
#include "mg_proto.h"

#include "aitoy_audio_priv.h"
#include "aitoy_voice.h"

mg_play_t *mg_play_get(void);   /* muse_gadget's player state (mg_bk_ble.c) */

#define TAG "mg.play"
#define PLAY_CHUNK (MG_PLAY_OUT_RATE / 100)        /* 10 ms */
#define PLAY_TAIL_CHUNKS 5                         /* silence after a stream: the queue and DMA hold nothing stale */
#define PLAY_FLUSH_FADE (MG_PLAY_OUT_RATE / 200)   /* a flush fades the FIFO's first 5 ms out */
#define PLAYER_PRIO 3
#define PLAYER_STACK 6144

static beken_semaphore_t s_kick;
static beken_thread_t s_task;
static volatile bool s_playing;
static volatile bool s_parked;   /* waiting between streams, or holding one: no write under way or coming */

void aitoy_player_kick(void)
{
    if (s_kick) {
        rtos_set_semaphore(&s_kick);
    }
}

bool aitoy_player_playing(void)
{
    return s_playing;
}

bool aitoy_player_quiet(void)
{
    return !s_task || s_parked;
}

static void speaker(const int16_t *pcm, size_t n)
{
    if (!aitoy_audio_speaker_write(pcm, n)) {
        rtos_delay_milliseconds((uint32_t)(n * 1000 / MG_PLAY_OUT_RATE));   /* the path is down: keep the pace */
    }
}

static const char *codec_name(uint8_t c)
{
    return c == mg_data_type_audio_sbc ? "SBC" : c == mg_data_type_audio_lc3 ? "LC3" : c == mg_data_type_audio_pcm ? "PCM" : "?";
}

static void log_stream(const char *how, const mg_play_params_t *pp, const mg_play_stats_t *st, const mg_dec_t *d,
                       const mg_level_t *spk)
{
    char text[400];
    mg_play_format_stats(text, sizeof(text), how, pp, st, d, spk);
    for (char *line = text; line;) {
        char *nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        BK_LOGI(TAG, "%s\r\n", line);
        line = nl ? nl + 1 : NULL;
    }
}

static void play_tick(bool end, const mg_play_stats_t *st, uint32_t buffered_us, uint16_t queued_ms,
                      const mg_trim_t *trim, uint32_t *prev_underruns, uint64_t *tick_t)
{
    uint64_t now = aitoy_audio_now_us();
    char line[192];
    int n = mg_play_format_tick(line, sizeof(line), end, st, *prev_underruns, (uint32_t)((now - *tick_t) / 1000),
                                buffered_us, queued_ms, (uint32_t)rtos_get_free_heap_size(),
                                (uint32_t)rtos_get_minimum_free_heap_size());
    if (end && n > 0 && (size_t)n < sizeof(line)) {
        mg_play_format_trimmed(line + n, sizeof(line) - (size_t)n, trim->dropped, trim->repeated, trim->repaid);
    }
    BK_LOGI(TAG, "%s\r\n", line);
    *prev_underruns = st->underruns;
    *tick_t = now;
}

static void player(void *arg)
{
    (void)arg;
    static const int16_t silence[PLAY_CHUNK];
    static int16_t fifo[MG_PLAY_MAX_OUT + PLAY_CHUNK];
    static uint8_t frames[MG_PLAY_MAX_POP];
    static int16_t rewind[MG_REWIND_MAX];
    static mg_trim_t trim;
    mg_dec_t *dec = NULL;
    size_t nfifo = 0, nrewind = 0;
    uint32_t stream = 0, flush_seen = 0, gap_seen = 0, idle_seen = 0, tick_underruns = 0;
    uint64_t tick_t = 0;
    bool was_barge = false;
    uint32_t level_tick = 0;
    mg_play_params_t pp = { 0 };
    mg_play_stats_t st = { 0 };
    mg_level_t spk = { 0 };
    mg_trim_reset(&trim);
    for (;;) {
        s_parked = false;
        mg_lock();
        mg_play_t *pl = mg_play_get();
        mg_proto_t *pr = mg_proto_get();
        mg_play_state_t state = pl->state;
        bool fresh = state != MG_PLAY_IDLE && (!dec || pl->stream != stream);
        bool live = state == MG_PLAY_PREBUFFER || state == MG_PLAY_PLAYING || state == MG_PLAY_DRAINING;
        /* A turn, the device's own sound, or a talk press's touch-down holds the reply: nothing popped, nothing lost. */
        bool held = mg_proto_play_held(pr) && live;
        bool barge = held && mg_proto_barge_held(pr);   /* a turn's claim ends the pause */
        uint32_t kept_us = pl->buffered_us + pl->pending_us;
        size_t n = 0;
        if (!fresh && !held && live) {
            n = mg_play_pop(pl, frames, sizeof(frames), MG_PLAY_CHUNK_US);
        }
        bool conceal = !fresh && !held && !n && mg_play_concealing(pl);
        uint32_t new_stream = pl->stream, new_flush = pl->flush_seq, flush_seq = flush_seen, flush_us = 0;
        mg_play_params_t new_pp = pl->params;
        uint32_t buffered = 0, held_us = 0, live_us = 0, live_allow = 0, out_us = pl->out_us;
        uint16_t queued = 0;
        bool trim_playing = false;
        if (!fresh && state != MG_PLAY_IDLE) {
            st = pl->st;
            buffered = pl->buffered_us;
            queued = mg_play_queued_ms(pl);
            held_us = pl->buffered_us + pl->pending_us;
            live_us = pl->live_us;
            live_allow = pl->live_allow_us;
            flush_seq = pl->flush_seq;
            flush_us = pl->flush_us;
            trim_playing = !held && pl->state == MG_PLAY_PLAYING && !pl->starving;
        }
        mg_unlock();

        if (dec && (fresh || state == MG_PLAY_IDLE)) {
            /* Dropped, or replaced by a new stream. */
            play_tick(true, &st, buffered, queued, &trim, &tick_underruns, &tick_t);
            log_stream("drop", &pp, &st, dec, &spk);
            mg_dec_close(dec);
            free(dec);
            dec = NULL;
            nfifo = nrewind = 0;   /* a dropped reply's: never played */
            for (int i = 0; i < PLAY_TAIL_CHUNKS; i++) {
                speaker(silence, PLAY_CHUNK);
            }
        }
        if (state == MG_PLAY_IDLE) {
            s_playing = false;
            mg_lock();
            mg_play_release(mg_play_get());
            mg_unlock();
            aitoy_audio_speaker_rest();   /* between streams: nothing to write, no underrun */
            s_parked = true;
            rtos_get_semaphore(&s_kick, BEKEN_WAIT_FOREVER);
            continue;
        }
        if (barge != was_barge && !fresh && dec) {
            was_barge = barge;
            if (barge) {
                /* Quiet at once, not after what the speaker holds; those samples come back for a tap's resume. */
                size_t got = aitoy_audio_speaker_clear(rewind + nrewind, MG_REWIND_MAX - nrewind);
                nrewind += got;
                BK_LOGI(TAG, "paused at the talk press (%u ms kept, %u ms back from the speaker)\r\n",
                        (unsigned)(kept_us / 1000), (unsigned)(got * 1000 / MG_PLAY_OUT_RATE));
            } else if (!held) {
                BK_LOGI(TAG, "resumed after the talk press (a tap)\r\n");
            }
        }
        if (held && !fresh) {
            aitoy_audio_speaker_rest();
            s_parked = true;
            rtos_get_semaphore(&s_kick, 20);
            continue;
        }
        if (fresh) {
            stream = new_stream;
            pp = new_pp;
            memset(&st, 0, sizeof(st));
            memset(&spk, 0, sizeof(spk));
            mg_trim_reset(&trim);
            flush_seen = new_flush;
            gap_seen = idle_seen = 0;
            was_barge = false;
            dec = malloc(sizeof(*dec));
            if (!dec || !mg_dec_open(dec, &pp)) {
                BK_LOGW(TAG, "no memory to decode the stream\r\n");
                if (dec) {
                    mg_dec_close(dec);
                }
                free(dec);
                dec = NULL;
                mg_lock();
                mg_play_t *p2 = mg_play_get();
                if (p2->stream == stream && mg_play_active(p2)) {
                    mg_play_stop(p2, false);
                    p2->state = MG_PLAY_DONE;
                    mg_proto_stream_finished(mg_proto_get());
                }
                mg_unlock();
                continue;
            }
            s_playing = true;
            BK_LOGI(TAG, "stream start: %s %u Hz%s%s\r\n", codec_name(pp.codec), (unsigned)pp.rate,
                    pp.rate != MG_PLAY_OUT_RATE ? ", resampled to 16 kHz" : "",
                    aitoy_audio_volume() ? "" : ", speaker off");
            tick_t = aitoy_audio_now_us();
            tick_underruns = 0;
            continue;
        }
        if (state == MG_PLAY_DONE) {
            /* Played out (keep), or given up starved: what the touch-down took back goes first (unless flushed). */
            if (nrewind && flush_seq == flush_seen) {
                mg_play_ramp_in(rewind, nrewind, MG_REWIND_RAMP);
                speaker(rewind, nrewind);
            }
            nrewind = 0;
            if (nfifo) {
                size_t padded = (nfifo + PLAY_CHUNK - 1) / PLAY_CHUNK * PLAY_CHUNK;
                memset(fifo + nfifo, 0, (padded - nfifo) * sizeof(int16_t));
                mg_level_add(&spk, fifo, nfifo, aitoy_audio_volume() == 0);
                speaker(fifo, padded);
                nfifo = 0;
            }
            for (int i = 0; i < PLAY_TAIL_CHUNKS; i++) {
                speaker(silence, PLAY_CHUNK);
            }
            aitoy_audio_speaker_rest();
            mg_lock();
            bool keep = mg_play_get()->done_keep;
            mg_proto_stream_finished(mg_proto_get());
            mg_unlock();
            play_tick(true, &st, 0, 0, &trim, &tick_underruns, &tick_t);
            log_stream(keep ? "keep" : "starved", &pp, &st, dec, &spk);
            mg_dec_close(dec);
            free(dec);
            dec = NULL;
            s_playing = false;
            continue;
        }
        if (aitoy_audio_now_us() - tick_t >= 1000000) {
            play_tick(false, &st, buffered, queued, &trim, &tick_underruns, &tick_t);
        }
        if (flush_seq != flush_seen) {
            /* a flush: the FIFO's first 5 ms fade out, the rest goes, the decoder starts over */
            flush_seen = flush_seq;
            if (nrewind) {
                nrewind = 0;   /* the touch-down already silenced the speaker: none of it plays */
                nfifo = 0;
            }
            size_t fade = nfifo < PLAY_FLUSH_FADE ? nfifo : PLAY_FLUSH_FADE;
            for (size_t i = 0; i < fade; i++) {
                fifo[i] = (int16_t)((int32_t)fifo[i] * (int32_t)(fade - i) / (int32_t)(fade + 1));
            }
            nfifo = fade;
            if (!mg_dec_flush(dec)) {
                BK_LOGW(TAG, "flush: the decoder didn't restart\r\n");
            }
            BK_LOGI(TAG, "flush (%u ms discarded)\r\n", (unsigned)(flush_us / 1000));
            mg_trim_forgive(&trim);
        }
        if (nrewind) {
            /* A tap resumed the reply: first what the touch-down took back, ramped in, then the FIFO and the ring. */
            mg_play_ramp_in(rewind, nrewind, MG_REWIND_RAMP);
            aitoy_audio_note_audio();
            speaker(rewind, nrewind);
            nrewind = 0;
        }
        if (st.idle_gaps != idle_seen) {
            idle_seen = st.idle_gaps;
            mg_trim_forgive(&trim);   /* a reply boundary: the next reply starts on time */
        }
        if (st.gap_us != gap_seen) {
            mg_trim_owe(&trim, st.gap_us - gap_seen);   /* an underrun, concealed: played back up */
            gap_seen = st.gap_us;
        }
        trim.live_cap_us = live_us ? (int32_t)(live_us + live_allow - (out_us == MG_PLAY_DEPTH_UNKNOWN ? 0 : out_us)) : 0;
        trim.live_allow_us = live_us ? (int32_t)live_allow : 0;
        trim.repay_room = held_us >= MG_PLAY_REPAY_ROOM_US;
        mg_trim_event_t tev = mg_trim_update(&trim, (int64_t)aitoy_audio_now_us(), held_us, trim_playing);
        if (tev != MG_TRIM_NONE) {
            char tl[48];
            mg_trim_format(tl, sizeof(tl), tev, &trim, out_us);
            BK_LOGI(TAG, "%s\r\n", tl);
        }
        if (n) {
            size_t got = mg_dec_run(dec, frames, n, fifo + nfifo, MG_PLAY_MAX_OUT + PLAY_CHUNK - nfifo);
            nfifo += mg_trim_run(&trim, fifo + nfifo, got, MG_PLAY_MAX_OUT + PLAY_CHUNK - nfifo);
            trim.repaid_now = false;
        } else if (conceal) {
            nfifo += mg_dec_conceal(dec, fifo + nfifo, MG_PLAY_MAX_OUT + PLAY_CHUNK - nfifo, MG_PLAY_CHUNK_US);
        }
        if (nfifo >= PLAY_CHUNK) {
            size_t whole = nfifo / PLAY_CHUNK * PLAY_CHUNK;
            if (n) {
                aitoy_audio_note_audio();   /* reply audio, not concealment: audible */
                if (++level_tick % 5 == 0 && !aitoy_voice_mic_on()) {
                    mg_bk_ui_level(aitoy_audio_speaker_meter());   /* the eyes, 20 Hz while it speaks */
                }
            }
            mg_level_add(&spk, fifo, whole, aitoy_audio_volume() == 0);
            speaker(fifo, whole);
            memmove(fifo, fifo + whole, (nfifo - whole) * sizeof(int16_t));
            nfifo -= whole;
            mg_lock();
            mg_play_t *p2 = mg_play_get();
            if (p2->stream == stream && p2->flush_seq == flush_seq) {
                mg_play_set_pending(p2, (uint32_t)(nfifo * 1000000u / MG_PLAY_OUT_RATE));
            }
            mg_unlock();
        } else if (!n) {
            speaker(silence, PLAY_CHUNK);   /* prebuffering, or an open stream with nothing to play */
        }
    }
}

int aitoy_player_start(void)
{
    if (s_task) {
        return 0;
    }
    if (!mg_active()) {
        return -3;   /* no protocol layer (BLE didn't start): nothing to play */
    }
    if (rtos_init_semaphore(&s_kick, 1) != BK_OK) {
        return -1;
    }
    mg_lock();
    mg_play_get()->out_us = AITOY_AUDIO_OUT_US;   /* the speaker path after a write returns (queue + DMA) */
    mg_unlock();
    if (rtos_create_thread(&s_task, PLAYER_PRIO, "mg_play", player, PLAYER_STACK, NULL) != BK_OK) {
        s_task = NULL;
        return -2;
    }
    return 0;
}
