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
 * The audio driver (include/aitoy_audio.h): the ADC's two channels into a DMA ring, the capture task (the
 * DC blocker, Beken's AEC when the gate says so, the meter, the voice task's callback), the speaker queue the
 * DAC's DMA interrupt drains, and the amp's enable line with its rest policy.
 */
#include <string.h>

#include <os/mem.h>
#include <os/os.h>
#include <components/log.h>
#include <components/bk_audio/audio_pipeline/audio_mem.h>
#include <driver/aon_rtc.h>
#include <driver/aud_adc.h>
#include <driver/aud_common.h>
#include <driver/aud_dac.h>
#include <driver/audio_ring_buff.h>
#include <driver/dma.h>
#include <driver/flash.h>
#include <driver/gpio.h>
#include <modules/aec_v3.h>
#include <modules/pm.h>
#include "gpio_driver.h"

#include "aitoy_aec_gate.h"
#include "aitoy_amp.h"
#include "aitoy_audio_priv.h"
#include "aitoy_dsp.h"

#define TAG "aud"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

/* bk_general_dma.h (private): where the DMA reads the speaker ring now. */
extern uint32_t dma_get_src_read_addr(dma_id_t id);

#define FRAME AITOY_AUDIO_FRAME
#define FRAME_US 10000
#define RB_SAFE 8                                  /* the SDK ring's pause-address margin */
#define MIC_FRAME_BYTES (FRAME * 4)                /* MIC1 (left) and MIC2 (right), 16-bit */
#define MIC_RING_FRAMES 4                          /* 40 ms of slack for the capture task */
#define MIC_RING_BYTES (MIC_FRAME_BYTES * MIC_RING_FRAMES + RB_SAFE)
#define SPK_FRAME_BYTES (FRAME * 2)
#define SPK_RING_BYTES (SPK_FRAME_BYTES * 2 + RB_SAFE)   /* the DAC DMA: two 10 ms frames */
#define SPK_RING_SAMPLES (SPK_RING_BYTES / 2)
#define SPK_Q (FRAME * 8)                          /* the speaker queue: 80 ms */
#define SPK_Q_PACE (FRAME * 2)                     /* speaker_write returns with at most 20 ms queued */
#define SPK_FADE (AITOY_AUDIO_RATE / 200)          /* 5 ms */
#define SPK_GUARD 16                               /* samples at the DMA's read point left to play at a clear */
#define AUDIBLE_TAIL_MS 300
#define AEC_DELAY_SAMPLES 1000                     /* the AEC's reference delay line */
#define AEC_MIC_DELAY 16                           /* reference lead in samples (hardware loop: the DAC's own output) */
#define CAP_PRIO 3                                 /* Beken scale: below the HCI tasks, above the workers */
#define CAP_STACK 6144                             /* aec_proc runs on it */
#define CAP_EXIT_MS 200                            /* how long a stop or a start waits for the capture task's exit */

#ifdef CONFIG_AE_PA_CNTRL_GPIO
#define PA_GPIO CONFIG_AE_PA_CNTRL_GPIO
#define PA_ON_LEVEL CONFIG_AE_PA_ON_LEVEL
#define PA_ON_DELAY_MS CONFIG_AE_PA_ON_DELAY
#define PA_OFF_DELAY_MS CONFIG_AE_PA_OFF_DELAY
#else
#define PA_GPIO 50
#define PA_ON_LEVEL 1
#define PA_ON_DELAY_MS 10
#define PA_OFF_DELAY_MS 30
#endif

typedef enum { AMP_OFF, AMP_ON, AMP_MUTING } amp_state_t;

static struct {
    beken_mutex_t life;             /* start, stop, and the speaker calls that read the DMA ring's position */
    volatile bool running;
    volatile bool quit;
    beken_thread_t task;            /* a capture task whose exit (done) hasn't been taken yet */
    beken_semaphore_t done;

    /* mic */
    dma_id_t mic_dma;
    uint8_t *mic_buf;
    RingBufferContext mic_rb;
    beken_semaphore_t mic_sem;
    volatile bool mic_paused;
    aitoy_audio_capture_cb_t cb;
    void *cb_arg;
    aitoy_audio_raw_cb_t raw;
    void *raw_arg;
    aitoy_meter_t mic_meter;
    aitoy_dcblock_t dc;
    volatile bool dc_on;
    int mic_db;
    uint8_t mic_ana;
    bool mic_single;

    /* speaker */
    dma_id_t spk_dma;
    uint8_t *spk_buf;
    RingBufferContext spk_rb;
    beken_semaphore_t spk_sem;
    uint32_t q_rd, q_n;
    int16_t isr_frame[FRAME];
    volatile bool expect;           /* the player is writing: an empty queue at the DMA is an underrun */
    aitoy_meter_t spk_meter;

    /* amp and volume */
    beken_mutex_t amp_lock;
    amp_state_t amp;
    uint64_t amp_off_at;
    aitoy_amp_policy_t policy;
    volatile bool inhibit, capture;
    volatile uint32_t audible_ms;   /* AON ms of the latest audible write: 32 bits, one store on either core */
    volatile uint8_t volume;
    int dig_now, dig_target;

    /* AEC */
    aitoy_aec_mode_t aec_mode;
    AECContext *aec;                /* the live path's: the capture task's alone */
    int16_t *aec_tx, *aec_rx, *aec_out;
    uint32_t aec_n, aec_fill;
    uint64_t aec_end[4];
    bool aec_on, aec_broken;
    aitoy_aec_gate_t gate;

    aitoy_audio_stats_t st;
    uint64_t aec_us_sum;
} s = {
    .volume = 60,
    .aec_mode = AITOY_AEC_AUTO,
    .mic_db = AITOY_MIC_TUNED_DB,
    .mic_ana = AITOY_MIC_ANA,
    .dc_on = true,
    .mic_dma = DMA_ID_MAX,   /* no channel held */
    .spk_dma = DMA_ID_MAX,
};

static int16_t s_q[SPK_Q];   /* the speaker queue (under rtos_enter_critical: the DMA interrupt drains it) */
static bool s_cli_done;

uint64_t aitoy_audio_now_us(void)
{
    return bk_aon_rtc_get_us();
}

/* ---- amp: GPIO 50 drives the HT6873's CTRL; the DAC mutes before it goes off and unmutes after it's up ---- */

static void pa_gpio(bool on)
{
    if (on == !!PA_ON_LEVEL) {
        bk_gpio_set_output_high(PA_GPIO);
    } else {
        bk_gpio_set_output_low(PA_GPIO);
    }
}

static void pa_init(void)
{
    gpio_dev_unmap(PA_GPIO);
    bk_gpio_disable_pull(PA_GPIO);
    bk_gpio_enable_output(PA_GPIO);
    pa_gpio(false);
}

/* Up before the first audible sample: the DAC plays the ring's silence through the amp's start, nothing lost. Never
 * once a stop has begun: the stop turns the amp off under the same lock. */
static void amp_up(void)
{
    if (s.inhibit || !s.volume) {
        return;
    }
    rtos_lock_mutex(&s.amp_lock);
    if (!s.running) {
        rtos_unlock_mutex(&s.amp_lock);
        return;
    }
    if (s.amp == AMP_MUTING) {
        bk_aud_dac_unmute();
        s.amp = AMP_ON;
    } else if (s.amp == AMP_OFF) {
        pa_gpio(true);
        rtos_delay_milliseconds(PA_ON_DELAY_MS);
        bk_aud_dac_set_gain((uint32_t)s.dig_target);
        s.dig_now = s.dig_target;
        bk_aud_dac_unmute();
        s.amp = AMP_ON;
        s.st.amp_ons++;
    }
    s.policy.quiet_since_us = 0;
    rtos_unlock_mutex(&s.amp_lock);
}

/* Mute now, the amp off PA_OFF_DELAY_MS later (amp_tick). */
static void amp_down(uint64_t now)
{
    rtos_lock_mutex(&s.amp_lock);
    if (s.amp == AMP_ON) {
        bk_aud_dac_mute();
        s.amp = AMP_MUTING;
        s.amp_off_at = now + PA_OFF_DELAY_MS * 1000ULL;
    }
    rtos_unlock_mutex(&s.amp_lock);
}

static uint32_t now_ms(void)
{
    return (uint32_t)(bk_aon_rtc_get_us() / 1000);
}

/* Audio written within hold_ms (a write after this reading, from the other core, counts as now). */
static bool audible_within(uint32_t hold_ms)
{
    return aitoy_recent_ms(now_ms(), s.audible_ms, hold_ms);
}

/* Every capture-task round (10 ms): when the amp may rest (aitoy_amp.h), the volume ramp, the amp's delayed off. */
static void amp_tick(uint64_t now)
{
    bool audible = audible_within(AUDIBLE_TAIL_MS);
    if (s.amp == AMP_MUTING && now >= s.amp_off_at) {
        rtos_lock_mutex(&s.amp_lock);
        if (s.amp == AMP_MUTING) {
            pa_gpio(false);
            s.amp = AMP_OFF;
            s.st.amp_offs++;
        }
        rtos_unlock_mutex(&s.amp_lock);
    }
    if (s.inhibit) {
        return;
    }
    if (s.amp == AMP_ON && s.dig_now != s.dig_target) {
        /* 1 dB per 10 ms (no zipper on a big change); 3 dB on the way to off */
        int step = s.volume ? 1 : 3, d = s.dig_target - s.dig_now;
        s.dig_now += d > step ? step : d < -step ? -step : d;
        bk_aud_dac_set_gain((uint32_t)s.dig_now);
    }
    if (!s.volume) {
        if (s.dig_now == s.dig_target) {
            amp_down(now);   /* faded to the bottom first: the mute doesn't click */
        }
        return;
    }
    bool open = s.capture || aitoy_player_playing();
    aitoy_amp_act_t act = aitoy_amp_step(&s.policy, open, audible, s.amp == AMP_ON, (int64_t)now);
    if (act == AITOY_AMP_OFF) {
        amp_down(now);
    } else if (act == AITOY_AMP_ON) {
        amp_up();
    }
}

/* ---- AEC v3 in hardware mode: MIC1 is the mic, MIC2 the DAC's own output ---- */

typedef struct {
    int16_t *tx, *rx, *out;
    uint32_t n;
} aec_bufs_t;

/* A fresh state in ctx with Beken's tuning (DEFAULT_AEC_V3_ALGORITHM_CONFIG), one mic, classic noise
 * suppression; its frame buffers. */
static bool aec_configure(AECContext *ctx, aec_bufs_t *b)
{
    uint32_t v = 0, n = 0;
    ctx->fs = 0;
    aec_init(ctx, AITOY_AUDIO_RATE);
    aec_ctrl(ctx, AEC_CTRL_CMD_GET_TX_BUF, (uint32_t)(uintptr_t)&v);
    b->tx = (int16_t *)(uintptr_t)v;
    aec_ctrl(ctx, AEC_CTRL_CMD_GET_RX_BUF, (uint32_t)(uintptr_t)&v);
    b->rx = (int16_t *)(uintptr_t)v;
    aec_ctrl(ctx, AEC_CTRL_CMD_GET_OUT_BUF, (uint32_t)(uintptr_t)&v);
    b->out = (int16_t *)(uintptr_t)v;
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_FLAGS, 0x1f & ~AEC_DM_FLAG_MSK);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_MIC_DELAY, AEC_MIC_DELAY);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_EC_DEPTH, 0xa);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_REF_SCALE, 0);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_VOL, 0xd);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_MAX_DELAY, AEC_DELAY_SAMPLES);
    aec_ctrl(ctx, AEC_CTRL_CMD_GET_FRAME_SAMPLE, (uint32_t)(uintptr_t)&n);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_NS_LEVEL, 7);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_NS_PARA, 2);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_DRC, 0);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_EC_FILTER, 0x7);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_DELAY_BUFF, (uint32_t)(uintptr_t)ctx->refbuff);
    aec_ctrl(ctx, AEC_CTRL_CMD_SET_NS_FILTER, 0x7);
    b->n = n;
    if (n != FRAME && n != 2 * FRAME) {
        LOGE("aec: frame of %u samples unsupported\n", (unsigned)n);
        return false;
    }
    return true;
}

/* The live path's context (allocated once): every enable starts converging anew. The capture task only. */
static bool aec_open(void)
{
    if (!s.aec) {
        s.aec = (AECContext *)audio_malloc(aec_size(AEC_DELAY_SAMPLES));
        if (!s.aec) {
            LOGE("aec: no memory\n");
            return false;
        }
        LOGI("aec v%u: %u B\n", (unsigned)aec_ver(), (unsigned)aec_size(AEC_DELAY_SAMPLES));
    }
    aec_bufs_t b;
    if (!aec_configure(s.aec, &b)) {
        return false;
    }
    s.aec_tx = b.tx;
    s.aec_rx = b.rx;
    s.aec_out = b.out;
    s.aec_n = b.n;
    return true;
}

static void deliver(const int16_t *pcm, uint64_t end_us)
{
    s.st.mic_meter = aitoy_meter_feed(&s.mic_meter, pcm, FRAME);
    if (s.cb) {
        uint64_t t0 = bk_aon_rtc_get_us();
        s.cb(pcm, FRAME, end_us, s.cb_arg);
        uint32_t dt = (uint32_t)(bk_aon_rtc_get_us() - t0);
        s.st.cap_us_max = dt > s.st.cap_us_max ? dt : s.st.cap_us_max;
    }
}

static void aec_set(bool on, aitoy_aec_why_t why)
{
    if (on == s.aec_on) {
        return;
    }
    if (on && !aec_open()) {
        s.aec_broken = true;   /* not retried until the gate goes off and on again */
        return;
    }
    if (!on) {
        for (uint32_t i = 0; i < s.aec_fill / FRAME; i++) {
            deliver(s.aec_tx + i * FRAME, s.aec_end[i]);   /* what waited for its pair goes out unprocessed */
        }
    }
    s.aec_fill = 0;
    s.aec_on = on;
    s.st.aec_changes++;
    bk_pm_module_vote_cpu_freq(PM_DEV_ID_AUDIO, on ? PM_CPU_FRQ_480M : PM_CPU_FRQ_DEFAULT);
    LOGI("aec %s (%s)\n", on ? "on" : "off", aitoy_aec_why_name(why));
}

/* Once a capture round, on the capture task: the one place that turns the AEC on or off. */
static void aec_tick(void)
{
    uint32_t t = now_ms();
    aitoy_aec_in_t in = {
        .mode = (uint8_t)s.aec_mode,
        .volume = s.volume != 0,
        .reply_open = aitoy_player_playing(),
        .sound = aitoy_recent_ms(t, s.audible_ms, AITOY_SOUND_HOLD_MS),
        .capture = s.capture,
    };
    if (aitoy_aec_gate_step(&s.gate, &in, t) && !s.gate.on) {
        s.aec_broken = false;
    }
    if (s.gate.on != s.aec_on && !(s.gate.on && s.aec_broken)) {
        aec_set(s.gate.on, s.gate.why);
    }
}

static void process_frame(const int16_t *lr, uint64_t end_us)
{
    int16_t mic[FRAME], ref[FRAME];
    for (int i = 0; i < FRAME; i++) {
        mic[i] = lr[2 * i];
        ref[i] = lr[2 * i + 1];
    }
    s.st.mic_frames++;
    if (s.raw) {
        s.raw(mic, ref, FRAME, s.raw_arg);   /* as the ADC gives them: its offset included */
    }
    if (s.dc_on) {
        aitoy_dcblock_run(&s.dc, mic, FRAME);
    }
    if (!s.aec_on) {
        deliver(mic, end_us);
        return;
    }
    memcpy(s.aec_tx + s.aec_fill, mic, sizeof(mic));
    memcpy(s.aec_rx + s.aec_fill, ref, sizeof(ref));
    s.aec_end[s.aec_fill / FRAME] = end_us;
    s.aec_fill += FRAME;
    if (s.aec_fill < s.aec_n) {
        return;
    }
    uint64_t t0 = bk_aon_rtc_get_us();
    aec_proc(s.aec, s.aec_rx, s.aec_tx, s.aec_out);
    uint32_t dt = (uint32_t)(bk_aon_rtc_get_us() - t0);
    s.st.aec_frames++;
    s.aec_us_sum += dt;
    s.st.aec_us_max = dt > s.st.aec_us_max ? dt : s.st.aec_us_max;
    for (uint32_t i = 0; i < s.aec_n / FRAME; i++) {
        deliver(s.aec_out + i * FRAME, s.aec_end[i]);
    }
    s.aec_fill = 0;
}

/* ---- the mic DMA (as the SDK's onboard mic stream: repeat mode into a ring, one interrupt per frame) ---- */

static void mic_isr(dma_id_t id)
{
    (void)id;
    rtos_set_semaphore(&s.mic_sem);
}

/* Flash erase/write: the ADC and its DMA stop until it's over (the SDK's mic stream does the same). */
static void flash_op(uint32_t param, void *args)
{
    (void)args;
    if (!s.running) {
        return;
    }
    if (param) {
        bk_dma_stop(s.mic_dma);
        bk_aud_adc_stop();
        ring_buffer_clear(&s.mic_rb);
        s.mic_paused = true;
        s.st.mic_gaps++;
    } else if (s.mic_paused) {
        s.mic_paused = false;
        bk_dma_start(s.mic_dma);
        bk_aud_adc_start();
    }
}

static int mic_dma_config(void)
{
    s.mic_dma = bk_dma_alloc(DMA_DEV_AUDIO);
    if (s.mic_dma < DMA_ID_0 || s.mic_dma >= DMA_ID_MAX) {
        return -1;
    }
    if (!s.mic_buf) {
        s.mic_buf = (uint8_t *)audio_dma_mem_calloc(1, MIC_RING_BYTES);   /* kept: see aitoy_audio_stop */
    }
    if (!s.mic_buf) {
        return -1;
    }
    uint32_t fifo = 0;
    if (bk_aud_adc_get_fifo_addr(&fifo) != BK_OK) {
        return -1;
    }
    dma_config_t c;
    memset(&c, 0, sizeof(c));
    c.mode = DMA_WORK_MODE_REPEAT;
    c.chan_prio = 1;
    c.trans_type = DMA_TRANS_DEFAULT;
    c.src.dev = DMA_DEV_AUDIO_RX;
    c.dst.dev = DMA_DEV_DTCM;
    c.src.width = DMA_DATA_WIDTH_32BITS;
    c.dst.width = DMA_DATA_WIDTH_32BITS;
    c.src.addr_inc_en = DMA_ADDR_INC_ENABLE;
    c.src.addr_loop_en = DMA_ADDR_LOOP_ENABLE;
    c.src.start_addr = fifo;
    c.src.end_addr = fifo + 4;
    c.dst.addr_inc_en = DMA_ADDR_INC_ENABLE;
    c.dst.addr_loop_en = DMA_ADDR_LOOP_ENABLE;
    c.dst.start_addr = (uint32_t)(uintptr_t)s.mic_buf;
    c.dst.end_addr = (uint32_t)(uintptr_t)s.mic_buf + MIC_RING_BYTES;
    if (bk_dma_init(s.mic_dma, &c) != BK_OK) {
        return -1;
    }
    bk_dma_set_transfer_len(s.mic_dma, MIC_FRAME_BYTES);
    bk_dma_register_isr(s.mic_dma, NULL, mic_isr);
    bk_dma_enable_finish_interrupt(s.mic_dma);
#if CONFIG_SPE
    bk_dma_set_dest_sec_attr(s.mic_dma, DMA_ATTR_SEC);
    bk_dma_set_src_sec_attr(s.mic_dma, DMA_ATTR_SEC);
#endif
    ring_buffer_init(&s.mic_rb, s.mic_buf, MIC_RING_BYTES, s.mic_dma, RB_DMA_TYPE_WRITE);
    return 0;
}

static int mic_init(void)
{
    aud_adc_config_t a = DEFAULT_AUD_ADC_CONFIG();
    a.adc_chl = AUD_ADC_CHL_LR;
    a.samp_rate = AITOY_AUDIO_RATE;
    a.adc_gain = (uint32_t)aitoy_mic_db_to_adc(s.mic_db);
    a.clk_src = AUD_CLK_XTAL;   /* the DAC's clock too: one clock domain for the AEC */
    a.adc_mode = AUD_ADC_MODE_DIFFEN;
    if (bk_aud_adc_init(&a) != BK_OK || bk_aud_adc_set_mic_mode(AUD_MIC_BOTH, AUD_ADC_MODE_DIFFEN) != BK_OK) {
        return -1;
    }
    if (s.mic_single) {
        bk_aud_adc_set_mic_mode(AUD_MIC_MIC1, AUD_ADC_MODE_SIGNAL_END);
    }
    bk_aud_set_ana_mic0_gain(s.mic_ana);
    return mic_dma_config();
}

/* ---- the speaker DMA: the interrupt refills each 10 ms frame from the queue (silence when it's dry) ---- */

static void spk_isr(dma_id_t id)
{
    (void)id;
    uint32_t f = rtos_enter_critical();
    uint32_t n = s.q_n < FRAME ? s.q_n : FRAME;
    for (uint32_t i = 0; i < n; i++) {
        s.isr_frame[i] = s_q[(s.q_rd + i) % SPK_Q];
    }
    s.q_rd = (s.q_rd + n) % SPK_Q;
    s.q_n -= n;
    if (n < FRAME) {
        memset(s.isr_frame + n, 0, (FRAME - n) * sizeof(int16_t));
        if (s.expect) {
            s.st.spk_underruns++;
            s.st.spk_dry_ms += 10;
        }
    }
    ring_buffer_write(&s.spk_rb, (uint8_t *)s.isr_frame, SPK_FRAME_BYTES);
    s.st.spk_frames++;
    rtos_exit_critical(f);
    rtos_set_semaphore(&s.spk_sem);
}

static int spk_dma_config(void)
{
    s.spk_dma = bk_dma_alloc(DMA_DEV_AUDIO);
    if (s.spk_dma < DMA_ID_0 || s.spk_dma >= DMA_ID_MAX) {
        return -1;
    }
    if (!s.spk_buf) {
        s.spk_buf = (uint8_t *)audio_dma_mem_calloc(1, SPK_RING_BYTES);   /* kept: see aitoy_audio_stop */
    }
    if (!s.spk_buf) {
        return -1;
    }
    memset(s.spk_buf, 0, SPK_RING_BYTES);   /* the DMA plays the whole ring: nothing of the last session's */
    ring_buffer_init(&s.spk_rb, s.spk_buf, SPK_RING_BYTES, s.spk_dma, RB_DMA_TYPE_READ);
    uint32_t fifo = 0;
    if (bk_aud_dac_get_fifo_addr(&fifo) != BK_OK) {
        return -1;
    }
    dma_config_t c;
    memset(&c, 0, sizeof(c));
    c.mode = DMA_WORK_MODE_REPEAT;
    c.chan_prio = 1;
    c.trans_type = DMA_TRANS_DEFAULT;
    c.src.dev = DMA_DEV_DTCM;
    c.dst.dev = DMA_DEV_AUDIO;
    c.src.width = DMA_DATA_WIDTH_32BITS;
    c.dst.width = DMA_DATA_WIDTH_16BITS;   /* mono */
    c.dst.addr_inc_en = DMA_ADDR_INC_ENABLE;
    c.dst.addr_loop_en = DMA_ADDR_LOOP_ENABLE;
    c.dst.start_addr = fifo;
    c.dst.end_addr = fifo + 4;
    c.src.addr_inc_en = DMA_ADDR_INC_ENABLE;
    c.src.addr_loop_en = DMA_ADDR_LOOP_ENABLE;
    c.src.start_addr = (uint32_t)(uintptr_t)s.spk_buf;
    c.src.end_addr = (uint32_t)(uintptr_t)s.spk_buf + SPK_RING_BYTES;
    if (bk_dma_init(s.spk_dma, &c) != BK_OK) {
        return -1;
    }
    bk_dma_set_transfer_len(s.spk_dma, SPK_FRAME_BYTES);
#if CONFIG_SPE
    bk_dma_set_dest_sec_attr(s.spk_dma, DMA_ATTR_SEC);
    bk_dma_set_src_sec_attr(s.spk_dma, DMA_ATTR_SEC);
#endif
    bk_dma_register_isr(s.spk_dma, NULL, spk_isr);
    bk_dma_enable_finish_interrupt(s.spk_dma);
    return 0;
}

static int spk_init(void)
{
    s.dig_target = aitoy_volume_to_dac(s.volume);
    if (s.dig_target < 0) {
        s.dig_target = 0;
    }
    s.dig_now = s.dig_target;
    aud_dac_config_t d = DEFAULT_AUD_DAC_CONFIG();
    d.dac_chl = AUD_DAC_CHL_L;
    d.samp_rate = AITOY_AUDIO_RATE;
    d.work_mode = AUD_DAC_WORK_MODE_DIFFEN;
    d.dac_gain = (uint32_t)s.dig_now;
    d.clk_src = AUD_CLK_XTAL;
    if (bk_aud_dac_init(&d) != BK_OK) {
        return -1;
    }
    bk_aud_dac_mute();
    bk_aud_set_ana_dac_gain(AITOY_DAC_ANA);
    return spk_dma_config();
}

/* Silence in the ring, the DMA and the DAC running muted, the amp off: nothing plays until it's audible. */
static int spk_open(void)
{
    static const uint8_t zeros[SPK_FRAME_BYTES * 2];
    uint32_t free_b = ring_buffer_get_free_size(&s.spk_rb);
    free_b = free_b > RB_SAFE ? free_b - RB_SAFE : 0;
    ring_buffer_write(&s.spk_rb, (uint8_t *)zeros, free_b < sizeof(zeros) ? free_b : sizeof(zeros));
    if (bk_dma_start(s.spk_dma) != BK_OK) {
        return -1;
    }
    bk_aud_dac_mute();
    pa_gpio(false);
    return bk_aud_dac_start() == BK_OK ? 0 : -1;
}

/* ---- the capture task: every mic frame, and the amp's and AEC's 10 ms decisions ---- */

static void capture_task(void *arg)
{
    (void)arg;
    static int16_t lr[FRAME * 2];
    while (!s.quit) {
        rtos_get_semaphore(&s.mic_sem, 50);
        if (s.quit) {
            break;   /* a stop: nothing more of the amp, the AEC or the ring */
        }
        uint64_t now = bk_aon_rtc_get_us();
        amp_tick(now);
        aec_tick();
        uint32_t fill = ring_buffer_get_fill_size(&s.mic_rb);
        if (fill >= MIC_FRAME_BYTES * (MIC_RING_FRAMES - 1)) {
            s.st.mic_overruns++;   /* the ring was (nearly) full: the ADC may have dropped samples */
        }
        while (fill >= MIC_FRAME_BYTES && !s.quit) {
            ring_buffer_read(&s.mic_rb, (uint8_t *)lr, MIC_FRAME_BYTES);
            fill -= MIC_FRAME_BYTES;
            uint64_t end_us = now - (uint64_t)(fill / MIC_FRAME_BYTES) * FRAME_US;
            process_frame(lr, end_us);
        }
    }
    rtos_set_semaphore(&s.done);
    rtos_delete_thread(NULL);
}

/* ---- public ---- */

/* The mic DMA channel back, once no capture task can read the ring through it (ring_buffer_read sets the channel's
 * pause address). */
static void mic_release(void)
{
    if (s.mic_dma < DMA_ID_MAX) {
        bk_dma_deinit(s.mic_dma);
        bk_dma_free(DMA_DEV_AUDIO, s.mic_dma);
        s.mic_dma = DMA_ID_MAX;
    }
}

/* Under s.life. */
static void stop_locked(void)
{
    s.running = false;
    if (s.task) {
        s.quit = true;
        rtos_set_semaphore(&s.mic_sem);
        if (rtos_get_semaphore(&s.done, CAP_EXIT_MS) == BK_OK) {
            s.task = NULL;
        } else {
            LOGW("stop: the capture task hasn't exited; its mic channel stays until it has\n");
        }
    }
    mb_flash_unregister_op_onboard_mic_stream_notify();
    if (s.amp_lock) {
        rtos_lock_mutex(&s.amp_lock);
        bk_aud_dac_mute();
        pa_gpio(false);
        s.amp = AMP_OFF;
        rtos_unlock_mutex(&s.amp_lock);
    }
    /* each channel goes back whether or not its ring was allocated (a failed start) */
    if (s.spk_dma < DMA_ID_MAX) {
        bk_dma_disable_finish_interrupt(s.spk_dma);
        bk_dma_stop(s.spk_dma);
        uint32_t f = rtos_enter_critical();   /* an interrupt already in spk_isr on the other core is done */
        rtos_exit_critical(f);
        bk_aud_dac_stop();
        bk_dma_deinit(s.spk_dma);
        bk_dma_free(DMA_DEV_AUDIO, s.spk_dma);
        s.spk_dma = DMA_ID_MAX;
    }
    bk_aud_dac_deinit();
    if (s.mic_dma < DMA_ID_MAX) {
        bk_dma_disable_finish_interrupt(s.mic_dma);
        bk_dma_stop(s.mic_dma);
        bk_aud_adc_stop();
        if (!s.task) {
            mic_release();
        }
    }
    bk_aud_adc_deinit();
    if (!s.task && s.aec_on) {
        bk_pm_module_vote_cpu_freq(PM_DEV_ID_AUDIO, PM_CPU_FRQ_DEFAULT);
        s.aec_on = false;
    }
    bk_pm_module_vote_sleep_ctrl(PM_SLEEP_MODULE_NAME_AUDP, 1, 0);
    /* The semaphores and both DMA rings stay: the player, a console tone and a late capture task may still use
     * them, and the speaker calls that read the ring take s.life. */
}

/* Under s.life. */
static int start_locked(void)
{
    if (s.running) {
        return 0;
    }
    if (!s.amp_lock && rtos_init_mutex(&s.amp_lock) != BK_OK) {
        return -1;
    }
    /* Made once and kept: a writer or the capture task may still wait on them after a stop. */
    if ((!s.mic_sem && rtos_init_semaphore(&s.mic_sem, 1) != BK_OK) ||
        (!s.spk_sem && rtos_init_semaphore(&s.spk_sem, 1) != BK_OK) ||
        (!s.done && rtos_init_semaphore(&s.done, 1) != BK_OK)) {
        return -1;
    }
    if (s.task) {
        /* The last stop's capture task hadn't exited: no second one beside it, nothing of its state reused. */
        if (rtos_get_semaphore(&s.done, CAP_EXIT_MS) != BK_OK) {
            LOGE("start: the last capture task still hasn't exited: not started\n");
            return -5;
        }
        s.task = NULL;
        mic_release();
        if (s.aec_on) {
            bk_pm_module_vote_cpu_freq(PM_DEV_ID_AUDIO, PM_CPU_FRQ_DEFAULT);
        }
    }
    bk_pm_module_vote_sleep_ctrl(PM_SLEEP_MODULE_NAME_AUDP, 0, 0);   /* the audio clocks stay up */
    pa_init();
    uint32_t f = rtos_enter_critical();
    s.q_rd = s.q_n = 0;
    rtos_exit_critical(f);
    s.amp = AMP_OFF;
    s.quit = false;
    s.aec_on = false;
    s.aec_broken = false;
    memset(&s.gate, 0, sizeof(s.gate));
    s.aec_fill = 0;
    if (mic_init() != 0 || spk_init() != 0) {
        LOGE("audio init failed\n");
        stop_locked();
        return -2;
    }
    ring_buffer_clear(&s.mic_rb);
    if (spk_open() != 0 || bk_dma_start(s.mic_dma) != BK_OK || bk_aud_adc_start() != BK_OK) {
        LOGE("audio start failed\n");
        stop_locked();
        return -3;
    }
    mb_flash_register_op_onboard_mic_stream_notify((void *)flash_op, NULL);
    s.running = true;
    if (rtos_create_thread(&s.task, CAP_PRIO, "aud_cap", capture_task, CAP_STACK, NULL) != BK_OK) {
        LOGE("capture task failed\n");
        s.task = NULL;
        stop_locked();
        return -4;
    }
    return 0;
}

int aitoy_audio_path_start(void)
{
    if (!s.life && rtos_init_mutex(&s.life) != BK_OK) {
        return -1;
    }
    rtos_lock_mutex(&s.life);
    bool was = s.running;
    int rc = start_locked();
    rtos_unlock_mutex(&s.life);
    if (rc == 0 && !was) {
        if (!s_cli_done) {
            s_cli_done = true;
            aitoy_audio_cli_init();
        }
        LOGI("audio up: 16 kHz, mic gain %+d dB, volume %u\n", s.mic_db, (unsigned)s.volume);
    }
    return rc;
}

/* Stops the path: the capture task's exit is waited for (a task that doesn't exit in time keeps its mic channel, and
 * the next start waits for it or refuses), the amp goes off, the channels go back. */
void aitoy_audio_stop(void)
{
    if (!s.life) {
        return;   /* never started */
    }
    rtos_lock_mutex(&s.life);
    stop_locked();
    rtos_unlock_mutex(&s.life);
}

bool aitoy_audio_running(void)
{
    return s.running;
}

void aitoy_audio_set_capture_cb(aitoy_audio_capture_cb_t cb, void *arg)
{
    s.cb_arg = arg;
    s.cb = cb;
}

void aitoy_audio_set_raw_tap(aitoy_audio_raw_cb_t cb, void *arg)
{
    s.raw_arg = arg;
    s.raw = cb;
}

static bool any_sound(const int16_t *pcm, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (pcm[i] > 8 || pcm[i] < -8) {
            return true;
        }
    }
    return false;
}

bool aitoy_audio_speaker_write(const int16_t *pcm, size_t n)
{
    if (!s.running) {
        return false;
    }
    s.expect = true;
    if (n && any_sound(pcm, n)) {
        s.audible_ms = now_ms();
        if (s.amp != AMP_ON) {
            amp_up();
        }
        s.st.spk_level = aitoy_meter_feed(&s.spk_meter, pcm, n);
    } else {
        s.st.spk_level = aitoy_meter_feed(&s.spk_meter, pcm, n ? n : 1);
    }
    while (n && s.running) {
        uint32_t f = rtos_enter_critical();
        uint32_t room = SPK_Q - s.q_n, take = n < room ? (uint32_t)n : room;
        uint32_t wr = (s.q_rd + s.q_n) % SPK_Q;
        for (uint32_t i = 0; i < take; i++) {
            s_q[(wr + i) % SPK_Q] = pcm[i];
        }
        s.q_n += take;
        rtos_exit_critical(f);
        pcm += take;
        n -= take;
        if (n) {
            rtos_get_semaphore(&s.spk_sem, 30);
        }
    }
    while (s.running && s.q_n > SPK_Q_PACE) {
        rtos_get_semaphore(&s.spk_sem, 30);   /* the speaker's pace */
    }
    return s.running;
}

uint32_t aitoy_audio_speaker_depth_us(void)
{
    uint32_t samples = 0;
    if (!s.life) {
        return 0;
    }
    rtos_lock_mutex(&s.life);   /* the ring's DMA channel stays while it's read */
    if (s.running) {
        uint32_t f = rtos_enter_critical();
        samples = s.q_n + ring_buffer_get_fill_size(&s.spk_rb) / 2;
        rtos_exit_critical(f);
    }
    rtos_unlock_mutex(&s.life);
    return samples * (1000000u / AITOY_AUDIO_RATE);
}

size_t aitoy_audio_speaker_clear(int16_t *keep, size_t max)
{
    if (!s.life) {
        return 0;
    }
    rtos_lock_mutex(&s.life);   /* the ring's DMA channel stays while it's read */
    if (!s.running) {
        rtos_unlock_mutex(&s.life);
        return 0;
    }
    size_t got = 0;
    int16_t *ring = (int16_t *)s.spk_buf;
    uint32_t f = rtos_enter_critical();
    /* What the DMA hasn't read: past a guard at its read point, kept, then faded out in place and zeroed. */
    uint32_t rp = (dma_get_src_read_addr(s.spk_dma) - (uint32_t)(uintptr_t)s.spk_buf) / 2;
    uint32_t wp = s.spk_rb.wp / 2;
    uint32_t unread = (wp + SPK_RING_SAMPLES - rp) % SPK_RING_SAMPLES;
    if (unread > SPK_GUARD) {
        uint32_t from = (rp + SPK_GUARD) % SPK_RING_SAMPLES, n = unread - SPK_GUARD;
        for (uint32_t i = 0; i < n; i++) {
            int16_t *p = &ring[(from + i) % SPK_RING_SAMPLES];
            if (got < max) {
                keep[got++] = *p;
            }
            *p = i < SPK_FADE ? (int16_t)((int32_t)*p * (int32_t)(SPK_FADE - i) / (SPK_FADE + 1)) : 0;
        }
    }
    for (uint32_t i = 0; i < s.q_n && got < max; i++) {
        keep[got++] = s_q[(s.q_rd + i) % SPK_Q];
    }
    s.q_rd = s.q_n = 0;
    rtos_exit_critical(f);
    rtos_unlock_mutex(&s.life);
    return got;
}

void aitoy_audio_speaker_rest(void)
{
    s.expect = false;
}

void aitoy_audio_set_volume(uint8_t volume)
{
    s.volume = volume > 100 ? 100 : volume;
    int g = aitoy_volume_to_dac(s.volume);
    s.dig_target = g < 0 ? 0 : g;
    if (s.amp != AMP_ON) {
        s.dig_now = s.dig_target;
        if (s.running) {
            bk_aud_dac_set_gain((uint32_t)s.dig_now);
        }
    }
}

uint8_t aitoy_audio_volume(void)
{
    return s.volume;
}

void aitoy_audio_set_mic_level(uint8_t level)
{
    s.st.mic_level = level;
    s.mic_db = aitoy_mic_level_db(level);
    if (s.running) {
        bk_aud_adc_set_gain((uint32_t)aitoy_mic_db_to_adc(s.mic_db));
    }
}

void aitoy_audio_set_mic_analog(uint8_t code)
{
    s.mic_ana = code > 15 ? 15 : code;
    if (s.running) {
        bk_aud_set_ana_mic0_gain(s.mic_ana);
    }
}

void aitoy_audio_set_mic_db(int db)
{
    s.mic_db = db;
    if (s.running) {
        bk_aud_adc_set_gain((uint32_t)aitoy_mic_db_to_adc(db));
    }
}

void aitoy_audio_set_mic_single(bool single)
{
    s.mic_single = single;
    if (s.running) {
        bk_aud_adc_set_mic_mode(AUD_MIC_MIC1, single ? AUD_ADC_MODE_SIGNAL_END : AUD_ADC_MODE_DIFFEN);
    }
}

void aitoy_audio_set_dcblock(bool on)
{
    s.dc_on = on;
}

uint8_t aitoy_audio_mic_meter(void)
{
    return s.st.mic_meter;
}

uint8_t aitoy_audio_speaker_meter(void)
{
    if (s.amp != AMP_ON) {
        return 0;
    }
    return audible_within(AITOY_SOUND_HOLD_MS) ? s.st.spk_level : 0;
}

void aitoy_audio_set_aec(aitoy_aec_mode_t mode)
{
    s.aec_mode = mode;
}

aitoy_aec_mode_t aitoy_audio_aec_mode(void)
{
    return s.aec_mode;
}

void aitoy_audio_capture_hold(bool on)
{
    s.capture = on;
}

void aitoy_audio_note_audio(void)
{
    s.audible_ms = now_ms();
}

void aitoy_audio_amp_inhibit(bool on)
{
    rtos_lock_mutex(&s.amp_lock);
    s.inhibit = on;
    pa_gpio(false);   /* the amp off at once; the DAC still drives MIC2's reference */
    s.amp = AMP_OFF;
    if (on) {
        bk_aud_dac_set_gain((uint32_t)s.dig_target);
        s.dig_now = s.dig_target;
        bk_aud_dac_unmute();
    } else {
        bk_aud_dac_mute();
    }
    rtos_unlock_mutex(&s.amp_lock);
}

void aitoy_audio_get_stats(aitoy_audio_stats_t *out)
{
    *out = s.st;
    out->aec_us_avg = s.st.aec_frames ? (uint32_t)(s.aec_us_sum / s.st.aec_frames) : 0;
    out->queued_us = aitoy_audio_speaker_depth_us();
    out->amp_on = s.amp == AMP_ON;
    out->aec_on = s.aec_on;
    out->volume = s.volume;
    out->mic_gain_db = s.mic_db;
    out->mic_ana = s.mic_ana;
    out->mic_single = s.mic_single;
    out->dc_on = s.dc_on;
    out->dac_dig = s.dig_now;
    out->dac_ana = AITOY_DAC_ANA;
    out->spk_level = aitoy_audio_speaker_meter();
}
