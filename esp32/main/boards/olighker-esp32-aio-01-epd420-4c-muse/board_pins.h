// SPDX-License-Identifier: Apache-2.0
#pragma once

enum {
    EPD420_BUSY = 26,
    EPD420_RESET = 17,
    EPD420_DC = 25,
    EPD420_CS = 27,
    EPD420_SCK = 18,
    EPD420_MOSI = 23,
    EPD420_TF_CS = 5,
    EPD420_TF_MISO = 19,
    EPD420_LED = 2,
    EPD420_UP = 14,
    EPD420_DOWN = 33,
    EPD420_MODE = 32,
};

enum { EPD420_WIDTH = 400, EPD420_HEIGHT = 300, EPD420_BYTES = EPD420_WIDTH * EPD420_HEIGHT / 4 };
