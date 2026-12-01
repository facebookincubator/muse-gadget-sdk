/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
namespace mg_giga {
// Caller serializes access. Only complete lines enter the transmit ring;
// overflow drops a whole line, never overwrites unread bytes.
class LogLines {
public:
    static constexpr size_t kQueueBytes=8192,kLineBytes=4096;
    size_t append(const uint8_t *data,size_t n) {
        if(!data && n)return 0;
        for(size_t i=0;i<n;++i) {
            uint8_t c=data[i];
            if(c=='\n') {
                if(overflow_ || used_+1>kQueueBytes-count_)++dropped_;
                else {
                    for(size_t j=0;j<used_;++j)push(line_[j]);
                    push('\n');
                }
                memset(line_,0,used_);used_=0;overflow_=false;
            } else if(used_<kLineBytes)line_[used_++]=c;
            else overflow_=true;
        }
        return n;
    }
    size_t take(uint8_t *out,size_t cap) {
        if(!out)return 0;
        size_t n=count_<cap?count_:cap;
        for(size_t i=0;i<n;++i) {out[i]=queue_[head_];queue_[head_]=0;head_=(head_+1)%kQueueBytes;}
        count_-=n;return n;
    }
    void clear() {
        bool partial=used_!=0 || overflow_;
        memset(queue_,0,sizeof(queue_));memset(line_,0,used_);
        head_=count_=used_=0;overflow_=partial;
    }
    // Discard output while the port is closed, remembering its line boundary.
    // Reopening halfway through print() must not publish that line's tail.
    void discard_piece(const uint8_t *data,size_t n) {
        clear();
        if(!data)return;
        for(size_t i=0;i<n;++i)overflow_=data[i]!='\n';
    }
    void discard_stalled() {if(count_ || used_)++dropped_;clear();}
    size_t pending() const {return count_;}
    uint32_t dropped() const {return dropped_;}
private:
    void push(uint8_t c) {queue_[(head_+count_)%kQueueBytes]=c;++count_;}
    uint8_t queue_[kQueueBytes]{},line_[kLineBytes]{};
    size_t head_=0,count_=0,used_=0;
    bool overflow_=false;
    uint32_t dropped_=0;
};
}
