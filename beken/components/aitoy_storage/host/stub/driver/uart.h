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

/* The UART calls and names ait_nfc.c uses (test_nfc.c answers them; the reader is the core's simulation). */
#pragma once

#include <stdint.h>

#include <os/os.h>

typedef int uart_id_t;
#define UART_ID_1 1
enum { UART_DATA_8_BITS = 3, UART_PARITY_NONE = 0, UART_STOP_BITS_1 = 0, UART_FLOWCTRL_DISABLE = 0, UART_SCLK_XTAL_26M = 0 };
typedef struct {
	uint32_t baud_rate;
	int data_bits, parity, stop_bits, flow_ctrl, src_clk;
} uart_config_t;
typedef void (*uart_isr_t)(uart_id_t id, void *param);

bk_err_t bk_uart_init(uart_id_t id, const uart_config_t *config);
bk_err_t bk_uart_deinit(uart_id_t id);
bk_err_t bk_uart_set_baud_rate(uart_id_t id, uint32_t baud_rate);
bk_err_t bk_uart_write_bytes(uart_id_t id, const void *data, uint32_t size);
bk_err_t bk_uart_wait_tx_over(uart_id_t id);
bk_err_t bk_uart_disable_sw_fifo(uart_id_t id);
bk_err_t bk_uart_register_rx_isr(uart_id_t id, uart_isr_t isr, void *param);
bk_err_t bk_uart_set_rx_full_threshold(uart_id_t id, uint8_t threshold);
bk_err_t bk_uart_enable_rx_interrupt(uart_id_t id);
bk_err_t bk_uart_disable_rx_interrupt(uart_id_t id);
