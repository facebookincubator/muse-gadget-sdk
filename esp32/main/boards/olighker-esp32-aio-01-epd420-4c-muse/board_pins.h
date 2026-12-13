/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

enum {
    EPD420_BUSY = 26,
    EPD420_RESET = 17,
    EPD420_DC = 25,
    EPD420_CS = 27,
    EPD420_SCK = 18,
    EPD420_MOSI = 23,
    EPD420_TF_CS = 5,
};

enum { EPD420_WIDTH = 400, EPD420_HEIGHT = 300, EPD420_BYTES = EPD420_WIDTH * EPD420_HEIGHT / 4 };
