/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaLogLines.h"
#include <cassert>
#include <cstring>
#include <cstdio>
#include <string>
static void put(mg_giga::LogLines &q,const std::string &s) {
    assert(q.append(reinterpret_cast<const uint8_t *>(s.data()),s.size())==s.size());
}
static std::string drain(mg_giga::LogLines &q) {
    std::string s;uint8_t bytes[64];size_t n;
    while((n=q.take(bytes,sizeof bytes)))s.append(reinterpret_cast<char *>(bytes),n);
    return s;
}
int main() {
    mg_giga::LogLines q;
    put(q,"MG_GIGA ");assert(q.pending()==0);
    put(q,"STATUS ok=1\n");assert(drain(q)=="MG_GIGA STATUS ok=1\n");
    put(q,std::string(mg_giga::LogLines::kLineBytes+1,'x')+"\n");
    assert(q.dropped()==1 && q.pending()==0);
    put(q,"after_overflow\n");assert(drain(q)=="after_overflow\n");
    std::string a(3000,'a'),b(3000,'b'),c(3000,'c');
    put(q,a+"\n");put(q,b+"\n");put(q,c+"\n");
    assert(q.dropped()==2 && drain(q)==a+"\n"+b+"\n");
    for(unsigned round=0;round<10000;++round) {
        std::string message="MG_GIGA STATUS frame="+std::to_string(round)+"\n";
        put(q,message);assert(drain(q)==message);
    }
    put(q,"partial");q.clear();put(q," tail\n");put(q,"fresh\n");assert(drain(q)=="fresh\n");
    assert(q.dropped()==3);
    q.discard_piece(reinterpret_cast<const uint8_t *>("MG_GIGA partial"),15);
    put(q," tail\n");put(q,"resumed\n");assert(drain(q)=="resumed\n");
    assert(q.dropped()==4);
    put(q,"stalled\n");q.discard_stalled();assert(q.pending()==0 && q.dropped()==5);
    assert(q.take(nullptr,64)==0 && q.append(nullptr,1)==0);
    puts("PASS non-blocking log queue: complete lines, backpressure, bounds, wrap, stalled transport recovery");
}
