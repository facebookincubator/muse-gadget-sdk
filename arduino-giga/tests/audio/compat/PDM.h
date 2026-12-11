/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Host stand-in for the isolated, patched GIGA PDM library
// (patches/arduino-pdm-giga-4.6.0-secure.patch): the same PDMClass surface
// GigaCapturePdm.cpp uses, with a producer thread playing the DMA callback
// (one 1024-byte block of 512 mono samples per 32 ms, published like the
// patched driver: available() == read() == 1024 inside onReceive).
// Recovered 2026-11-30 (the original mock was not recoverable): see
// RECOVERY_MANIFEST. Test-only; never part of the firmware.
#pragma once
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>

uint32_t us_ticker_read();

struct PDMDiagnostics {
    uint32_t halves=0,errors=0,regular_overruns=0,injected_overruns=0;
    uint32_t dma_transfer=0,dma_fifo=0,dma_direct_mode=0,other=0;
    uint32_t first_dfsdm_error=0,first_dma_error=0,first_halves=0,first_ndtr=0;
    uint32_t first_par=0,first_m0ar=0,buffer_address=0;
    bool first_stream_enabled=false,fatal=false;
};

namespace FakePdm {
enum : int {Valid=0,Silent=1,BadRate=2,Stall=3,Transient=4};
inline std::atomic<int> mode{Valid};
inline std::atomic<bool> fast{false},beginOk{true};
inline std::atomic<uint32_t> starts{0},micros{0};
}

class PDMClass {
public:
    int begin(int channels,int rate) {
        end();
        if(channels!=1 || rate!=16000 || !FakePdm::beginOk.load())return 0;
        ++FakePdm::starts;
        running_=true;sample_=0;blocks_=0;
        producer_=std::thread([this](){produce();});
        return 1;
    }
    void end() {
        running_=false;
        if(producer_.joinable())producer_.join();
        std::lock_guard<std::mutex> lock(m_);
        std::memset(block_,0,sizeof(block_));avail_=0;
    }
    int available() {std::lock_guard<std::mutex> lock(m_);return (int)avail_;}
    int read(void *out,size_t n) {
        std::lock_guard<std::mutex> lock(m_);
        size_t take=n<avail_?n:avail_;
        std::memcpy(out,block_,take);
        std::memset(block_,0,sizeof(block_));avail_=0;
        return (int)take;
    }
    void onReceive(void (*fn)()) {fn_=fn;}
    void setGain(int gain) {gain_=gain;}
    void setBufferSize(int bytes) {if(!running_)size_=bytes;}
    size_t getBufferSize() {return (size_t)size_;}
    uint32_t overruns() const {return 0;}
    void diagnostics(PDMDiagnostics &out) {out=PDMDiagnostics{};}
    ~PDMClass() {end();}
private:
    void produce() {
        while(running_.load()) {
            const int m=FakePdm::mode.load();
            if(m==FakePdm::Stall && blocks_>=10) {std::this_thread::sleep_for(std::chrono::milliseconds(2));continue;}
            {
                std::lock_guard<std::mutex> lock(m_);
                for(size_t i=0;i<512;++i,++sample_) {
                    double v=0;
                    if(m==FakePdm::Valid || m==FakePdm::BadRate || m==FakePdm::Stall)
                        v=3000.0*std::sin(2.0*3.14159265358979*440.0*(double)sample_/16000.0);
                    else if(m==FakePdm::Transient && sample_<1536)
                        v=8000.0*std::exp(-(double)sample_/400.0);  // power-up settling only
                    block_[i]=(int16_t)v;
                }
                avail_=1024;
            }
            FakePdm::micros+=m==FakePdm::BadRate?40000u:32000u;  // 12.8 kHz when BadRate
            ++blocks_;
            if(fn_)fn_();
            std::this_thread::sleep_for(std::chrono::milliseconds(FakePdm::fast.load()?4:32));
        }
    }
    std::thread producer_;
    std::mutex m_;
    std::atomic<bool> running_{false};
    void (*fn_)()=nullptr;
    int16_t block_[512]={};
    size_t avail_=0;
    uint64_t sample_=0;
    uint32_t blocks_=0;
    int gain_=0,size_=1024;
};
inline PDMClass PDM;
