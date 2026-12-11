/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaArena.h"
#include <string.h>
#include <limits.h>
struct mg_giga_block { size_t size; struct mg_giga_block *next; uint32_t magic; uint8_t free; };
#define MAGIC 0x47494741u
#define ALIGN 8u
#define HEADER ((sizeof(mg_giga_block)+ALIGN-1u)&~(ALIGN-1u))
int mg_giga_arena_init(mg_giga_arena *a, void *memory, size_t bytes) {
    if (!a || !memory || ((uintptr_t)memory&(ALIGN-1u)) || bytes <= HEADER) return 0;
    bytes &= ~(ALIGN-1u);
    a->base=memory; a->bytes=bytes; a->used=a->peak=0; a->head=memory;
    *a->head=(mg_giga_block){bytes-HEADER,NULL,MAGIC,1}; return 1;
}
void *mg_giga_arena_alloc(mg_giga_arena *a, size_t size) {
    if (!a || !a->head || !size || size>SIZE_MAX-ALIGN+1u) return NULL;
    size=(size+ALIGN-1u)&~(ALIGN-1u);
    for (mg_giga_block *b=a->head; b; b=b->next) {
        if (b->magic!=MAGIC) return NULL;
        if (!b->free || b->size<size) continue;
        if (b->size-size>=HEADER+ALIGN) {
            mg_giga_block *next=(mg_giga_block *)((uint8_t *)b+HEADER+size);
            *next=(mg_giga_block){b->size-size-HEADER,b->next,MAGIC,1}; b->next=next; b->size=size;
        }
        b->free=0; a->used+=b->size; if(a->used>a->peak)a->peak=a->used;
        return (uint8_t *)b+HEADER;
    }
    return NULL;
}
int mg_giga_arena_free(mg_giga_arena *a, void *p) {
    if (!a || !p) return p==NULL;
    mg_giga_block *found=NULL;
    for (mg_giga_block *b=a->head; b; b=b->next) {
        if (b->magic!=MAGIC) return 0;
        if ((uint8_t *)b+HEADER==(uint8_t *)p) { found=b; break; }
    }
    if (!found || found->free) return 0;
    found->free=1; a->used-=found->size;
    for (mg_giga_block *b=a->head; b && b->next;) {
        if (b->free && b->next->free) {
            mg_giga_block *next=b->next; b->size+=HEADER+next->size; b->next=next->next; next->magic=0;
        } else b=b->next;
    }
    return 1;
}
size_t mg_giga_arena_free_bytes(const mg_giga_arena *a) {
    size_t n=0; if(a)for(const mg_giga_block *b=a->head;b;b=b->next)if(b->free)n+=b->size; return n;
}
size_t mg_giga_arena_largest(const mg_giga_arena *a) {
    size_t n=0; if(a)for(const mg_giga_block *b=a->head;b;b=b->next)if(b->free && b->size>n)n=b->size; return n;
}
