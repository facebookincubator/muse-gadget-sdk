/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaCapture.h"
#include "GigaMbedIO.h"
#include "voice/giga_voice.h"
#include <PDM.h>
#include <mbed.h>
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
extern "C" {volatile uint32_t g_pdm_aclk_hz=60000000,g_pdm_ckout_hz=2000000,g_pdm_hw_overruns=0;
volatile uint32_t g_pdm_hal_error=0,g_pdm_dma_error=0,g_pdm_dma_remaining=0,g_pdm_filter_status=0;}
static const auto epoch=std::chrono::steady_clock::now();
uint32_t millis(){return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-epoch).count();}
uint32_t us_ticker_read(){return FakePdm::micros;}
static std::atomic<uint32_t> generation{1},pressed{0},released{0},cancelled{0},framesSent{0};
static std::atomic<bool> voiceHeld{false},allowed{true};
bool giga_config_provisioned(){return true;}bool giga_config_unknown(){return false;}
uint32_t giga_config_generation(){return generation;}
bool giga_memory_admit(size_t,size_t){return true;}void *giga_alloc(size_t n){return malloc(n);}void giga_free(void*p){free(p);}
giga::muse::HeapSnapshot giga_heap_snapshot(){giga::muse::HeapSnapshot s;s.reserved=131072;return s;}
uint32_t giga::muse::HeapFreeEstimate(const giga::muse::HeapSnapshot &s) noexcept{return s.reserved;}
bool giga_voice_press(){if(!allowed)return false;voiceHeld=true;++pressed;return true;}
bool giga_voice_audio(const int16_t *p,size_t n){assert(p && n);if(!voiceHeld)return false;framesSent+=(uint32_t)n;return true;}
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
static GigaCaptureStatus state(){GigaCaptureStatus s;giga_capture_status(s);return s;}
template<class P>static void await(P p,unsigned ms=10000){auto end=std::chrono::steady_clock::now()+std::chrono::milliseconds(ms);while(!p()){if(std::chrono::steady_clock::now()>=end){auto s=state();std::fprintf(stderr,"timeout mode=%d error=%s frames=%u capture=%d stream=%d measured=%u sent=%u\n",(int)FakePdm::mode.load(),s.error,s.frames,s.capturing,s.streaming,s.measured_rate,(unsigned)framesSent.load());std::abort();}std::this_thread::sleep_for(std::chrono::milliseconds(2));}}
static void stop(){giga_capture_hold(false);await([](){return !state().capturing;});}
static void reset(int mode=FakePdm::Valid){stop();FakePdm::mode=mode;FakePdm::fast=false;FakePdm::beginOk=true;pressed=released=cancelled=framesSent=0;voiceHeld=false;allowed=true;}
static void start(){giga_capture_hold(true);await([](){return state().capturing;});}
int main(){
    assert(giga_capture_begin());std::this_thread::sleep_for(std::chrono::milliseconds(35));
    assert(FakePdm::starts==0 && !state().capturing && !strcmp(state().source,"shield_pdm"));
    start();await([](){return state().streaming;});await([](){return state().frames>=8192;});stop();
    assert(released==1 && framesSent>=4800 && state().measured_rate==16000 && state().overruns==0);
    assert(framesSent==state().frames-4096u+1600u); // includes the release's published FIFO tail
    reset(FakePdm::Transient);start();await([](){return state().frames>=8192;});stop();
    assert(pressed==0 && !strcmp(state().error,"no_audio_signal"));
    reset(FakePdm::Silent);start();await([](){return state().frames>=4096;});giga_capture_cancel();await([](){return !state().capturing;});
    assert(cancelled==0); // a cancelled pre-speech hold leaves the old reply alone
    reset(FakePdm::Silent);start();await([](){return state().frames>=8192;});stop();
    assert(pressed==0 && !strcmp(state().error,"no_audio_signal"));
    reset();start();await([](){return state().streaming;});giga_capture_cancel();await([](){return !state().capturing;});
    assert(cancelled>=1 && released==0 && !strcmp(state().error,"capture_cancelled"));
    reset();start();await([](){return state().streaming;});++generation;await([](){return !state().capturing;});stop();
    assert(cancelled>=1 && released==0);
    reset();start();await([](){return state().streaming;});allowed=false;await([](){return !state().capturing;});stop();
    assert(cancelled==0 && released==0 && !strcmp(state().error,"voice_ended"));
    reset(FakePdm::BadRate);start();await([](){return !state().capturing;});stop();
    assert(pressed==0 && !strcmp(state().error,"pdm_rate_mismatch"));
    reset(FakePdm::Stall);start();await([](){return !state().capturing;});stop();assert(!strcmp(state().error,"pdm_stalled"));
    reset();FakePdm::fast=true;unsigned sent=state().submitted;giga_capture_hold(true);
    await([&](){return state().submitted>sent;},15000);assert(state().frames==320000 && released==1);stop();
    reset();FakePdm::beginOk=false;giga_capture_hold(true);await([](){return !strcmp(state().error,"pdm_start_failed");});stop();
    // In a live call the same hold talks into the call, never a Wi-Fi note;
    // the sink is chosen once, at the capture's start.
    reset();callRoute=true;start();await([](){return state().streaming;});await([](){return state().frames>=8192;});stop();
    assert(callPressed==1 && callReleased==1 && callFrames>=4800 && pressed==0 && framesSent==0);
    reset();callRoute=true;start();await([](){return state().streaming;});callRoute=false;await([](){return !state().capturing;});stop();
    assert(!strcmp(state().error,"voice_ended") && pressed==0);   // the call ended mid-hold: the turn stops
    // After the call, holds are voice notes again.
    callRoute=false;reset();start();await([](){return state().streaming;});await([](){return state().frames>=8192;});stop();
    assert(pressed==1 && released==1 && callReleased==1);
    rtos::Thread::shutdown_all();
    puts("PASS PDM capture worker: no idle clock/capture; signed PCM; measured 16 kHz; speak/release; silence; cancel; owner; terminal; rate refusal; stall; cap; start failure; call sink");
}
