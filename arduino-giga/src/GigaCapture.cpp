/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "sdkconfig.h"
#if CONFIG_GIGA_MIC_JACK
#include "GigaCapture.h"
#include "GigaConfig.h"
#include "GigaMemory.h"
#include "GigaMbedIO.h"
#include "audio/giga_capture_logic.h"
#include "voice/giga_voice.h"
#include "GigaGadget.h"
#include <Arduino_AdvancedAnalog.h>
#include <mbed.h>
#include <atomic>
#include <string.h>
namespace {
using namespace mg_giga::audio;
rtos::Mutex statusMutex;
GigaCaptureStatus status;
rtos::Thread worker(osPriorityAboveNormal,4096,nullptr,"giga-mic");
std::atomic<bool> wanted{false};
std::atomic<uint32_t> pressSeq{0},cancelSeq{0};
int16_t *preroll=nullptr;
bool started=false;
constexpr uint32_t Wake=1;
void publish(bool recording,bool streaming,uint32_t frames,const Metrics &m,const char *error) {
    mbed::ScopedLock<rtos::Mutex> lock(statusMutex);
    status.capturing=recording;status.streaming=streaming;status.frames=frames;
    status.elapsed_ms=frames*1000u/Rate;
    status.level=m.level;status.peak=m.peak;status.bias_fraction=m.bias;
    status.bias_ok=m.biasOk;status.signal_ok=m.signalOk;status.error=error;
}
void run() {
    uint32_t seen=0;
    AdvancedADC adc(A7);
    Pcm16 converter;
    int16_t pcm[Block];
    for(;;) {
        uint32_t press=pressSeq.load(std::memory_order_acquire);
        if(!wanted.load(std::memory_order_acquire) || press==seen) {
            rtos::ThisThread::flags_wait_any(Wake);continue;
        }
        seen=press;
        const GigaVoiceSink &sink=giga_capture_sink();  // one destination for the whole capture
        uint32_t cancelled=cancelSeq.load(std::memory_order_acquire);
        uint32_t generation=giga_config_generation();
        uint32_t frames=0,preNext=0,preCount=0,lastBlock=0;
        bool stream=false,signal=false,failure=false,cancelVoice=true;
        Metrics metrics;
        const char *error="none";
        if(!giga_config_provisioned() || giga_config_unknown()) {error="pair_first";failure=true;}
        // The public DMA library allocates its 8 x 320-sample pool internally.
        // Leave far more than that pool plus context/allocator overhead.
        if(!failure && giga::muse::HeapFreeEstimate(giga_heap_snapshot())<32768u) {
            error="internal_heap_low";failure=true;
        }
        if(!failure && !adc.begin(AN_RESOLUTION_16,Rate,Block,8,true,AN_ADC_SAMPLETIME_64_5)) {
            adc.stop();error="adc_start_failed";failure=true;
        }
        if(failure) {publish(false,false,0,metrics,error);continue;}
        {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);++status.captures;}
        converter.reset();wipe(preroll,PreFrames*sizeof(int16_t));
        uint32_t began=millis();lastBlock=began;
        publish(true,false,0,metrics,"none");
        while(wanted.load(std::memory_order_acquire) && pressSeq.load(std::memory_order_acquire)==press) {
            uint32_t now=millis();
            if(cancelSeq.load(std::memory_order_acquire)!=cancelled ||
               giga_config_generation()!=generation || !giga_config_provisioned() || giga_config_unknown()) {
                failure=true;error="capture_cancelled";break;
            }
            if((uint32_t)(now-began)>=MaxMs || frames>=Rate*MaxMs/1000u)break;
            if(stream && !sink.accepting()) {failure=true;cancelVoice=false;error="voice_ended";break;}
            if(!adc.available()) {
                if((uint32_t)(now-lastBlock)>350u) {failure=true;error="adc_stalled";break;}
                rtos::ThisThread::flags_wait_any_for(Wake,std::chrono::milliseconds(2));continue;
            }
            SampleBuffer raw=adc.read();
            if(!raw || raw.size()!=Block || raw.get_flags(arduino::DMA_BUFFER_DISCONT)) {
                if(raw) {wipe(raw.data(),raw.bytes());raw.flush();raw.release();}
                {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);++status.overruns;}
                failure=true;error="adc_discontinuity";break;
            }
            metrics=converter.process(raw.data(),pcm,Block);
            wipe(raw.data(),raw.bytes());raw.flush();raw.release();
            lastBlock=millis();frames+=Block;signal=signal || metrics.signalOk;
            if(!stream) {
                memcpy(preroll+preNext*Block,pcm,sizeof(pcm));
                preNext=(preNext+1)%PreBlocks;if(preCount<PreBlocks)++preCount;
                // Keep 100 ms before the first usable signal. Never submit
                // an un-biased/silent jack or an always-on background stream.
                if(preCount==PreBlocks && metrics.biasOk && metrics.signalOk) {
                    if(!sink.press()) {failure=true;error="voice_not_ready";break;}
                    stream=true;
                    for(size_t i=0;i<PreBlocks;++i) {
                        size_t block=(preNext+i)%PreBlocks;
                        if(!sink.audio(preroll+block*Block,Block)) {failure=true;cancelVoice=false;error="voice_backlog";break;}
                    }
                    wipe(preroll,PreFrames*sizeof(int16_t));
                }
            } else if(!sink.audio(pcm,Block)) {failure=true;cancelVoice=false;error="voice_backlog";}
            wipe(pcm,sizeof(pcm));
            publish(true,stream,frames,metrics,error);
            if(failure)break;
        }
        adc.stop();wipe(pcm,sizeof(pcm));wipe(preroll,PreFrames*sizeof(int16_t));
        if(cancelSeq.load(std::memory_order_acquire)!=cancelled || giga_config_generation()!=generation) {
            failure=true;cancelVoice=true;error="capture_cancelled";
        }
        if(!failure && signal && frames<Rate*MinMs/1000u) {failure=true;error="too_short";}
        else if(!failure && (!stream || !signal)) {
            failure=true;error=metrics.biasOk?"no_audio_signal":"input_needs_bias";
        }
        if(stream) {
            if(failure && cancelVoice)sink.cancel();
            else if(!failure)sink.release();
        }
        {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);
         if(failure)++status.discarded;else ++status.submitted;}
        publish(false,false,frames,metrics,error);
    }
}
}
bool giga_capture_begin() {
    if(started)return true;
    if(!giga_memory_admit(PreFrames*sizeof(int16_t)))return false;
    preroll=static_cast<int16_t *>(giga_alloc(PreFrames*sizeof(int16_t)));
    if(!preroll)return false;
    wipe(preroll,PreFrames*sizeof(int16_t));
    if(worker.start(run)!=osOK) {giga_free(preroll);preroll=nullptr;return false;}
    started=true;mbed::ScopedLock<rtos::Mutex> lock(statusMutex);status.ready=true;status.source="jack_adc";return true;
}
void giga_capture_hold(bool down) {
    if(!started)return;
    bool previous=wanted.exchange(down,std::memory_order_acq_rel);
    if(down && !previous)pressSeq.fetch_add(1,std::memory_order_release);
    {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);status.held=down;}
    worker.flags_set(Wake);
}
void giga_capture_cancel() {
    if(!started)return;
    wanted.store(false,std::memory_order_release);cancelSeq.fetch_add(1,std::memory_order_release);
    {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);status.held=false;}
    worker.flags_set(Wake);
}
void giga_capture_status(GigaCaptureStatus &out) {
    {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);out=status;}
    if(started)out.stack_peak=worker.max_stack();
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
    out.dcache_enabled=(SCB->CCR&SCB_CCR_DC_Msk)!=0;
#endif
}
#endif // CONFIG_GIGA_MIC_JACK
