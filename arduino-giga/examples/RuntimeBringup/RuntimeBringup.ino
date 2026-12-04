/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include <GigaDisplay.h>
#include <GigaConsole.h>
#include <GigaStorage.h>
#include <GigaConfig.h>
#include <GigaInput.h>
#include <GigaPairing.h>
#include <GigaMemory.h>
#include <account/giga_account_json.h>
uint32_t lastFrame=0,lastStatus=0;
bool wasPrompt=false;
void setup() {
    Serial.begin(115200);
    if(!giga_display_begin()) {Serial.println("MG_GIGA ERROR display_or_sdram");return;}
    (void)giga_storage_probe();
    (void)giga_config_begin();
    (void)giga_input_begin();
    (void)giga_pairing_begin();
    giga_console_status();
}
void loop() {
    uint32_t now=millis();bool loading=giga_console_poll();
    giga_pairing_poll(now);giga_input_poll(now);
    bool prompt=giga_pairing_pending();giga_display_pair_prompt(prompt);
    if(!loading && (prompt!=wasPrompt || (!giga_pairing_active() && (uint32_t)(now-lastFrame)>=80))) {
        lastFrame=now;giga_display_tick(now);wasPrompt=prompt;
    }
    if(Serial && (uint32_t)(now-lastStatus)>=1000) {lastStatus=now;giga_console_status();}
    delay(1);
}
