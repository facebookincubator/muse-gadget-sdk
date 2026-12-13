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

#include "board_pins.h"
#include "jd79668.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "epd.jd79668";
static spi_device_handle_t s_panel;

static void delay_ms(unsigned ms) {
    vTaskDelay(pdMS_TO_TICKS(ms) + 1);
}

static esp_err_t wait_idle(unsigned timeout_ms) {
    const int64_t until = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (!gpio_get_level(EPD420_BUSY)) {
        if (esp_timer_get_time() >= until) return ESP_ERR_TIMEOUT;
        delay_ms(10);
    }
    return ESP_OK;
}

static esp_err_t send_command(uint8_t command, const uint8_t *data, size_t size) {
    spi_transaction_t op = {
        .flags = SPI_TRANS_USE_TXDATA,
        .length = 8,
        .tx_data = {command},
    };
    gpio_set_level(EPD420_DC, 0);
    esp_err_t err = spi_device_polling_transmit(s_panel, &op);
    if (err != ESP_OK || !size) return err;
    gpio_set_level(EPD420_DC, 1);
    spi_transaction_t payload = {.length = 8 * size, .tx_buffer = data};
    return spi_device_polling_transmit(s_panel, &payload);
}

esp_err_t jd79668_init_bus(void) {
    gpio_set_level(EPD420_TF_CS, 1);
    gpio_set_level(EPD420_RESET, 1);
    const gpio_config_t output = {
        .pin_bit_mask = (1ULL << EPD420_TF_CS) | (1ULL << EPD420_DC) | (1ULL << EPD420_RESET),
        .mode = GPIO_MODE_OUTPUT,
    };
    const gpio_config_t input = {
        .pin_bit_mask = 1ULL << EPD420_BUSY,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&output), TAG, "output GPIO");
    ESP_RETURN_ON_ERROR(gpio_config(&input), TAG, "input GPIO");

    const spi_bus_config_t bus = {
        .mosi_io_num = EPD420_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = EPD420_SCK,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
        .data4_io_num = -1, .data5_io_num = -1, .data6_io_num = -1, .data7_io_num = -1,
        .max_transfer_sz = EPD420_WIDTH / 4 * JD79668_BAND_ROWS,
    };
    const spi_device_interface_config_t device = {
        .clock_speed_hz = 4 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = EPD420_CS,
        .queue_size = 1,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "SPI3 init");
    esp_err_t err = spi_bus_add_device(SPI3_HOST, &device, &s_panel);
    if (err != ESP_OK) spi_bus_free(SPI3_HOST);
    return err;
}

static esp_err_t wake_panel(void) {
    // DEPG0420RYF668F38 full-refresh register settings (OTP, section 10.2).
    static const struct {
        uint8_t reg, count, data[7];
    } settings[] = {
        {0x4d, 1, {0x78}},
        {0x00, 2, {0x0f, 0x29}},
        {0x06, 7, {0x0d, 0x12, 0x24, 0x25, 0x12, 0x29, 0x10}},
        {0x30, 1, {0x08}},
        {0x50, 1, {0x37}},
        {0x61, 4, {EPD420_WIDTH >> 8, EPD420_WIDTH & 0xff,
                   EPD420_HEIGHT >> 8, EPD420_HEIGHT & 0xff}},
        {0xae, 1, {0xcf}},
        {0xb0, 1, {0x13}},
        {0xbd, 1, {0x07}},
        {0xbe, 1, {0xfe}},
        {0xe9, 1, {0x01}},
    };
    delay_ms(100);
    gpio_set_level(EPD420_RESET, 0);
    delay_ms(50);
    gpio_set_level(EPD420_RESET, 1);
    delay_ms(50);
    ESP_RETURN_ON_ERROR(wait_idle(3000), TAG, "BUSY after reset");
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i) {
        ESP_RETURN_ON_ERROR(send_command(settings[i].reg, settings[i].data, settings[i].count),
                            TAG, "panel register");
    }
    ESP_RETURN_ON_ERROR(send_command(0x04, NULL, 0), TAG, "power on");
    delay_ms(10);
    return wait_idle(5000);
}

esp_err_t jd79668_begin_frame(void) {
    ESP_RETURN_ON_ERROR(wake_panel(), TAG, "panel wake");
    return send_command(0x10, NULL, 0);
}

esp_err_t jd79668_write_band(const uint8_t *data, size_t size) {
    // The controller retains its RAM write address across CS pulses.
    gpio_set_level(EPD420_DC, 1);
    spi_transaction_t payload = {.length = 8 * size, .tx_buffer = data};
    return spi_device_polling_transmit(s_panel, &payload);
}

esp_err_t jd79668_end_frame(bool refresh) {
    static const uint8_t zero = 0;
    static const uint8_t sleep_key = 0xa5;
    static const uint8_t border = 0x37;
    esp_err_t err = ESP_OK;
    if (refresh) err = send_command(0x50, &border, 1);
    if (refresh && err == ESP_OK) err = send_command(0x12, &zero, 1);
    if (refresh && err == ESP_OK) {
        // A disconnected BUSY pin reads high. Require an actual refresh pulse.
        const int64_t until = esp_timer_get_time() + 500000;
        while (gpio_get_level(EPD420_BUSY) && esp_timer_get_time() < until) delay_ms(5);
        err = gpio_get_level(EPD420_BUSY) ? ESP_ERR_TIMEOUT : wait_idle(50000);
    }
    if (gpio_get_level(EPD420_BUSY)) {
        esp_err_t sleep = send_command(0x02, &zero, 1);
        if (sleep == ESP_OK) {
            delay_ms(10);
            sleep = wait_idle(5000);
        }
        if (sleep == ESP_OK) sleep = send_command(0x07, &sleep_key, 1);
        if (err == ESP_OK && sleep != ESP_OK) ESP_LOGW(TAG, "panel sleep: %s", esp_err_to_name(sleep));
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "refresh: %s", esp_err_to_name(err));
    return err;
}
