/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
constexpr int A7=83,AN_RESOLUTION_16=4,AN_ADC_SAMPLETIME_64_5=64;
namespace arduino {constexpr uint32_t DMA_BUFFER_DISCONT=4;}
namespace FakeAdc {
enum Mode {Valid,Silent,NoBias,Discontinuity,Stall};
inline std::atomic<int> mode{Valid};
inline std::atomic<bool> fast{false},beginOk{true};
inline std::atomic<unsigned> starts{0},stops{0},reads{0},maxBlocks{UINT32_MAX};
}
class FakeBuffer {
    std::array<uint16_t,320> data_{};bool gap_=false;
public:
    void fill(int mode) {
        gap_=mode==FakeAdc::Discontinuity;
        for(size_t i=0;i<data_.size();++i)data_[i]=mode==FakeAdc::NoBias?0:
            mode==FakeAdc::Silent?32768:(uint16_t)(32768+(i%16<8?6000:-6000));
    }
    operator bool() const{return true;}
    size_t size() const{return data_.size();}size_t bytes() const{return data_.size()*2;}
    uint16_t *data(){return data_.data();}
    bool get_flags(uint32_t mask){return gap_ && (mask&arduino::DMA_BUFFER_DISCONT);}
    void release(){}
    void flush(){}
};
using SampleBuffer=FakeBuffer &;
class AdvancedADC {
    bool active_=false;FakeBuffer b_;unsigned blocks_=0;
    std::chrono::steady_clock::time_point next_;
public:
    explicit AdvancedADC(int){}
    int begin(uint32_t resolution,uint32_t rate,size_t block,size_t depth,bool start,int) {
        ++FakeAdc::starts;
        if(!FakeAdc::beginOk || resolution!=4 || rate!=16000 || block!=320 || depth!=8 || !start)return 0;
        active_=true;blocks_=0;next_=std::chrono::steady_clock::now()+std::chrono::milliseconds(20);return 1;
    }
    bool available(){return active_ && blocks_<FakeAdc::maxBlocks && FakeAdc::mode!=FakeAdc::Stall &&
        (FakeAdc::fast || std::chrono::steady_clock::now()>=next_);}
    SampleBuffer read(){b_.fill(FakeAdc::mode);++FakeAdc::reads;++blocks_;next_+=std::chrono::milliseconds(20);return b_;}
    int stop(){active_=false;++FakeAdc::stops;return 1;}
};
