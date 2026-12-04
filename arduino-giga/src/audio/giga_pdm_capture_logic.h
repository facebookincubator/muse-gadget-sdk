/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include "giga_capture_logic.h"
#include <atomic>
#include <string.h>
namespace mg_giga::audio {
constexpr size_t PdmFrames=512,PdmSlots=8;
struct PdmBlock {uint32_t timestamp_us=0;int16_t pcm[PdmFrames];};
// Producer: PDM ISR. Consumer: capture worker. A slot is returned only after
// its PCM is copied/wiped; no allocation, lock, network or RTOS calls in ISR.
class PdmFifo {
    PdmBlock *mem_=nullptr;
    std::atomic<uint32_t> head_{0},tail_{0};
public:
    void init(PdmBlock *mem) {mem_=mem;head_=0;tail_=0;}
    PdmBlock *write_slot() {
        uint32_t h=head_.load(std::memory_order_relaxed);
        if(!mem_ || h-tail_.load(std::memory_order_acquire)>=PdmSlots)return nullptr;
        return mem_+(h&(PdmSlots-1));
    }
    void wrote() {head_.fetch_add(1,std::memory_order_release);}
    PdmBlock *read_slot() {
        uint32_t t=tail_.load(std::memory_order_relaxed);
        if(t==head_.load(std::memory_order_acquire))return nullptr;
        return mem_+(t&(PdmSlots-1));
    }
    void read_done() {tail_.fetch_add(1,std::memory_order_release);}
    void clear() {if(mem_)wipe(mem_,PdmSlots*sizeof(PdmBlock));head_=0;tail_=0;}
};
class PcmPreroll {
    int16_t *mem_=nullptr;size_t next_=0,count_=0;
public:
    void init(int16_t *mem) {mem_=mem;clear();}
    void clear() {if(mem_)wipe(mem_,PreFrames*sizeof(int16_t));next_=count_=0;}
    void append(const int16_t *pcm,size_t n) {
        for(size_t i=0;i<n;++i) {mem_[next_]=pcm[i];next_=(next_+1)%PreFrames;if(count_<PreFrames)++count_;}
    }
    size_t size() const{return count_;}
    const int16_t *first(size_t &n) const {
        size_t start=count_==PreFrames?next_:0;
        n=count_<PreFrames?count_:PreFrames-start;return mem_+start;
    }
    const int16_t *second(size_t &n) const {n=count_==PreFrames?next_:0;return mem_;}
};
}
