/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <cstdint>
#include <cstring>
struct GDTpoint_t {uint16_t x,y;};
namespace touch_test {
inline uint32_t now=0;
inline uint8_t status=0x80,count=0;
inline bool ioError=false,coordinateError=false;
inline GDTpoint_t points[5]{};
}
inline uint32_t millis() {return touch_test::now;}
constexpr uint8_t GT911_I2C_ADDR_BA_BB=0x5d;
class TestWire {
public:
    void beginTransmission(uint8_t) {}
    void write(uint8_t) {}
    int endTransmission() {return touch_test::ioError?1:0;}
    int requestFrom(uint8_t,uint8_t) {return touch_test::ioError?0:1;}
    uint8_t read() {return touch_test::status;}
};
inline TestWire Wire1;
class Arduino_GigaDisplayTouch {
public:
    bool begin() {return true;}
    uint8_t getTouchPoints(GDTpoint_t *out) {
        if(touch_test::coordinateError)return 0; // matches the real library's ambiguous failure result
        std::memcpy(out,touch_test::points,sizeof(touch_test::points));return touch_test::count;
    }
};
