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

#include "pair_confirm_console.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

// The chip's own USB port, where it has one and the log goes to it (as sdk_token_console.c).
#define USJ_CONSOLE (SOC_USB_SERIAL_JTAG_SUPPORTED && \
                     (CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG))
#if USJ_CONSOLE
#include "driver/usb_serial_jtag.h"
#include "hal/usb_serial_jtag_ll.h"
#endif

static const char *TAG = "link.pair_confirm";

bool pair_confirm_console_command(const char *line) {
    if (!strcmp(line, "pair.confirm")) {
        const char *result = app_console_pair_confirm();
        bool confirmed = !strcmp(result, "confirmed");
        bool consumed = !strcmp(result, "not_confirmed");
        if (!confirmed) ESP_LOGI(TAG, "pair.confirm confirmed nothing (%s)", result);
        printf("@pair.confirm %s\n", confirmed ? "confirmed" : consumed ? "consumed" : "none");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "crash")) {
        // As the Muse console's crash word: a deliberate panic, so a rig runs the crash-report path (error_report.c)
        // with nobody at the board.
        printf("@crash\n");
        fflush(stdout);
        ESP_LOGW(TAG, "test rig: deliberate crash");
        vTaskDelay(pdMS_TO_TICKS(100));
        abort();
    }
    return false;
}

void pair_confirm_console_pending(void) {
    printf("@pair.pending\n");
    fflush(stdout);
}

#if !CONFIG_GADGET_SDK_TOKEN_CONSOLE
// The confirm runs on the reader's task (notify_pairing_confirmed(), the encrypted status), as on the button's and
// the SDK-token console's 4 KB.
#define READER_STACK 4096
#define CONFIRM_LINE_MAX 64

typedef struct {
    char buf[CONFIRM_LINE_MAX];
    size_t len;
    bool overflow;
} line_reader_t;

// Runs a whole '>' line; longer lines are dropped.
static void feed(line_reader_t *r, char c) {
    if (c == '\r') return;
    if (c != '\n') {
        if (r->len < sizeof(r->buf) - 1) {
            r->buf[r->len++] = c;
        } else {
            r->overflow = true;
        }
        return;
    }
    r->buf[r->len] = '\0';
    if (!r->overflow && r->buf[0] == '>') (void)pair_confirm_console_command(r->buf + 1);
    r->len = 0;
    r->overflow = false;
}

#if CONFIG_ESP_CONSOLE_UART
static void uart_task(void *arg) {
    (void)arg;
    line_reader_t r = {0};
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, &c, 1, portMAX_DELAY) == 1) feed(&r, (char)c);
    }
}
#endif

#if USJ_CONSOLE
static void usj_task(void *arg) {
    (void)arg;
    line_reader_t r = {0};
    for (;;) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) == 1) feed(&r, (char)c);
    }
}
#endif

#endif

void pair_confirm_console_start(void) {
    ESP_LOGW(TAG, "test-rig build: >pair.confirm on the console confirms a waiting setup");
#if CONFIG_GADGET_SDK_TOKEN_CONSOLE
    // The SDK-token console's reader takes the lines (sdk_token_console_command()).
#else
#if CONFIG_ESP_CONSOLE_UART
    if (uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 256, 0, 0, NULL, 0) == ESP_OK) {
        uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
        xTaskCreate(uart_task, "pair_confirm_uart", READER_STACK, NULL, 3, NULL);
    } else {
        ESP_LOGW(TAG, "no console UART for pair.confirm");
    }
#endif
#if USJ_CONSOLE
    // As sdk_token_console.c: firmware flashed before can leave the port's interrupts on across a reset.
    usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 256;
    if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) {
        xTaskCreate(usj_task, "pair_confirm_usj", READER_STACK, NULL, 3, NULL);
    } else {
        ESP_LOGW(TAG, "no USB Serial/JTAG driver for pair.confirm");
    }
#endif
#endif
}
