/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaSerialLog.h"
#include "GigaLogLines.h"
#include <mbed.h>
#include <USB/PluggableUSBSerial.h>
namespace {
mg_giga::LogLines lines;
rtos::Mutex lineGuard;
rtos::EventFlags ready;
// The renderer is CPU-heavy at normal priority. A below-normal sender can
// be starved, so use the same priority and yield after each non-blocking try.
rtos::Thread transmitter(osPriorityNormal,2048,nullptr,"muse-log");
bool started=false;
uint32_t stalls=0;
class Output final : public Print {
public:
    using Print::write;
    size_t write(uint8_t c) override {return write(&c,1);}
    size_t write(const uint8_t *data,size_t n) override {
        lineGuard.lock();
        if(started && _SerialUSB.connected())lines.append(data,n);
        else lines.discard_piece(data,n);
        lineGuard.unlock();ready.set(1);return n;
    }
} output;
void transmit() {
    uint8_t packet[64]{};
    size_t count=0,offset=0;
    uint32_t lastProgress=millis();
    bool resync=false;
    for(;;) {
        if(!_SerialUSB.connected()) {
            lineGuard.lock();lines.clear();lineGuard.unlock();
            memset(packet,0,sizeof(packet));count=offset=0;resync=true;
            (void)ready.wait_any(1,50);continue;
        }
        if(!count) {
            if(resync) {packet[0]='\n';count=1;resync=false;}
            else {lineGuard.lock();count=lines.take(packet,sizeof(packet));lineGuard.unlock();}
            offset=0;lastProgress=millis();
        }
        if(!count) {(void)ready.wait_any(1,50);continue;}
        // USBSerial::write/send can wait forever when the host is suspended.
        // Use its PUBLIC non-blocking USBCDC API on a dedicated thread; no
        // interrupt hooks, private-member access or lock is held across I/O.
        uint32_t sent=0;
        _SerialUSB.send_nb(packet+offset,static_cast<uint32_t>(count-offset),&sent,true);
        if(sent && sent<=count-offset) {offset+=sent;lastProgress=millis();}
        if(offset==count) {memset(packet,0,sizeof(packet));count=offset=0;continue;}
        if(static_cast<uint32_t>(millis()-lastProgress)>=200) {
            lineGuard.lock();++stalls;lines.discard_stalled();lineGuard.unlock();
            memset(packet,0,sizeof(packet));count=offset=0;resync=true;
        }
        rtos::ThisThread::sleep_for(std::chrono::milliseconds(2));
    }
}
}
bool giga_log_begin() {
    lineGuard.lock();
    if(started) {lineGuard.unlock();return true;}
    started=true;lineGuard.unlock();
    osStatus rc=transmitter.start(mbed::callback(transmit));
    if(rc!=osOK) {lineGuard.lock();started=false;lineGuard.unlock();return false;}
    return true;
}
Print &giga_log() {return output;}
uint32_t giga_log_dropped() {lineGuard.lock();uint32_t n=lines.dropped();lineGuard.unlock();return n;}
uint32_t giga_log_stalls() {lineGuard.lock();uint32_t n=stalls;lineGuard.unlock();return n;}
uint32_t giga_log_stack_peak() {return transmitter.max_stack();}
