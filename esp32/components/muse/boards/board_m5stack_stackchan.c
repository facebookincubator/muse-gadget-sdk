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

/*
 * M5Stack Stack-Chan (CoreS3 + Stack-Chan motorized base).
 * Core unit: 320x240 ILI9342C LCD, FT6336U touch, AW88298 speaker, ES7210 dual mic,
 * AXP2101 PMU and AW9523B IO expander (via espressif/m5stack_core_s3 BSP).
 * Stack-Chan base (M5Stack's firmware: https://github.com/m5stack/StackChan, firmware/main/hal/):
 * - Servo power (VM_EN) on pin 0 of the base's PY32L020 IO expander (py32_init()).
 * - 2x Feetech SCS0009 serial bus servos (Yaw ID 1, Pitch ID 2) over UART1 (1 Mbps,
 *   GPIO 6 TX, GPIO 7 RX), with safe pitch limits and runtime stall protection.
 * - 12x WS2812C RGB LEDs driven by the base PY32L020 MCU at I2C address 0x6F.
 * The pitch stall protection (pitch_check_stall()) is adapted from M5Stack's
 * firmware/main/hal/hal_servo.cpp at 28b9f0c8; its MIT notice is retained in
 * devices/licenses/StackChan.txt.
 */

#include "bsp/esp-bsp.h"
#include "esp_check.h"
#include "esp_log.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "muse_board.h"
#include "muse_audio.h"
#include "muse_mem.h"
#include "muse_pmu.h"
#include "muse_state.h"

#define TAG "stackchan"

#define PMU_KEY_EVERY 2         /* poll the PMU over I2C every 20 ms */

/* Servo UART settings (matches M5Stack StackChan hal_servo.cpp: UART1, 1 Mbps, TX=G6, RX=G7) */
#define SCS_UART_NUM           UART_NUM_1
#define SCS_BAUD_RATE          1000000
#define SCS_TX_PIN             GPIO_NUM_6
#define SCS_RX_PIN             GPIO_NUM_7

#define SERVO_ID_YAW           1
#define SERVO_ID_PITCH         2

/*
 * Servo raw position limits (0..1000, ~0.3125 deg/step).
 * M5Stack hal_servo.cpp & docs.m5stack.com/en/StackChan:
 * - Yaw:   defaultZeroPos=460, raw [0, 1000]
 * - Pitch: defaultZeroPos=620, angleLimit=[30, 870] (0.1 deg -> raw [629, 898]);
 *          recommended safe vertical range is 5..85 deg -> raw [636, 892].
 * Keep pitch strictly within [636, 880] so the head never hits the base.
 */
#define YAW_CENTER             460
#define YAW_MIN                200
#define YAW_MAX                720
#define PITCH_CENTER           690
#define PITCH_MIN              636
#define PITCH_MAX              880

/* Feetech SCSCL registers & instructions */
#define SCS_INST_READ          0x02
#define SCS_INST_WRITE         0x03
#define SCSCL_TORQUE_ENABLE    40
#define SCSCL_GOAL_POSITION_L  42
#define SCSCL_PRESENT_POS_L    56
#define SCSCL_FEEDBACK_LEN     15  /* regs 56..70: pos, speed, load, volt, temp, ..., current */

/* Pitch stall protection thresholds (matching M5Stack hal_servo.cpp) */
#define STALL_MIN_TARGET_DELTA_RAW  8
#define STALL_MAX_POS_DELTA_RAW     1
#define STALL_CURRENT_RISE_THRESH   80
#define STALL_LOAD_RISE_THRESH      150
#define STALL_CURRENT_ABS_THRESH    350
#define STALL_LOAD_ABS_THRESH       650
#define STALL_CONFIRM_SAMPLES       2

/* PY32L020 Base IO Expander I2C Address and Registers */
#define PY32_I2C_ADDR          0x6F
#define PY32_REG_VERSION       0x02
#define PY32_REG_GPIO_M_L      0x03
#define PY32_REG_GPIO_M_H      0x04
#define PY32_REG_GPIO_O_L      0x05
#define PY32_REG_GPIO_O_H      0x06
#define PY32_REG_GPIO_PU_L     0x09
#define PY32_REG_GPIO_PU_H     0x0A
#define PY32_REG_GPIO_DRV_L    0x13
#define PY32_REG_GPIO_DRV_H    0x14
#define PY32_REG_LED_CFG       0x24
#define PY32_REG_LED_RAM_START 0x30
#define PY32_LED_COUNT         12
#define PY32_BOOT_TIMEOUT_MS   1200
#define PY32_BOOT_RETRY_MS     150

#define MOTION_STOP_WAIT_MS    500   /* power_off's wait for the motion task: its start-up centring and a loop */

typedef struct {
    int runtime_min;
    int runtime_max;
    int last_pos;
    int last_current_abs;
    int last_load_abs;
    int last_dir;
    int confirm_count;
    bool valid;
} pitch_stall_t;

static esp_codec_dev_handle_t s_spk, s_mic;
static bool s_pmu = false;
static bool s_servos_ready = false;
static i2c_master_dev_handle_t s_py32_dev = NULL;
static TaskHandle_t s_motion_task = NULL;
/* power_off asks the motion task to stop (s_motion_stop) and waits until it
 * has (s_motion_stopped): the servo bus and the base's LEDs then have one
 * writer, power_off. */
static volatile bool s_motion_stop, s_motion_stopped;
static pitch_stall_t s_pitch_stall = {
    .runtime_min = PITCH_MIN,
    .runtime_max = PITCH_MAX,
};

/* -------------------------------------------------------------------------
 * Feetech SCS0009 Serial Bus Servo Driver (with Pitch Stall Protection)
 * ------------------------------------------------------------------------- */

static int clamp_int(int val, int min_val, int max_val)
{
    return val < min_val ? min_val : (val > max_val ? max_val : val);
}

static void scs_uart_init(void)
{
    const uart_config_t uart_cfg = {
        .baud_rate = SCS_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(SCS_UART_NUM, 256, 256, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "UART driver install failed: %s", esp_err_to_name(err));
        return;
    }

    err = uart_param_config(SCS_UART_NUM, &uart_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "UART param config failed: %s", esp_err_to_name(err));
        uart_driver_delete(SCS_UART_NUM);
        return;
    }

    err = uart_set_pin(SCS_UART_NUM, SCS_TX_PIN, SCS_RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "UART set pin failed: %s", esp_err_to_name(err));
        uart_driver_delete(SCS_UART_NUM);
        return;
    }

    s_servos_ready = true;
    ESP_LOGI(TAG, "Servos UART1 initialized on TX=%d, RX=%d @ %d baud", SCS_TX_PIN, SCS_RX_PIN, SCS_BAUD_RATE);
}

/* Every goal position goes out here, and each servo's stays inside its fixed
 * window whoever asked for it: the head never reaches the base. */
static void scs_write_pos(uint8_t id, uint16_t pos, uint16_t time, uint16_t speed)
{
    if (!s_servos_ready) {
        return;
    }
    if (id == SERVO_ID_PITCH) {
        pos = (uint16_t)clamp_int(pos, PITCH_MIN, PITCH_MAX);
    } else if (id == SERVO_ID_YAW) {
        pos = (uint16_t)clamp_int(pos, YAW_MIN, YAW_MAX);
    }

    uint8_t buf[13];
    buf[0] = 0xFF;
    buf[1] = 0xFF;
    buf[2] = id;
    buf[3] = 9;   /* Length: 6 data bytes + 1 MemAddr + 1 Fun + 1 Checksum */
    buf[4] = SCS_INST_WRITE;
    buf[5] = SCSCL_GOAL_POSITION_L;
    buf[6] = (uint8_t)((pos >> 8) & 0xFF);
    buf[7] = (uint8_t)(pos & 0xFF);
    buf[8] = (uint8_t)((time >> 8) & 0xFF);
    buf[9] = (uint8_t)(time & 0xFF);
    buf[10] = (uint8_t)((speed >> 8) & 0xFF);
    buf[11] = (uint8_t)(speed & 0xFF);

    uint8_t sum = 0;
    for (int i = 2; i <= 11; i++) {
        sum += buf[i];
    }
    buf[12] = (uint8_t)(~sum);

    uart_write_bytes(SCS_UART_NUM, (const char *)buf, sizeof(buf));
}

static void scs_set_torque(uint8_t id, bool enable)
{
    if (!s_servos_ready) {
        return;
    }

    uint8_t buf[8];
    buf[0] = 0xFF;
    buf[1] = 0xFF;
    buf[2] = id;
    buf[3] = 4;   /* Length */
    buf[4] = SCS_INST_WRITE;
    buf[5] = SCSCL_TORQUE_ENABLE;
    buf[6] = enable ? 1 : 0;
    buf[7] = (uint8_t)(~(id + 4 + SCS_INST_WRITE + SCSCL_TORQUE_ENABLE + (enable ? 1 : 0)));

    uart_write_bytes(SCS_UART_NUM, (const char *)buf, sizeof(buf));
}

/* Read SCSCL feedback registers 56..70 (position, load, current). Returns true on valid reply. */
static bool scs_read_feedback(uint8_t id, int *pos_out, int *load_abs_out, int *current_abs_out)
{
    if (!s_servos_ready || !s_py32_dev) {
        return false;
    }

    uint8_t req[8];
    req[0] = 0xFF;
    req[1] = 0xFF;
    req[2] = id;
    req[3] = 4;
    req[4] = SCS_INST_READ;
    req[5] = SCSCL_PRESENT_POS_L;
    req[6] = SCSCL_FEEDBACK_LEN;
    req[7] = (uint8_t)(~(id + 4 + SCS_INST_READ + SCSCL_PRESENT_POS_L + SCSCL_FEEDBACK_LEN));

    uart_flush_input(SCS_UART_NUM);
    uart_write_bytes(SCS_UART_NUM, (const char *)req, sizeof(req));
    uart_wait_tx_done(SCS_UART_NUM, pdMS_TO_TICKS(10));

    /* Read up to 48 bytes (covers optional 8-byte half-duplex TX echo + 21-byte reply). */
    uint8_t rx[48];
    int total = 0;
    int64_t deadline = esp_timer_get_time() + 12000; /* 12 ms */
    while (total < (int)sizeof(rx) && esp_timer_get_time() < deadline) {
        int n = uart_read_bytes(SCS_UART_NUM, rx + total, sizeof(rx) - total, pdMS_TO_TICKS(2));
        if (n > 0) {
            total += n;
            /* Stop early once a complete status frame is in the buffer. */
            if (total >= 6 + SCSCL_FEEDBACK_LEN) {
                for (int i = 0; i <= total - (6 + SCSCL_FEEDBACK_LEN); i++) {
                    if (rx[i] == 0xFF && rx[i + 1] == 0xFF && rx[i + 2] == id &&
                        rx[i + 3] == SCSCL_FEEDBACK_LEN + 2) {
                        uint8_t sum = 0;
                        for (int k = 2; k < 5 + SCSCL_FEEDBACK_LEN; k++) {
                            sum += rx[i + k];
                        }
                        if ((uint8_t)(~sum) == rx[i + 5 + SCSCL_FEEDBACK_LEN]) {
                            const uint8_t *m = &rx[i + 5];
                            int pos = ((int)m[0] << 8) | m[1];
                            int load = ((int)m[4] << 8) | m[5];
                            int cur = ((int)m[13] << 8) | m[14];
                            if (pos < 0 || pos > 1000) {
                                return false;
                            }
                            *pos_out = pos;
                            *load_abs_out = load & 0x3FF;     /* bit 10 is direction sign */
                            *current_abs_out = cur & 0x7FFF;  /* bit 15 is direction sign */
                            return true;
                        }
                    }
                }
            }
        }
    }
    return false;
}

static void pitch_stall_reset(void)
{
    s_pitch_stall.valid = false;
    s_pitch_stall.last_dir = 0;
    s_pitch_stall.confirm_count = 0;
}

/* Check pitch servo feedback for mechanical stall; returns true if stalled and held in place. */
static bool pitch_check_stall(int target_raw_pos)
{
    int current_pos = 0, load_abs = 0, current_abs = 0;
    /* Only a position inside the fixed window can become a limit, as in the
     * vendor's firmware: the head moved outside it by hand (torque off) is
     * driven back in, not held there. */
    if (!scs_read_feedback(SERVO_ID_PITCH, &current_pos, &load_abs, &current_abs) ||
        current_pos < PITCH_MIN || current_pos > PITCH_MAX) {
        pitch_stall_reset();
        return false;
    }

    int target_delta = target_raw_pos - current_pos;
    if (abs(target_delta) < STALL_MIN_TARGET_DELTA_RAW) {
        pitch_stall_reset();
        return false;
    }

    int dir = target_delta > 0 ? 1 : -1;
    if (s_pitch_stall.valid && dir == s_pitch_stall.last_dir) {
        int pos_delta = abs(current_pos - s_pitch_stall.last_pos);
        bool stuck = pos_delta <= STALL_MAX_POS_DELTA_RAW;
        bool cur_spike = current_abs >= STALL_CURRENT_ABS_THRESH ||
                         (current_abs - s_pitch_stall.last_current_abs) >= STALL_CURRENT_RISE_THRESH;
        bool load_spike = load_abs >= STALL_LOAD_ABS_THRESH ||
                          (load_abs - s_pitch_stall.last_load_abs) >= STALL_LOAD_RISE_THRESH;
        if (stuck && (cur_spike || load_spike)) {
            s_pitch_stall.confirm_count++;
        } else if (pos_delta > STALL_MAX_POS_DELTA_RAW) {
            s_pitch_stall.confirm_count = 0;
        }
    } else {
        s_pitch_stall.confirm_count = 0;
    }

    s_pitch_stall.last_pos = current_pos;
    s_pitch_stall.last_current_abs = current_abs;
    s_pitch_stall.last_load_abs = load_abs;
    s_pitch_stall.last_dir = dir;
    s_pitch_stall.valid = true;

    if (s_pitch_stall.confirm_count < STALL_CONFIRM_SAMPLES) {
        return false;
    }

    if (dir > 0 && current_pos < s_pitch_stall.runtime_max) {
        s_pitch_stall.runtime_max = current_pos;
    } else if (dir < 0 && current_pos > s_pitch_stall.runtime_min) {
        s_pitch_stall.runtime_min = current_pos;
    }
    pitch_stall_reset();
    scs_write_pos(SERVO_ID_PITCH, (uint16_t)current_pos, 20, 0);
    ESP_LOGW(TAG, "Pitch stall detected at raw=%d (dir=%d, cur=%d, load=%d); clamped to [%d, %d]",
             current_pos, dir, current_abs, load_abs,
             s_pitch_stall.runtime_min, s_pitch_stall.runtime_max);
    return true;
}

/* -------------------------------------------------------------------------
 * PY32L020 Base IO Expander & WS2812C LED Driver
 * ------------------------------------------------------------------------- */

static esp_err_t py32_write_reg(uint8_t reg, const uint8_t *data, size_t len)
{
    if (!s_py32_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[68];
    if (len + 1 > sizeof(buf)) {
        return ESP_ERR_NO_MEM;
    }
    buf[0] = reg;
    memcpy(buf + 1, data, len);
    return i2c_master_transmit(s_py32_dev, buf, len + 1, 50);
}

static esp_err_t py32_write_reg8(uint8_t reg, uint8_t val)
{
    return py32_write_reg(reg, &val, 1);
}

static bool py32_read_reg8(uint8_t reg, uint8_t *val_out)
{
    if (!s_py32_dev) {
        return false;
    }
    return i2c_master_transmit_receive(s_py32_dev, &reg, 1, val_out, 1, 50) == ESP_OK;
}

static void py32_set_bit(uint8_t reg, uint8_t mask, bool high)
{
    uint8_t val = 0;
    if (!py32_read_reg8(reg, &val)) {
        val = 0;
    }
    if (high) {
        val |= mask;
    } else {
        val &= (uint8_t)(~mask);
    }
    py32_write_reg8(reg, val);
}

static void stackchan_set_leds_rgb(uint8_t r, uint8_t g, uint8_t b);

static void py32_init(i2c_master_bus_handle_t bus)
{
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PY32_I2C_ADDR,
        .scl_speed_hz = 100000,
    };

    if (i2c_master_bus_add_device(bus, &dev_cfg, &s_py32_dev) != ESP_OK) {
        ESP_LOGW(TAG, "PY32 base IO expander add device failed");
        s_py32_dev = NULL;
        return;
    }

    /* PY32 MCU on the robot base may boot slowly; retry version read for ~1.2 s (as M5Stack does). */
    uint8_t version = 0;
    bool found = false;
    int64_t deadline = esp_timer_get_time() + (int64_t)PY32_BOOT_TIMEOUT_MS * 1000;
    while (true) {
        if (py32_read_reg8(PY32_REG_VERSION, &version) && version != 0x00 && version != 0xFF) {
            found = true;
            break;
        }
        if (esp_timer_get_time() >= deadline) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(PY32_BOOT_RETRY_MS));
    }

    if (!found) {
        ESP_LOGI(TAG, "PY32 base not responding at 0x%02X after %d ms (standalone CoreS3)",
                 PY32_I2C_ADDR, PY32_BOOT_TIMEOUT_MS);
        i2c_master_bus_rm_device(s_py32_dev);
        s_py32_dev = NULL;
        return;
    }

    /* Configure Pin 0 (VM_EN - Servo motor power) as output, pull-up, High */
    py32_set_bit(PY32_REG_GPIO_M_L, 0x01, true);   /* Pin 0 output */
    py32_set_bit(PY32_REG_GPIO_PU_L, 0x01, true);  /* Pull-up */
    py32_set_bit(PY32_REG_GPIO_O_L, 0x01, true);   /* High -> enable servo power */
    vTaskDelay(pdMS_TO_TICKS(200));

    /* Configure Pin 13 (RGB LED) as output, pull-up, push-pull */
    py32_set_bit(PY32_REG_GPIO_M_H, 0x20, true);   /* Pin 13 (bit 5 of high reg) */
    py32_set_bit(PY32_REG_GPIO_PU_H, 0x20, true);
    py32_set_bit(PY32_REG_GPIO_DRV_H, 0x20, false);/* Push-pull */

    /* Set LED count to 12 and clear */
    py32_write_reg8(PY32_REG_LED_CFG, PY32_LED_COUNT & 0x3F);
    vTaskDelay(pdMS_TO_TICKS(50));
    stackchan_set_leds_rgb(0, 0, 0);

    ESP_LOGI(TAG, "PY32 base IO expander initialized (ver=0x%02X, servo power on, 12 LEDs ready)", version);
}

static void stackchan_set_leds_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_py32_dev) {
        return;
    }
    /* Convert RGB888 to RGB565 */
    uint16_t c565 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
    uint8_t ram[PY32_LED_COUNT * 2];
    for (int i = 0; i < PY32_LED_COUNT; i++) {
        ram[i * 2] = (uint8_t)(c565 & 0xFF);
        ram[i * 2 + 1] = (uint8_t)((c565 >> 8) & 0xFF);
    }
    py32_write_reg(PY32_REG_LED_RAM_START, ram, sizeof(ram));
    /* Trigger refresh: bit 6 of REG_LED_CFG */
    py32_write_reg8(PY32_REG_LED_CFG, (PY32_LED_COUNT & 0x3F) | (1 << 6));
}

/* -------------------------------------------------------------------------
 * Background Motion & Expressive State Animation Task
 * ------------------------------------------------------------------------- */

static void stackchan_motion_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Stack-Chan motion & LED task started (power-save enabled)");

    /* Center servos at startup */
    vTaskDelay(pdMS_TO_TICKS(300));
    scs_set_torque(SERVO_ID_YAW, true);
    scs_set_torque(SERVO_ID_PITCH, true);
    scs_write_pos(SERVO_ID_YAW, YAW_CENTER, 60, 0);
    scs_write_pos(SERVO_ID_PITCH, PITCH_CENTER, 60, 0);
    stackchan_set_leds_rgb(0, 30, 45);

    uint32_t tick = 0;
    muse_mode_t prev_mode = MUSE_MODE_BOOT;
    bool torque_active = true;
    uint32_t idle_settle_ticks = 0;
    bool quiet = false;   /* asleep or off: torque and LEDs off, and nothing written */

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(40)); /* 25 Hz loop */
        if (s_motion_stop) {
            s_motion_stopped = true;
            while (s_motion_stop) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* power_off writes now; it wakes us if it fails */
            }
            s_motion_stopped = false;
            quiet = true;   /* power_off released torque and turned the LEDs off */
            torque_active = false;
        }
        tick++;

        float secs_in_mode = 0.0f;
        muse_mode_t mode = muse_state_mode(&secs_in_mode);

        /* Asleep (the screen dark) or powered off: torque and LEDs off once,
         * then no servo or LED writes until it wakes. */
        if (mode == MUSE_MODE_OFF || muse_state_asleep()) {
            if (!quiet) {
                scs_set_torque(SERVO_ID_YAW, false);
                scs_set_torque(SERVO_ID_PITCH, false);
                stackchan_set_leds_rgb(0, 0, 0);
                pitch_stall_reset();
                torque_active = false;
                quiet = true;
            }
            continue;
        }
        bool woke = quiet;   /* as on a mode change: the mode takes torque back */
        quiet = false;
        float level = muse_state_level();
        float t = (float)(esp_timer_get_time() % 31415926) / 1000000.0f;

        /* Check battery power */
        muse_power_t power = muse_state_power();
        bool on_battery = !power.usb;
        bool low_battery = on_battery && ((power.battery_pct >= 0 && power.battery_pct <= 20) ||
                                          (power.battery_mv > 0 && power.battery_mv <= 3500));

        /* Low battery safety guard: release servo torque and turn off LEDs to protect battery cell */
        if (low_battery && torque_active) {
            ESP_LOGW(TAG, "Battery LOW (%d%%, %d mV): releasing servo torque",
                     power.battery_pct, power.battery_mv);
            scs_set_torque(SERVO_ID_YAW, false);
            scs_set_torque(SERVO_ID_PITCH, false);
            stackchan_set_leds_rgb(0, 0, 0);
            pitch_stall_reset();
            torque_active = false;
        }

        if (mode != prev_mode || woke) {
            ESP_LOGD(TAG, "Mode changed: %d -> %d", prev_mode, mode);

            /* Re-enable torque when leaving idle into an active state */
            if (mode != MUSE_MODE_IDLE && mode != MUSE_MODE_OFF && !low_battery) {
                if (!torque_active) {
                    scs_set_torque(SERVO_ID_YAW, true);
                    scs_set_torque(SERVO_ID_PITCH, true);
                    pitch_stall_reset();
                    torque_active = true;
                }
            }
            idle_settle_ticks = 0;
            prev_mode = mode;
        }

        int target_yaw = YAW_CENTER;
        int target_pitch = PITCH_CENTER;

        switch (mode) {
        case MUSE_MODE_BOOT: {
            target_yaw = YAW_CENTER;
            target_pitch = PITCH_CENTER;
            float pulse = 0.5f + 0.5f * sinf(t * 4.0f);
            stackchan_set_leds_rgb((uint8_t)(40 * pulse), (uint8_t)(30 * pulse), (uint8_t)(5 * pulse));
            break;
        }

        case MUSE_MODE_IDLE: {
            target_pitch = PITCH_CENTER;
            target_yaw = YAW_CENTER;
            idle_settle_ticks++;

            /* After 35 ticks (~1.4s) settled in center: release servo torque and turn off LEDs (saves ~500mA!) */
            if (idle_settle_ticks > 35 && torque_active) {
                scs_set_torque(SERVO_ID_YAW, false);
                scs_set_torque(SERVO_ID_PITCH, false);
                pitch_stall_reset();
                torque_active = false;
                stackchan_set_leds_rgb(0, 0, 0); /* LEDs off in idle saves ~80mA */
            }

            /* On USB power only, do a subtle glance once every 30 seconds */
            if (power.usb && idle_settle_ticks > 750) { /* 750 * 40ms = 30s */
                idle_settle_ticks = 0;
                scs_set_torque(SERVO_ID_YAW, true);
                scs_set_torque(SERVO_ID_PITCH, true);
                pitch_stall_reset();
                torque_active = true;
                int glance = (tick / 750 % 2 == 0) ? 55 : -55;
                target_yaw = YAW_CENTER + glance;
                target_pitch = PITCH_CENTER + 15;
            }
            break;
        }

        case MUSE_MODE_LISTENING: {
            if (low_battery) {
                stackchan_set_leds_rgb(0, 0, 0);
                break;
            }
            /* Attentive posture: tilt head slightly up towards user (higher raw = tilt up) */
            float attentive_nod = sinf(t * 2.5f) * 6.0f;
            target_pitch = PITCH_CENTER + 25 + (int)attentive_nod;
            target_yaw = YAW_CENTER;

            /* Soft glowing blue LEDs indicating active listening */
            float pulse = 0.6f + 0.4f * sinf(t * 3.5f);
            stackchan_set_leds_rgb(0, (uint8_t)(25 * pulse), (uint8_t)(90 * pulse));
            break;
        }

        case MUSE_MODE_THINKING: {
            if (low_battery) {
                stackchan_set_leds_rgb(0, 0, 0);
                break;
            }
            /* Curious tilted posture while reasoning / thinking */
            float tilt = sinf(t * 2.8f) * 25.0f;
            float nod = cosf(t * 2.8f) * 12.0f;
            target_yaw = YAW_CENTER + (int)tilt;
            target_pitch = PITCH_CENTER + 20 + (int)nod;

            /* Soft purple / magenta shimmer */
            float pulse = 0.5f + 0.5f * sinf(t * 4.0f);
            stackchan_set_leds_rgb((uint8_t)(70 * pulse), (uint8_t)(15 * pulse), (uint8_t)(75 * pulse));
            break;
        }

        case MUSE_MODE_SPEAKING: {
            if (low_battery) {
                stackchan_set_leds_rgb(0, 0, 0);
                break;
            }
            /* Expressive conversational micro-movements synced with voice level */
            float nod = sinf(t * 7.5f) * (10.0f + 22.0f * level);
            float tilt = sinf(t * 3.2f) * (12.0f + 28.0f * level);
            target_pitch = PITCH_CENTER + 10 + (int)nod;
            target_yaw = YAW_CENTER + (int)tilt;

            /* Cheerful friendly turquoise LEDs reacting to speech level */
            uint8_t brightness = (uint8_t)(35 + 75.0f * level);
            stackchan_set_leds_rgb(0, brightness, (uint8_t)(brightness * 0.75f));
            break;
        }

        default:
            target_yaw = YAW_CENTER;
            target_pitch = PITCH_CENTER;
            stackchan_set_leds_rgb(0, 0, 0);
            break;
        }

        /* Apply safety clamps (including runtime pitch stall limits) */
        target_yaw = clamp_int(target_yaw, YAW_MIN, YAW_MAX);
        target_pitch = clamp_int(target_pitch, s_pitch_stall.runtime_min, s_pitch_stall.runtime_max);

        /* Update servo positions smoothly only when torque is active and not low battery */
        if (torque_active && !low_battery && (tick % 2 == 0)) {
            scs_write_pos(SERVO_ID_YAW, (uint16_t)target_yaw, 35, 0);
            if (!pitch_check_stall(target_pitch)) {
                scs_write_pos(SERVO_ID_PITCH, (uint16_t)target_pitch, 35, 0);
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * Muse Board Interface Implementation
 * ------------------------------------------------------------------------- */

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c init");

    /* Initialize AXP2101 PMU first for power sensing and power key */
    esp_err_t err = muse_pmu_init(bsp_i2c_get_handle(), true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PMU unavailable (%s): no talk button or battery status", esp_err_to_name(err));
    } else {
        s_pmu = true;
        (void)muse_pmu_set_key_shutdown(true);
    }

    /* Initialize PY32L020 Base IO Expander & WS2812C LEDs (with boot retry) */
    py32_init(bsp_i2c_get_handle());

    /* Initialize Servos UART (1 Mbps, GPIO 6 TX / GPIO 7 RX) */
    scs_uart_init();

    /* Spawn background motion & LED task */
    BaseType_t res = xTaskCreateWithCaps(stackchan_motion_task, "stk_act", 4096, NULL, 2, &s_motion_task, MUSE_BIG_CAPS);
    if (res != pdPASS) {
        res = xTaskCreate(stackchan_motion_task, "stk_act", 4096, NULL, 2, &s_motion_task);
        if (res != pdPASS) {
            ESP_LOGW(TAG, "Failed to create Stack-Chan motion task");
        }
    }

    return ESP_OK;
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BSP_LCD_H_RES * CONFIG_BSP_LCD_DRAW_BUF_HEIGHT,
        .double_buffer = true,
        .flags = { .buff_dma = true, .buff_spiram = false },
    };
    cfg.lvgl_port_cfg.task_affinity = MUSE_UI_CORE;
    cfg.lvgl_port_cfg.task_priority = MUSE_UI_PRIORITY;
    cfg.lvgl_port_cfg.task_stack = 10240;
    lv_display_t *disp = bsp_display_start_with_config(&cfg);
    if (!disp) {
        return NULL;
    }
    *touch = bsp_display_get_input_dev();
    return *touch ? disp : NULL;
}

static bool display_lock(int timeout_ms)
{
    return bsp_display_lock(timeout_ms < 0 ? 0 : (uint32_t)timeout_ms);
}

static void set_brightness(int pct)
{
    bsp_display_brightness_set(pct);
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    const i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din = BSP_I2S_DSIN,
        },
    };
    ESP_RETURN_ON_ERROR(bsp_audio_init(&cfg), TAG, "duplex audio init");
    *spk = s_spk = bsp_audio_codec_speaker_init();
    *mic = s_mic = bsp_audio_codec_microphone_init();
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    db = (db / 3) * 3;
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

static unsigned poll_buttons(void)
{
    static unsigned tick;
    if (!s_pmu || tick++ % PMU_KEY_EVERY) {
        return 0;
    }
    unsigned key = muse_pmu_poll_key();
    bool press = key & MUSE_PMU_KEY_PRESS, release = key & MUSE_PMU_KEY_RELEASE;
    if (press != release) {
        (void)muse_pmu_set_key_shutdown(release);
    }
    return (press ? MUSE_BTN_TALK_PRESS : 0) | (release ? MUSE_BTN_TALK_RELEASE : 0);
}

static esp_err_t read_power(muse_power_t *out)
{
    return s_pmu ? muse_pmu_read_power(out) : ESP_ERR_INVALID_STATE;
}

static esp_err_t power_off_now(void)
{
    ESP_RETURN_ON_ERROR(bsp_display_backlight_off(), TAG, "backlight off");
    bsp_display_lock(0);
    esp_err_t err = lvgl_port_stop();
    bsp_display_unlock();
    ESP_RETURN_ON_ERROR(err, TAG, "display stop");
    if (s_spk) {
        esp_codec_dev_close(s_spk);
    }
    if (s_mic) {
        esp_codec_dev_close(s_mic);
    }
    scs_set_torque(SERVO_ID_YAW, false);
    scs_set_torque(SERVO_ID_PITCH, false);
    stackchan_set_leds_rgb(0, 0, 0);
    return muse_pmu_power_off();
}

static esp_err_t power_off(void)
{
    ESP_RETURN_ON_FALSE(s_pmu, ESP_ERR_INVALID_STATE, TAG, "no PMU");
    /* The motion task stops between writes first, so power_off's own servo
     * and LED writes are the last ones. */
    if (s_motion_task) {
        s_motion_stop = true;
        for (int waited = 0; !s_motion_stopped && waited < MOTION_STOP_WAIT_MS; waited += 10) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    esp_err_t err = power_off_now();
    /* Only reached if it didn't power off: the motion task carries on. */
    s_motion_stop = false;
    if (s_motion_task) {
        xTaskNotifyGive(s_motion_task);
    }
    return err;
}

/* SAFE mode (muse_board_t.safe_display_off): the backlight off on the AXP2101. */
static void safe_display_off(void)
{
    if (bsp_i2c_init() == ESP_OK) {
        bsp_display_backlight_off();   /* the AXP2101's backlight LDO off (the BSP opens the PMU itself) */
    }
}

static const muse_board_t s_board = {
    .name = "M5Stack Stack-Chan",
    .width = BSP_LCD_H_RES,
    .height = BSP_LCD_V_RES,
    .round = false,
    .touch = true,
    .diagonal_in = 2.0f,
    .talk_button = "power",
    .talk_hint = { LV_ALIGN_TOP_LEFT, 8, 8 },
    .touch_talk = true,
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = bsp_display_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .audio_init = audio_init,
    .mic_slot = -1,
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .read_power = read_power,
    .charged = MUSE_CHARGED_DONE,   /* the AXP2101's charge-done state */
    .power_off = power_off,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
