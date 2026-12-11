/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "../src/GigaArena.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
int main(void) {
    void *memory=malloc(1024u*1024u);assert(memory);
    mg_giga_arena a={0};assert(mg_giga_arena_init(&a,memory,1024u*1024u));
    size_t original=mg_giga_arena_free_bytes(&a);assert(original==mg_giga_arena_largest(&a));
    assert(!mg_giga_arena_alloc(&a,0));assert(!mg_giga_arena_alloc(&a,SIZE_MAX));
    void *x=mg_giga_arena_alloc(&a,123),*y=mg_giga_arena_alloc(&a,456),*z=mg_giga_arena_alloc(&a,789);
    assert(x && y && z && !((uintptr_t)x&7) && !((uintptr_t)y&7));
    assert(!mg_giga_arena_free(&a,(char *)x+1));assert(!mg_giga_arena_free(&a,&a));
    assert(mg_giga_arena_free(&a,y));assert(!mg_giga_arena_free(&a,y));
    assert(mg_giga_arena_free(&a,x));assert(mg_giga_arena_free(&a,z));
    assert(a.used==0 && mg_giga_arena_free_bytes(&a)==original && mg_giga_arena_largest(&a)==original);
    void *slots[128]={0};uint32_t state=123456789;
    for(unsigned i=0;i<100000;i++) {
        state=state*1664525u+1013904223u;unsigned index=state%128;
        if(slots[index]) { assert(mg_giga_arena_free(&a,slots[index]));slots[index]=NULL; }
        else { size_t n=32+(state>>8)%8192;slots[index]=mg_giga_arena_alloc(&a,n);if(slots[index])memset(slots[index],0x55,n); }
        assert(a.used<=a.bytes && mg_giga_arena_free_bytes(&a)<=original);
    }
    for(unsigned i=0;i<128;i++)if(slots[i])assert(mg_giga_arena_free(&a,slots[i]));
    assert(a.used==0 && mg_giga_arena_largest(&a)==original);free(memory);
    puts("PASS: arena bounds, alignment, invalid/double free, coalescing and 100000 allocation operations");
}
