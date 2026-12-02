/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Muse Gadget SDK runtime for the Arduino GIGA R1 WiFi + GIGA Display Shield:
// SDK renderer (normal avatar default), physical-confirm BLE pairing, the
// network runtime (Wi-Fi, account API, verified TLS /v1/noise, Noise XX Link,
// link.register / heartbeat / invoke), and the Muse app's live call over BLE
// (CALL: the phone's live avatar video decoded here, its subtitles, and
// push-to-talk into the call). The network stays dormant until a real
// pairing is committed and Wi-Fi settings exist. The serial console prints
// status only: never credentials or the SSID.
#include <GigaDisplay.h>
#include <GigaConsole.h>
#include <GigaStorage.h>
#include <GigaConfig.h>
#include <GigaInput.h>
#include <GigaPairing.h>
#include <GigaMemory.h>
#include <GigaNetwork.h>
#include <GigaSerialLog.h>
#include <GigaCapture.h>

static uint32_t lastFrame = 0, lastStatus = 0;
static bool wasPrompt = false;

void setup() {
  Serial.begin(115200);
  (void)giga_log_begin();
  if (!giga_display_begin()) {  // also brings up the SDRAM arena
    giga_log().println("MG_GIGA ERROR display_or_sdram");
    return;
  }
  (void)giga_storage_probe();
  (void)giga_config_begin();
  (void)giga_input_begin();
  (void)giga_pairing_begin();
  if (!giga_network_begin()) giga_log().println("MG_GIGA ERROR network_runtime");
  if (!giga_capture_begin()) giga_log().println("MG_GIGA ERROR audio_capture_init");
  giga_console_status();
}

void loop() {
  uint32_t now = millis();
  bool loading = giga_console_poll();
  giga_pairing_poll(now);
  giga_input_poll(now);
  giga_network_main_poll();  // applies a queued avatar.pose on this (display) thread
  bool prompt = giga_pairing_pending();
  giga_display_pair_prompt(prompt);
  // The idle screen redraws every 80 ms; a call's view as its pictures come.
  if (!loading && (prompt != wasPrompt || (!giga_pairing_active() && giga_display_due(now)))) {
    lastFrame = now;
    giga_display_tick(now);
    wasPrompt = prompt;
  }
  if (Serial && (uint32_t)(now - lastStatus) >= 1000) {
    lastStatus = now;
    giga_console_status();
  }
  delay(1);
}
