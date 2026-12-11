/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stdint.h>
namespace giga::wifi {
// Radio success must not resume the old saved network before the atomic
// pairing/Wi-Fi commit. A durable new generation OR an explicit commit
// completion (including failure) releases the network worker.
class CommitBarrier {
public:
    void joined(uint32_t generation) {generation_=generation;waiting_=true;}
    bool waiting(uint32_t generation) const {return waiting_ && generation==generation_;}
    void completed() {waiting_=false;}
private:
    uint32_t generation_=0;bool waiting_=false;
};
}
