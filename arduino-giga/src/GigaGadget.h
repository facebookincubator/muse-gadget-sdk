/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// The GIGA as a Muse Gadget over Bluetooth beside its Wi-Fi community link:
// the SDK's musegadgets protocol (esp32/components/muse_gadget_ble/mg_proto.c,
// unchanged) behind ArduinoBLE, for the Muse app's live call
// (protocols/mgcommands.h, Live call). The phone holds the call with the Muse;
// this gadget asks for it (CALL), shows the call's state, its live avatar
// video (GigaVideo) and subtitles (the SDK's muse_subs_core), sends the
// user's push-to-talk into it (LC3 over Data) and ends it. Avatar sync and
// voice notes outside a call stay on Wi-Fi.
// Everything here runs on the main thread (ArduinoBLE is polled there),
// except the giga_gadget_ptt_* sink, which the capture worker calls.
#include <stddef.h>
#include <stdint.h>
#include "GigaCallLogic.h"
bool giga_gadget_enabled();
// After BLE.begin() and before advertising: the musegadgets, Battery and
// Nordic UART services, and the protocol.
bool giga_gadget_begin();
// ArduinoBLE's link handlers (GigaPairing's onConnect/onDisconnect): queue only.
void giga_gadget_link_up(uint16_t attHandle);
void giga_gadget_link_down();
// Provisioning committed or erased: a proof made with the old key is void.
void giga_gadget_setup_changed();
// Every main-loop pass, after BLE.poll(): queued writes, pumps and deadlines.
void giga_gadget_poll(uint32_t now);
// Long draws call this between steps (after the radio's BLE.poll()): one
// protocol pass at most every 4 ms, so the phone is answered mid-draw.
void giga_gadget_service();
// The CALL button. Asks for a call (pending until a phone answers), or ends one.
void giga_gadget_call_tap(uint32_t now);
const mg_giga::CallModel &giga_gadget_call();
// A phone's musegadgets link is up and its client listens (subscribed).
bool giga_gadget_client_ready();
bool giga_gadget_linked();
// Advertise fast: a call waits for a phone with none connected.
bool giga_gadget_wants_fast_advertising();
// The phone's assistant_state (mg_assistant_state_t) in the call, 0: idle.
uint8_t giga_gadget_assistant_state();
// The display drew a call picture (its 16-bit frame number): subtitles and the
// phone's latency echo follow the picture on the panel.
void giga_gadget_frame_shown(uint16_t number,uint32_t now);
// The subtitle band (main thread): up to maxLines ASCII lines, oldest first,
// wrapped to maxChars; returns how many.
int giga_gadget_subtitle_lines(char (*lines)[64],int maxLines,int maxChars,uint32_t now);
uint32_t giga_gadget_subtitle_generation();
// Push-to-talk into the call: the capture worker's sink. route(): a talk hold
// now goes to the call (not a Wi-Fi voice note).
bool giga_gadget_call_route();
bool giga_gadget_ptt_press();
bool giga_gadget_ptt_audio(const int16_t *pcm,size_t frames);
bool giga_gadget_ptt_accepting();
void giga_gadget_ptt_release();
void giga_gadget_ptt_cancel();
void giga_gadget_print_diagnostics();
// The call's reply audio is playing on the 3.5 mm jack (GigaJack.h).
bool giga_gadget_audio_playing();
// The call's reply audio level now (0..1), for the local avatar.
float giga_gadget_reply_level();
// A 1.5 s 440 Hz tone on the jack when no stream plays (console jack.tone).
bool giga_gadget_jack_tone();
// The jack's level (speaker_volume 0-100; 100 = +6 dB under a peak limiter): RAM only.
void giga_gadget_set_volume(uint8_t v);
uint8_t giga_gadget_volume();
// Bench builds only (GIGA_BENCH_CONSOLE=1): the protocol's bench switch
// (mg_proto_set_output_bench) for a Mac bench client without the owner's
// token proof. False (nothing changed) on a release build.
bool giga_gadget_set_bench(bool on);
