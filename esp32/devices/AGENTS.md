<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Adding a device

A recipe for porting the firmware to a new ESP32 board. Read `../AGENTS.md`
first for building, flashing and monitoring. Paths below are relative to
`esp32/`.

## Vendor sources

Before you add a feature to a board (its IMU, camera, RTC, SD card, power
chip and so on) or port a board from the same vendor, read the vendor's own
code for it. Clone the repo rather than reading it on the web, and search it.

| Board | Vendor source | Where to look |
|---|---|---|
| Waveshare ESP32-S3-Touch-AMOLED-1.43C | [waveshareteam/ESP32-S3-Touch-AMOLED-1.43C](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.43C) | `hardware/schematic/` for the pins, the ES7210 inputs (MIC1 and MIC2 are the microphones, MIC3 the speaker loopback) and the battery divider (2x, GPIO4) and charge status (GPIO7). `examples/esp-idf/<example>/components/port_bsp/` (`bsp_config.h`, `esp32_s3_touch_amoled_1.43c.cpp`) for the SH8601 init table, the 8-column gap and the raw CST820 register protocol; `codec_board/board_cfg.txt` in `04_Audio_Test` for the codecs. No BSP in the component registry. |
| Waveshare ESP32-S3-Touch-AMOLED-1.75C | [waveshareteam/ESP32-S3-Touch-AMOLED-1.75C](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75C) | `Schematic/`. `examples/esp-idf/` for the AXP2101 power chip (`01_AXP2101`) and the QMI8658 IMU (`04_Immersive_block`). `examples/arduino/examples/` for the ES7210 mics and the ES8311 codec. Muse drives the display and touch through its BSP, `waveshare/esp32_s3_touch_amoled_1_75c`, and sets the codecs up as it does, on I2S channels the board makes itself (the BSP's `bsp_audio_init()` takes no DMA config; live reply audio needs 3 x 160). |
| Waveshare ESP32-S3-Touch-LCD-1.85B | [Waveshare BSP](https://github.com/waveshareteam/ESP32-S3-Touch-LCD-1.85B/tree/7232af4c501c64d34215b73e1d8319376dfd9c19/examples/esp-idf/05_bq27220/components/esp32_s3_touch_lcd_1_85B) | `include/bsp/esp32_s3_touch_lcd_1_85B.h` for pins; `esp32_s3_touch_lcd_1_85B.cpp` for the ST77916 revision selection and codecs; `bsp_board.cpp` for BQ27220 registers. Muse reads the gauge without writing the vendor's fixed-capacity battery profile. See [port details](waveshare-s3-185b.md). |
| Waveshare ESP32-S3-Touch-AMOLED-1.75 | [waveshareteam/ESP32-S3-Touch-AMOLED-1.75](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75) | The 1.75C's chips on other pins (LCD and touch reset on GPIO 39 and 40, MCLK on 42), plus an SD slot on GPIO 1 to 3 and a TCA9554 expander. PWR reaches the ESP32 only through the AXP2101. Muse uses the 1.75C driver with its BSP, `waveshare/esp32_s3_touch_amoled_1_75`. |
| Waveshare ESP32-S3-Touch-AMOLED-1.8 | [waveshareteam/ESP32-S3-Touch-AMOLED-1.8](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.8) | `examples/arduino/` (SH8601 and FT3168) and `examples/arduino-v2/` (CO5300 and CST820) for the two revisions: `libraries/Mylibrary/pin_config.h` for pins, `02_Drawing_board` for the TCA9554 reset lines, `12_LVGL_AXP2101_ADC_Data` for the AXP2101 and the PWR key. Muse drives the display, touch and codec through its BSP, `waveshare/esp32_s3_touch_amoled_1_8`. xiaozhi-esp32's [board](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/waveshare/esp32-s3-touch-amoled-1.8) is a second reference. |
| Waveshare ESP32-S3-Touch-LCD-1.9 | [waveshareteam/ESP32-S3-LCD-1.9](https://github.com/waveshareteam/ESP32-S3-LCD-1.9) | One repo for the 1.9-inch LCD series, the touch version included. `02_Example/ESP-IDF/07_LVGL_Test/` brings up the panel and touch (`main/idf_component.yml` pulls in `espressif/esp_lcd_sh8601`, and the touch controller answers at 0x15, a CST816S) and `components/i2c_bsp/` has the bus pins; `02_Example/ESP-IDF/03_SD_Card/` covers the microSD slot. The [wiki](https://docs.waveshare.com/ESP32-S3-LCD-1.9/Resources-And-Documents) links both product schematics. Its feature table calls the panel an ST7789; the example drives it with the `esp_lcd_sh8601` driver and an ST7789-style init sequence, which Muse copies. |
| Waveshare ESP32-C6-Touch-AMOLED-2.06 | [waveshareteam/ESP32-C6-Touch-AMOLED-2.06](https://github.com/waveshareteam/ESP32-C6-Touch-AMOLED-2.06), [Waveshare-ESP32-components](https://github.com/waveshareteam/Waveshare-ESP32-components/tree/master/bsp/esp32_c6_touch_amoled_2_06) | `Schematic/ESP32-C6-Touch-AMOLED-2.06-Schematic-V1.0.pdf` for BOOT GPIO9, the PWR circuit, and ES7210 MIC1/MIC2. Muse polls PWR edges through the AXP2101. Muse uses the published v2.0.0 BSP for display, touch, ES8311 speaker and ES7210 capture. Set `CONFIG_BSP_I2S_NUM=0` and `CONFIG_BSP_DISPLAY_LVGL_BUF_HEIGHT=8`: the BSP defaults to I2S1 and ignores runtime draw-buffer settings. |
| Waveshare ESP32-S3-Touch-AMOLED-2.06 | [waveshareteam/ESP32-S3-Touch-AMOLED-2.06](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-2.06) | `Schematic/ESP32-S3-Touch-AMOLED-2.06-Schematic-V1.0.pdf` for BOOT GPIO0, the PWR circuit (AXP2101 PWRON only), the GD25Q256 flash and ES7210 MIC1/MIC2. `examples/esp-idf/01_AXP2101` for the power chip (it switches no rails), `04_Immersive_block` for the QMI8658 IMU. Muse uses the published v2.0.0 BSP, `waveshare/esp32_s3_touch_amoled_2_06`, for the panel (CO5300 through the SH8601 driver, 22-column gap), FT3168 touch (ft5x06 driver) and codecs, and draws through `muse_lcd_bands` as on the 2.16. The BSP opens I2S mono at 22.05 kHz unless `bsp_audio_init()` gets a config first. |
| Waveshare ESP32-S3-Touch-AMOLED-2.16 | [waveshareteam/ESP32-S3-Touch-AMOLED-2.16](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-2.16) | `schematic/`. `examples/esp-idf/` for the AXP2101 power chip (`01_AXP2101`) and the QMI8658 IMU (`04_Immersive_block`). Muse drives the display, touch and codec through its BSP, `waveshare/esp32_s3_touch_amoled_2_16`. |
| LilyGO T-Display-S3 AMOLED 1.75 | [Xinyuan-LilyGO/T-Display-S3-AMOLED-1.43-1.75](https://github.com/Xinyuan-LilyGO/T-Display-S3-AMOLED-1.43-1.75) | `components/private_library/pin_config.h` for the pins of the H0175Y003AM (1.75) screen. `libraries/Arduino_DriveBus/src/power_chip/Arduino_SY6970.cpp` for the SY6970 charger's registers (ADC, watchdog, BATFET) and `examples/SY6970/` for its setup. Muse drives the CO5300 with `esp_lcd_co5300` and the CST9217 touch with `waveshare/esp_lcd_touch_cst9217`. |
| Waveshare ESP32-S3-Touch-LCD-1.46 | [waveshareteam/ESP32-S3-Touch-LCD-1.46](https://github.com/waveshareteam/ESP32-S3-Touch-LCD-1.46) | `example/ESP-IDF-5.3.2/ESP32-S3-Touch-LCD-1.46-Test/main/`: `LCD_Driver/` and `Touch_Driver/` for the SPD2010 and its TCA9554 resets (LCD EXIO2, touch EXIO1), `Audio_Driver/` (PCM5101) and `MIC_Driver/` for the I2S pins, `BAT_Driver/` (GPIO8) and `PWR_Key/` (PWR GPIO6, power hold GPIO7). The wiki covers the 1.46, 1.46B and 1.46C. |
| Waveshare ESP32-S3-ePaper-1.54G | [waveshareteam/ESP32-S3-ePaper-1.54G](https://github.com/waveshareteam/ESP32-S3-ePaper-1.54G) | `Hardware/schematics/` for the pins, the battery latch (GPIO17) and the panel supply switch (GPIO6). `Example/ESP-IDF_5.5.1/09_E_Paper_Test` for the panel's commands (`components/epaper_port/`). `Example/ESP-IDF_5.5.1/03_I2C_SHTC3` for the SHTC3 sensor (`components/i2c_equipment/`). `Example/ESP-IDF_5.5.1/07_Audio_Test` for the ES8311 codec, the audio rail (GPIO42) and the speaker amplifier (GPIO46). |
| Waveshare ESP32-S3-Touch-LCD-3.5 | [Waveshare wiki](https://www.waveshare.com/wiki/ESP32-S3-Touch-LCD-3.5) (schematic), xiaozhi-esp32's [esp32-s3-touch-lcd-3.5 board](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/waveshare/esp32-s3-touch-lcd-3.5) | The board's `config.h` for the ST7796, FT6336, ES8311 and I2C pins; the board `.cc` for the AXP2101 power-up sequence and the TCA9554 expander holding LCD CS/reset. No vendor BSP in the registry: the board file drives esp_lcd, the codec and the GPIOs itself, like `board_fnk0104b.c`. |
| Seeed SenseCAP Watcher | [Seeed-Studio/SenseCAP-Watcher-Firmware](https://github.com/Seeed-Studio/SenseCAP-Watcher-Firmware) | `components/sensecap-watcher/` is Seeed's BSP. `include/sensecap-watcher.h` has the pins for the LCD, touch, knob, IO expander, audio, battery, SD card and the Himax camera chip (driven through `components/sscma_client/`). `examples/factory_firmware/` is the firmware it ships with. xiaozhi-esp32's [sensecap-watcher board](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/sensecap-watcher) is a second reference. |
| Seeed reTerminal E1003 | [Seeed-Studio/Seeed_GFX2](https://github.com/Seeed-Studio/Seeed_GFX2) and the E1003 V1.0 schematic (202004522) | `src/driver/epaper/Driver_IT8951.cpp` for SPI command framing and `Driver_ED103TC2.cpp` for panel setup and monochrome refresh. Schematic sheets 4–8 give the GPIO assignments and shared SPI2 wiring. |
| Seeed reTerminal Sticky | Seeed's `Seeed-reTerminal-E10xx-Firmware` `factory_fw` checkout; [hardware overview](https://www.seeedstudio.com/sticky/docs/en/device-guide/hardware-overview/) | `main/boards/reterminal_e1005/config.h` defines GPIOs; `reterminal_e1005.cpp` drives GPIO45/46 power hold and selects a 480×800 portrait UI (270° rotation and panel X mirror). `components/seeed_epaper/driver/ssd1677.c` supplies SSD1677 full/partial refresh on SPI2 (GPIO13–18, enable GPIO47, active-high BUSY); the SHT40 is on I2C1 (SDA GPIO1, SCL GPIO0), AI button on GPIO4. |
| Seeed XIAO AMOLED Display (2.05", 1.75" and 2.16" modules) | Seeed's carrier schematic ("XIAO 2.16 AMOLED Display" v1.0); [waveshareteam/ESP32-S3-Touch-AMOLED-1.8](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.8) for a 368×448 CO5300 module; the `waveshare/esp32_s3_touch_amoled_2_16` BSP and `waveshare/esp_lcd_touch_cst9217` for the 480×480 CO5300 + CST9220 | The schematic for the PCA9535 map, QSPI and I2S pins. Waveshare's `examples/esp-idf/13_display_colorbar` for the 2.05"'s CO5300 init and 16-column offset; `board_m5stack_stopwatch.c` for the 1.75"'s; the 2.16 BSP's `lcd_init_cmds` (less its MADCTL) and the CST9217 driver's register reads for the 2.16". The esp32 Arduino core's `variants/XIAO_ESP32S3_Plus/pins_arduino.h` for XIAO pin to GPIO. |
| M5Stack CoreMatrix | [M5GFX](https://github.com/m5stack/M5GFX/tree/28d47949bdc84f30881623476f555398e2194313), [M5Unified](https://github.com/m5stack/M5Unified/tree/96576a14247ddc935149145aa6b51943464120f1) | `src/lgfx/v1/panel/Panel_TM1680.*` in M5GFX for the matrix commands and frame layout, `src/board_detect/m5/pmic_ops.hpp` for the IOE1 pin that powers it. The buttons are M5PM1 inputs read over I2C (`src/utility/power/M5PM1_Class.inl` in M5Unified). See [`m5stack-corematrix.md`](m5stack-corematrix.md). |
| Every M5Stack board (AtomS3, StickS3, StickC Plus2, Cardputer ADV, Cardputer v1.1, StopWatch, CoreS3, Core2) | [m5stack/M5Unified](https://github.com/m5stack/M5Unified), and [M5GFX](https://github.com/m5stack/M5GFX) for the panels | `src/M5Unified.inl` for pins, buttons and audio. `src/utility/` for power and the battery (`Power_Class.inl`), the IMU, RTC, mic, speaker and LEDs. `src/M5GFX.cpp` in M5GFX for the panel. Search both for the model's `board_M5...` name. AtomS3 uses M5GFX's `Panel_GC9107` (GC9107 command table in `src/lgfx/v1/panel/Panel_GC9A01.hpp`); Muse uses Espressif's `espressif/esp_lcd_gc9107` component. For the StopWatch, M5's factory firmware [m5stack/M5StopWatch-UserDemo](https://github.com/m5stack/M5StopWatch-UserDemo): `main/hal/` for the power chip, IO expander, buttons and audio, and `main/apps/app_stopwatch/view/view.cpp` for where the buttons sit. For the Core2, Espressif's BSP [esp-bsp/bsp/m5stack_core_2](https://github.com/espressif/esp-bsp/tree/master/bsp/m5stack_core_2): `m5stack_core_2.c` for the AXP rail setup, display, touch and speaker init. |
| OSTB EchoEar-2ST (experimental) | [Product page](https://docs.yishierniao.cn/details/ai/echoear-2st/product.html), [user guide](https://docs.yishierniao.cn/details/ai/echoear-2st/user_guide.html), xiaozhi-esp32 [ESP-VoCat reference](https://github.com/78/xiaozhi-esp32/blob/0d576d3d4c049c6f55eaf879725dc23e516511b4/main/boards/espressif/esp-vocat/esp_vocat.cc) | The public ST77916 panel sequence is reused with its MIT notice. Stock ESP-VoCat pins differ from the measured EchoEar unit; use [the variant pin map](echoear-setup.md#hardware-map), not its generic pin configuration or an N32R8 box label. |
| Espressif ESP-VoCat v1.2 (experimental) | [ESP-VoCat BSP](https://github.com/espressif/esp-bsp/tree/master/bsp/esp_vocat), [user guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp-vocat/user_guide_v1.2.html), [schematic](https://dl.espressif.com/AE/esp-dev-kits/ESP-VoCat_SCH_V1_2.pdf) | Shares the EchoEar panel and codec setup. Use the dedicated v1.2 pin map. |
| Espressif ESP32-S3-BOX-3 | [espressif/esp-bsp](https://github.com/espressif/esp-bsp) | `bsp/esp-box-3/`: pins in `include/bsp/esp-box-3.h`, LCD/touch revision detection and codecs in `esp-box-3.c`, duplex I2S in `esp-box-3_idf5.c`. |
| Espressif ESP-Mosaico | [esp-mosaico/esp-mosaico-bsp](https://github.com/esp-mosaico/esp-mosaico-bsp), [esp-mosaico/esp-mosaico-claw](https://github.com/esp-mosaico/esp-mosaico-claw), the [user guides](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp-mosaico/index.html) | BSP: `components/esp-mosaico-bsp/` for the pins (v1.0 and v1.2), `components/mosaico_module_camera/` for the Camera Module, `components/mosaico_module_mgr/` for the slots' EEPROM. Claw: `components/mosaic_ui/core/mosaic_camera.c` for the rotation. The SC101IOT's paged registers: [espressif/esp32-camera](https://github.com/espressif/esp32-camera) `sensors/sc101iot.c`. |
| ALIENTEK ATK-DNESP32S3-BOX | No vendor repo for this board. xiaozhi-esp32's [atk-dnesp32s3-box board](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/alientek/atk-dnesp32s3-box) | `config.h` for the i80 LCD, I2S and button pins, then `atk_dnesp32s3_box.cc` for the XL9555 (address 0x20: P0.5 speaker enable, P0.7 backlight) and the ES8311. K1 and K2 are XL9555 P0.4 and P0.3, active low, found on a unit. Other ALIENTEK boxes (BOX0, BOX2, BOX3) sit beside it there with different pins. |
| ALIENTEK ATK-DNESP32S3-BOX2 | No vendor repo for this board. xiaozhi-esp32's [atk-dnesp32s3-box2-wifi board](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/alientek/atk-dnesp32s3-box2-wifi) | `config.h` for the i80 LCD, I2S, button and XL9555 lines (16-bit, 0x20: P1.2 power latch, P1.1 speaker enable, P1.7 charge state, P0.5 key L active low, P0.7 key M active high), `atk_dnesp32s3_box2.cc` for the ST7789 tuning table, the ES8389 and the power-off sequence, `power_manager.h` for the battery ADC (GPIO1) table. The `-4g` board beside it is the same hardware with a 4G modem. Not in xiaozhi: an SC7A20 accelerometer (WHO_AM_I 0x11, LIS2DH registers) answers at 0x19 on the same bus, found by an I2C scan on a unit. Key Q (P0.6) is the power key, active low on USB and battery; also found on a unit. |
| M5Stack CoreS3 | [espressif/esp-bsp](https://github.com/espressif/esp-bsp) | `bsp/m5stack_core_s3/`: pins in `include/bsp/m5stack_core_s3.h`, the AXP2101 rails and AW9523 lines each part needs in `src/bsp_feature_en.c` and `src/bsp_io_expander.c`, codecs in `src/bsp_audio.c`. Muse drives it through that BSP, `espressif/m5stack_core_s3`. |
| M5Stack Stack-Chan (K151) | [m5stack/StackChan](https://github.com/m5stack/StackChan/tree/28b9f0c8bd6acd81cb3c70f1a93c3e373b39d400/firmware), [M5Stack docs](https://docs.m5stack.com/en/StackChan) | A CoreS3 on a servo base. `firmware/main/hal/hal_servo.cpp` for the servo bus (UART, pins, per-unit zero positions, angle limits and stall protection), with the Feetech driver in `hal/drivers/FTServo_Arduino/`. `hal/hal_io_expander.cpp` and `hal/drivers/PY32IOExpander_Class/` for the base's PY32 expander: servo power on pin 0 and the 12 LEDs. |
| FoloToy AI Passport | [FoloToy/ai-passport](https://github.com/FoloToy/ai-passport) | `components/bsp/include/bsp_pins.h` for every pin, the button ladder's windows and the I2C addresses. `components/bsp/src/` for the ST7789P3's init table (`bsp_display.c`), the ES8311 setup (`bsp_audio.c`, keep `no_dac_ref`) and the CW2017 gauge (`bsp_battery.c`). `docs/hardware-design/` has the hardware guide. |
| AIPI Lite | xiaozhi-esp32's [aipi-lite board](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/xorigin/aipi-lite) | `config.h` for pins, then `aipi-lite.cc` and `power_manager.h`. |
| Guition JC3248W535 | No vendor repo. [me-processware/JC3248W535-Driver](https://github.com/me-processware/JC3248W535-Driver), [sirisakG2/JC3248W535C](https://github.com/sirisakG2/JC3248W535C) | `src/JC3248W535_Display.h` and `src/JC3248W535_Touch.h` in the driver for the LCD and touch pins and the touch read command; the notes repo for the audio pins and USB. Arduino_GFX's `Arduino_AXS15231B.h` for the panel's init sequence. |
| VN ESP32-S3 1.83-inch NV3023 | [TienHuyIoT/xiaozhi-esp32_vietnam](https://github.com/TienHuyIoT/xiaozhi-esp32_vietnam) | `main/boards/xiaozhi-ai-iot-vietnam-1st/`: `config.h` for pins, the `.cc` for the NV3023 init table and the codecs (`BoxAudioCodec`), `power_manager.h` for the battery. `xingzhi-cube-1.83tft-wifi/` has the same panel. |
| Home Assistant Voice Preview Edition | [esphome/home-assistant-voice-pe](https://github.com/esphome/home-assistant-voice-pe) | `home-assistant-voice.yaml`, its ESPHome config. |
| Elecrow CrowPanel Advance 4.3 V1.3 | [Elecrow-RD/CrowPanel-Advance-4.3-HMI-ESP32-S3-AI-Powered-IPS-Touch-Screen-800x480](https://github.com/Elecrow-RD/CrowPanel-Advance-4.3-HMI-ESP32-S3-AI-Powered-IPS-Touch-Screen-800x480) | `factory_sourcecode/LovyanGFX_Driver.h` for RGB and touch pins; `Eagle_SCH&PCB/1.3/readme.md` for STC8 commands and GT911 recovery. |
| Freenove FNK0104B | [Freenove/Freenove_ESP32_S3_Display](https://github.com/Freenove/Freenove_ESP32_S3_Display) | `Tutorial_With_Touch/Sketches/`: `Sketch_07.1_Music` (ES8311 + I2S pins), `Sketch_11.1_Touch` (FT6336U), `Sketch_05.1_Battery_Voltage` (battery divider), `Sketch_02.1_LedPixel` (WS2812 pin). `Libraries/FNK0104AB/` has the TFT_eSPI setup with the display pins. |
| Waveshare ESP32-S3-Touch-LCD-7 | [waveshareteam/ESP32-S3-Touch-LCD-7](https://github.com/waveshareteam/ESP32-S3-Touch-LCD-7), [waveshareteam/waveshare_boards](https://github.com/waveshareteam/waveshare_boards) | `examples/ESP-IDF/09_lvgl_v9_demo/components/waveshare_rgb_lcd_port.[ch]` for RGB timing, GT911 reset and CH422G output; `boards/esp32_s3_touch_lcd_7/` for the pin map. |
| Waveshare ESP32-S3-Touch-LCD-1.28 | No ESP-IDF vendor repo (Arduino and MicroPython demos on the [Waveshare wiki](https://www.waveshare.com/wiki/ESP32-S3-Touch-LCD-1.28)). [waveshareteam/RP2040-Touch-LCD-1.28](https://github.com/waveshareteam/RP2040-Touch-LCD-1.28) carries the same panel module | The wiki for pins, backlight and battery divider. `c/lib/LCD/LCD_1in28.c` in the RP2040 repo for the GC9A01A init and MADCTL, `c/lib/Touch/CST816S.c` for touch. |
| Waveshare ESP32-S3-Touch-LCD-3.49 V2 | [waveshareteam/ESP32-S3-Touch-LCD-3.49-V2](https://github.com/waveshareteam/ESP32-S3-Touch-LCD-3.49-V2) | `schematic/` for the pins and the TCA9554 lines (backlight enable, panel reset, battery switch, amp). `ESP-IDF/11_FactoryProgram`: `main/main.cpp` for the panel's init, reset and full-frame flush, `main/user_config.h` for the pins, `components/codec_board/board_cfg.txt` for the ES8311 and ES7210, `components/user_app/` for the backlight PWM and the battery switch. The repository without `-V2` is V1's, whose backlight and panel reset are on other pins. |
| Seeed Wio Tracker L2 (IPS) | [Seeed hardware overview](https://wiki.seeedstudio.com/meshtastic_wio_tracker_l2_intro/#hardware-overview), [Meshtastic L2 variant](https://github.com/meshtastic/firmware/tree/2ab8abdebb006e9bd4ef4fea8bdf95a258548583/variants/esp32s3/seeed_wio_tracker_L2) | `variant.h` for the two codecs and GPIOs, `earlyInitVariant()` in `src/platform/extra_variants/seeed_wio_tracker_l2/variant.cpp` for the expander, panel rails and GT911 address selection. The [board notes](seeed-wio-tracker-l2.md) link the NV3031B panel sequence and the LP5814 reference. |
| Seeed XIAO ESP32-S3 1.47 Touch Display | [Seeed-Studio/Seeed_GFX2](https://github.com/Seeed-Studio/Seeed_GFX2), the [Seeed board guide](https://wiki.seeedstudio.com/getting_started_1.47_inch_touch_display_esp32s3/) | `src/driver/tft/Driver_JD9853A.cpp` for the panel sequence, `src/touch/Touch_AXS5106L.cpp` for touch, and the `0519_DashBoard_147_ESP32` example for the PDM mic. The XIAO ESP32-S3 Plus wiki for D pin to GPIO. |
| Waveshare ESP32-P4-WIFI6-Touch-LCD-3.5 | [waveshareteam/ESP32-P4-WIFI6-Touch-LCD-3.5](https://github.com/waveshareteam/ESP32-P4-WIFI6-Touch-LCD-3.5) | `schematic/`, and the BSP component `waveshare/esp32_p4_wifi6_touch_lcd_3_5` for the pin map, LCD, touch and ES8311. C6 SDIO GPIO14–19, C6 enable GPIO54; the AXP2101 on I2C GPIO7/8 reports PWR. |
| Waveshare ESP32-P4-WIFI6-Touch-LCD-4.3 | [waveshareteam/ESP32-P4-WIFI6-Touch-LCD-4.3](https://github.com/waveshareteam/ESP32-P4-WIFI6-Touch-LCD-4.3) | `schematic/` and `docs/HARDWARE.md` for the pins. The BSP component `waveshare/esp32_p4_wifi6_touch_lcd_4_3` 1.0.1 (`esp32_p4_wifi6_touch_lcd_4_3.c`) for the ST7701 init table (copied into `board_waveshare_p4_lcd43.c`), the DSI timing and the inverted backlight PWM; Muse drives the panel, GT911 and codecs without it, since it pins LVGL 9.5.0. C6 SDIO GPIO14–19, C6 enable GPIO54, as on the 3.5. |
| VIEWE SmartRing-Plus | [VIEWESMART/SmartRing-Plus](https://github.com/VIEWESMART/SmartRing-Plus), [product page](https://viewedisplay.com/product/smart-ring-plus-esp32-ai-chatbot-1-8-inch-smart-touch-display/), BSP `viewesmart/smartring_plus` 1.1.2 | `schematic/` and `examples/esp-idf/` for the hardware. The BSP's `board_config.h` for pins, `lcd_init_seq.h` (B panel) for the init table, `bsp_battery.c` and `bsp_axp2101.c` for the V1 and V2 battery. Muse drives these directly, without the BSP. Audio is the board file's own 16 kHz I2S, not `bsp_audio_init()`. Muse leaves the BSP's GPIO47 soft power-off unused; power-off is the switch. See [`viewe-smartring-plus.md`](viewe-smartring-plus.md). |
| Seeed reSpeaker Lite | [respeaker/reSpeaker_Lite](https://github.com/respeaker/reSpeaker_Lite) | `doc/images/pinout.png`, the I2C examples, `xmos_firmwares/`. |
| Seeed reSpeaker XVF3800 with XIAO ESP32-S3 | [respeaker/reSpeaker_XVF3800_USB_4MIC_ARRAY](https://github.com/respeaker/reSpeaker_XVF3800_USB_4MIC_ARRAY), [Seeed wiki](https://wiki.seeedstudio.com/respeaker_xvf3800_xiao_i2s/) | `xmos_firmwares/i2s/` for clock role and the 1.0.9 baseline, `host_control/README.md` and `python_control/xvf_host.py` for VERSION, GPO and output ownership. Use the pre-soldered XIAO SKU only. |
| FutureProofHomes Satellite1 | [FutureProofHomes/Satellite1-Hardware](https://github.com/FutureProofHomes/Satellite1-Hardware), [FutureProofHomes/Satellite1-XMOS](https://github.com/FutureProofHomes/Satellite1-XMOS), [TI TAS2780 datasheet](https://www.ti.com/lit/gpn/tas2780) | Hardware repo core rev5.1 / HAT rev6.1 schematics for the pins, buses and supply rails — confirm the unit's PCB revision from the silkscreen before trusting it. XMOS firmware v1.1.0-beta.2 (`docs/device-control-spi-protocol.md`, its control resources and I2S setup) as the definition of the SPI control interface. TAS2780 datasheet for the amp bring-up. ESPHome's Satellite1 and TAS2780 code is GPLv3: do not use it as a reference for this Apache-2.0 driver. |
| SpotPear ESP32-AI-1.28 v1.0 | [Pinned reference firmware](https://github.com/tomorrow56/xiaozhi-esp32/tree/fed7f14669fddecc7a658c806ab072a972a2af97/main/boards/spotpear/spotpear-esp32-ai-1.28) | `config.h` for the old non-legged MAX98357A/NP0557 pin map; the board `.cc` for the GC9A01 and separate I2S clocks. Not the ES8311 box revision. |
| DFRobot UNIHIKER K10 | [DFRobot/framework-arduinounihiker](https://github.com/DFRobot/framework-arduinounihiker) | `libraries/unihiker_k10/src/`, `libraries/TFT_eSPI/User_Setup.h`, `variants/unihiker_k10/pins_arduino.h`, and the [schematic](https://www.unihiker.com/wiki/K10/HardwareReference/img/hardwarereference_onboard/UnihikerK10Schematic.pdf). |
| WeatherXM WG1200 | [WeatherXM/wg1200-firmware](https://github.com/WeatherXM/wg1200-firmware), [Seeed SenseCAP Indicator wiki](https://wiki.seeedstudio.com/SenseCAP_Indicator_Get_Started/) | WG1200 v1.1 schematic and firmware: `PCA9535` (`0x20`) lines for `ST7701S` CS/RST, `FT6336U` touch, `BMP390` (`0x77`) power switch (`IO1_2`), `SX1262` LoRa (`SPI3` sharing `GPIO41`/`48` after 9-bit LCD init), passive buzzer (`IO1_5`), `GPIO38` top button, `GPIO10` BOOT, and `0xC000` dual-boot partition layout. See [`wxm-wg1200.md`](wxm-wg1200.md). |
| OpenGND S1 | [OpenGND/s1-firmware](https://github.com/OpenGND/s1-firmware) | `firmware/muse-gadget-bsp/` for the vendor's copy of this port; `components/opengnd_board_power/` for the `RTC_GPIO7` latch, the RTC watchdog, the key gestures and the battery divider (4:1, GPIO5) and charge pin (GPIO6); `components/opengnd_lcd_hil/` for the NV3031A and CST226SE. No BSP in the component registry. |
| Waveshare ESP32-S3-RLCD-4.2 | [waveshareteam/ESP32-S3-RLCD-4.2](https://github.com/waveshareteam/ESP32-S3-RLCD-4.2) | `examples/esp-idf/09_LVGL_V9_Test`: `main/user_config.h` for the panel and I2C pins, `components/port_bsp/display_bsp.cpp` for the ST7305 init sequence and the landscape packed-pixel layout (copied into `waveshare_s3_rlcd42_init.h`). `07_Audio_Test`: `codec_board/board_cfg.txt` (`S3_RLCD_4_2`) for the I2S pins and the amplifier (GPIO46), `port_bsp/button_bsp.c` for BOOT (GPIO0) and KEY (GPIO18). `03_ADC_Test` for the battery voltage (GPIO4, ADC1 channel 3, 3:1 divider). The [docs](https://docs.waveshare.com/ESP32-S3-RLCD-4.2) cover the 4.2B too (same board with a screen cover). xiaozhi-esp32's [board](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/waveshare/esp32-s3-rlcd-4.2) is a second reference. |
| LilyGO T-Embed CC1101 | [Xinyuan-LilyGO/T-Embed-CC1101](https://github.com/Xinyuan-LilyGO/T-Embed-CC1101) | `examples/utilities.h` and `docs/pinmap_cn.md` for the pins: the switched 3.3 V rail (GPIO15), the shared SPI2 bus (LCD, microSD and CC1101 chip selects), the encoder (GPIO4/5, click GPIO0) and the side key (GPIO6). `lib/TFT_eSPI/User_Setups/Setup214_LilyGo_T_Embed_PN532.h` for the ST7789 (inverted, rotation 3 in `examples/encode_test`), `examples/test_mic_speaker` for the PDM mic (I2S0) and MAX98357A (I2S1), `examples/factory/factory.cpp` for the encoder steps and power-off. Muse leaves the CC1101, PN532, IR, WS2812 and BQ25896/BQ27220 unused. |

For the Cardputer keyboards, also read [m5stack/M5Cardputer](https://github.com/m5stack/M5Cardputer): `src/utility/Keyboard/KeyboardReader/TCA8418.cpp` and `src/utility/Adafruit_TCA8418/` for the ADV, `src/utility/Keyboard/KeyboardReader/IOMatrix.cpp` (the 74HC138 scan) and the key map in `src/utility/Keyboard/Keyboard.h` for the v1.1. M5Unified has the v1.1 as `board_M5Cardputer`: PDM mic on GPIO46 with its clock on GPIO43, NS4168 on I2S1 (BCLK 41, word select 43, data 42).

## 1. Gather the facts

Collect these before you write anything, and cite where each came from (the
vendor source, wiki, schematic, BSP or a reference firmware such as
xiaozhi-esp32) in a comment at the top of the overlay or board file. Don't
guess pins.

- Chip and module: target, flash size, PSRAM size and mode (none, quad or
  octal; an `R8` in an S3 part number means 8 MB octal).
- USB: native USB (`usbmodem`, `ttyACM`) or a bridge such as a CH340 or
  CH9102 (`usbserial`, `wchusbserial`, `ttyUSB`), with its USB vendor and
  product ID. The Muse tools find boards by these, not by port name.
- Buttons and their GPIOs. BOOT is GPIO0 on the ESP32 and S3, GPIO9 on the C3
  and C6, and GPIO28 on the C5.
- The status light, if any: type (addressable or PWM RGB) and pins.
- The display: controller, bus (SPI, QSPI, RGB, I80), resolution, pins and
  backlight. Touch controller and pins.
- Audio codec, mic and speaker. The PMU or battery sense.
- Whether the vendor publishes a BSP in the ESP Component Registry.

For an M5Stack board, or any board from a vendor under Vendor sources, start
from that vendor's code.

## 2. Pick the kind

| Kind | Status shown on | You add | Start from |
|---|---|---|---|
| Light | status LED, or nothing | an overlay | `sdkconfig.defaults` (the C5 DevKitC-1) |
| Status screen | edge bars and an animation | an overlay and a display backend in `main/` | `sdkconfig.ideaspark`, `sdkconfig.sensecap-indicator` |
| E-paper | a status screen with text | an overlay and its own `led_status.h` implementation | `sdkconfig.reterminal-e1001`, `sdkconfig.reterminal-e1002`, `main/epaper_status.c` |
| UI | LVGL avatar, voice and settings | an overlay on top of `sdkconfig.muse` and a `muse_board_t` | `sdkconfig.muse-*` |

A board with a screen, mic and speaker should run the full UI. The UI needs 8 MB
of flash or more: 16 MB boards use `partitions_muse.csv`, and 8 MB boards
`partitions_muse_8mb.csv`. Without PSRAM it loses the tunnel and images, and voice
notes go over Link's session with text-only replies. Link builds need 8 MB or
more, since `partitions.csv` ends past 4 MB and its offsets must not move. A
4 MB board needs its own single-app table and has no OTA, as the Waveshare C6
LCD 1.47 and the CYD do (`partitions_waveshare_c6_lcd_147.csv`,
`partitions_cyd_4mb.csv`).

## 3. Name it

Use the vendor and model, in lowercase with hyphens, and add the chip and
screen size when the vendor sells the model in several versions
(`waveshare-s3-175c`). Reuse that name everywhere:

| Where | Light / status screen | UI |
|---|---|---|
| Overlay | `devices/sdkconfig.<name>` | `devices/sdkconfig.muse-<name>` |
| Helper | `tools/board.sh <name>` | `tools/muse/board.sh build <alias>` |
| Kconfig | `HOMEHUB_LED_BACKEND_<VENDOR>_<CONTROLLER>` (new backends only) | `MUSE_BOARD_<NAME>`, `MUSE_BOARD_ID "<name_with_underscores>"` |
| Source | `main/led_status.c` block | `components/muse/boards/board_<name_with_underscores>.c` |

## 4. Write the overlay (every board)

Copy the closest overlay and keep its layout: a header comment naming the
board, its chip, flash, PSRAM and USB bridge, which file it loads after, then
settings grouped under short comments saying why. Set:

- `CONFIG_IDF_TARGET="esp32xx"`, followed by the board's model:
  `CONFIG_MUSE_DEVICE_MODEL_ID="muse-gadget-<name>"` and
  `CONFIG_MUSE_DEVICE_MODEL_NAME` with its name from `devices/README.md`.
  Another profile of the same hardware uses the same two lines
  (`../../protocols/DEVICE.md`). Light and status-screen boards use the guide
  `main/guide.md`, and full-UI boards `devices/guides/muse.md`. Guides say
  what the board is and can do, what it shows, its controls, recovery and
  limits, not how to set it up or pair it. If that guide
  would be wrong about the board's controls, write `devices/guides/<name>.md`
  following "Guides in this repository" in `../../protocols/DEVICE.md`, and set
  `CONFIG_MUSE_DEVICE_GUIDE` to it.
- `CONFIG_HOMEHUB_BUTTON_GPIO`. The button is active low with an internal
  pull-up. Boards with the full UI ignore it, because their talk button or touch control confirms pairing.
- The status backend, `CONFIG_HOMEHUB_LED_BACKEND_*=y` (`..._NONE` for no
  light). `sdkconfig.muse` sets `..._MUSE` for you.
- Flash: `CONFIG_ESPTOOLPY_FLASHSIZE_<N>MB=y` and
  `CONFIG_ESPTOOLPY_FLASHSIZE="<N>MB"`. Use `CONFIG_ESPTOOLPY_FLASHMODE_DIO=y`
  unless you know the part does QIO.
- PSRAM. `sdkconfig.defaults` assumes quad. Octal needs `CONFIG_SPIRAM_MODE_OCT=y`
  (see `sdkconfig.sensecap-indicator`). With no PSRAM, copy the whole block from
  `sdkconfig.ideaspark`: `CONFIG_SPIRAM=n`, mbedtls internal allocation,
  `CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN=4096` and `CONFIG_HOMEHUB_TUNNEL=n`.
- `CONFIG_HOMEHUB_BLE_NAME_SUFFIX="-Disp"` on status-screen boards, which
  advertise as `MuseGadget-Disp-XXXXXX`. Light boards keep the defaults, and
  `sdkconfig.muse` sets the `MuseGadget` prefix explicitly.
- On a classic ESP32, `sdkconfig.ideaspark`'s chip block: `CONFIG_ESP32_REV_MIN_3=y`
  (signed apps need it), BLE-only BTDM, and the Wi-Fi and lwIP IRAM options off.

`sdkconfig.defaults` is tuned for the C5 (IRAM placement, Wi-Fi buffers). On
other chips, Kconfig ignores options that don't exist and drops options whose
dependencies aren't met, without failing the build. Step 8 checks for this.

## 5. Status-screen boards: add a display backend

Everything above the panel comes for free under `CONFIG_HOMEHUB_DISPLAY`: bars,
animation, agent name, connected dot, images and the `display.*` commands.
Your backend supplies the panel.

In `main/Kconfig.projbuild`:

- Add `config HOMEHUB_LED_BACKEND_<X>` to the `HOMEHUB_LED_BACKEND` choice,
  with `depends on` for the target (and `SPIRAM` if it needs a frame buffer in
  PSRAM), and mention the board in the choice's help.
- Add `default y if HOMEHUB_LED_BACKEND_<X>` to `HOMEHUB_DISPLAY`.

In `main/led_status.c`:

- Pins and geometry: an `#elif CONFIG_HOMEHUB_LED_BACKEND_<X>` block beside the
  ideaspark and SenseCAP Indicator ones. Define `LCD_NAME`, `LCD_H_RES`,
  `LCD_V_RES` (portrait), `LCD_PIN_BL`, `LCD_BAR_ROWS`, `LCD_ANIM_SCALE`,
  `LCD_DOT_MARGIN`, `LCD_BUF_CAPS` and your bus pins. The animation is 56×59
  cells, so keep `56 * LCD_ANIM_SCALE <= LCD_H_RES`.
- The panel functions: `lcd_draw()` (it returns once `buf` can be reused),
  `lcd_from_be()` (the panel's RGB565 byte order), `lcd_panel_init()` (it
  creates `s_panel`) and `lcd_panel_on()`.
- Four places split by backend, the SPI panels first and
  `#elif CONFIG_HOMEHUB_LED_BACKEND_SENSECAP_ST7701` last: the includes,
  `lcd_draw()` and `lcd_from_be()`, `lcd_panel_init()` and `lcd_panel_on()`,
  and the pixel copy in `lcd_draw_image_rect()`. Add yours to each: another
  SPI panel joins the SPI branches (pick its driver in `lcd_panel_init()`, as
  the CYD does), and anything else gets its own `#elif`. The pixel
  copy depends only on byte order. SPI panels usually take big-endian like the
  ideaspark, and RGB frame buffers take native order like the SenseCAP
  Indicator.
- `led_hw_init()` turns the backlight on by driving `LCD_PIN_BL` high. A
  backlight that is active low, PWM or behind an expander needs a change there.

If the panel driver isn't part of `esp_lcd` in IDF v6.0.3 (check
`$IDF_PATH/components/esp_lcd`), add it to `main/idf_component.yml`, and to
`GADGET_REQUIRES` in `main/CMakeLists.txt` under an `if()` for your backend, as
`led_strip` is. Images from Muse are sized with
`tools/image_for_display.py --width W --height H`.

A single addressable LED on another pin needs only the overlay:
`CONFIG_HOMEHUB_LED_BACKEND_DEVKIT_GPIO27=y` and `CONFIG_HOMEHUB_LED_STRIP_GPIO`
(and `CONFIG_HOMEHUB_LED_RGB_ORDER=n` for the usual GRB order). Another LED type
follows the same two steps. Copy `DEVKIT_GPIO27` (addressable) or `PWM_RGB`.

## 6. Boards with the full UI: add a board

1. **Kconfig.** In `components/muse/Kconfig`, add `config MUSE_BOARD_<NAME>`
   to the `MUSE_BOARD` choice with `depends on IDF_TARGET_<CHIP>`. Then add
   `default "<id>" if MUSE_BOARD_<NAME>` to `MUSE_BOARD_ID`, above
   `default "none"`.
2. **Sources.** In `components/muse/CMakeLists.txt`, add
   `elseif(CONFIG_MUSE_BOARD_<NAME>)` and `list(APPEND srcs "boards/board_<id>.c")`.
   Any new IDF component goes in the unconditional `REQUIRES` or
   `PRIV_REQUIRES`, because requirements resolve before Kconfig.
3. **Managed components.** In `components/muse/idf_component.yml`, add the
   vendor BSP with `rules: - if: "$CONFIG{MUSE_BOARD_ID} == \"<id>\""`. Add
   `<id>` to the `esp_lvgl_adapter` rule if you use it. Always key rules on
   `MUSE_BOARD_ID`, never on `MUSE_BOARD_<NAME>`, which is undefined on other
   targets.
4. **Board file.** Write `components/muse/boards/board_<id>.c`. It defines a
   `static const muse_board_t s_board` (see `muse_board.h`) and
   `muse_board_get()`. Start from `board_waveshare_c6_18.c` or
   `board_waveshare_s3_175c.c` when a vendor BSP does the display, touch,
   codec and PMU. Start from `board_aipi.c` when you drive `esp_lcd`, the codec
   and GPIOs yourself.
5. **Overlay.** Write `devices/sdkconfig.muse-<name>`, loaded after
   `sdkconfig.muse`. It holds the target and model (step 4),
   `CONFIG_MUSE_BOARD_<NAME>=y`, PSRAM, the flash size if it isn't 16 MB (with
   8 MB, also
   `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_muse_8mb.csv"`), and any
   LVGL fonts or options the board needs. Leave bench options, like
   screenshots, to `sdkconfig.muse-bench` (`MUSE_BENCH=1`). Leave the CJK
   caption font off: it's opt-in on every board, through
   `sdkconfig.muse-cjk` ([CJK captions](README.md#cjk-captions)).
6. **Helper.** Add a case to `tools/muse/board.sh` with a short alias, the
   profile (the overlay suffix), the target, and `baud` if its USB bridge
   can't take 460800. Add the alias to the usage comment and to `${2:?...}`.
   In `tools/muse/ports.py`, map the alias to its console's USB vendor and
   product ID in `USB` (a new bridge gets a constant and a `KINDS` name), and
   add it to `COMMANDS` if its console takes Muse's serial commands. Then map
   the board's `name` to the alias in `BOARDS` in `tools/muse/avatar.py`.

The fields of `muse_board_t`:

| Field | Contract |
|---|---|
| `name`, `width`, `height` | The panel as the UI draws it |
| `round`, `touch` | Round panel; `touch` only if `display_start` returns an input device |
| `touch_talk` | Optional on-screen push-to-talk, alone or beside a physical talk button. The LVGL microphone sends press/release edges through the existing input handler, and an explicit screen press confirms pending pairing (not on boards with `pairing_on_screen`, which confirm with the on-screen Confirm control). Releasing either source normally ends the recording. Defaults to false and requires `touch`. |
| `keyboard` | Dedicated navigation keys: `poll_buttons` emits `MUSE_BTN_UP/DOWN/LEFT/RIGHT/ENTER/ESCAPE` presses. Enter selects and confirms pairing; Talk is not repurposed as Select while the menu is open. Defaults to false for two-button boards. |
| `talk_button`, `aux_button` | On-screen captions ("boot", "pwr"). `talk_hint` and `aux_hint` place them next to the physical button |
| `wake_button` | The menu's power-off page names this button as the one that turns the board back on, when that isn't `aux_button` (and the board has no `keyboard`). May be NULL |
| `flat_menu_hints` | With `aux_hint` on `LV_ALIGN_RIGHT_MID` the menu turns that button's hint on end, drawn through a ~14 KB layer. Set it on a board that can't spare the RAM (the ESP32-C3): the hint lies flat on the menu's bar instead |
| `frame_ms` | Avatar frame period: 40 on the S3 boards, 50 on the C6. A mode change (a talk press) draws at once, not at the next frame |
| `avatar_px` | Optional avatar canvas size in pixels; 0 uses the layout default |
| `init` | Runs first: power latches, I2C bus, PMU |
| `display_start` | Panel, LVGL and its task. Returns the display; leaves `*touch` NULL without touch |
| `display_lock`, `display_unlock` | LVGL's lock |
| `set_brightness` | 0 to 100. A person chooses down to 10% (Settings, the button menu, phone setup, the console's `brightness=`); a screen still readable lower can set its own floor: `CONFIG_MUSE_BRIGHTNESS_FLOOR=y` in its overlay (off by default) and `muse_settings_set_brightness_min(1..100)` in its `init`, which runs before `muse_settings_init()`. The device's status then reports `brightness_min`, and the web flasher and phone setup take it as their slider's lowest |
| `set_rotation` | Optional. How far the device is turned clockwise, in quarter turns (0-3), from Settings > Display > Rotation, called once at boot with the display lock held, before the UI is built: turn the picture back to upright, with touch, the rim hints and the keys' names (`talk_button` and the rest), and return true; if the panel refuses the turn, leave all of them upright and return false (Settings then ticks Upright, and the saved row can be confirmed again). `board_m5stack_stopwatch.c` uses the panel's MADCTL, so video follows too, keeps `s_board` writable for the hints and names, and times bands against TE only upright, since the panel still scans its own rows. NULL hides the setting |
| `panel_sleep` | Puts the panel to sleep when the screen goes off. May be NULL: then only the backlight turns off |
| `display_pause` | Once the screen is dark on battery: stops LVGL (`esp_lv_adapter_pause`), sleeps the touch controller and stops anything else holding a PM lock, so the chip can light-sleep. Only buttons wake it. With a USB host attached the CPU stays at full speed anyway. May be NULL: LVGL keeps running and the CPU stays at full speed. Needs the PM block in the overlay (see `sdkconfig.muse-aipi`), and with PSRAM its static-buffers block too: light sleep's code takes internal RAM Link needs. CPU power-down in light sleep (`CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP`) saves more but takes about 15 KB of internal RAM for good on an S3 with PSRAM (`muse_input_power_init()` takes it at boot, before the radios fragment the heap): the Watcher pays for it with `CONFIG_MUSE_STATIC_BUFFERS_IN_PSRAM` |
| `audio_init` | `esp_codec_dev` speaker and mic. A mic without a codec (PDM) leaves the mic NULL and supplies `mic_read`, as `board_crowpanel_advance_43.c` does. `mic_slot` is 0 or 1, or -1 to mix. `set_mic_gain` may be NULL |
| `audio_power` | Audio power such as an amp's enable: on once the codecs are open, off before they close to rest. May be NULL |
| `codec_power` | The codecs' own supply, where the board switches it: on before they open (the first time too, before `audio_init`), off once both have closed to rest. While it's off, `muse_audio` sends them nothing and reapplies volume and gain on the next open. Park the I2S lines so they don't feed the unpowered codec, and redo any codec setup a power-on reset loses (see `board_m5stack_stopwatch.c`). May be NULL: always powered |
| `poll_buttons` | Called every 10 ms, or 50 ms while the display is paused and `wait_buttons` is NULL. Returns `MUSE_BTN_*` edges. Report each press with the prompt showing read where its key was last seen up (`muse_input_press_seen_up()`, `muse_press_order.h`): pairing counts a press only if its key was seen up after the prompt armed, never by when it was reported. A press without it counts as up at the previous poll, even one whose read failed, so a source whose read can fail calls it. A board whose presses come from more than one source (two GPIO keys, a GPIO key and the PMU's, a key and an expander's) passes each source's events through `muse_input_press_seen_for()` right after that source's read, on a statement of its own, so each key's press counts from its own key's evidence, never from another's in the same poll. Two keys that both talk (the Cardputer ADV's GO and Space, the S3 2.16's KEY3 and PWR) report a press of either while the other holds talk as the held press's release and the new press in one poll, so the new press counts from its own key and a hold never hides it. A debounced key reports the last sample that read it up with its debounced state up (its press starts at its debounced edge; a sample the debounced state hasn't followed yet is no up evidence, down, such as one after a gap in the polls, or up, a release under way, so a key still debouncing holds back only its own press; a bounce up while it's held is no release). The GPIO and PMU helpers do this; read the PMU key with `muse_pmu_key_due()`, so a new showing's first poll reads it. A source with no level to read reports where it last showed nothing pending only if its events mark a press's start (a latched press edge, a key FIFO's press events, the FIFO read until it's empty at a new showing and the keys read then flushed); a click reported only at its release can't say when its press began. A prompt's arming calls it itself, under the input task's poll lock, on the arming task: LVGL's (a setup prompt or the update card), the e-paper UI's, the task that asks for an update on the e-paper UI, the Link task on a board with no prompt UI, the input task on a takeover. So a key up then counts as seen up for it: keep it safe to run there (no long waits, nothing shared with `read_power` or `wait_buttons` without a lock); its edges reach the input task at its next poll. If the lock is held past a short wait, the prompt takes no press until the input task's next poll has read the keys. Known exceptions, each bounded: the StopWatch's PMIC read retries up to about 170 ms, the BOX2's `check_flip()` takes the LVGL lock (recursive) and turns the picture, and `muse_gpio_buttons_wait()` reads a button's debounced state without the lock (at worst its wait ends early or waits for the next change). A failed read counts as neither up nor down for pairing (reads that keep failing may still end a held press, as no key does: the AI Passport ladder). One reported once a hold passes its threshold, not at its edge, adds `MUSE_BTN_TALK_HELD`: call `muse_input_touch_down()` at its touch-down, and pairing counts it from there (the update prompt never takes it). Use `muse_gpio_button_*` for GPIO buttons, or `muse_pmu_poll_key()` for an AXP2101 PWR key |
| `poll_capacitive_touch` | Optional callback returning one fresh, timestamped frame per call. Events and finger position feed `capacitive_touch`. The input task latches ownership when the contact begins. A pad's press keeps no up evidence, so a pad never confirms a pairing prompt. |
| `pairing_on_screen` | A talk press (a pad, the screen microphone) never confirms pairing; it wakes the screen to the prompt. The on-screen Confirm control does, or a confirm key (Enter, the second key). Set it where the talk control is easy to touch by accident (ESP-VoCat). |
| `app_touch_exit` | Show a firmware-owned Close button above the app. Talk remains available to the firmware. |
| `wait_buttons` | While the display is paused: blocks until a button changes, so the chip light-sleeps instead of waking to poll. `muse_gpio_buttons_wait()` for GPIO buttons; a key only the PMU sees has to be polled, unless the PMU can interrupt (the StopWatch's M5PM1 pulls GPIO12 low on a click). May be NULL: polled every 50 ms |
| `motion_enable`, `motion_read` | Only with `CONFIG_MUSE_MOTION_GESTURES` (lift to wake and face-down quiet; the 1.75C so far), called from the input task. `motion_enable` turns the accelerometer on or off. `motion_read` fills one sample in milli-g, +Z out of the screen, or returns `ESP_ERR_NOT_FINISHED` when there's no new one; any other error, or a second without a sample, turns the gestures off. See `boards/qmi8658_motion.c` |
| `read_power` | May be NULL (no battery). `muse_pmu_read_power` on an AXP2101. Leave `battery_mv` 0 if the board can't measure the voltage in millivolts. The battery meter (`muse_battery.h`: Settings → Battery, `tools/muse/power.py`) reads it |
| `power_off` | Required. Returns only if it fails; return `ESP_ERR_NOT_SUPPORTED` when no software power mechanism is verified (EchoEar-2ST). Do not guess a latch GPIO. |

On a classic ESP32 (see `board_m5stack_stickc_plus2.c`):

- There's no USB Serial/JTAG, so the Muse tools use the console UART behind
  the USB bridge. `muse_console.h` covers both; don't call either driver
  directly.
- Set `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y` (with
  `CONFIG_ESP32_REV_MIN_3=y`). Muse's voice task keeps its stack in PSRAM, and
  without it the board asserts at boot and restarts in a loop.
- GPIO34 to 39 are inputs only, with no pull-ups. Buttons on them need the
  board's own pull-ups.
- Only I2S0 does PDM. Its PDM-to-PCM filter leaves a large DC offset, so
  remove it before the mic gain or the samples clip. Each 16-bit stereo pair
  lands swapped in memory, so a mic on the right slot is `mic_slot` 0.

## 7. Wire up the tools and docs

- For light and status-screen boards, add a case to `tools/board.sh` with
  `TARGET`, the overlay appended to `DEFAULTS`, and the `PORTS` globs for its
  USB. Add a line to the usage comment, and widen the `sed -n` range
  in `usage()` by the lines you added.
- In `devices/README.md`, add a row to Supported devices, a column to
  Features, and a row to Build. Link only to reference and product pages you
  have opened, and use "—" when there is none.
- If the vendor publishes code for the board, add it to Vendor sources above.
- Add the board to the Supported boards table in `../AGENTS.md` and the Boards
  table in `../README.md`. If the board changes the BLE name or how status is
  shown, update "First boot and pairing" too.

## 8. Verify

1. Build the new board from scratch in its own directory (delete it first if
   it exists): `tools/board.sh <name> build` or
   `tools/muse/board.sh build <alias>`.
2. Check that every line of the overlay reached the generated config. Anything
   listed was misspelled, or had its dependencies unmet:

   ```sh
   o=devices/sdkconfig.<name>; s=build-<name>/sdkconfig
   grep '^CONFIG_' "$o" | while IFS= read -r l; do
     k=${l%%=*}
     case $l in *=n) ! grep -q "^$k=" "$s" ;; *) grep -qxF "$l" "$s" ;; esac ||
       echo "not applied: $l"
   done
   ```

3. Check the `check_sizes` line ("Smallest app partition is ..."). Flag
   anything under 10% free.
4. Rebuild what you touched: `idf.py build`, plus the ideaspark and SenseCAP
   Indicator if you changed `led_status.c`, or another board with the full UI if you changed
   `components/muse`. UI and other builds share `managed_components/`, so
   delete it and `dependencies.lock` between them.
5. Run the host tests: `python3 -m unittest discover -s tests -p 'test_*.py'`.
6. On hardware, flash and capture the boot with `tools/muse/monitor.py PORT 30`
   (for a board with the full UI, `$(tools/muse/ports.py <alias>)` gives the port).
   You should see `link.main: Muse Gadget starting` and the `link.led: LED
   status ready: ...` line for your backend, PSRAM found if the board has it,
   and no panic or reboot loop. The status should breathe orange, and a BLE
   scan should show `<prefix>-XXXXXX`.

If you don't have the board, say that the port was only built, not run.

## 9. Power measurement

Optional, for battery-powered boards. Measuring with a Nordic PPK2 on the
battery input is documented in `docs/power/`; read the doc that matches the
job before touching hardware:

| When | Read |
|---|---|
| Before any PPK2 use: authorization and fixture gates, host setup, the single continuous source owner, the control handshake, accepting a capture | [`docs/power/ppk2.md`](../docs/power/ppk2.md) |
| Profiling a new board or device: choosing a level, the fixture checklist, porting the `CONFIG_MUSE_POWER_TEST` diagnostic | [`docs/power/README.md`](../docs/power/README.md) |
| Running or extending the SenseCAP Watcher sweep | [`docs/power/sensecap-watcher.md`](../docs/power/sensecap-watcher.md) |

The diagnostic core is already board-neutral: implement `muse_ptest_board_*`
from `components/muse/boards/muse_power_test_board.h`, including the board
name and immutable state matrices, and extend its supported-board Kconfig
list. Use `tools/power/power_sweep.py`; do not fork or rename the core, and
keep the Watcher conformance tests green. The board owner's authorization and
the fixture checks come before any hardware step.
