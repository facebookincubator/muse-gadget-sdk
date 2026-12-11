/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include "SDKHeaders.h"
#include <stdint.h>
bool giga_display_begin();
bool giga_display_ready();
void giga_display_tick(uint32_t milliseconds);
// Whether a tick should draw now: the call view (its picture as it comes),
// else every 80 ms.
bool giga_display_due(uint32_t milliseconds);
// The call's state changed (the CALL button): redraw its controls at once.
void giga_display_call_changed();
// The longest call-view side-panel repaint so far (microseconds; diagnostics).
uint32_t giga_display_sides_us_max();
void giga_display_mode(muse_mode_t mode, float level=0);
const char *giga_display_mode_name();
void giga_display_happy();
void giga_display_pair_prompt(bool pending);
void giga_display_pair_instructions();
void giga_display_validation_frame();
uint32_t giga_display_avatar_crc();
uint32_t giga_display_frames();
uint32_t giga_display_last_us();
float giga_display_fps();
void giga_display_ptt(bool armed,float fill);
bool giga_display_has_caption();
// Disabled only while saved pairing is connected through registered Muse Link.
bool giga_display_pair_disabled();
void giga_display_caption_next();
// Main thread only. Contact ownership is handled by GigaInput; no network,
// audio capture, allocation or voice-view copy occurs in these scroll calls.
void giga_display_caption_down(int x,int y,uint32_t now);
void giga_display_caption_move(int x,int y,uint32_t now);
void giga_display_caption_up();
void giga_display_caption_cancel();
void giga_display_caption_tick(uint32_t now);
struct GigaCaptionStatus {
    uint32_t lines=0,first_line=0,gestures=0,changes=0;
    bool visible=false,scrollable=false,follow_tail=true,dragging=false;
};
void giga_display_caption_status(GigaCaptionStatus &out);
