/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
/* Playback (mg_command_stream_audio): the ring, credits and decoders, unchanged.
 * Its ring comes from the SDRAM arena, not the 512 KiB AXI heap Wi-Fi/TLS/BLE
 * share: stdlib.h first, then malloc/free renamed for this unit only. */
#include <stdlib.h>
void *giga_sdram_alloc(size_t n);
void giga_sdram_free(void *p);
#define malloc giga_sdram_alloc
#define free giga_sdram_free
#include "../../../esp32/components/muse_gadget_ble/mg_play.c"
