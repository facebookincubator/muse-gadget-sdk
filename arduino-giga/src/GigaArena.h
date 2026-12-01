/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct mg_giga_block mg_giga_block;
typedef struct { uint8_t *base; size_t bytes, used, peak; mg_giga_block *head; } mg_giga_arena;
int mg_giga_arena_init(mg_giga_arena *, void *, size_t);
void *mg_giga_arena_alloc(mg_giga_arena *, size_t);
int mg_giga_arena_free(mg_giga_arena *, void *);
size_t mg_giga_arena_free_bytes(const mg_giga_arena *);
size_t mg_giga_arena_largest(const mg_giga_arena *);
#ifdef __cplusplus
}
#endif
