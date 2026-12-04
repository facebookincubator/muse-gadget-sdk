/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "sdkconfig.h"
#if !CONFIG_GIGA_MIC_JACK
#include "GigaCapture.h"
#include "GigaConfig.h"
#include "GigaMemory.h"
#include "GigaMbedIO.h"
#include "audio/giga_pdm_capture_logic.h"
#include "voice/giga_voice.h"
#include "GigaGadget.h"
#include <PDM.h>
#include <mbed.h>
#include <atomic>
#include <string.h>
extern "C" {extern volatile uint32_t g_pdm_aclk_hz,g_pdm_ckout_hz,g_pdm_hw_overruns;}
// Driver error details come from the isolated PDM library's per-session
// PDM.diagnostics() (patches/arduino-pdm-giga-4.6.0-secure.patch). Any HAL
// error callback still fails the capture (g_pdm_hw_overruns moves): no class
// of DFSDM/DMA error is tolerated.
namespace {
using namespace mg_giga::audio;
rtos::Mutex statusMutex;
GigaCaptureStatus status;
rtos::Thread worker(osPriorityAboveNormal,4096,nullptr,"giga-pdm");
std::atomic<bool> wanted{false},irqActive{false};
std::atomic<uint32_t> pressSeq{0},cancelSeq{0},dropped{0};
std::atomic<uint32_t> irqCallbacks{0},irqAccepted{0},fifoFull{0},badBuffer{0},lastAvailable{0},lastRead{0};
std::atomic<uint32_t> firstCallbackUs{0},lastCallbackUs{0};
PdmFifo fifo;
PcmPreroll preroll;
PdmBlock *discard=nullptr;
bool started=false;
constexpr uint32_t Wake=1;
// Called by the stock PDM DMA path. Drain its complete read buffer while
// still in that callback, then publish one fixed SPSC slot. No network,
// mutex, allocator or RTOS API is called here.
void received() {
    if(!irqActive.load(std::memory_order_acquire))return;
    uint32_t stamp=us_ticker_read();
    if(irqCallbacks.fetch_add(1,std::memory_order_relaxed)==0)firstCallbackUs.store(stamp,std::memory_order_relaxed);
    lastCallbackUs.store(stamp,std::memory_order_relaxed);
    int bytes=PDM.available();lastAvailable.store(bytes>0?(uint32_t)bytes:0,std::memory_order_relaxed);
    if(bytes<=0) {badBuffer.fetch_add(1,std::memory_order_relaxed);dropped.fetch_add(1,std::memory_order_relaxed);return;}
    PdmBlock *slot=fifo.write_slot();
    bool bad=bytes!=(int)(PdmFrames*sizeof(int16_t));
    PdmBlock *target=slot && !bad?slot:discard;
    int got=PDM.read(target->pcm,PdmFrames*sizeof(int16_t));
    lastRead.store(got>0?(uint32_t)got:0,std::memory_order_relaxed);
    if(!slot || bad || got!=(int)(PdmFrames*sizeof(int16_t))) {
        if(!slot)fifoFull.fetch_add(1,std::memory_order_relaxed);
        if(bad || got!=(int)(PdmFrames*sizeof(int16_t)))badBuffer.fetch_add(1,std::memory_order_relaxed);
        wipe(target->pcm,sizeof(target->pcm));dropped.fetch_add(1,std::memory_order_relaxed);return;
    }
    irqAccepted.fetch_add(1,std::memory_order_relaxed);
    slot->timestamp_us=stamp;fifo.wrote();
}
void publish(bool recording,bool streaming,uint32_t frames,uint32_t blocks,uint32_t measured,
             const Metrics &m,const char *error) {
    uint32_t now=millis();static uint32_t lastStackScan=0;
    mbed::ScopedLock<rtos::Mutex> lock(statusMutex);
    if(!recording || (uint32_t)(now-lastStackScan)>=1000u) {status.stack_peak=worker.max_stack();lastStackScan=now;}
    status.capturing=recording;status.streaming=streaming;status.frames=frames;
    status.elapsed_ms=frames*1000u/Rate;status.callback_blocks=blocks;status.measured_rate=measured;
    status.pdm_aclk_hz=g_pdm_aclk_hz;status.pdm_clock_hz=g_pdm_ckout_hz;
    status.fifo_overruns=dropped.load(std::memory_order_acquire);status.driver_overruns=PDM.overruns();
    PDMDiagnostics diag{};PDM.diagnostics(diag);
    // hal/dma codes: the HAL ErrorCode values of the session's first error;
    // dma_remaining: NDTR then; filter_status: 1 once a fatal error stopped it.
    status.hal_errors=g_pdm_hw_overruns;status.hal_error_code=diag.first_dfsdm_error;status.dma_error_code=diag.first_dma_error;
    status.dma_remaining=diag.first_ndtr;status.filter_status=diag.fatal?1u:0u;
    status.irq_callbacks=irqCallbacks.load(std::memory_order_acquire);status.irq_accepted=irqAccepted.load(std::memory_order_acquire);
    status.fifo_full=fifoFull.load(std::memory_order_acquire);status.bad_buffer=badBuffer.load(std::memory_order_acquire);
    status.last_available=lastAvailable.load(std::memory_order_acquire);status.last_read=lastRead.load(std::memory_order_acquire);
    status.irq_first_us=firstCallbackUs.load(std::memory_order_acquire);status.irq_last_us=lastCallbackUs.load(std::memory_order_acquire);
    status.buffer_bytes=PDM.getBufferSize();
    status.level=m.level;status.peak=m.peak;status.bias_fraction=0.5f;
    status.bias_ok=blocks!=0;status.signal_ok=m.signalOk;status.error=error;
}
void run() {
    uint32_t seen=0;
    Pcm16 converter;int16_t pcm[PdmFrames];
    for(;;) {
        uint32_t press=pressSeq.load(std::memory_order_acquire);
        if(!wanted.load(std::memory_order_acquire) || press==seen) {
            rtos::ThisThread::flags_wait_any(Wake);continue;
        }
        seen=press;uint32_t cancelled=cancelSeq.load(std::memory_order_acquire);
        const GigaVoiceSink &sink=giga_capture_sink();  // one destination for the whole capture
        uint32_t generation=giga_config_generation(),frames=0,blocks=0,measured=0;
        uint32_t firstUs=0,dropStart=dropped.load(std::memory_order_acquire),hwStart=g_pdm_hw_overruns;
        bool stream=false,signal=false,failure=false,cancelVoice=true;unsigned signalBlocks=0;
        Metrics metrics;const char *error="none";
        if(!giga_config_provisioned() || giga_config_unknown()) {publish(false,false,0,0,0,metrics,"pair_first");continue;}
        if(giga::muse::HeapFreeEstimate(giga_heap_snapshot())<16384u) {publish(false,false,0,0,0,metrics,"internal_heap_low");continue;}
        fifo.clear();preroll.clear();converter.reset();wipe(discard,sizeof(PdmBlock));
        irqCallbacks=0;irqAccepted=0;fifoFull=0;badBuffer=0;lastAvailable=0;lastRead=0;
        firstCallbackUs=0;lastCallbackUs=0;
        PDM.onReceive(received);PDM.setGain(12);
        irqActive.store(true,std::memory_order_release);
        if(!PDM.begin(1,Rate)) {
            irqActive.store(false,std::memory_order_release);PDM.end();
            fifo.clear();preroll.clear();wipe(discard,sizeof(PdmBlock));wipe(pcm,sizeof(pcm));
            publish(false,false,0,0,0,metrics,"pdm_start_failed");continue;
        }
        {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);++status.captures;}
        uint32_t began=millis(),lastBlock=began;publish(true,false,0,0,0,metrics,"none");
        while(wanted.load(std::memory_order_acquire) && pressSeq.load(std::memory_order_acquire)==press) {
            uint32_t now=millis();
            if(cancelSeq.load(std::memory_order_acquire)!=cancelled || giga_config_generation()!=generation ||
               !giga_config_provisioned() || giga_config_unknown()) {failure=true;error="capture_cancelled";break;}
            if((uint32_t)(now-began)>=MaxMs || frames>=Rate*MaxMs/1000u)break;
            if(stream && !sink.accepting()) {failure=true;cancelVoice=false;error="voice_ended";break;}
            if(dropped.load(std::memory_order_acquire)!=dropStart || PDM.overruns() || g_pdm_hw_overruns!=hwStart) {
                {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);++status.overruns;}
                failure=true;error="pdm_overrun";break;
            }
            PdmBlock *block=fifo.read_slot();
            if(!block) {
                if((uint32_t)(now-lastBlock)>500u) {failure=true;error="pdm_stalled";break;}
                rtos::ThisThread::flags_wait_any_for(Wake,std::chrono::milliseconds(2));continue;
            }
            uint32_t stamp=block->timestamp_us;
            memcpy(pcm,block->pcm,sizeof(pcm));wipe(block->pcm,sizeof(block->pcm));fifo.read_done();
            if(!blocks)firstUs=stamp;++blocks;
            if(blocks>1 && stamp!=firstUs)measured=(uint32_t)(((uint64_t)(blocks-1)*PdmFrames*1000000u)/(uint32_t)(stamp-firstUs));
            lastBlock=millis();frames+=PdmFrames;
            if(blocks<=3) { // microphone/filter settling: not speech or pre-roll
                wipe(pcm,sizeof(pcm));converter.reset();preroll.clear();
                publish(true,false,frames,blocks,measured,metrics,"none");continue;
            }
            metrics=converter.process_signed(pcm,pcm,PdmFrames);signal=signal || metrics.signalOk;
            signalBlocks=metrics.signalOk?signalBlocks+1:0;
            // A longer timestamp window avoids a false failure from one
            // low-priority interrupt arriving a little late at startup.
            if(blocks>=8 && (measured<15680u || measured>16320u)) {failure=true;error="pdm_rate_mismatch";break;}
            if(!stream) {
                preroll.append(pcm,PdmFrames);
                if(blocks>=8 && signalBlocks>=2) {
                    if(!sink.press()) {failure=true;error="voice_not_ready";break;}
                    stream=true;size_t count=0;const int16_t *part=preroll.first(count);
                    if(count && !sink.audio(part,count)) {failure=true;cancelVoice=false;error="voice_backlog";}
                    if(!failure) {part=preroll.second(count);if(count && !sink.audio(part,count)) {failure=true;cancelVoice=false;error="voice_backlog";}}
                    preroll.clear();
                }
            } else if(!sink.audio(pcm,PdmFrames)) {failure=true;cancelVoice=false;error="voice_backlog";}
            wipe(pcm,sizeof(pcm));publish(true,stream,frames,blocks,measured,metrics,error);
            if(failure)break;
        }
        irqActive.store(false,std::memory_order_release);
        bool overrun=dropped.load(std::memory_order_acquire)!=dropStart || PDM.overruns() || g_pdm_hw_overruns!=hwStart;
        PDM.end(); // clock/DMA stopped: the published FIFO is now a bounded snapshot
        if(overrun && !failure) {failure=true;error="pdm_overrun";mbed::ScopedLock<rtos::Mutex> lock(statusMutex);++status.overruns;}
        if(cancelSeq.load(std::memory_order_acquire)!=cancelled || giga_config_generation()!=generation) {
            failure=true;cancelVoice=true;error="capture_cancelled";
        }
        // A normal release includes the PCM already published before the mic
        // stopped. Do not clip the last word; never drain on cancellation.
        if(!failure && stream) {
            for(size_t drained=0;drained<PdmSlots && frames<Rate*MaxMs/1000u;++drained) {
                PdmBlock *tail=fifo.read_slot();if(!tail)break;
                if(cancelSeq.load(std::memory_order_acquire)!=cancelled || giga_config_generation()!=generation) {
                    failure=true;cancelVoice=true;error="capture_cancelled";break;
                }
                memcpy(pcm,tail->pcm,sizeof(pcm));wipe(tail->pcm,sizeof(tail->pcm));fifo.read_done();
                metrics=converter.process_signed(pcm,pcm,PdmFrames);frames+=PdmFrames;++blocks;
                if(!sink.audio(pcm,PdmFrames)) {failure=true;cancelVoice=false;error="voice_backlog";break;}
                wipe(pcm,sizeof(pcm));
            }
        }
        fifo.clear();preroll.clear();wipe(discard,sizeof(PdmBlock));wipe(pcm,sizeof(pcm));
        if(!failure && !frames) {failure=true;error="no_audio_samples";}
        else if(!failure && signal && frames<Rate*MinMs/1000u) {failure=true;error="too_short";}
        else if(!failure && (!stream || !signal)) {failure=true;error="no_audio_signal";}
        if(stream) {if(failure && cancelVoice)sink.cancel();else if(!failure)sink.release();}
        {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);if(failure)++status.discarded;else ++status.submitted;}
        publish(false,false,frames,blocks,measured,metrics,error);
    }
}
}
bool giga_capture_begin() {
    if(started)return true;
    constexpr size_t bytes=(PdmSlots+1)*sizeof(PdmBlock)+PreFrames*sizeof(int16_t);
    if(!giga_memory_admit(bytes))return false;
    auto *mem=static_cast<uint8_t *>(giga_alloc(bytes));if(!mem)return false;wipe(mem,bytes);
    fifo.init(reinterpret_cast<PdmBlock *>(mem));discard=reinterpret_cast<PdmBlock *>(mem)+PdmSlots;
    preroll.init(reinterpret_cast<int16_t *>(mem+(PdmSlots+1)*sizeof(PdmBlock)));
    // Allocates the PDM buffers, but does not clock/sample the microphone.
    PDM.setBufferSize(PdmFrames*sizeof(int16_t));
    if(worker.start(run)!=osOK) {giga_free(mem);return false;}
    started=true;mbed::ScopedLock<rtos::Mutex> lock(statusMutex);status.ready=true;status.source="shield_pdm";return true;
}
void giga_capture_hold(bool down) {
    if(!started)return;bool previous=wanted.exchange(down,std::memory_order_acq_rel);
    if(down && !previous)pressSeq.fetch_add(1,std::memory_order_release);
    {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);status.held=down;}worker.flags_set(Wake);
}
void giga_capture_cancel() {
    if(!started)return;wanted=false;cancelSeq.fetch_add(1,std::memory_order_release);
    {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);status.held=false;}worker.flags_set(Wake);
}
void giga_capture_status(GigaCaptureStatus &out) {
    {mbed::ScopedLock<rtos::Mutex> lock(statusMutex);out=status;}
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
    out.dcache_enabled=(SCB->CCR&SCB_CCR_DC_Msk)!=0;
#endif
}
#endif
