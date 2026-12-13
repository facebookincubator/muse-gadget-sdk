/* SPDX-License-Identifier: Apache-2.0 */
/*
 * ST7305 init sequence for the Waveshare ESP32-S3-RLCD-4.2's 400x300
 * reflective LCD, landscape and 1-bit (board_waveshare_s3_rlcd42.c). Copied
 * from Waveshare's Apache-2.0 example for the board
 * (waveshareteam/ESP32-S3-RLCD-4.2 at 53d236e9e34da88e90733a863b818aad2f7ced87,
 * examples/esp-idf/09_LVGL_V9_Test/components/port_bsp/display_bsp.cpp,
 * DisplayPort::RLCD_Init()), which ends with 0x38 and 0x29 as the board file
 * does.
 */
#pragma once

#include <stdint.h>

typedef struct {
    uint8_t cmd, len;
    uint16_t delay_ms;
    uint8_t data[10];
} st7305_cmd_t;

static const st7305_cmd_t s_st7305_init[] = {
    {0xD6, 2, 0,   {0x17, 0x02}},  // NVM load control
    {0xD1, 1, 0,   {0x01}},        // booster enable
    {0xC0, 2, 0,   {0x11, 0x04}},  // gate voltage
    {0xC1, 4, 0,   {0x69, 0x69, 0x69, 0x69}},
    {0xC2, 4, 0,   {0x19, 0x19, 0x19, 0x19}},
    {0xC4, 4, 0,   {0x4B, 0x4B, 0x4B, 0x4B}},
    {0xC5, 4, 0,   {0x19, 0x19, 0x19, 0x19}},
    {0xD8, 2, 0,   {0x80, 0xE9}},
    {0xB2, 1, 0,   {0x02}},
    {0xB3, 10, 0,  {0xE5, 0xF6, 0x05, 0x46, 0x77, 0x77, 0x77, 0x77, 0x76, 0x45}},
    {0xB4, 8, 0,   {0x05, 0x46, 0x77, 0x77, 0x77, 0x77, 0x76, 0x45}},
    {0x62, 3, 0,   {0x32, 0x03, 0x1F}},
    {0xB7, 1, 0,   {0x13}},
    {0xB0, 1, 0,   {0x64}},        // gate lines
    {0x11, 0, 200, {0}},           // sleep out
    {0xC9, 1, 0,   {0x00}},
    {0x36, 1, 0,   {0x48}},        // MX=1, DO=1: landscape
    {0x3A, 1, 0,   {0x11}},        // 1-bit monochrome
    {0xB9, 1, 0,   {0x20}},
    {0xB8, 1, 0,   {0x29}},
    {0x21, 0, 0,   {0}},           // inversion on
    {0x2A, 2, 0,   {0x12, 0x2A}},  // column address set
    {0x2B, 2, 0,   {0x00, 0xC7}},  // page address set
    {0x35, 1, 0,   {0x00}},
    {0xD0, 1, 0,   {0xFF}},
};
