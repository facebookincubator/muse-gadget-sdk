/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
bool giga_memory_begin();
void *giga_alloc(size_t);
void giga_free(void *);
size_t giga_memory_free();
size_t giga_memory_largest();
size_t giga_memory_peak();
// The arena's size (0: not started). See GigaMemory.cpp for the SDRAM budget.
size_t giga_memory_capacity();
bool giga_memory_admit(size_t bytes, size_t reserve=1024u*1024u);
