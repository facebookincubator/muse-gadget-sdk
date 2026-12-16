/*
 * MIT License
 *
 * Copyright (c) 2026 FreeInk
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * FreeInk's idf/include/SPI.h at fe8d01fd, with bus() and pinSS() added: its
 * Sticky driver calls them (Ssd1677Driver.cpp, stickyHasSsd2677) and the
 * upstream header lacks them. Placed first on FreeInk's include path
 * (components/muse/CMakeLists.txt).
 */

#pragma once

#if defined(ARDUINO)
#error "FreeInk's ESP-IDF Arduino shim must not be built with arduino-esp32; use the real core's headers."
#endif

// FreeInk SDK — Arduino-style SPI on ESP-IDF's spi_master (see Arduino.h).
// Chip select stays a plain GPIO the drivers toggle themselves, as on Arduino.
// The bus is SPI2_HOST (Arduino's default FSPI); if the firmware already
// initialized it (e.g. for an SD card), FreeInk adds its device to that bus.

#include <Arduino.h>
#include <driver/spi_master.h>

#define MSBFIRST 1
#define LSBFIRST 0
#define SPI_MODE0 0
#define SPI_MODE1 1
#define SPI_MODE2 2
#define SPI_MODE3 3

class SPISettings {
 public:
  SPISettings() = default;
  SPISettings(uint32_t clock, uint8_t bitOrder, uint8_t dataMode) : clock(clock), bitOrder(bitOrder), dataMode(dataMode) {}
  uint32_t clock = 1000000;
  uint8_t bitOrder = MSBFIRST;
  uint8_t dataMode = SPI_MODE0;
};

class SPIClass {
 public:
  void begin(int8_t sck = -1, int8_t miso = -1, int8_t mosi = -1, int8_t ss = -1);
  void end();
  void beginTransaction(const SPISettings& settings);
  void endTransaction();
  uint8_t transfer(uint8_t data);
  void writeBytes(const uint8_t* data, uint32_t size);
  spi_device_handle_t bus() const { return _dev; }
  int8_t pinSS() const { return -1; }

 private:
  spi_device_handle_t _dev = nullptr;
  SPISettings _settings;
  bool _ownsBus = false;
};
extern SPIClass SPI;
