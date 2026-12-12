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

/* Experimental FutureProofHomes Satellite1 port.
 *
 * Hardware reference: https://github.com/flashingcursor/Satellite1-ESPHome
 * (pin map, SPI servicer protocol, TAS2780 driver, mic decimation) and
 * https://github.com/FutureProofHomes/Satellite1-Hardware (schematics).
 * Pin numbers below assume core rev5.1 / hat rev6.1 schematics -- the
 * latest in the hardware repo. The tested unit's PCB revision is unconfirmed
 * from the silkscreen: if it is an older rev, re-check the pins against
 * that rev's schematic before trusting this file.
 *
 * The ESP32-S3 talks to the XMOS XU316 over a custom SPI servicer protocol
 * (not I2C), audio runs at 48 kHz native while the Muse voice path is
 * 16 kHz, and the 25 W speaker runs through a TAS2780 amp (I2C 0x3F).
 * The XMOS firmware (v1.1.0-beta.2) is left exactly as it is: this port never
 * reflashes it. Flashing this firmware replaces ESPHome on the ESP32-S3;
 * keep a known-good ESPHome binary for the unit to flash back.
 *
 * SPI: SPI2, CS GPIO10, 8 MHz, MODE3, MSB first. The ESPHome YAML
 * (satellite1.base.yaml) says MODE3 / 8 MHz; the satellite1 C++ class
 * template defaults say mode 0 / 1 kHz, but the YAML is what runs, so the
 * YAML wins. Confirm clock/mode on the wire at bring-up if the servicer
 * does not answer.
 * I2S: slave role (XMOS is clock master), 48 kHz, Philips slot, 32-bit
 * stereo. BCLK GPIO8, WS GPIO7, MCLK GPIO16, DOUT GPIO9, DIN GPIO15.
 * Mic: every third 48 kHz frame's left slot, decimated to 16 kHz mono --
 * the same stream ESPHome feeds its wake-word engine (its micro_wake_word
 * takes channel 0 of the decimated stream). Which slot carries the
 * processed mic is still hardware-unverified: flip
 * CONFIG_SATELLITE1_MIC_SLOT_RIGHT to try the right slot instead.
 * Amp: TAS2780 in fixed power mode 0 (ESPHome's no-PD fallback). USB-C PD
 * negotiation (FUSB302B) is NOT ported in v1, so loudness on a plain 5 V
 * supply is unverified -- if mode 0 is unusably quiet, PD jumps onto the
 * critical path. The PCM5122 line-out DAC (I2C 0x4D) is left alone in v1.
 * Buttons: action GPIO0 (the SDK button driver), Vol+/Vol-/HW mute via
 * the XMOS GPIO servicer (INPUT_A pins 0/2/3; mute is NOT inverted).
 * LED ring: 24x WS2812 on GPIO21, driven directly over RMT by led_status.c
 * (HOMEHUB_LED_BACKEND_SATELLITE1), not through this file.
 */
#include "voice_board.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <string.h>

#ifndef CONFIG_HOMEHUB_VOICE_BOARD_SATELLITE1
#error "voice_board_satellite1.c requires CONFIG_HOMEHUB_VOICE_BOARD_SATELLITE1"
#endif

#define SAT1_SPI_MOSI 11
#define SAT1_SPI_MISO 13
#define SAT1_SPI_CLK 12
#define SAT1_SPI_CS 10
#define SAT1_SPI_HZ 8000000
#define SAT1_XMOS_RST_GPIO 4
#define SAT1_I2C_SDA 5
#define SAT1_I2C_SCL 6
#define SAT1_TAS2780_ADDR 0x3F
#define SAT1_I2S_BCLK 8
#define SAT1_I2S_WS 7
#define SAT1_I2S_MCLK 16
#define SAT1_I2S_DOUT 9
#define SAT1_I2S_DIN 15
#define SAT1_I2S_RATE 48000
#define SAT1_I2S_DMA_FRAMES 480
#define SAT1_MIC_CHUNK_FRAMES 320
#define SAT1_MIC_DECIMATION 3
#if defined(CONFIG_SATELLITE1_MIC_SLOT_RIGHT) && CONFIG_SATELLITE1_MIC_SLOT_RIGHT
#define SAT1_MIC_SLOT 1
#else
#define SAT1_MIC_SLOT 0
#endif
#define SAT1_CONTROL_RETRIES 3
#define SAT1_CONTROL_RETRY_MS 1
#define SAT1_BOOT_WAIT_MS 3000
#define SAT1_BOOT_RETRY_MS 250
#define SAT1_RESET_PULSE_MS 100
/* CS is driven as a GPIO, as ESPHome does, so the XMOS software SPI slave
 * has time to arm its port before the first clock edge. With the SPI
 * peripheral's hardware CS the first clock follows CS by half a bit time
 * and the XMOS drops byte 0 in both directions. */
#define SAT1_CS_SETUP_US 10
#define SAT1_CS_HOLD_US 2
#define SAT1_I2C_TIMEOUT_MS 100
#define SAT1_I2S_TIMEOUT_MS 500
#define SAT1_SPEAKER_TIMEOUT_MS 1000

/* XMOS servicer protocol (esphome/components/satellite1/satellite1.h). */
#define SAT1_CNTRL_ID 1
#define SAT1_READ_BIT 0x80
#define SAT1_RET_CMD_SUCCESS 0
#define SAT1_RET_IGNORED 7
#define SAT1_RET_PAYLOAD_AVAILABLE 23
#define SAT1_CONTROL_GET_VERSION (0 | SAT1_READ_BIT)
#define SAT1_RES_GPIO_IN_A 211
#define SAT1_RES_GPIO_IN_B 212
#define SAT1_RES_GPIO_OUT_A 221
#define SAT1_RES_DFU 240
#define SAT1_DFU_GET_VERSION (88 | SAT1_READ_BIT)
#define SAT1_STATUS_LEN 4
#define SAT1_STATUS_GPIO_IN_A 1
#define SAT1_GPIO_VOL_UP_PIN 0
#define SAT1_GPIO_VOL_DOWN_PIN 2
/* ~100 ms of release at the dial task's 20 ms poll (see sat1_button_steps). */
#define SAT1_BUTTON_RELEASE_POLLS 5
/* A held Vol+/Vol- steps again this often. */
#define SAT1_BUTTON_REPEAT_MS 500
#define SAT1_GPIO_MUTE_PIN 3

/* TAS2780 registers (esphome/components/tas2780/tas2780.cpp). Page 0
 * unless noted. */
#define TAS_PAGE_SELECT 0x00
#define TAS_SW_RESET 0x01
#define TAS_MODE_CTRL 0x02
#define TAS_MODE_CTRL_BOP_SRC_PVDD_UVLO 0x80
#define TAS_MODE_CTRL_MODE_MASK 0x07
#define TAS_MODE_CTRL_ACTIVE 0x00
#define TAS_MODE_CTRL_SHTDWN 0x02
#define TAS_CHNL_0 0x03
#define TAS_CHNL_0_CDS_MODE_SHIFT 6
#define TAS_CHNL_0_CDS_MODE_MASK (0x03 << TAS_CHNL_0_CDS_MODE_SHIFT)
#define TAS_CHNL_0_AMP_LEVEL_SHIFT 1
#define TAS_CHNL_0_AMP_LEVEL_MASK (0x1F << TAS_CHNL_0_AMP_LEVEL_SHIFT)
#define TAS_DC_BLK0 0x04
#define TAS_DC_BLK0_VBAT1S_MODE_SHIFT 7
#define TAS_DC_BLK1 0x05
#define TAS_TDM_CFG2 0x0A
#define TAS_TDM_CFG2_RX_SCFG_STEREO_DWN_MIX (3 << 4)
#define TAS_TDM_CFG2_RX_WLEN_32BIT (3 << 2)
#define TAS_TDM_CFG2_RX_SLEN_32BIT 2
#define TAS_TDM_CFG5 0x0E
#define TAS_TDM_CFG6 0x0F
#define TAS_DVC 0x1A
#define TAS_DVC_MUTE 0xC9
#define TAS_DVC_MAX_ATTN 0xC8
#define TAS_INT_MASK4 0x3D
#define TAS_INT_MASK2 0x40
#define TAS_INT_MASK3 0x41
#define TAS_INT_MASK1 0x3C
#define TAS_INT_CLK_CFG 0x5C
#define TAS_PVDD_UVLO 0x71
#define TAS_LSR 0x19
#define TAS_INIT_0 0x17
#define TAS_INIT_1 0x21
#define TAS_INIT_2 0x35
#define TAS_INIT_3 0x3E
/* Power mode 0 is ESPHome's fallback when no >= 9 V PD contract is present:
 * PVDD is the only supply used to deliver output power. Mode 2 (what
 * ESPHome uses with a 20 V contract) is the follow-up once PD is ported. */
#define SAT1_TAS2780_POWER_MODE 0
#define SAT1_TAS2780_AMP_LEVEL 8
#define SAT1_TAS2780_VOL_MIN 0.3f
#define SAT1_TAS2780_VOL_MAX 1.0f

static const char *TAG = "link.satellite1";
static SemaphoreHandle_t s_lock;
static spi_device_handle_t s_spi;
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_tas;
static i2s_chan_handle_t s_rx;
static i2s_chan_handle_t s_tx;
static int32_t s_raw[SAT1_MIC_CHUNK_FRAMES * SAT1_MIC_DECIMATION * 2];
static int32_t s_dc_offset;  /* DC estimate, scaled by 1024 (fixed point). */
static uint8_t s_status[SAT1_STATUS_LEN];
static bool s_mic_on;
static bool s_ready;
static bool s_amp_ok;
static uint8_t s_tas_power_mode;
static bool s_tas_muted;
static int s_tas_volume_pct;
/* One volume button's debounce and hold-repeat state. */
typedef struct {
    int released_polls;     /* consecutive polls read released (saturating) */
    TickType_t next_repeat; /* while held: when the next repeat step is due */
} sat1_button_t;
static sat1_button_t s_vol_up = {.released_polls = SAT1_BUTTON_RELEASE_POLLS};
static sat1_button_t s_vol_down = {.released_polls = SAT1_BUTTON_RELEASE_POLLS};

/* One CS-framed SPI transaction with explicit setup/hold around it. */
static esp_err_t sat1_spi_xmit(spi_transaction_t *trans) {
    gpio_set_level(SAT1_SPI_CS, 0);
    esp_rom_delay_us(SAT1_CS_SETUP_US);
    esp_err_t err = spi_device_polling_transmit(s_spi, trans);
    esp_rom_delay_us(SAT1_CS_HOLD_US);
    gpio_set_level(SAT1_SPI_CS, 1);
    return err;
}

/* SPI servicer transfer, mirroring Satellite1::transfer() in ESPHome.
 * Sends [resource, command, len + read_bit] + payload, plus
 * max(0, 4 - len - 1) dummy bytes so a status-register report has room to
 * come back. Retries while the device answers CONTROL_COMMAND_IGNORED (7).
 * A response whose first three bytes are all zero means the XMOS is not
 * answering at all. A response of [CNTRL_ID (1), CMD_SUCCESS (0), ...] is
 * a status-register report: its four bytes land in the cached status
 * register. Reads take a second phase (command with
 * 0x80 set): under control protocol 0x11 the response is
 * [PAYLOAD_AVAILABLE, CMD_SUCCESS, payload...], so the payload comes back
 * at buf[2..len+1]. Caller holds s_lock
 * for the status-register update + cache read to stay atomic. */
static bool sat1_transfer_locked(uint8_t resource, uint8_t command, uint8_t *payload, uint8_t payload_len) {
    uint8_t buf[16];
    int dummies = SAT1_STATUS_LEN - payload_len - 1;
    if (dummies < 0) dummies = 0;
    size_t total = payload_len + 3 + (size_t)dummies;
    if (total > sizeof(buf)) return false;
    for (int attempt = 0; attempt <= SAT1_CONTROL_RETRIES; attempt++) {
        memset(buf, 0, total);
        buf[0] = resource;
        buf[1] = command;
        buf[2] = (uint8_t)(payload_len + ((command & SAT1_READ_BIT) ? 1 : 0));
        if (payload_len && payload) memcpy(&buf[3], payload, payload_len);
        spi_transaction_t trans = {
            .length = total * 8,
            .tx_buffer = buf,
            .rx_buffer = buf,
        };
        if (sat1_spi_xmit(&trans) != ESP_OK) return false;
        vTaskDelay(pdMS_TO_TICKS(SAT1_CONTROL_RETRY_MS));
        if (buf[0] != SAT1_RET_IGNORED) break;
        if (attempt == SAT1_CONTROL_RETRIES) return false;
    }
    if (buf[0] == SAT1_RET_IGNORED) return false;
    if (buf[0] + buf[1] + buf[2] == 0) return false;
    /* A status-register report is [CNTRL_ID, CMD_SUCCESS, status...].
     * Only copy it on CMD_SUCCESS: copying on any other reply (an error
     * frame, a payload-available frame) fills the cache with garbage and
     * the buttons/mute read back wrong. */
    if (buf[0] == SAT1_CNTRL_ID && buf[1] == SAT1_RET_CMD_SUCCESS) {
        memcpy(s_status, &buf[2], SAT1_STATUS_LEN);
    }
    if (command & SAT1_READ_BIT) {
        size_t read_total = payload_len + 3;
        for (int attempt = 0; attempt <= SAT1_CONTROL_RETRIES; attempt++) {
            memset(buf, 0, read_total);
            spi_transaction_t trans = {
                .length = read_total * 8,
                .tx_buffer = buf,
                .rx_buffer = buf,
            };
            if (sat1_spi_xmit(&trans) != ESP_OK) return false;
            vTaskDelay(pdMS_TO_TICKS(SAT1_CONTROL_RETRY_MS));
            if (buf[0] != SAT1_RET_IGNORED) break;
            if (attempt == SAT1_CONTROL_RETRIES) return false;
        }
        if (buf[0] == SAT1_RET_IGNORED) return false;
        /* A read reply is [PAYLOAD_AVAILABLE, CMD_SUCCESS, payload...].
         * Validate the frame before trusting the payload: without this,
         * a status report or error frame is silently copied as data
         * (the version read returned 2.1.7 for a 1.1.0-beta.2 XMOS). */
        if (buf[0] != SAT1_RET_PAYLOAD_AVAILABLE || buf[1] != SAT1_RET_CMD_SUCCESS) {
            ESP_LOGD(TAG, "SPI read unexpected frame: res=%u cmd=0x%02X rx=[0x%02X 0x%02X 0x%02X]",
                     resource, command, buf[0], buf[1], buf[2]);
            return false;
        }
        if (payload_len && payload) memcpy(payload, &buf[2], payload_len);
    }
    return true;
}

static bool sat1_transfer(uint8_t resource, uint8_t command, uint8_t *payload, uint8_t payload_len) {
    if (!s_spi || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = sat1_transfer_locked(resource, command, payload, payload_len);
    xSemaphoreGive(s_lock);
    return ok;
}

/* Refresh the cached status register, then read INPUT_A (the buttons).
 * Returns false when the XMOS does not answer; callers fail closed.
 * The refresh is ESPHome's transfer(0, 0): the XMOS treats an all-zero
 * header as a NOP and clocks out a fresh [CNTRL_ID, CMD_SUCCESS, status...]
 * frame, so one transaction updates the cache. */
static bool sat1_input_a(uint8_t *out) {
    if (!s_spi || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = sat1_transfer_locked(0, 0, NULL, 0);
    if (ok) *out = s_status[SAT1_STATUS_GPIO_IN_A];
    xSemaphoreGive(s_lock);
    return ok;
}

static void sat1_xmos_reset(void) {
    gpio_set_level(SAT1_XMOS_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(SAT1_RESET_PULSE_MS));
    gpio_set_level(SAT1_XMOS_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(SAT1_RESET_PULSE_MS));
}

/* TAS2780 register access. Each write selects the page first, then writes
 * (reg, val); each read selects the page, writes the register address, then
 * reads one byte back. */
static esp_err_t tas_write(uint8_t page, uint8_t reg, uint8_t val) {
    if (!s_tas || !s_lock) return ESP_ERR_INVALID_STATE;
    uint8_t page_sel[] = {TAS_PAGE_SELECT, page};
    uint8_t pair[] = {reg, val};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = i2c_master_transmit(s_tas, page_sel, sizeof(page_sel), SAT1_I2C_TIMEOUT_MS);
    if (err == ESP_OK) err = i2c_master_transmit(s_tas, pair, sizeof(pair), SAT1_I2C_TIMEOUT_MS);
    xSemaphoreGive(s_lock);
    return err;
}

static esp_err_t tas_read(uint8_t page, uint8_t reg, uint8_t *val) {
    if (!s_tas || !s_lock) return ESP_ERR_INVALID_STATE;
    uint8_t page_sel[] = {TAS_PAGE_SELECT, page};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = i2c_master_transmit(s_tas, page_sel, sizeof(page_sel), SAT1_I2C_TIMEOUT_MS);
    if (err == ESP_OK) err = i2c_master_transmit(s_tas, &reg, 1, SAT1_I2C_TIMEOUT_MS);
    if (err == ESP_OK) err = i2c_master_receive(s_tas, val, 1, SAT1_I2C_TIMEOUT_MS);
    xSemaphoreGive(s_lock);
    return err;
}

static const uint8_t s_tas_power_modes[4][2] = {
    {2, 0},  // PWR_MODE0: CDS_MODE=10, VBAT1S_MODE=0
    {0, 0},  // PWR_MODE1: CDS_MODE=00, VBAT1S_MODE=0
    {3, 1},  // PWR_MODE2: CDS_MODE=11, VBAT1S_MODE=1
    {1, 0},  // PWR_MODE3: CDS_MODE=01, VBAT1S_MODE=0
};

static esp_err_t tas_set_power_mode(uint8_t power_mode) {
    uint8_t chnl_0 = 0;
    esp_err_t err = tas_read(0, TAS_CHNL_0, &chnl_0);
    if (err == ESP_OK) {
        err = tas_write(0, TAS_CHNL_0,
                        (uint8_t)((chnl_0 & ~TAS_CHNL_0_CDS_MODE_MASK) |
                                  (s_tas_power_modes[power_mode][0] << TAS_CHNL_0_CDS_MODE_SHIFT)));
    }
    uint8_t dc_blk0 = 0;
    if (err == ESP_OK) err = tas_read(0, TAS_DC_BLK0, &dc_blk0);
    if (err == ESP_OK) {
        err = tas_write(0, TAS_DC_BLK0,
                        (uint8_t)((dc_blk0 & ~(1 << TAS_DC_BLK0_VBAT1S_MODE_SHIFT)) |
                                  (s_tas_power_modes[power_mode][1] << TAS_DC_BLK0_VBAT1S_MODE_SHIFT)));
    }
    return err;
}

static esp_err_t tas_update_register(void) {
    uint8_t reg_val = 0;
    esp_err_t err = tas_read(0, TAS_CHNL_0, &reg_val);
    if (err == ESP_OK) {
        reg_val &= (uint8_t)~TAS_CHNL_0_AMP_LEVEL_MASK;
        reg_val |= (uint8_t)(SAT1_TAS2780_AMP_LEVEL << TAS_CHNL_0_AMP_LEVEL_SHIFT);
        err = tas_write(0, TAS_CHNL_0, reg_val);
    }
    if (err == ESP_OK) {
        err = tas_write(0, TAS_TDM_CFG2,
                        (uint8_t)(TAS_TDM_CFG2_RX_SCFG_STEREO_DWN_MIX | TAS_TDM_CFG2_RX_WLEN_32BIT |
                                  TAS_TDM_CFG2_RX_SLEN_32BIT));
    }
    return err;
}

static esp_err_t tas_write_volume(void) {
    /* DVC is attenuation in 0.5 dB steps: 0x00 is 0 dB, 0xC8 is -100 dB.
     * ESPHome maps the 0..1 volume into 0.3..1.0 first. */
    float volume = s_tas_volume_pct / 100.0f * (SAT1_TAS2780_VOL_MAX - SAT1_TAS2780_VOL_MIN) +
                   SAT1_TAS2780_VOL_MIN;
    float attenuation = (1.0f - volume) * 100.0f;
    uint8_t dvc = attenuation <= 0 ? 0 : attenuation >= TAS_DVC_MAX_ATTN ? TAS_DVC_MAX_ATTN
                                                                          : (uint8_t)attenuation;
    return tas_write(0, TAS_DVC, dvc);
}

static esp_err_t tas_write_mute(void) {
    if (s_tas_muted) return tas_write(0, TAS_DVC, TAS_DVC_MUTE);
    return tas_write_volume();
}

static esp_err_t tas_init(void) {
    esp_err_t err = tas_write(0, TAS_PAGE_SELECT, 0x00);
    if (err == ESP_OK) err = tas_write(0, TAS_SW_RESET, 0x01);
    uint8_t chip = 0;
    if (err == ESP_OK) err = tas_read(0, TAS_DC_BLK1, &chip);
    if (err == ESP_OK && chip != 0x41) {
        ESP_LOGW(TAG, "TAS2780 chip not found (reg 0x05 = 0x%02x)", chip);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) err = tas_write(0, TAS_PAGE_SELECT, 0x00);
    if (err == ESP_OK) err = tas_write(0, TAS_TDM_CFG5, 0x44);
    if (err == ESP_OK) err = tas_write(0, TAS_TDM_CFG6, 0x40);
    if (err == ESP_OK) err = tas_write(1, TAS_LSR, 0x00);
    if (err == ESP_OK) err = tas_write(1, TAS_INIT_0, 0xC8);
    if (err == ESP_OK) err = tas_write(1, TAS_INIT_1, 0x00);
    if (err == ESP_OK) err = tas_write(1, TAS_INIT_2, 0x74);
    if (err == ESP_OK) err = tas_write(0xFD, 0x0D, 0x0D);
    if (err == ESP_OK) err = tas_write(0xFD, TAS_INIT_3, 0x4A);
    if (err == ESP_OK) err = tas_write(0xFD, 0x0D, 0x00);
    if (err == ESP_OK) err = tas_write(0, TAS_PAGE_SELECT, 0x00);
    if (err == ESP_OK) err = tas_set_power_mode(s_tas_power_mode);
    if (err == ESP_OK) err = tas_write(0, TAS_PVDD_UVLO, 0x03);
    if (err == ESP_OK) err = tas_write(0, TAS_PAGE_SELECT, 0x00);
    if (err == ESP_OK) err = tas_write(0, TAS_INT_MASK4, 0xFF);
    if (err == ESP_OK) err = tas_write(0, TAS_INT_MASK2, 0xFF);
    if (err == ESP_OK) err = tas_write(0, TAS_INT_MASK3, 0xFF);
    if (err == ESP_OK) err = tas_write(0, TAS_INT_MASK1, 0xFF);
    uint8_t int_clk = 0;
    if (err == ESP_OK) err = tas_read(0, TAS_INT_CLK_CFG, &int_clk);
    if (err == ESP_OK) err = tas_write(0, TAS_INT_CLK_CFG, (uint8_t)((int_clk & ~0x03) | 0x00));
    if (err == ESP_OK) err = tas_update_register();
    return err;
}

static esp_err_t tas_activate(uint8_t power_mode) {
    esp_err_t err = tas_write(0, TAS_INT_CLK_CFG, (uint8_t)(0x19 | (1 << 2)));
    if (err == ESP_OK && power_mode != s_tas_power_mode) {
        s_tas_power_mode = power_mode;
        err = tas_init();
        if (err == ESP_OK) err = tas_write_mute();
    }
    if (err == ESP_OK) {
        err = tas_write(0, TAS_MODE_CTRL,
                        (uint8_t)((TAS_MODE_CTRL_BOP_SRC_PVDD_UVLO & ~TAS_MODE_CTRL_MODE_MASK) |
                                  TAS_MODE_CTRL_ACTIVE));
    }
    return err;
}

static esp_err_t tas_deactivate(void) {
    return tas_write(0, TAS_MODE_CTRL,
                     (uint8_t)((TAS_MODE_CTRL_BOP_SRC_PVDD_UVLO & ~TAS_MODE_CTRL_MODE_MASK) |
                               TAS_MODE_CTRL_SHTDWN));
}

static esp_err_t tas_set_volume(int percent) {
    s_tas_volume_pct = percent;
    s_tas_muted = (percent == 0);
    return tas_write_mute();
}

void voice_board_amp(bool on) {
    if (!s_ready || !s_amp_ok) return;
    esp_err_t err = on ? tas_activate(SAT1_TAS2780_POWER_MODE) : tas_deactivate();
    if (err != ESP_OK) ESP_LOGW(TAG, "amplifier: %s", esp_err_to_name(err));
}

void voice_board_set_volume(int percent) {
    if (!s_ready || !s_amp_ok) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    esp_err_t err = tas_set_volume(percent);
    if (err != ESP_OK) ESP_LOGW(TAG, "volume: %s", esp_err_to_name(err));
}

bool voice_board_muted(void) {
    if (!s_ready) return true;
    uint8_t in_a = 0;
    /* HW mute is INPUT_A pin 3, NOT inverted: bit 1 means muted. Fail
     * closed when the XMOS does not answer. */
    return !sat1_input_a(&in_a) || (in_a & (1 << SAT1_GPIO_MUTE_PIN)) != 0;
}

/* The XMOS does AEC, but whether the slot this board reads is the
 * echo-cancelled one is unverified on hardware: report false (half duplex)
 * until the play-while-capturing test says otherwise. */
bool voice_board_echo_cancelled(void) {
    return false;
}

/* Steps (0 or 1) one volume button contributes this poll.
 * Debounce: a press counts only after the button read released for
 * SAT1_BUTTON_RELEASE_POLLS polls in a row. The tested unit's Vol+ bounces
 * open for 20-60 ms mid-press, which the 20 ms poll otherwise counted as
 * extra presses; real gaps between presses are 200 ms or more.
 * Hold-repeat: while held (bounces included), one more step every
 * SAT1_BUTTON_REPEAT_MS after the press. A late poll doesn't catch up. */
static int sat1_button_steps(sat1_button_t *b, bool pressed, TickType_t now) {
    if (!pressed) {
        if (b->released_polls < SAT1_BUTTON_RELEASE_POLLS) b->released_polls++;
        return 0;
    }
    bool fresh = b->released_polls >= SAT1_BUTTON_RELEASE_POLLS;
    b->released_polls = 0;
    if (!fresh && (int32_t)(now - b->next_repeat) < 0) return 0;
    b->next_repeat = now + pdMS_TO_TICKS(SAT1_BUTTON_REPEAT_MS);
    return 1;
}

int voice_board_dial_steps(void) {
    if (!s_ready) return 0;
    uint8_t in_a = 0;
    if (!sat1_input_a(&in_a)) return 0;
    /* Vol+ / Vol- are INPUT_A pins 0 / 2, inverted: pressed reads 0.
     * One step per fresh press, then one per SAT1_BUTTON_REPEAT_MS held;
     * the dial task polls every 20 ms. */
    bool up = (in_a & (1 << SAT1_GPIO_VOL_UP_PIN)) == 0;
    bool down = (in_a & (1 << SAT1_GPIO_VOL_DOWN_PIN)) == 0;
    TickType_t now = xTaskGetTickCount();
    int steps = sat1_button_steps(&s_vol_up, up, now) - sat1_button_steps(&s_vol_down, down, now);
    return steps;
}

esp_err_t voice_board_mic_start(void) {
    if (!s_ready || !s_rx) return ESP_ERR_INVALID_STATE;
    if (s_mic_on) return ESP_OK;
    esp_err_t err = i2s_channel_enable(s_rx);
    if (err == ESP_OK) s_mic_on = true;
    return err;
}

void voice_board_mic_stop(void) {
    if (!s_mic_on) return;
    i2s_channel_disable(s_rx);
    s_mic_on = false;
}

size_t voice_board_mic_read(int16_t *pcm, size_t frames, int *peak) {
    *peak = 0;
    if (!s_ready || !s_mic_on || frames == 0) return 0;
    if (frames > SAT1_MIC_CHUNK_FRAMES) frames = SAT1_MIC_CHUNK_FRAMES;
    size_t bytes = 0;
    esp_err_t err = i2s_channel_read(s_rx, s_raw,
                                     frames * SAT1_MIC_DECIMATION * 2 * sizeof(int32_t), &bytes,
                                     SAT1_I2S_TIMEOUT_MS);
    if (err != ESP_OK) return 0;
    size_t in_frames = bytes / (2 * sizeof(int32_t));
    size_t count = in_frames / SAT1_MIC_DECIMATION;
    if (count > frames) count = frames;
    if (voice_board_muted()) return 0;
    for (size_t i = 0; i < count; i++) {
        /* Every third 48 kHz frame, one slot's high 16 bits. The slot is
         * the left one by default (ESPHome's wake-word channel); flip
         * CONFIG_SATELLITE1_MIC_SLOT_RIGHT for the right one. */
        int16_t sample = (int16_t)(s_raw[2 * SAT1_MIC_DECIMATION * i + SAT1_MIC_SLOT] >> 16);
        /* DC-offset correction, same shape as ESPHome's sat1_microphone
         * (exponential moving average, weight ~1/1000), but kept in
         * fixed point: a plain integer /1000 EMA stalls once the error
         * drops below 1000 LSBs and leaves a ~999 LSB DC bias behind.
         * The scaled state converges to within 1 LSB instead. */
        s_dc_offset += (((int32_t)sample << 10) - s_dc_offset) / 1024;
        sample -= (int16_t)(s_dc_offset / 1024);
        pcm[i] = sample;
        int magnitude = sample == INT16_MIN ? 32768 : sample < 0 ? -sample : sample;
        if (magnitude > *peak) *peak = magnitude;
    }
    return count;
}

esp_err_t voice_board_speaker_write(const int32_t *frames, size_t count) {
    /* The player already upsamples to 48 kHz stereo 32-bit, which is
     * exactly what this bus carries: a plain I2S TX write, no resampling. */
    if (!s_ready || !s_tx) return ESP_ERR_INVALID_STATE;
    size_t bytes = count * 2 * sizeof(int32_t);
    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_tx, frames, bytes, &written, SAT1_SPEAKER_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    if (written != bytes) return ESP_ERR_TIMEOUT;
    return ESP_OK;
}

esp_err_t voice_board_init(void) {
    s_ready = false;
    s_mic_on = false;
    s_amp_ok = false;
    s_tas_power_mode = SAT1_TAS2780_POWER_MODE;
    s_tas_volume_pct = 60;
    s_tas_muted = false;
    s_dc_offset = 0;
    memset(s_status, 0, sizeof(s_status));
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    spi_bus_config_t buscfg = {
        .mosi_io_num = SAT1_SPI_MOSI,
        .miso_io_num = SAT1_SPI_MISO,
        .sclk_io_num = SAT1_SPI_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 0,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_DISABLED);
    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = SAT1_SPI_HZ,
        .mode = 3,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    gpio_config_t cs = {
        .pin_bit_mask = 1ULL << SAT1_SPI_CS,
        .mode = GPIO_MODE_OUTPUT,
    };
    if (err == ESP_OK) err = gpio_config(&cs);
    gpio_set_level(SAT1_SPI_CS, 1);
    if (err == ESP_OK) err = spi_bus_add_device(SPI2_HOST, &devcfg, &s_spi);
    if (err != ESP_OK) return err;

    /* One dummy byte first, as ESPHome's setup() does. */
    uint8_t dummy = 0;
    spi_transaction_t dummy_trans = {
        .length = 8,
        .tx_buffer = &dummy,
        .rx_buffer = &dummy,
    };
    (void)sat1_spi_xmit(&dummy_trans);

    gpio_config_t reset = {
        .pin_bit_mask = 1ULL << SAT1_XMOS_RST_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    err = gpio_config(&reset);
    if (err != ESP_OK) return err;

    /* The XMOS boots from its own flash at power-up and may not answer
     * yet, so keep asking for its version for a few seconds. One hardware
     * reset, then one more round, before giving up. */
    uint8_t version[5] = {0};
    bool answered = false;
    for (int round = 0; round < 2 && !answered; round++) {
        for (int waited = 0;; waited += SAT1_BOOT_RETRY_MS) {
            if (sat1_transfer(SAT1_RES_DFU, SAT1_DFU_GET_VERSION, version, sizeof(version))) {
                answered = version[0] || version[1] || version[2] || version[3] || version[4];
                if (answered) break;
            }
            if (waited >= SAT1_BOOT_WAIT_MS) break;
            vTaskDelay(pdMS_TO_TICKS(SAT1_BOOT_RETRY_MS));
        }
        if (!answered && round == 0) sat1_xmos_reset();
    }
    if (!answered) {
        ESP_LOGE(TAG, "XMOS not responding: requires Satellite1 XMOS firmware v1.1.0-beta.2");
        return ESP_ERR_TIMEOUT;
    }
    ESP_LOGI(TAG, "Satellite1 XMOS firmware %u.%u.%u", version[0], version[1], version[2]);
    if (version[0] != 1 || version[1] != 1 || version[2] != 0) {
        ESP_LOGW(TAG, "expected XMOS firmware v1.1.0-beta.2; servicer behavior may differ");
    }

    i2c_master_bus_config_t i2c_bus = {
        .i2c_port = 0,
        .sda_io_num = SAT1_I2C_SDA,
        .scl_io_num = SAT1_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    err = i2c_new_master_bus(&i2c_bus, &s_bus);
    i2c_device_config_t device = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SAT1_TAS2780_ADDR,
        .scl_speed_hz = 400000,
    };
    if (err == ESP_OK) err = i2c_master_bus_add_device(s_bus, &device, &s_tas);
    if (err != ESP_OK) return err;
    /* The amp is on the speaker path only: if it does not answer, the mic
     * still works, so warn and carry on without it. */
    if (tas_init() == ESP_OK) {
        s_amp_ok = true;
        (void)tas_deactivate();
    } else {
        ESP_LOGW(TAG, "TAS2780 not answering; speaker will be silent");
    }

    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_SLAVE);
    channel.dma_desc_num = 6;
    channel.dma_frame_num = SAT1_I2S_DMA_FRAMES;
    channel.auto_clear = true;
    err = i2s_new_channel(&channel, &s_tx, &s_rx);
    i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAT1_I2S_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = SAT1_I2S_MCLK,
            .bclk = SAT1_I2S_BCLK,
            .ws = SAT1_I2S_WS,
            .dout = SAT1_I2S_DOUT,
            .din = SAT1_I2S_DIN,
        },
    };
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_tx, &config);
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_rx, &config);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) return err;
    s_ready = true;
    ESP_LOGI(TAG, "Satellite1 audio ready; action button is push-to-talk");
    return ESP_OK;
}
