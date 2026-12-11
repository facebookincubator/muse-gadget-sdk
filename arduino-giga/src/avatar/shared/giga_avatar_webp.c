/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
/* GIGA build wrapper: compiles the SDK's esp32/main/avatar_webp.c, unmodified.
 *
 * Off ESP_PLATFORM that file takes its blocks from malloc()/free(); here the
 * two calls are mapped, in this translation unit only, to the GIGA avatar
 * allocator (giga_avatar_alloc.h: the parent's SDRAM arena with its reserve).
 * Function-like macros, defined after the system headers, so only the calls
 * change and no declaration does. Everything else (the budget, live/peak
 * accounting, scaled RGB565 decode, alpha compositing) is the SDK's code.
 * Needs include dir third_party/libwebp/src (for "webp/decode.h"). */
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../giga_avatar_alloc.h"

#if defined(ESP_PLATFORM)
#error "giga_avatar_webp.c is for the GIGA target; the ESP32 build compiles avatar_webp.c itself"
#endif

#define malloc(size) giga_avatar_backing_alloc(size)
#define free(ptr) giga_avatar_backing_free(ptr)
#include "../../../third_party/sdk_avatar/avatar_webp.c"
#undef malloc
#undef free
