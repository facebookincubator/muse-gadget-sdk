/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// A live call's picture: the H.264 stream the phone sends over BLE
// (mg_command_stream_video) decoded on the Cortex-M7 by the SDK's tinyh264
// (xplat/tinyh264, through esp32/components/muse/muse_vdec.c) on its own
// worker thread, converted there to RGB565 in tightly coupled RAM, and drawn
// by the display (GigaVideoBlit.h). The ring the protocol fills is the SDK's
// muse_vstream (one producer: the main thread's BLE pump; one consumer: the
// worker). Nothing here touches BLE: the gadget glue reports the counters.
#include <stddef.h>
#include <stdint.h>
#include "muse_vstream.h"
struct GigaVideoParams {uint8_t codec=0;uint16_t width=0,height=0;uint8_t fps=0;uint16_t kbps=0;};
// The largest picture this target decodes and shows (2x to the 480 canvas).
inline constexpr uint16_t kGigaVideoMax=240;
// The receive ring (the SDK's CONFIG_MUSE_GADGET_BLE_VIDEO_BUFFER, twice its
// 64 KB default) and its largest frame, half of it (the phone keeps every
// frame under report_capabilities' buffer_size / 2 - 8).
inline constexpr uint32_t kGigaVideoRing=128u*1024u,kGigaVideoMaxFrame=kGigaVideoRing/2u;
bool giga_video_begin();                       // once at boot: the worker and its memory
// Main thread. 0: started; else why not: 2 codec, 3 size, 4 no room, 5 no worker.
int giga_video_start(const GigaVideoParams &p,muse_vstream_t *ring);
void giga_video_stop();                        // main thread: the stream ended (either side)
bool giga_video_streaming();
void giga_video_kick();                        // main thread: new bytes are in the ring
// Display thread: the newest converted picture (transposed RGB565, w x h),
// valid until giga_video_release(); false when none is waiting.
struct GigaVideoPicture {const uint16_t *pixels=nullptr;int w=0,h=0;uint16_t number=0;uint32_t seq=0;};
bool giga_video_take(GigaVideoPicture &out);
void giga_video_release();
struct GigaVideoStats {
    uint32_t streams=0,frames=0,decoded=0,shown=0,dropped=0,errors=0,keyframes_wanted=0,no_memory=0;
    uint32_t decode_us=0,decode_us_max=0,convert_us=0,blit_us=0,present_us=0;
    uint16_t last_number=0;uint16_t width=0,height=0;
    bool streaming=false,tcm=false;
    // This stream's (reset at each start): frames taken, keyframes, the
    // largest access unit, frames too big for the frame buffer, damaged
    // reads, frames dropped waiting for a keyframe, decode errors, pictures.
    uint32_t s_frames=0,s_keys=0,s_max_len=0,s_damaged=0,s_await=0,s_dec_err=0,s_pics=0;
    // buffer_update's own (mgcommands.h): since start_streaming.
    uint32_t s_shown=0,s_dropped=0;uint64_t s_decode_us_total=0;
    // Decoded but never shown (a newer picture replaced it while the display
    // was busy), and skips to a keyframe because the decoder fell behind.
    uint32_t s_skipped=0,s_backlog_skips=0;
    uint32_t resyncs=0,ring_overruns=0;
};
void giga_video_stats(GigaVideoStats &out);
void giga_video_note_shown(uint16_t number,uint32_t blit_us,uint32_t present_us);
// Main thread: whether the decoder now waits for a keyframe it hasn't asked for.
bool giga_video_take_keyframe_request();
// Main thread: whether the stream's decoder failed for good (no memory): the
// stream should end (mg_proto_video_stop). Reported once.
bool giga_video_take_failure();
