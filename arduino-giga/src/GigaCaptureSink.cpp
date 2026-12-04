/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaCapture.h"
#include "GigaGadget.h"
#include "voice/giga_voice.h"
namespace {
const GigaVoiceSink wifi={giga_voice_press,giga_voice_audio,giga_voice_accepting_audio,giga_voice_release,giga_voice_cancel,"wifi_note"};
const GigaVoiceSink call={giga_gadget_ptt_press,giga_gadget_ptt_audio,giga_gadget_ptt_accepting,giga_gadget_ptt_release,giga_gadget_ptt_cancel,"ble_call"};
}
// A hold that starts while a call is connecting or live talks into the call;
// any other hold is a voice note over Wi-Fi, exactly as before.
const GigaVoiceSink &giga_capture_sink() {return giga_gadget_call_route()?call:wifi;}
