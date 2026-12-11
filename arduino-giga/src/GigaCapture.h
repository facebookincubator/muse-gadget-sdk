/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
struct GigaCaptureStatus {
    bool ready=false,held=false,capturing=false,streaming=false;
    uint32_t rate=16000,frames=0,elapsed_ms=0,captures=0,submitted=0,discarded=0,overruns=0;
    float level=0,peak=0,bias_fraction=0;
    bool bias_ok=false,signal_ok=false,dcache_enabled=false;
    uint32_t stack_peak=0,callback_blocks=0,measured_rate=0,pdm_aclk_hz=0,pdm_clock_hz=0;
    uint32_t fifo_overruns=0,driver_overruns=0,hal_errors=0,hal_error_code=0,dma_error_code=0,dma_remaining=0,filter_status=0;
    uint32_t irq_callbacks=0,irq_accepted=0,fifo_full=0,bad_buffer=0,last_available=0,last_read=0,buffer_bytes=0;
    uint32_t irq_first_us=0,irq_last_us=0;
    const char *source="uninitialized";
    const char *error="none"; // static text only, never PCM or user content
};
bool giga_capture_begin();
// Where one capture's audio goes, chosen at its start: a Wi-Fi voice note
// (voice/giga_voice.h), or the live call's push-to-talk over BLE
// (GigaGadget.h) while a call is connecting or live. Same contract both ways:
// press once the audio is ready, audio in order, then release or cancel.
struct GigaVoiceSink {
    bool (*press)();
    bool (*audio)(const int16_t *pcm,size_t frames);
    bool (*accepting)();
    void (*release)();
    void (*cancel)();
    const char *name;
};
const GigaVoiceSink &giga_capture_sink();
// Only a real on-screen hold requests acquisition. The capture worker owns all
// voice press/audio/release calls; no audio is sampled outside a hold.
void giga_capture_hold(bool down);
// Cancel, rather than send, on lost touch, a pairing prompt or owner change.
void giga_capture_cancel();
void giga_capture_status(GigaCaptureStatus &out);
