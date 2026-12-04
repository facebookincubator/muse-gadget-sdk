/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Regression for the actual Mbed flags API. A numeric second argument to
// flags_wait_any becomes bool clear and waits forever; only _for is timed.
#define GIGA_TEST_ALLOW_NUMERIC_UNTIMED_WAIT 1
#include <mbed.h>
#include <cassert>
#include <cstdio>
#include <type_traits>
static_assert(std::is_same<decltype(&rtos::ThisThread::flags_wait_any),uint32_t (*)(uint32_t,bool)>::value,
              "Mock must match the real Mbed flags_wait_any signature");
static std::atomic<bool> entered{false},finished{false};
static std::atomic<uint32_t> timedMillis{0};
static void wrong_wait() {
    entered=true;
    (void)rtos::ThisThread::flags_wait_any(1,2); // 2 converts to true, not a two-ms wait
    finished=true;
}
static void timed_wait() {
    auto before=std::chrono::steady_clock::now();
    auto flags=rtos::ThisThread::flags_wait_any_for(1,std::chrono::milliseconds(2));
    assert(flags==0);
    timedMillis=(uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-before).count();
    finished=true;
}
int main() {
    {
        rtos::Thread t(osPriorityAboveNormal,4096,nullptr,"wrong-wait");assert(t.start(wrong_wait)==osOK);
        while(!entered)std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        assert(!finished); // the bug persists until the physical-release flag
        t.flags_set(1);
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while(!finished){assert(std::chrono::steady_clock::now()<deadline);std::this_thread::yield();}
    }
    finished=false;
    {
        rtos::Thread t(osPriorityAboveNormal,4096,nullptr,"timed-wait");assert(t.start(timed_wait)==osOK);
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while(!finished){assert(std::chrono::steady_clock::now()<deadline);std::this_thread::yield();}
        assert(timedMillis>=2 && timedMillis<5000);
    }
    puts("PASS Mbed wait regression: integer argument is clear=true/infinite; explicit chrono _for expires");
}
