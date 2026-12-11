/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
 * Internal renderer bring-up only. Not a paired/synced SDK completion image. */
#include <GigaDisplay.h>
#include <GigaConsole.h>
#include <GigaStorage.h>
uint32_t lastFrame=0,lastStatus=0;
void setup() {
    Serial.begin(115200);
    if(!giga_display_begin()) {Serial.println("MG_GIGA ERROR display_or_sdram");return;}
  (void)giga_storage_probe();
  giga_console_status();
}
void loop() {
    uint32_t now=millis();bool loading=giga_console_poll();
    if(!loading && (uint32_t)(now-lastFrame)>=80) {lastFrame=now;giga_display_tick(now);}
    if(Serial && (uint32_t)(now-lastStatus)>=1000) {lastStatus=now;giga_console_status();}
    delay(1);
}
