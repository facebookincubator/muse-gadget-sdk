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

/* FutureProofHomes Satellite1 (core rev5.1 + HAT rev6.1).
 * Sources:
 *   Satellite1-Hardware schematics (core/rev5.1coreSCH.pdf, hat/rev6.1hatSCH.pdf):
 *     https://github.com/FutureProofHomes/Satellite1-Hardware
 *   Satellite1-XMOS firmware v1.1.0-beta.2, as the definition of the XMOS's
 *   SPI device-control interface (docs/device-control-spi-protocol.md):
 *     https://github.com/FutureProofHomes/Satellite1-XMOS
 *   TI TAS2780 datasheet (SLOSE75B): https://www.ti.com/lit/gpn/tas2780
 *
 * The HAT's XMOS XU316 runs the 4-mic pipeline and is the I2S clock master
 * (48 kHz, Philips, 2 x 32-bit slots); the ESP32-S3 follows. The XMOS sends its
 * processed voice channel, a 16 kHz stream with each sample repeated three
 * times, to the ESP on GPIO15, and passes the ESP's playback (GPIO9) straight
 * on to the TAS2780 class-D amplifier. Vol+, Vol- and the mic-mute switch are
 * XMOS pins. The firmware copies them into the status frame that every SPI
 * NOP returns, and that is where this driver reads them: its GPIO READ_PORT
 * handler (resource 211) never returns, wedging device control until reset,
 * so no resource-211 command is ever sent. The amplifier is set up over I2C.
 * The XMOS firmware is only ever read: this driver sends NOPs and DFU
 * GETVERSION, no write, DFU or update command, and it never clocks SPI while
 * the XMOS reset line is high, because that routes the SPI bus to the XMOS's
 * boot flash.
 */
#include "voice_board.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if !CONFIG_HOMEHUB_VOICE_BOARD_SATELLITE1
#error "voice_board_satellite1.c requires CONFIG_HOMEHUB_VOICE_BOARD_SATELLITE1"
#endif

static const char *TAG = "link.satellite1";

// ---- Pins (core J1 / HAT J3) ------------------------------------------------------
// GPIO16 (MCLK) and GPIO40 (XMOS -> amplifier data) are XMOS outputs: never driven.
#define PIN_XMOS_SCLK  12
#define PIN_XMOS_MOSI  11
#define PIN_XMOS_MISO  13
#define PIN_XMOS_CS    10   // active low, driven as a plain GPIO
#define PIN_XMOS_RESET 4    // high holds the XMOS in reset and routes SPI to its flash
#define PIN_I2C_SDA    5
#define PIN_I2C_SCL    6
#define PIN_I2S_BCLK   8
#define PIN_I2S_WS     7
#define PIN_I2S_DOUT   9    // ESP -> XMOS DIN (playback)
#define PIN_I2S_DIN    15   // XMOS DOUT1 -> ESP (microphone)

// ---- XMOS SPI device control -------------------------------------------------------
#define XMOS_SPI_HOST    SPI2_HOST
#define XMOS_SPI_HZ      (8 * 1000 * 1000)
#define XMOS_FRAME       8      // every transfer is 8 bytes
// Hardware CS lost the first byte; with GPIO CS these gaps worked on a unit.
#define XMOS_CS_SETUP_US 10     // CS low to first clock
#define XMOS_CS_HOLD_US  2      // last clock to CS high
#define XMOS_CS_IDLE_US  10     // CS high between transfers (2.27 us minimum)
// Reply codes in MISO byte 0.
#define XMOS_FRAME_STATUS  1    // 1, ret, ready, buttons, ...
#define XMOS_FRAME_BUSY    7    // default buffer: the transfer was dropped
#define XMOS_FRAME_PAYLOAD 23   // 23, ret, data...
// A dropped transfer is resent every 250 us for at most about 20 ms. Code 7
// for longer is not "busy": device control is wedged until an XMOS reset.
#define XMOS_BUSY_RETRY_US  250
#define XMOS_BUSY_ATTEMPTS  (20000 / XMOS_BUSY_RETRY_US)
// Boot: NOP polls for about 3 s until the ready status frame, reset once,
// about 3 s more. Code 7 on two polls in a row (50 ms) is a wedge: reset at once.
#define XMOS_BOOT_POLLS        60
#define XMOS_BOOT_POLL_MS      50
#define XMOS_BOOT_WEDGED_POLLS 2
#define XMOS_RESET_PULSE_US    1000   // datasheet minimum 5 us
#define XMOS_RESET_SETTLE_MS   100
// After boot, a wedged XMOS is reset at most this often.
#define XMOS_RECOVER_INTERVAL_US (10 * 1000 * 1000)
// The only command: DFU GETVERSION, a read that copies constants.
#define XMOS_RES_DFU          240
#define XMOS_DFU_GETVERSION   88
#define XMOS_VERSION_LEN      5      // major, minor, patch, pre-release, counter
#define XMOS_REQUIRED_FIRMWARE "v1.1.0-beta.2"

// ---- Buttons and mute: status frame byte 3 (port 8D bits 7..4 shifted to 3..0) -----
// Bit 1 is the HAT's action button and bits 4-7 are always 0: ignored.
#define SAT1_STATUS_VOL_UP_BIT   (1u << 0)   // X0D40, BTN_2
#define SAT1_STATUS_VOL_DOWN_BIT (1u << 2)   // X0D42, BTN_4
#define SAT1_STATUS_MUTE_BIT     (1u << 3)   // X0D43, MIC_MUTED
// To be confirmed on hardware: inferred from the schematic (switches to GND,
// XMOS pull-ups on); the idle reading 0x07 fits. 0 means pressed.
#define SAT1_BUTTON_PRESSED_LEVEL 0
// To be confirmed on hardware: inferred from the schematic (the flip-flop
// output that lights the mute LED also cuts mic power). 1 means muted.
#define SAT1_MUTE_ACTIVE_LEVEL 1
// The status buffer starts at 0 and is only written on a pin change, so 0x00
// means "not reported yet": mute fails closed and buttons count as released.
#define SAT1_STATUS_UNKNOWN 0x00

// Volume buttons, polled every 20 ms by the dial task.
#define BUTTON_RELEASE_POLLS 5           // released this many polls in a row ends a press
#define BUTTON_REPEAT_US     (500 * 1000)

// ---- TAS2780 (I2C 0x3F, book 0) ----------------------------------------------------
#define I2C_HZ          400000
#define AMP_ADDR        0x3F
#define AMP_PAGE        0x00
#define AMP_MODE_CTRL   0x02
#define AMP_DVC         0x1A
#define AMP_INT_LTCH2   0x4F
#define AMP_INT_CLK_CFG 0x5C
// MODE_CTRL: PVDD as BOP/UVLO source, I/V sense off (SDOUT is not connected).
#define AMP_MODE_ACTIVE   0x98
#define AMP_MODE_SHUTDOWN 0x9A
#define AMP_LTCH_CLEAR    0x1D   // INT_CLK_CFG reset value + INT_LTCH_CLR
#define AMP_PUVLO_BIT     0x01   // INT_LTCH2: PVDD under-voltage
#define AMP_DVC_MUTE      0xFF
// 1..100% spread linearly in dB from -45 dB to 0 dB, in DVC's 0.5 dB steps.
#define AMP_VOLUME_MIN_HALF_DB 90
#define AMP_DEFAULT_VOLUME     60
#define AMP_TURN_ON_MS         20   // 6.7 ms with the volume ramp
#define AMP_RESET_DELAY_US     2000 // OTP load after software reset, 1 ms minimum

// ---- Audio --------------------------------------------------------------------------
#define BUS_RATE   48000
#define DECIMATION (BUS_RATE / VOICE_MIC_RATE)
#define CHUNK      320   // 16 kHz frames per mic read
#if CONFIG_SATELLITE1_MIC_SLOT_RIGHT
#define MIC_SLOT 1   // NS output before AGC
#else
#define MIC_SLOT 0   // processed ASR output
#endif

typedef struct {
    uint8_t reg, val;
} amp_write_t;

// TAS2780 bring-up after the XMOS clocks are running. Ends in software shutdown.
static const amp_write_t AMP_INIT[] = {
    // TI pre-reset configuration (datasheet 10.1), values as listed.
    {0x00, 0x01}, {0x37, 0x3A}, {0x00, 0xFD}, {0x0D, 0x0D}, {0x06, 0xC1},
    {0x00, 0x01}, {0x19, 0xC0}, {0x00, 0xFD}, {0x0D, 0x0D}, {0x06, 0xD5},
    // Page 0, book 0, software reset.
    {0x00, 0x00}, {0x7F, 0x00}, {0x01, 0x01},
};
static const amp_write_t AMP_CONFIG[] = {
    // TI post-reset configuration (datasheet 10.1).
    {0x00, 0x01}, {0x37, 0x3A}, {0x00, 0xFD}, {0x0D, 0x0D}, {0x06, 0xC1}, {0x06, 0xD5},
    // TI PWR_MODE0 settings (datasheet 10.2). Whether these are required or
    // only tuning is not documented.
    {0x00, 0x01}, {0x21, 0x00}, {0x17, 0xC8}, {0x19, 0x00}, {0x35, 0x74},
    {0x00, 0xFD}, {0x0D, 0x0D}, {0x3E, 0x4A}, {0x0D, 0x00}, {0x00, 0x00},
    {AMP_MODE_CTRL, AMP_MODE_SHUTDOWN},
    {0x03, 0x80},   // class-D from PVDD only, lowest amplifier level (11 dBV) for 5 V
    {0x71, 0x03},   // PVDD UVLO 2.76 V
    {0x0A, 0x3E},   // RX stereo downmix, 32-bit words in 32-bit slots
    {0x0E, 0x02}, {0x0F, 0x00},   // no V/I-sense transmit
};
// Latched fault registers, logged after init.
static const uint8_t AMP_LATCHES[] = {0x49, 0x4A, 0x4B, 0x4F, 0x50, 0x51};

typedef struct {
    uint8_t mask;
    int8_t step;
    bool held;
    uint8_t released_polls;
    int64_t repeat_at_us;
} button_t;

static SemaphoreHandle_t s_lock;   // XMOS SPI and amplifier I2C
static spi_device_handle_t s_spi;
static bool s_xmos_in_reset;
static bool s_xmos_wedged;     // code 7 outlasted the busy budget; only a reset clears it
static bool s_xmos_reset_done;
static int64_t s_xmos_reset_us;
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_amp;   // NULL when the amplifier didn't answer
static i2s_chan_handle_t s_rx, s_tx;
static int32_t s_raw[CHUNK * DECIMATION * 2];
static bool s_mic_on;
static bool s_ready;
static button_t s_buttons[] = {
    {.mask = SAT1_STATUS_VOL_UP_BIT, .step = 1},
    {.mask = SAT1_STATUS_VOL_DOWN_BIT, .step = -1},
};

// ---- XMOS ---------------------------------------------------------------------------

// One 8-byte full-duplex transfer. Caller holds s_lock.
static esp_err_t xmos_transfer(const uint8_t *tx, uint8_t *rx) {
    if (s_xmos_in_reset) return ESP_ERR_INVALID_STATE;   // would reach the boot flash
    spi_transaction_t t = {.length = XMOS_FRAME * 8, .tx_buffer = tx, .rx_buffer = rx};
    gpio_set_level(PIN_XMOS_CS, 0);
    esp_rom_delay_us(XMOS_CS_SETUP_US);
    esp_err_t err = spi_device_polling_transmit(s_spi, &t);
    esp_rom_delay_us(XMOS_CS_HOLD_US);
    gpio_set_level(PIN_XMOS_CS, 1);
    esp_rom_delay_us(XMOS_CS_IDLE_US);
    return err;
}

// Send `tx` until a transfer isn't dropped. A dropped transfer (code 7) had
// no effect, so the same frame is resent: the request in the request phase,
// the NOP in the response phase. Once wedged, one try only, so a stuck XMOS
// costs each caller a single transfer. Caller holds s_lock.
static esp_err_t xmos_send_n(const uint8_t *tx, uint8_t *rx, int attempts) {
    for (int attempt = 0; attempt < attempts; attempt++) {
        if (attempt) esp_rom_delay_us(XMOS_BUSY_RETRY_US);
        esp_err_t err = xmos_transfer(tx, rx);
        if (err != ESP_OK) return err;
        if (rx[0] != XMOS_FRAME_BUSY) {
            s_xmos_wedged = false;
            return ESP_OK;
        }
    }
    if (attempts > 1) {
        if (!s_xmos_wedged) ESP_LOGE(TAG, "XMOS device control wedged (code 7 for 20 ms)");
        s_xmos_wedged = true;
    }
    return ESP_ERR_INVALID_STATE;
}

static esp_err_t xmos_send(const uint8_t *tx, uint8_t *rx) {
    return xmos_send_n(tx, rx, s_xmos_wedged ? 1 : XMOS_BUSY_ATTEMPTS);
}

// A NOP. Returns the frame staged by the previous transfer and stages a fresh
// status frame. ESP_ERR_NOT_FOUND when nothing live answered. Caller holds s_lock.
static esp_err_t xmos_nop(uint8_t *rx) {
    static const uint8_t nop[XMOS_FRAME] = {0};
    esp_err_t err = xmos_send(nop, rx);
    if (err != ESP_OK) return err;
    if (rx[0] != XMOS_FRAME_STATUS && rx[0] != XMOS_FRAME_PAYLOAD) return ESP_ERR_NOT_FOUND;
    return ESP_OK;
}

static bool status_ready(const uint8_t *rx) {
    return rx[0] == XMOS_FRAME_STATUS && rx[2] == 1;
}

// DFU GETVERSION: the request, then a NOP that clocks out the reply. The only
// command this driver sends. Caller holds s_lock.
static esp_err_t xmos_read_version(uint8_t version[XMOS_VERSION_LEN]) {
    // Bit 7 marks a read; the length counts the status byte the reply starts with.
    const uint8_t req[XMOS_FRAME] = {XMOS_RES_DFU, 0x80 | XMOS_DFU_GETVERSION, XMOS_VERSION_LEN + 1};
    uint8_t rx[XMOS_FRAME];
    esp_err_t err = xmos_send(req, rx);
    if (err != ESP_OK) return err;
    if (rx[0] != XMOS_FRAME_STATUS && rx[0] != XMOS_FRAME_PAYLOAD) return ESP_ERR_NOT_FOUND;
    err = xmos_nop(rx);
    if (err != ESP_OK) return err;
    if (rx[0] != XMOS_FRAME_PAYLOAD || rx[1] != 0) return ESP_ERR_INVALID_RESPONSE;
    memcpy(version, rx + 2, XMOS_VERSION_LEN);
    return ESP_OK;
}

// Pulse reset once. SPI stays idle throughout: s_lock is held, and the
// transfer function refuses to run while reset is high. Caller holds s_lock.
static void xmos_reset_locked(void) {
    s_xmos_in_reset = true;
    gpio_set_level(PIN_XMOS_RESET, 1);
    esp_rom_delay_us(XMOS_RESET_PULSE_US);
    gpio_set_level(PIN_XMOS_RESET, 0);
    s_xmos_in_reset = false;
    s_xmos_wedged = false;
    s_xmos_reset_done = true;
    s_xmos_reset_us = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(XMOS_RESET_SETTLE_MS));
}

// Buttons and mute from a status frame. Two NOPs: the frame the first one
// returns was copied at the end of the previous transfer, perhaps 20 ms ago;
// the second one's was copied just now.
static esp_err_t xmos_status(uint8_t *bits) {
    if (!s_spi) return ESP_ERR_INVALID_STATE;
    uint8_t rx[XMOS_FRAME];
    esp_err_t err = ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int pass = 0; pass < 2; pass++) {
        err = xmos_nop(rx);
        if (err == ESP_OK) err = xmos_nop(rx);
        if (err == ESP_OK) err = status_ready(rx) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
        // Wedged after boot: reset, rate-limited, and read once more.
        if (err == ESP_OK || !s_xmos_wedged || !s_ready || pass) break;
        int64_t now = esp_timer_get_time();
        if (s_xmos_reset_done && now - s_xmos_reset_us < XMOS_RECOVER_INTERVAL_US) break;
        ESP_LOGW(TAG, "resetting the wedged XMOS");
        xmos_reset_locked();
    }
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) *bits = rx[3];
    return err;
}

typedef enum { BOOT_OK, BOOT_SILENT, BOOT_WEDGED } boot_result_t;

// NOP polls until the ready status frame, then GETVERSION. With
// `stop_on_wedge`, gives up as soon as code 7 outlasts a poll.
static boot_result_t xmos_boot(uint8_t version[XMOS_VERSION_LEN], bool stop_on_wedge) {
    int busy_polls = 0;
    for (int poll = 0; poll < XMOS_BOOT_POLLS; poll++) {
        if (poll) vTaskDelay(pdMS_TO_TICKS(XMOS_BOOT_POLL_MS));
        uint8_t rx[XMOS_FRAME] = {0};
        static const uint8_t nop[XMOS_FRAME] = {0};
        xSemaphoreTake(s_lock, portMAX_DELAY);
        // One transfer per poll: a 7 that lasts across polls is counted here.
        esp_err_t err = xmos_send_n(nop, rx, 1);
        if (err == ESP_OK && status_ready(rx)) err = xmos_read_version(version);
        else if (err == ESP_OK) err = ESP_ERR_NOT_FOUND;
        bool busy = s_xmos_wedged || rx[0] == XMOS_FRAME_BUSY;
        xSemaphoreGive(s_lock);
        if (err == ESP_OK) return BOOT_OK;
        busy_polls = busy ? busy_polls + 1 : 0;
        if (stop_on_wedge && busy_polls >= XMOS_BOOT_WEDGED_POLLS) return BOOT_WEDGED;
    }
    return busy_polls ? BOOT_WEDGED : BOOT_SILENT;
}

static esp_err_t xmos_init(void) {
    // Reset low before it becomes an output, so the XMOS keeps running.
    gpio_set_level(PIN_XMOS_RESET, 0);
    gpio_set_level(PIN_XMOS_CS, 1);
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << PIN_XMOS_RESET) | (1ULL << PIN_XMOS_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&out);
    if (err != ESP_OK) return err;
    gpio_set_level(PIN_XMOS_RESET, 0);
    gpio_set_level(PIN_XMOS_CS, 1);

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_XMOS_MOSI,
        .miso_io_num = PIN_XMOS_MISO,
        .sclk_io_num = PIN_XMOS_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = XMOS_FRAME,
    };
    err = spi_bus_initialize(XMOS_SPI_HOST, &bus, SPI_DMA_DISABLED);
    if (err != ESP_OK) return err;
    spi_device_interface_config_t dev = {
        .mode = 3,
        .clock_speed_hz = XMOS_SPI_HZ,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    spi_device_handle_t spi;
    err = spi_bus_add_device(XMOS_SPI_HOST, &dev, &spi);
    if (err == ESP_OK) s_spi = spi;
    return err;
}

// ---- TAS2780 ------------------------------------------------------------------------

// Caller holds s_lock.
static esp_err_t amp_write(uint8_t reg, uint8_t val) {
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_amp, buf, sizeof(buf), 100);
}

static esp_err_t amp_write_all(const amp_write_t *writes, size_t count) {
    esp_err_t err = ESP_OK;
    for (size_t i = 0; i < count && err == ESP_OK; i++) err = amp_write(writes[i].reg, writes[i].val);
    return err;
}

static esp_err_t amp_read(uint8_t reg, uint8_t *val) {
    return i2c_master_transmit_receive(s_amp, &reg, 1, val, 1, 100);
}

static uint8_t amp_volume_code(int percent) {
    if (percent <= 0) return AMP_DVC_MUTE;
    if (percent > 100) percent = 100;
    return (uint8_t)((AMP_VOLUME_MIN_HALF_DB * (100 - percent) + 49) / 99);
}

static void amp_log_latches(void) {
    for (size_t i = 0; i < sizeof(AMP_LATCHES); i++) {
        uint8_t val = 0;
        if (amp_read(AMP_LATCHES[i], &val) == ESP_OK && val) {
            ESP_LOGW(TAG, "TAS2780 latched fault 0x%02x = 0x%02x", AMP_LATCHES[i], val);
        }
    }
}

// Caller holds s_lock.
static esp_err_t amp_configure(void) {
    esp_err_t err = amp_write_all(AMP_INIT, sizeof(AMP_INIT) / sizeof(AMP_INIT[0]));
    if (err != ESP_OK) return err;
    esp_rom_delay_us(AMP_RESET_DELAY_US);
    err = amp_write_all(AMP_CONFIG, sizeof(AMP_CONFIG) / sizeof(AMP_CONFIG[0]));
    if (err == ESP_OK) err = amp_write(AMP_DVC, amp_volume_code(AMP_DEFAULT_VOLUME));
    if (err == ESP_OK) err = amp_write(AMP_INT_CLK_CFG, AMP_LTCH_CLEAR);
    if (err == ESP_OK) amp_log_latches();
    return err;
}

static void amp_init(void) {
    i2c_master_bus_config_t bus = {
        .i2c_port = 0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false,   // 4.7 k on both boards
    };
    esp_err_t err = i2c_new_master_bus(&bus, &s_bus);
    if (err == ESP_OK) err = i2c_master_probe(s_bus, AMP_ADDR, 100);
    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AMP_ADDR,
        .scl_speed_hz = I2C_HZ,
    };
    i2c_master_dev_handle_t amp = NULL;
    if (err == ESP_OK) err = i2c_master_bus_add_device(s_bus, &dev, &amp);
    if (err == ESP_OK) {
        s_amp = amp;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        err = amp_configure();
        xSemaphoreGive(s_lock);
    }
    if (err != ESP_OK) {
        s_amp = NULL;
        ESP_LOGW(TAG, "TAS2780 amplifier not answering (%s); speaker disabled", esp_err_to_name(err));
    }
}

// ---- Public API ---------------------------------------------------------------------

void voice_board_set_volume(int percent) {
    if (!s_ready || !s_amp) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = amp_write(AMP_PAGE, 0);
    if (err == ESP_OK) err = amp_write(AMP_DVC, amp_volume_code(percent));
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) ESP_LOGW(TAG, "volume: %s", esp_err_to_name(err));
}

void voice_board_amp(bool on) {
    if (!s_ready || !s_amp) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = amp_write(AMP_PAGE, 0);
    if (err == ESP_OK) err = amp_write(AMP_MODE_CTRL, on ? AMP_MODE_ACTIVE : AMP_MODE_SHUTDOWN);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "amplifier %s: %s", on ? "on" : "off", esp_err_to_name(err));
        return;
    }
    if (!on) return;
    // PVDD under-voltage while leaving shutdown needs clear, shutdown, active.
    vTaskDelay(pdMS_TO_TICKS(AMP_TURN_ON_MS));
    uint8_t latch = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    err = amp_write(AMP_PAGE, 0);
    if (err == ESP_OK) err = amp_read(AMP_INT_LTCH2, &latch);
    if (err == ESP_OK && (latch & AMP_PUVLO_BIT)) {
        err = amp_write(AMP_INT_CLK_CFG, AMP_LTCH_CLEAR);
        if (err == ESP_OK) err = amp_write(AMP_MODE_CTRL, AMP_MODE_SHUTDOWN);
        if (err == ESP_OK) err = amp_write(AMP_MODE_CTRL, AMP_MODE_ACTIVE);
    }
    xSemaphoreGive(s_lock);
    if (latch & AMP_PUVLO_BIT) ESP_LOGW(TAG, "TAS2780 PVDD under-voltage; retried");
    if (err != ESP_OK) ESP_LOGW(TAG, "amplifier faults: %s", esp_err_to_name(err));
}

// Playing while capturing hasn't been verified on this board.
bool voice_board_echo_cancelled(void) {
    return false;
}

static bool status_muted(uint8_t bits) {
    if (bits == SAT1_STATUS_UNKNOWN) return true;
    return ((bits & SAT1_STATUS_MUTE_BIT) != 0) == (SAT1_MUTE_ACTIVE_LEVEL != 0);
}

static bool status_pressed(uint8_t bits, uint8_t mask) {
    if (bits == SAT1_STATUS_UNKNOWN) return false;
    return ((bits & mask) != 0) == (SAT1_BUTTON_PRESSED_LEVEL != 0);
}

bool voice_board_muted(void) {
    uint8_t bits;
    if (!s_ready || xmos_status(&bits) != ESP_OK) return true;   // fail closed
    return status_muted(bits);
}

// Volume buttons as dial steps. A press is new only after the button read
// released for BUTTON_RELEASE_POLLS polls in a row (some switches bounce open
// mid-press); a held button repeats every BUTTON_REPEAT_US without catching up.
int voice_board_dial_steps(void) {
    uint8_t bits;
    if (!s_ready || xmos_status(&bits) != ESP_OK) return 0;
    int64_t now = esp_timer_get_time();
    int steps = 0;
    for (size_t i = 0; i < sizeof(s_buttons) / sizeof(s_buttons[0]); i++) {
        button_t *b = &s_buttons[i];
        if (!status_pressed(bits, b->mask)) {
            if (b->held && ++b->released_polls >= BUTTON_RELEASE_POLLS) b->held = false;
            continue;
        }
        b->released_polls = 0;
        if (!b->held || now >= b->repeat_at_us) {
            b->held = true;
            b->repeat_at_us = now + BUTTON_REPEAT_US;
            steps += b->step;
        }
    }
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
    if (s_mic_on) {
        i2s_channel_disable(s_rx);
        s_mic_on = false;
    }
}

size_t voice_board_mic_read(int16_t *pcm, size_t frames, int *peak) {
    *peak = 0;
    if (!s_ready || !s_mic_on) return 0;
    if (frames > CHUNK) frames = CHUNK;
    size_t bytes = 0;
    if (i2s_channel_read(s_rx, s_raw, frames * DECIMATION * 2 * sizeof(int32_t), &bytes, 500) !=
        ESP_OK) {
        return 0;
    }
    // The XMOS repeats each 16 kHz sample three times: the mean of each three
    // gives it back exactly when aligned, and a gentle low-pass when not.
    size_t count = bytes / (DECIMATION * 2 * sizeof(int32_t));
    int top = 0;
    for (size_t i = 0; i < count; i++) {
        const int32_t *frame = s_raw + i * DECIMATION * 2;
        int64_t sum = 0;
        for (size_t k = 0; k < DECIMATION; k++) sum += frame[2 * k + MIC_SLOT];
        pcm[i] = (int16_t)((int32_t)(sum / DECIMATION) >> 16);
        int magnitude = pcm[i] < 0 ? -(int)pcm[i] : pcm[i];
        if (magnitude > top) top = magnitude;
    }
    // Checked after the read, so a chunk captured while muting is dropped.
    if (voice_board_muted()) return 0;
    *peak = top;
    return count;
}

// The XMOS passes 48 kHz stereo straight to the amplifier: write it unchanged.
esp_err_t voice_board_speaker_write(const int32_t *frames, size_t count) {
    if (!s_ready || !s_tx) return ESP_ERR_INVALID_STATE;
    if (!count) return ESP_OK;
    size_t len = count * 2 * sizeof(int32_t);
    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_tx, frames, len, &written, 1000);
    if (err != ESP_OK) return err;
    return written == len ? ESP_OK : ESP_ERR_TIMEOUT;
}

static esp_err_t i2s_init(void) {
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_SLAVE);
    chan.dma_desc_num = 6;
    chan.dma_frame_num = 480;   // 10 ms at 48 kHz
    chan.auto_clear = true;
    esp_err_t err = i2s_new_channel(&chan, &s_tx, &s_rx);
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(BUS_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,   // GPIO16 carries the XMOS's MCLK: leave it alone
            .bclk = PIN_I2S_BCLK,
            .ws = PIN_I2S_WS,
            .dout = PIN_I2S_DOUT,
            .din = PIN_I2S_DIN,
        },
    };
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_tx, &cfg);
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_rx, &cfg);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    return err;
}

esp_err_t voice_board_init(void) {
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    esp_err_t err = xmos_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "XMOS SPI init failed: %s", esp_err_to_name(err));
        return err;
    }

    // The XMOS may still be booting, or be wedged from before this boot (a
    // wedge survives an ESP reboot): poll, reset it once, poll again.
    uint8_t version[XMOS_VERSION_LEN] = {0};
    boot_result_t boot = xmos_boot(version, true);
    if (boot != BOOT_OK) {
        ESP_LOGW(TAG, "XMOS %s; resetting it once",
                 boot == BOOT_WEDGED ? "wedged (code 7)" : "not answering");
        xSemaphoreTake(s_lock, portMAX_DELAY);
        xmos_reset_locked();
        xSemaphoreGive(s_lock);
        boot = xmos_boot(version, false);
    }
    if (boot != BOOT_OK) {
        ESP_LOGE(TAG, "XMOS %s after reset: requires Satellite1 XMOS firmware %s",
                 boot == BOOT_WEDGED ? "wedged (code 7)" : "not answering", XMOS_REQUIRED_FIRMWARE);
        return ESP_ERR_TIMEOUT;
    }
    ESP_LOGI(TAG, "Satellite1 XMOS firmware %u.%u.%u (pre-release %u.%u)",
             version[0], version[1], version[2], version[3], version[4]);
    if (version[0] != 1 || version[1] != 1 || version[2] != 0) {
        ESP_LOGW(TAG, "XMOS firmware is not 1.1.0; this driver expects %s", XMOS_REQUIRED_FIRMWARE);
    }

    // Once, so a hardware test can confirm the button and mute polarities.
    uint8_t bits = 0;
    if (xmos_status(&bits) == ESP_OK) {
        ESP_LOGI(TAG, "XMOS status byte 3 raw 0x%02x (vol+ bit 0, vol- bit 2, mute bit 3)", bits);
    } else {
        ESP_LOGW(TAG, "XMOS status frame unreadable");
    }

    // The XMOS answers, so the I2S clocks the amplifier needs are running.
    amp_init();

    err = i2s_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_ready = true;
    ESP_LOGI(TAG, "Satellite1 audio ready; action button is push-to-talk");
    return ESP_OK;
}
