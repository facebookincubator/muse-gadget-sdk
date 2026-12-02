/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Exercises the real GigaCapture.cpp control loop with synthetic ADC/RTOS
// adapters. No USB, microphone, network, credentials or Muse account calls.
#include "GigaCapture.h"
#include "GigaMbedIO.h"
#include "GigaConfig.h"
#include "voice/giga_voice.h"
#include <Arduino_AdvancedAnalog.h>
#include <mbed.h>
#include <assert.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
static const auto epoch=std::chrono::steady_clock::now();
uint32_t millis(){return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-epoch).count();}
static std::atomic<uint32_t> generation{1},freeHeap{131072},pressed{0},released{0},cancelled{0},audioFrames{0};
static std::atomic<bool> provisioned{true},allowed{true},voiceHeld{false},backlogFail{false};
bool giga_config_provisioned(){return provisioned;}
bool giga_config_unknown(){return false;}
uint32_t giga_config_generation(){return generation;}
bool giga_memory_admit(size_t,size_t){return true;}
void *giga_alloc(size_t n){return malloc(n);}
void giga_free(void *p){free(p);}
giga::muse::HeapSnapshot giga_heap_snapshot(){giga::muse::HeapSnapshot s;s.reserved=freeHeap;return s;}
uint32_t giga::muse::HeapFreeEstimate(const giga::muse::HeapSnapshot &h) noexcept{return h.reserved-h.current;}
bool giga_voice_press(){if(!allowed)return false;++pressed;voiceHeld=true;return true;}
bool giga_voice_audio(const int16_t *p,size_t n){assert(p && n);if(!voiceHeld || backlogFail)return false;audioFrames+=(uint32_t)n;return true;}
bool giga_voice_accepting_audio(){return voiceHeld && allowed;}
void giga_voice_release(){if(voiceHeld.exchange(false))++released;}
void giga_voice_cancel(){voiceHeld=false;++cancelled;}
// The live call's sink (GigaGadget.h): a hold while a call is on talks into it.
static std::atomic<bool> callRoute{false},callHeld{false};
static std::atomic<uint32_t> callPressed{0},callReleased{0},callCancelled{0},callFrames{0};
bool giga_gadget_call_route(){return callRoute;}
bool giga_gadget_ptt_press(){if(!callRoute)return false;callHeld=true;++callPressed;return true;}
bool giga_gadget_ptt_audio(const int16_t *p,size_t n){assert(p && n);if(!callHeld)return false;callFrames+=(uint32_t)n;return true;}
bool giga_gadget_ptt_accepting(){return callHeld && callRoute;}
void giga_gadget_ptt_release(){if(callHeld.exchange(false))++callReleased;}
void giga_gadget_ptt_cancel(){callHeld=false;++callCancelled;}
static GigaCaptureStatus snapshot(){GigaCaptureStatus s;giga_capture_status(s);return s;}
template<class P> static void await(P p,unsigned timeout=2000) {
    auto end=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeout);
    while(!p()) {assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(2));}
}
static void begin(){giga_capture_hold(true);await([](){return snapshot().capturing;});}
static void end(){giga_capture_hold(false);await([](){return !snapshot().capturing;});}
static void sleep(unsigned ms){std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
static void reset(int mode=FakeAdc::Valid) {
    end();FakeAdc::mode=mode;FakeAdc::fast=false;FakeAdc::beginOk=true;FakeAdc::maxBlocks=UINT32_MAX;
    provisioned=true;allowed=true;backlogFail=false;freeHeap=131072;
    pressed=released=cancelled=audioFrames=0;voiceHeld=false;
}
int main() {
    assert(giga_capture_begin());assert(giga_capture_begin());sleep(35);
    assert(snapshot().ready && !snapshot().capturing && FakeAdc::starts==0 && FakeAdc::reads==0 && pressed==0);
    reset();begin();await([](){return snapshot().streaming;});sleep(350);end();
    assert(released==1 && audioFrames>=4800 && snapshot().submitted==1 && !voiceHeld);
    unsigned stops=FakeAdc::stops;unsigned reads=FakeAdc::reads;sleep(40);
    assert(FakeAdc::stops==stops && FakeAdc::reads==reads); // idle is not an open microphone
    reset();FakeAdc::maxBlocks=2;begin();await([](){return snapshot().frames==640;});end();
    assert(pressed==0 && released==0 && !strcmp(snapshot().error,"too_short"));
    reset(FakeAdc::NoBias);begin();sleep(360);end();
    assert(!snapshot().bias_ok && !strcmp(snapshot().error,"input_needs_bias") && pressed==0);
    reset(FakeAdc::Silent);begin();sleep(360);end();
    assert(snapshot().bias_ok && !snapshot().signal_ok && !strcmp(snapshot().error,"no_audio_signal") && pressed==0);
    reset();begin();await([](){return snapshot().streaming;});giga_capture_cancel();await([](){return !snapshot().capturing;});
    assert(cancelled>=1 && released==0 && !strcmp(snapshot().error,"capture_cancelled"));
    reset(FakeAdc::Discontinuity);begin();await([](){return !snapshot().capturing;});end();
    assert(snapshot().overruns>=1 && !strcmp(snapshot().error,"adc_discontinuity") && released==0);
    reset();begin();await([](){return snapshot().streaming;});++generation;await([](){return !snapshot().capturing;});end();
    assert(cancelled>=1 && released==0 && !strcmp(snapshot().error,"capture_cancelled"));
    reset();begin();await([](){return snapshot().streaming;});backlogFail=true;await([](){return !snapshot().capturing;});end();
    assert(cancelled==0 && released==0 && !strcmp(snapshot().error,"voice_backlog"));
    reset();begin();await([](){return snapshot().streaming;});allowed=false;await([](){return !snapshot().capturing;});end();
    assert(cancelled==0 && released==0 && !strcmp(snapshot().error,"voice_ended"));
    reset();allowed=false;begin();await([](){return !snapshot().capturing;});end();
    assert(pressed==0 && !strcmp(snapshot().error,"voice_not_ready"));
    reset();provisioned=false;unsigned starts=FakeAdc::starts;
    giga_capture_hold(true);await([](){return !strcmp(snapshot().error,"pair_first");});end();
    assert(FakeAdc::starts==starts && pressed==0);
    reset();freeHeap=16384;starts=FakeAdc::starts;
    giga_capture_hold(true);await([](){return !strcmp(snapshot().error,"internal_heap_low");});end();
    assert(FakeAdc::starts==starts);
    reset(FakeAdc::Stall);begin();await([](){return !snapshot().capturing;});end();
    assert(!strcmp(snapshot().error,"adc_stalled") && released==0);
    reset();FakeAdc::fast=true;starts=FakeAdc::starts;unsigned sent=snapshot().submitted;
    giga_capture_hold(true);await([&](){return snapshot().submitted>sent;});
    assert(snapshot().frames==320000 && released==1 && FakeAdc::starts==starts+1);
    sleep(30);assert(FakeAdc::starts==starts+1); // max hold cannot restart while a finger stays down
    end();
    reset();FakeAdc::beginOk=false;giga_capture_hold(true);
    await([](){return !strcmp(snapshot().error,"adc_start_failed");});end();assert(!snapshot().capturing);
    rtos::Thread::shutdown_all();
    puts("PASS: real capture loop — no idle sampling; WAV feed/release; short hold; bias/silence guard; cancel; DMA gap; owner change; backlog; not ready; heap gate; stall; 20 s cap; ADC failure");
}
