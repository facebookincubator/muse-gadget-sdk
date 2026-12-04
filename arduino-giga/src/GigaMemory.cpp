/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaMemory.h"
#include "GigaArena.h"
#include <SDRAM.h>
#include <mbed.h>
static mg_giga_arena arena={};
static rtos::Mutex guard;
static size_t capacity=0;
// SDRAM budget: two DSI frames plus GigaDisplay_GFX's separate drawing
// buffer consume 3*480*800*2 = 2,304,000 bytes. The 5.5 MiB SDK arena leaves
// 317,440 bytes before allocator overhead for other SDRAM users; reserve at
// least 256 KiB there. The avatar allocator separately preserves 1 MiB INSIDE
// the arena. Do not confuse that reserve with external free space.
static constexpr size_t kArenaBytes=5632u*1024u;
static constexpr size_t kArenaFallbackBytes=4096u*1024u;
static_assert(kArenaBytes+3u*480u*800u*2u+256u*1024u<=8u*1024u*1024u,"SDRAM: arena + three framebuffers + 256 KiB spare");
bool giga_memory_begin() {
    guard.lock();
    if(arena.head) { guard.unlock(); return true; }
    // Called after display.begin(), which initializes SDRAM; never reinitialize
    // its allocator while the display owns framebuffers.
    bool ok=false;
    for(size_t bytes:{kArenaBytes,kArenaFallbackBytes}) {
        void *raw=SDRAM.malloc(bytes+7u);
        void *p=raw?reinterpret_cast<void *>(((uintptr_t)raw+7u)&~(uintptr_t)7u):nullptr;
        ok=p && mg_giga_arena_init(&arena,p,bytes);
        if(ok) {capacity=bytes;break;}
        if(raw)SDRAM.free(raw);
    }
    guard.unlock();return ok;
}
size_t giga_memory_capacity() {guard.lock();size_t n=capacity;guard.unlock();return n;}
void *giga_alloc(size_t n) { guard.lock(); void *p=mg_giga_arena_alloc(&arena,n); guard.unlock(); return p; }
void giga_free(void *p) { if(!p)return; guard.lock(); mg_giga_arena_free(&arena,p); guard.unlock(); }
size_t giga_memory_free() { guard.lock();size_t n=mg_giga_arena_free_bytes(&arena);guard.unlock();return n; }
size_t giga_memory_largest() { guard.lock();size_t n=mg_giga_arena_largest(&arena);guard.unlock();return n; }
size_t giga_memory_peak() { guard.lock();size_t n=arena.peak;guard.unlock();return n; }
bool giga_memory_admit(size_t n,size_t reserve) {
    guard.lock();size_t free=mg_giga_arena_free_bytes(&arena),largest=mg_giga_arena_largest(&arena);
    bool ok=n<=largest && n<=free && reserve<=free-n;guard.unlock();return ok;
}
// The SDRAM arena for C units of the SDK (the playback ring: shared/sdk_mg_play.c).
extern "C" void *giga_sdram_alloc(size_t n) {return giga_alloc(n?n:1);}
extern "C" void giga_sdram_free(void *p) {giga_free(p);}
