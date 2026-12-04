/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>
constexpr int osPriorityAboveNormal=1,osOK=0;
constexpr uint32_t osWaitForever=UINT32_MAX;
uint32_t millis();
uint32_t us_ticker_read();
namespace rtos {
struct Stop {};
class Mutex {
    std::mutex m_;
public:
    void lock(){m_.lock();}void unlock(){m_.unlock();}
};
class Thread {
    std::thread t_;std::mutex m_;std::condition_variable cv_;
    uint32_t bits_=0;bool stop_=false;
    inline static thread_local Thread *current_=nullptr;
    static std::vector<Thread *> &all(){static std::vector<Thread *> v;return v;}
public:
    Thread(int,unsigned,void *,const char *) {all().push_back(this);}
    ~Thread(){shutdown();}
    int start(void (*fn)()) {
        t_=std::thread([this,fn](){current_=this;try{fn();}catch(const Stop &){};});return osOK;
    }
    void flags_set(uint32_t bits) {std::lock_guard<std::mutex> lock(m_);bits_|=bits;cv_.notify_all();}
    uint32_t wait(uint32_t mask,uint32_t timeout,bool clear=true) {
        std::unique_lock<std::mutex> lock(m_);
        auto ready=[&](){return stop_ || (bits_&mask);};
        if(timeout==osWaitForever)cv_.wait(lock,ready);
        else cv_.wait_for(lock,std::chrono::milliseconds(timeout),ready);
        if(stop_)throw Stop{};
        uint32_t got=bits_&mask;if(clear)bits_&=~got;return got;
    }
    static uint32_t wait_current(uint32_t mask,uint32_t timeout,bool clear=true){return current_->wait(mask,timeout,clear);}
    void shutdown() {
        {std::lock_guard<std::mutex> lock(m_);stop_=true;cv_.notify_all();}
        if(t_.joinable())t_.join();
    }
    static void shutdown_all(){for(auto *t:all())t->shutdown();}
    uint32_t max_stack() const{return 0;}
};
// Match Mbed GIGA 4.6.0 exactly: flags_wait_any's second argument is
// clear, NOT a timeout. The timed variant is flags_wait_any_for.
namespace ThisThread {
#ifndef GIGA_TEST_ALLOW_NUMERIC_UNTIMED_WAIT
uint32_t flags_wait_any(uint32_t flags,int numericClear) = delete;
#endif
inline uint32_t flags_wait_any(uint32_t flags,bool clear=true) {
    return Thread::wait_current(flags,osWaitForever,clear);
}
template<class Rep,class Period>
inline uint32_t flags_wait_any_for(uint32_t flags,std::chrono::duration<Rep,Period> time,bool clear=true) {
    auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
    return Thread::wait_current(flags,ms>0?(uint32_t)ms:0,clear);
}
}
}
namespace mbed {
template<class T> class ScopedLock {
    T &m_;
public:explicit ScopedLock(T &m):m_(m){m_.lock();}~ScopedLock(){m_.unlock();}
};
}
