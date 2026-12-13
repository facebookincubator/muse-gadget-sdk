/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Input echo suppression follows played PCM, not encoded traffic or a
 * nonempty reply stream. A small digital floor excludes codec silence;
 * any energetic chunk holds the gate through DMA/speaker decay. */
#define MG_SPK_ENERGY_RMS 64u
#define MG_SPK_ENERGY_TAIL_MS 300u
static inline bool mg_spk_pcm_energetic(const int16_t *pcm, size_t frames)
{
    if (!pcm || !frames) return false;
    uint64_t squares = 0;
    for (size_t i = 0; i < frames; i++) squares += (uint64_t)((int32_t)pcm[i] * pcm[i]);
    return squares / frames >= MG_SPK_ENERGY_RMS * MG_SPK_ENERGY_RMS;
}

/* The tail's end after an energetic piece taken at now_us with depth_us of
 * output path behind it; in esp_timer microseconds, 64 bits: no wrap. */
static inline int64_t mg_spk_tail_until(int64_t now_us, uint32_t depth_us)
{
    return now_us + (int64_t)depth_us + (int64_t)MG_SPK_ENERGY_TAIL_MS * 1000;
}

static inline bool mg_spk_tail_active(int64_t until_us, int64_t now_us)
{
    return until_us > now_us;
}
