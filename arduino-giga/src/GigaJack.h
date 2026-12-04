/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// The GIGA R1's 3.5 mm jack as a line output for a call's reply audio: the
// STM32H747's DAC1, channel 1 (A12 / DAC0, PA4) and channel 2 (A13 / DAC1,
// PA5) in dual mode, both written by one circular DMA (DMA1 stream 4, the
// DHR12RD register) and converted together on TIM4's update at 48 kHz: the
// 16 kHz voice upsampled three times and low-pass filtered (GigaJackResample.h).
// TIM4 alone: TIM5 is Mbed's microsecond ticker on this core (us_ticker_data.h),
// so the AdvancedAnalog library's channel-2 timer is not usable here.
// Mono, the same sample on both channels; 12 bits around mid-scale (1.65 V).
// The GIGA R1's jack has no amplifier and no DC-blocking capacitor (0 ohm
// links straight to the DAC pins; Arduino: "the GIGA R1 does NOT have an
// amplifying circuit onboard"). So the output buffer is OFF by default: the
// DAC's ~15 kOhm ladder then drives any load safely and linearly, headphones
// included (quiet, a fraction of a milliamp of bias, no distortion). Line
// mode (console jack.line=1, RAM only, off at every boot) turns the buffer on
// for amplified speakers or a line input (5 kOhm and up): full level, but a
// low-impedance headphone would pull the 1.65 V bias through the buffer.
// The DMA reads a ring of 160 ms; the player keeps about 40 ms written ahead
// of the read position and the ring behind it returns to silence, so a late
// player plays silence, never stale audio. Single caller: the player thread.
#include <stddef.h>
#include <stdint.h>
inline constexpr uint32_t kGigaJackRate=16000;      // the voice the player writes
inline constexpr uint32_t kGigaJackDacRate=48000;   // the DAC's conversion rate
inline constexpr uint32_t kGigaJackAheadUs=40000;   // what is queued past the DMA's read position
bool giga_jack_start();                // ramps from 0 V up to mid-scale, then plays silence
void giga_jack_stop();                 // ramps back down to 0 V and stops the timer and DMA
bool giga_jack_running();
size_t giga_jack_room();               // 16 kHz samples that may be written now (0..the target depth)
// Mono 16 kHz PCM; gain_q12: 4096 is unity (the caller's volume and boost).
void giga_jack_write(const int16_t *pcm,size_t n,int32_t gain_q12);
void giga_jack_silence(size_t n);
void giga_jack_flush_ahead();          // a flush (barge-in): what is queued ahead becomes silence
void giga_jack_set_line(bool on);      // line mode (output buffer on): applies at the next start
bool giga_jack_line();
struct GigaJackStats {uint32_t starts=0,underruns=0,dma_errors=0,restarts=0;uint64_t written=0;bool running=false,ready=false,line=false;};
void giga_jack_stats(GigaJackStats &out);
