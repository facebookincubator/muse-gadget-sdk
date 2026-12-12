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
 * The audio console words (aud ...), on the UART shell and the Nordic UART line console (docs/audio.md).
 * Every build: status, volume, mic gain and the AEC mode. Bench builds (CONFIG_MG_AUTOMATION) also take the
 * mic's tuning knobs, a speaker tone, and the words that press the talk key, feed a stored clip or run the
 * silent self-test.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <os/mem.h>
#include <os/os.h>
#include <components/log.h>
#include "bk_cli.h"

#include "mg_bk.h"
#include "mg_voice.h"

#include "aitoy_audio_priv.h"
#include "aitoy_dsp.h"
#include "aitoy_voice.h"

#define TAG "aud"
#define OUT(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define RATE AITOY_AUDIO_RATE
#define FRAME AITOY_AUDIO_FRAME
#if CONFIG_MG_AUTOMATION
#define BENCH 1
#else
#define BENCH 0
#endif

static void cmd_status(void)
{
    aitoy_audio_stats_t st;
    aitoy_audio_get_stats(&st);
    static const char *const aec[] = { "off", "on", "auto" };
    OUT("audio %s: volume %u (dac 0x%02x/ana 0x%02x), amp %s (on %u, off %u)\n", aitoy_audio_running() ? "up" : "down",
        (unsigned)st.volume, (unsigned)st.dac_dig, (unsigned)st.dac_ana, st.amp_on ? "on" : "off", (unsigned)st.amp_ons,
        (unsigned)st.amp_offs);
    OUT("mic: MIC1 %s, analog 0x%x, digital %+d dB (level %u), DC blocker %s\n",
        st.mic_single ? "single-ended" : "differential", (unsigned)st.mic_ana, st.mic_gain_db, (unsigned)st.mic_level,
        st.dc_on ? "on" : "off");
    OUT("mic: %u frames, overruns %u, flash gaps %u, meter %u\n", (unsigned)st.mic_frames, (unsigned)st.mic_overruns,
        (unsigned)st.mic_gaps, (unsigned)st.mic_meter);
    OUT("speaker: %u frames, underruns %u (%u ms), queued %u us, meter %u\n", (unsigned)st.spk_frames,
        (unsigned)st.spk_underruns, (unsigned)st.spk_dry_ms, (unsigned)st.queued_us, (unsigned)st.spk_level);
    OUT("aec %s (%s): %u switches, %u frames, %u us avg, %u us max per frame\n", aec[aitoy_audio_aec_mode()],
        st.aec_on ? "running" : "idle", (unsigned)st.aec_changes, (unsigned)st.aec_frames, (unsigned)st.aec_us_avg,
        (unsigned)st.aec_us_max);
    aitoy_voice_print_status();
}

#if CONFIG_MG_AUTOMATION
static int arg_int(int argc, char **argv, int i, int def)
{
    return argc > i ? atoi(argv[i]) : def;
}

/* The speaker for a bench sound, refused while a reply plays: the device's own sound claims it (a reply that starts
 * meanwhile ends, a new one is refused as busy), then the player's last write has to retire.
 * Every true is released with speaker_release. */
static bool speaker_claim(const char *what)
{
    if (aitoy_player_playing()) {
        OUT("%s: a reply is playing\n", what);   /* two writers would interleave on the speaker */
        return false;
    }
    mg_voice_claim(true);
    for (int i = 0; i < 50 && !aitoy_player_quiet(); i++) {
        rtos_delay_milliseconds(10);
    }
    if (!aitoy_player_quiet()) {
        mg_voice_claim(false);
        OUT("%s: the speaker is busy\n", what);
        return false;
    }
    return true;
}

static void speaker_release(void)
{
    mg_voice_claim(false);
}

/* Plays n samples (silence for pcm NULL) in 10 ms writes. */
static void play(const int16_t *pcm, uint32_t n)
{
    static const int16_t zeros[FRAME];
    for (uint32_t off = 0; off < n; off += FRAME) {
        uint32_t k = n - off < FRAME ? n - off : FRAME;
        aitoy_audio_speaker_write(pcm ? pcm + off : zeros, k);
    }
}

static void play_tone(uint32_t hz, float dbfs, uint32_t ms)
{
    aitoy_tone_t t;
    int16_t f[FRAME];
    uint32_t n = RATE / 1000 * ms;
    aitoy_tone_init(&t, hz, dbfs, n);
    for (uint32_t off = 0; off < n; off += FRAME) {
        aitoy_tone_fill(&t, f, FRAME);
        aitoy_audio_speaker_write(f, FRAME);
    }
}

static void cmd_tone(int argc, char **argv)
{
    int hz = arg_int(argc, argv, 2, 1000), dbfs = arg_int(argc, argv, 3, -20), ms = arg_int(argc, argv, 4, 500);
    int vol = arg_int(argc, argv, 5, 20);
    if (hz < 50 || hz > 7900 || dbfs > 0 || ms <= 0 || ms > 5000 || vol < 0 || vol > 100) {
        OUT("aud tone [hz 50-7900] [peak dBFS <= 0] [ms <= 5000] [volume 0-100]\n");
        return;
    }
    if (!speaker_claim("tone")) {
        return;
    }
    uint8_t keep = aitoy_audio_volume();
    aitoy_audio_set_volume((uint8_t)vol);   /* RAM only, back after */
    play_tone((uint32_t)hz, (float)dbfs, (uint32_t)ms);
    play(NULL, RATE / 10);
    aitoy_audio_speaker_rest();
    speaker_release();
    if (aitoy_audio_volume() == (uint8_t)vol) {
        aitoy_audio_set_volume(keep);   /* unless someone set another meanwhile */
    }
    OUT("tone: %d Hz, %d dBFS peak, %d ms at volume %d\n", hz, dbfs, ms, vol);
}

/* ---- bench: both ADC channels recorded from the raw tap (MIC1, and MIC2: the DAC's own output) ---- */

static struct {
    int16_t *mic, *ref;
    volatile uint32_t n, cap;
} rec;

static void rec_tap(const int16_t *mic, const int16_t *ref, size_t n, void *arg)
{
    (void)arg;
    uint32_t at = rec.n;
    if (at + n > rec.cap) {
        return;
    }
    memcpy(rec.mic + at, mic, n * sizeof(int16_t));
    memcpy(rec.ref + at, ref, n * sizeof(int16_t));
    rec.n = at + (uint32_t)n;
}

static bool rec_begin(uint32_t samples)
{
    rec.mic = psram_malloc(samples * sizeof(int16_t));
    rec.ref = psram_malloc(samples * sizeof(int16_t));
    if (!rec.mic || !rec.ref) {
        OUT("no memory for %u samples\n", (unsigned)samples);
        return false;
    }
    rec.n = 0;
    rec.cap = samples;
    aitoy_audio_set_raw_tap(rec_tap, NULL);
    return true;
}

static void rec_end(void)
{
    aitoy_audio_set_raw_tap(NULL, NULL);
    rtos_delay_milliseconds(20);
    if (rec.mic) {
        psram_free(rec.mic);
    }
    if (rec.ref) {
        psram_free(rec.ref);
    }
    rec.mic = rec.ref = NULL;
}

static void rec_wait(uint32_t samples)
{
    for (int i = 0; i < 1000 && rec.n < samples; i++) {
        rtos_delay_milliseconds(10);
    }
}

/*
 * The silent self-test: the amp stays off while the DAC plays a 1 kHz tone, which MIC2 hears through the echo
 * reference resistors. Checks the DAC, the ADC, their clocks and rate (the tone's frequency), and gives the
 * write-to-capture latency.
 */
static void cmd_selftest(void)
{
    const uint32_t base = RATE / 5, tone = RATE * 6 / 10, total = base + tone + RATE / 5;
    if (!speaker_claim("selftest")) {
        return;
    }
    if (!rec_begin(total + FRAME * 4)) {
        rec_end();
        speaker_release();
        return;
    }
    uint8_t vol = aitoy_audio_volume();
    aitoy_audio_amp_inhibit(true);
    aitoy_audio_set_volume(100);   /* the DAC's loudest level, into the reference only */
    rec_wait(base);
    uint32_t tone_at = rec.n;
    play_tone(1000, -20.0f, tone * 1000 / RATE);
    play(NULL, RATE / 5);
    rec_wait(total);
    speaker_release();
    aitoy_audio_set_volume(vol);
    aitoy_audio_amp_inhibit(false);
    uint32_t n = rec.n;
    aitoy_audio_set_raw_tap(NULL, NULL);

    float ref_floor = aitoy_dbfs(rec.ref + FRAME, base - 2 * FRAME);
    uint32_t onset = 0;
    for (uint32_t off = tone_at; off + FRAME <= n; off += FRAME / 4) {
        if (aitoy_dbfs(rec.ref + off, FRAME / 4) > ref_floor + 20.0f) {
            onset = off;
            break;
        }
    }
    float ref_db = -120.0f, mic_db = -120.0f;
    uint32_t best_hz = 0;
    if (onset) {
        uint32_t a = onset + RATE / 10, len = tone - RATE / 5;
        if (a + len > n) {
            len = n > a ? n - a : 0;
        }
        float best = -200.0f;
        for (uint32_t hz = 900; hz <= 1100; hz += 5) {
            float db = aitoy_tone_dbfs(rec.ref + a, len, hz);
            if (db > best) {
                best = db;
                best_hz = hz;
            }
        }
        ref_db = aitoy_tone_dbfs(rec.ref + a, len, 1000);
        mic_db = aitoy_tone_dbfs(rec.mic + a, len, 1000);
    }
    /* From the first write to the tone on MIC2: the speaker's queue and DMA, the DAC, the ADC and its DMA. */
    int32_t lat_ms = onset ? (int32_t)((onset - tone_at) * 1000 / RATE) : -1;
    bool ok = onset && ref_db > ref_floor + 20.0f && best_hz >= 975 && best_hz <= 1025;
    OUT("selftest %s: reference tone %.1f dB (floor %.1f dBFS), peak at %u Hz, loop latency ~%d ms, mic crosstalk "
        "%.1f dB (amp off)\n",
        ok ? "PASS" : "FAIL", (double)ref_db, (double)ref_floor, (unsigned)best_hz, (int)lat_ms, (double)mic_db);
    rec_end();
}

/* The talk key from the console, through the same queue as the real key's edges. */
static void cmd_key(int argc, char **argv)
{
    if (!strcmp(argv[2], "tap")) {
        /* down and up MS apart (120) in one word: two words would arrive past the 250 ms hold */
        unsigned long ms = argc > 3 ? strtoul(argv[3], NULL, 10) : 120;
        ms = ms < 1 ? 1 : ms > 10000 ? 10000 : ms;
        uint64_t now = aitoy_audio_now_us();
        aitoy_voice_talk_key(true, now > ms * 1000ULL ? now - ms * 1000ULL : 1);
        aitoy_voice_talk_key(false, now);
        OUT("key tap: down and up %lu ms apart (a tap is under %d ms)\n", ms, AITOY_HOLD_MS);
        return;
    }
    bool down = !strcmp(argv[2], "down");
    aitoy_voice_talk_key(down, 0);
    if (down) {
        aitoy_voice_talk_held(0);   /* no hold marks come from the console: its press counts as held from the start */
    }
}

/* The longer words run on their own task, one at a time. */
#define TEST_ARGS 6
#define TEST_ARG_LEN 16
static char s_targ[TEST_ARGS][TEST_ARG_LEN];
static char *s_targv[TEST_ARGS];
static int s_targc;
static volatile bool s_test_busy;

static void test_task(void *arg)
{
    (void)arg;
    const char *w = s_targv[1];
    if (!strcmp(w, "tone")) {
        cmd_tone(s_targc, s_targv);
    } else if (!strcmp(w, "selftest")) {
        cmd_selftest();
    }
    s_test_busy = false;
    rtos_delete_thread(NULL);
}

static void run_test(int argc, char **argv)
{
    if (s_test_busy) {
        OUT("a test is running\n");
        return;
    }
    s_targc = argc < TEST_ARGS ? argc : TEST_ARGS;
    for (int i = 0; i < s_targc; i++) {
        strncpy(s_targ[i], argv[i], TEST_ARG_LEN - 1);
        s_targ[i][TEST_ARG_LEN - 1] = 0;
        s_targv[i] = s_targ[i];
    }
    s_test_busy = true;
    beken_thread_t t;
    if (rtos_create_thread(&t, 6, "aud_test", test_task, 4096, NULL) != BK_OK) {
        s_test_busy = false;
        OUT("no memory for the test task\n");
    }
}
#endif

/* The mic's tuning knobs, the tone and the words that press the talk key, feed it a stored clip or run the
 * self-test: bench builds only. */
static bool bench_word(const char *w)
{
    static const char *const words[] = { "ana", "dig", "mode", "dc", "tone", "key", "clip", "clip?", "selftest" };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (!strcmp(w, words[i])) {
            return true;
        }
    }
    return false;
}

static void cmd_aud(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    (void)pcWriteBuffer;
    (void)xWriteBufferLen;
    const char *w = argc > 1 ? argv[1] : "status";
    if (bench_word(w) && !BENCH) {
        OUT("aud %s: a bench build word (tools/build.sh --bench)\n", w);
    } else if (!strcmp(w, "status")) {
        cmd_status();
    } else if (!strcmp(w, "vol") && argc > 2) {
        int v = atoi(argv[2]);
        aitoy_audio_set_volume((uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v));
        OUT("volume %u (RAM only)\n", (unsigned)aitoy_audio_volume());
    } else if (!strcmp(w, "mic") && argc > 2) {
        int l = atoi(argv[2]);
        aitoy_audio_set_mic_level((uint8_t)(l < 0 ? 0 : l > 100 ? 100 : l));
        cmd_status();
    } else if (!strcmp(w, "aec") && argc > 2) {
        aitoy_audio_set_aec(!strcmp(argv[2], "on") ? AITOY_AEC_ON : !strcmp(argv[2], "off") ? AITOY_AEC_OFF : AITOY_AEC_AUTO);
        cmd_status();
#if CONFIG_MG_AUTOMATION
    } else if (!strcmp(w, "ana") && argc > 2) {
        aitoy_audio_set_mic_analog((uint8_t)strtoul(argv[2], NULL, 0));   /* RAM only */
        cmd_status();
    } else if (!strcmp(w, "dig") && argc > 2) {
        int db = atoi(argv[2]);
        aitoy_audio_set_mic_db(db < -45 ? -45 : db > 18 ? 18 : db);   /* RAM only; aud mic LEVEL goes back to the map */
        cmd_status();
    } else if (!strcmp(w, "mode") && argc > 2) {
        aitoy_audio_set_mic_single(!strcmp(argv[2], "se"));
        cmd_status();
    } else if (!strcmp(w, "dc") && argc > 2) {
        aitoy_audio_set_dcblock(strcmp(argv[2], "off") != 0);
        cmd_status();
    } else if (!strcmp(w, "tone")) {
        run_test(argc, argv);
    } else if (!strcmp(w, "clip") || !strcmp(w, "clip?")) {
        aitoy_voice_clip_word(argc - 1, argv + 1);
    } else if (!strcmp(w, "key") && argc > 2) {
        cmd_key(argc, argv);
    } else if (!strcmp(w, "selftest")) {
        run_test(argc, argv);
#endif
    } else {
        OUT("aud status | vol N | mic LEVEL | aec on|off|auto%s\n",
            BENCH ? " | ana CODE | dig DB | mode diff|se | dc on|off | tone [hz] [dbfs] [ms] [vol] | key down|up|tap [ms] | "
                    "clip load|d|end|arm N [hold]|off|clear|? | selftest"
                  : "");
    }
}

static const struct cli_command s_cmds[] = {
    { "aud", "AI Toy audio: aud help", cmd_aud },
};

bool aitoy_audio_console_line(const char *line)
{
    char buf[168];
    char *argv[8];
    int argc = 0;
    if (strncmp(line, "aud", 3) || (line[3] != 0 && line[3] != ' ')) {
        return false;
    }
    strncpy(buf, line, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    char *save = NULL;
    for (char *s = strtok_r(buf, " ", &save); s && argc < 8; s = strtok_r(NULL, " ", &save)) {
        argv[argc++] = s;
    }
    cmd_aud(NULL, 0, argc, argv);
    return true;
}

void aitoy_audio_cli_init(void)
{
    cli_register_commands(s_cmds, sizeof(s_cmds) / sizeof(s_cmds[0]));
    mg_bk_console_set_ext(aitoy_audio_console_line);
}
