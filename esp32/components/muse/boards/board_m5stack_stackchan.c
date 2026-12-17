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
 * - 12x WS2812C RGB LEDs (two rows of 6) driven by the base PY32L020 MCU at I2C address 0x6F, powered from the
 *   CoreS3's 5 V bus (body_power_on()).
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
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "muse_board.h"
#include "muse_audio.h"
#include "muse_battery_policy.h"   /* MUSE_BATTERY_SHUTDOWN_HYSTERESIS_PCT: the low-battery cut's own check */
#include "muse_link.h"   /* MUSE_LINK_PRESS_SETTLE_MS, pairing's settle time (KEY_FRESH_MS) */
#include "muse_mem.h"
#include "muse_mic_ring.h"   /* muse_mic_ring_on(): the mic capturing for a talk press, from the press */
#include "muse_pmu.h"
#include "muse_state.h"
#include "stackchan_commands.h"
#include "stackchan_moves.h"

#define TAG "stackchan"

#define PMU_KEY_EVERY 2         /* poll the PMU over I2C every 20 ms */
/* A press is reported within this long of its start (muse_board_t.poll_buttons): pairing's settle time, which
 * takes a press as having begun no earlier than that long before it handles it, later in the same poll. A press
 * is reported only while, with its read, its clear and the hold-off update all done, no longer than this has
 * passed since the last complete read began; an edge read later may be older, and counts for no press. */
#define KEY_FRESH_MS MUSE_LINK_PRESS_SETTLE_MS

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

/* Idle settles in the center for this many motion loops (40 ms each, ~1.4 s) before it lets go of torque */
#define IDLE_SETTLE_LOOPS      35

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
/* Low-battery shutdown by the AXP2101's gauge: strictly below this, on
 * battery, for MUSE_BATTERY_SHUTDOWN_READINGS good readings in a row. */
#define BATTERY_OFF_BELOW_PCT  5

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
/* A power-off asks the motion task to stop with one word, s_motion_req: 0
 * for none, else that request's own generation (s_motion_gen, never 0). The
 * task acknowledges the exact word it loaded as it parks (s_motion_ack) and
 * stays parked while the word isn't 0: the servo bus and the base's LEDs then
 * have one writer, the power-off. The acknowledgement is the task's, between
 * its writes; it says nothing of where the servos physically are. */
static atomic_uint s_motion_req, s_motion_ack;
/* The request word whose power-off released torque and turned the LEDs off:
 * the motion task takes those as off only for the word it parked on, the LEDs
 * only if their black went (s_motion_release_lit: it didn't). */
static atomic_uint s_motion_released;
static atomic_bool s_motion_release_lit;
static unsigned s_motion_gen;   /* the power-offs' (input task) */
/* The power key's reads (input task). s_keys_stale: the PMU's key latch
 * holds edges of unknown age until stale_keys_drain() empties it
 * (muse_board_t.keys_stale, a failed read or one too long after the last).
 * s_key_read_us: when the last complete read (read, and cleared) began;
 * 0: none yet. s_stale_release_sent: a release reported since it went
 * stale. */
static bool s_keys_stale, s_stale_release_sent;
static int64_t s_key_read_us;
/* The PMU's hold-to-off follows the power key (key_hold_sync()):
 * s_hold_wanted, off while PWR is down (a talk can outlast it) and on while
 * it's up; s_hold_applied, what the PMU last took: 1 on, 0 off, -1 not known
 * (a write that failed, or none yet). */
static bool s_hold_wanted = true;
static int s_hold_applied = -1;
static pitch_stall_t s_pitch_stall = {
    .runtime_min = PITCH_MIN,
    .runtime_max = PITCH_MAX,
};
/* Muse's head moves and light (stackchan_commands.h): planned under
 * s_muse_lock by the calls, followed by the motion task, which stays the
 * servos' and LEDs' only writer. Under the lock too: s_muse_low, the task's
 * last low-battery verdict, which refuses the calls, and s_muse_shown_logged,
 * this colour's "shown" went to the log. The task's own: s_muse_lit, the LEDs
 * may show Muse's colour; s_leds_black_unsent, a black they should show didn't
 * go; s_muse_pose_tries and s_muse_fresh, a move waiting for the servos to say
 * where the head is. */
static portMUX_TYPE s_muse_lock = portMUX_INITIALIZER_UNLOCKED;
static sc_head_plan_t s_muse_head = {
    .win = { .yaw = { YAW_MIN, YAW_CENTER, YAW_MAX }, .pitch = { PITCH_MIN, PITCH_CENTER, PITCH_MAX } },
};
static sc_light_t s_muse_light;
static bool s_muse_low, s_muse_shown_logged;
static bool s_muse_lit, s_leds_black_unsent;
static int s_muse_pose_tries;
static bool s_muse_fresh;
static atomic_uint s_muse_gen;   /* under s_muse_lock: one more every cancel, so a frame from before one is dropped */
static bool s_body_5v;      /* the body's 5 V came on at boot (body_power_on()): the LEDs can light */
static bool s_body_fault;   /* the body's power couldn't be confirmed at boot: servos and LEDs off this boot */
#define MUSE_POSE_TRIES        5   /* then a move starts from the last goals */
#define MUSE_LOW_BATTERY       "the battery is low: the servos and the LEDs stay off to save it"
#define MUSE_LISTENING         "Stack-Chan is listening: the head stays still until the talk ends"
/* Muse's colours at most this bright (of 255), as M5Stack's own firmware keeps the LEDs (two strips of 6 on the
 * head, driven by the base's PY32). */
#define MUSE_LIGHT_MAX         168
static void muse_cancel(void);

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

/* Check pitch servo feedback for mechanical stall toward goal; true if stalled, with *hold then where (for the
 * caller to hold it). */
static bool pitch_stall_found(int goal, int *hold)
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

    int target_delta = goal - current_pos;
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

    /* The newest stall wins: the limit on its side moves to where it holds, and a limit on the other side
     * that this contradicts goes back to the fixed window's. The two never cross, so they can't clamp a held
     * goal back and forth. */
    if (dir > 0 && current_pos < s_pitch_stall.runtime_max) {
        s_pitch_stall.runtime_max = current_pos;
        if (s_pitch_stall.runtime_min > current_pos) {
            s_pitch_stall.runtime_min = PITCH_MIN;
        }
    } else if (dir < 0 && current_pos > s_pitch_stall.runtime_min) {
        s_pitch_stall.runtime_min = current_pos;
        if (s_pitch_stall.runtime_max < current_pos) {
            s_pitch_stall.runtime_max = PITCH_MAX;
        }
    }
    pitch_stall_reset();
    *hold = current_pos;
    ESP_LOGW(TAG, "Pitch stall detected at raw=%d (dir=%d, cur=%d, load=%d); clamped to [%d, %d]",
             current_pos, dir, current_abs, load_abs,
             s_pitch_stall.runtime_min, s_pitch_stall.runtime_max);
    return true;
}

/* Check pitch servo feedback for mechanical stall; returns true if stalled and held in place, with *goal then
 * the position it holds. */
static bool pitch_check_stall(int *goal)
{
    int hold;
    if (!pitch_stall_found(*goal, &hold)) {
        return false;
    }
    scs_write_pos(SERVO_ID_PITCH, (uint16_t)hold, 20, 0);
    *goal = hold;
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

static esp_err_t stackchan_set_leds_rgb(uint8_t r, uint8_t g, uint8_t b);

/* -------------------------------------------------------------------------
 * The body's 5 V
 * ------------------------------------------------------------------------- */

/* The body's LEDs run on the CoreS3's 5 V bus: its SY7088 boost (BUS_5V, enabled by the AW9523's P1_7) switched
 * onto the M-Bus 5 V (P0_1). M5Stack's StackChan docs: "the BUS side also requires BOOST_EN and BUS_OUT_EN to provide
 * 5 V" for the light bar, and M5Stack's own firmwares turn both on. The BSP's AW9523 driver resets the expander on
 * its first use, every output low, and only raises the pins of the features asked of it, so both stay off unless
 * turned on here. The sequence is M5Stack's (esphome-yaml examples/kit/stackchan-bsp.factory.yaml, bus_power_on):
 * the boost first, then eight short pulses of the switch that precharge the body's capacitance, then the switch on
 * for good. The bus is a capacitive load, and a converter's under-voltage meanwhile would latch the AXP2101 off until
 * the power key: its DCDC under-voltage power-off (REG 23H bits 4:0) is held off for the switch-on. M5Stack's script
 * leaves it off; here it is put back on after (bits 4:0 to their power-on value, whatever an interrupted earlier
 * switch-on or another firmware left, which goes back first). The hold-off, the restore, the boost and the switch's
 * close and open are read back from the chips; the pulses go by their writes' status. M5Stack's pulses are I2C writes
 * at 100 kHz, each on about 0.3 ms plus its delay; these are at 400 kHz, so BODY_PULSE_BASE_US adds about the
 * difference. */
#define BODY_BOOST_EN          IO_EXPANDER_PIN_NUM_15   /* AW9523 P1_7: the SY7088 boost (BUS_5V) */
#define BODY_BUS_OUT_EN        IO_EXPANDER_PIN_NUM_1    /* AW9523 P0_1: BUS_5V onto the M-Bus 5 V, the body's */
#define BODY_PULSE_BASE_US     160
#define BODY_PULSE_TIMEOUT_MS  10     /* a pulse's write: a stuck one ends the precharge, not after the driver's 1 s */
#define BODY_RECOVER_US        1000000   /* a failed roll-back or restore, asked again this long (plus timeouts) */
#define BODY_RECOVER_MS        50        /* ... this far apart: a short I2C outage passes */
#define AW9523_I2C_ADDR        0x58
#define AW9523_REG_OUTPUT_P0   0x02   /* P1's at 0x03 */
#define AXP2101_I2C_ADDR       0x34
#define AXP2101_REG_DC_OVP_UVP 0x23
#define AXP2101_DC_UVP_OFF     0x1F   /* bits 4:0: power off on a DCDC1-5 under-voltage (all set at power-on) */

static i2c_master_dev_handle_t body_dev(uint8_t addr)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 400000,
    };
    i2c_master_dev_handle_t dev = NULL;
    return i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &dev) == ESP_OK ? dev : NULL;
}

static esp_err_t body_reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(dev, &reg, 1, val, 1, 50);
}

/* REG 23H, three reads at most: whether one came back. */
static bool axp2101_uvp_read(i2c_master_dev_handle_t pmu, uint8_t *val)
{
    for (int i = 0; i < 3; i++) {
        if (body_reg_read(pmu, AXP2101_REG_DC_OVP_UVP, val) == ESP_OK) {
            return true;
        }
    }
    return false;
}

/* Sets REG 23H to val, up to three tries, each read back: whether it holds val (a write that reports a failure may
 * still have landed, so the read decides). */
static bool axp2101_uvp_set(i2c_master_dev_handle_t pmu, uint8_t val)
{
    for (int i = 0; i < 3; i++) {
        uint8_t buf[2] = { AXP2101_REG_DC_OVP_UVP, val }, now;
        (void)i2c_master_transmit(pmu, buf, sizeof(buf), 50);
        if (body_reg_read(pmu, AXP2101_REG_DC_OVP_UVP, &now) == ESP_OK && now == val) {
            return true;
        }
    }
    return false;
}

/* Writes pin's level to the chip through the BSP driver's own register writer, from its copy of the outputs: it
 * always writes (esp_io_expander_set_level() skips a write its copy says is done, and a write that landed but
 * reported a failure leaves that copy wrong), and the driver updates its copy when the write succeeds. Every write
 * but the switch's own closing one opens the switch, whatever the copy says, so a stale copy can't close it. */
static esp_err_t body_pin_write(esp_io_expander_handle_t io, uint32_t pin, bool level)
{
    uint32_t out;
    esp_err_t err = io->read_output_reg(io, &out);
    if (err == ESP_OK) {
        out = level ? (out | pin) : (out & ~pin);
        if (pin != BODY_BUS_OUT_EN || !level) {
            out &= ~(uint32_t)BODY_BUS_OUT_EN;
        }
        err = io->write_output_reg(io, out);
    }
    return err;
}

/* Whether the chip's own output latch holds level for pin (a failed read is asked again, three reads at most). */
static bool body_pin_is(i2c_master_dev_handle_t aw, uint32_t pin, bool level)
{
    uint8_t reg = pin < 0x100 ? AW9523_REG_OUTPUT_P0 : AW9523_REG_OUTPUT_P0 + 1;
    uint8_t bit = (uint8_t)(pin < 0x100 ? pin : pin >> 8), latch;
    for (int i = 0; i < 3; i++) {
        if (body_reg_read(aw, reg, &latch) == ESP_OK) {
            return !!(latch & bit) == level;
        }
    }
    return false;
}

/* Sets pin to level and confirms it, up to three tries: done when the write succeeded (the driver's copy holds
 * level) and the chip's latch shows it. It never writes the other level. */
static bool body_pin_set(esp_io_expander_handle_t io, i2c_master_dev_handle_t aw, uint32_t pin, bool level)
{
    for (int i = 0; i < 3; i++) {
        if (body_pin_write(io, pin, level) == ESP_OK && body_pin_is(aw, pin, level)) {
            return true;
        }
    }
    return false;
}

/* The body's 5 V off, the bus switch and then the boost: whether that's confirmed. Confirmed once the boost's
 * write succeeded and its latch reads off (that write opened the switch too, in the driver's copy and on the chip)
 * and the switch's latch reads open. */
static bool body_off(esp_io_expander_handle_t io, i2c_master_dev_handle_t aw)
{
    (void)body_pin_set(io, aw, BODY_BUS_OUT_EN, false);
    return body_pin_set(io, aw, BODY_BOOST_EN, false) && body_pin_is(aw, BODY_BUS_OUT_EN, false);
}

/* One precharge pulse of the switch, written straight to P0 on this board's own handle with a short timeout: the
 * BSP driver's copy never holds the switch closed from a pulse, and a stuck write ends the precharge at once.
 * p0 is P0 as the driver's copy has it, the switch open. Whether both edges went out. */
static bool body_pulse(i2c_master_dev_handle_t aw, uint8_t p0, uint32_t on_us)
{
    uint8_t buf[2] = { AW9523_REG_OUTPUT_P0, (uint8_t)(p0 | BODY_BUS_OUT_EN) };
    bool ok = i2c_master_transmit(aw, buf, sizeof(buf), BODY_PULSE_TIMEOUT_MS) == ESP_OK;
    if (ok) {
        esp_rom_delay_us(on_us);   /* a failed edge opens again at once (it may have landed) */
    }
    buf[1] = p0;
    bool open = i2c_master_transmit(aw, buf, sizeof(buf), BODY_PULSE_TIMEOUT_MS) == ESP_OK;
    return ok && open;
}

typedef enum {
    BODY_POWER_OFF,       /* off: never switched on, or confirmed off again, with the protection on */
    BODY_POWER_ON,        /* on, with the AXP2101's protection confirmed back */
    BODY_POWER_UNKNOWN,   /* not confirmed off, or the protection not confirmed back */
} body_power_t;

/* A roll-back or restore that failed, asked again until it's confirmed or BODY_RECOVER_US is up: the protection
 * first, then the switch-off (io NULL: only the protection). Whether both are confirmed. */
static bool body_recover(esp_io_expander_handle_t io, i2c_master_dev_handle_t aw, i2c_master_dev_handle_t pmu,
                         uint8_t want, bool *off, bool *restored)
{
    int64_t until = esp_timer_get_time() + BODY_RECOVER_US;
    while ((!*off || !*restored) && esp_timer_get_time() < until) {
        vTaskDelay(pdMS_TO_TICKS(BODY_RECOVER_MS));
        *restored = *restored || axp2101_uvp_set(pmu, want);
        *off = *off || (io && body_off(io, aw));
    }
    return *off && *restored;
}

static body_power_t body_power_on_with(i2c_master_dev_handle_t pmu, i2c_master_dev_handle_t aw)
{
    uint8_t uvp = 0;
    if (!pmu || !axp2101_uvp_read(pmu, &uvp)) {
        /* Not known to be on (an interrupted earlier switch-on leaves it off): the bus isn't switched on, and
         * nothing drives the body. */
        ESP_LOGE(TAG, "the AXP2101 can't be read: its DCDC under-voltage power-off isn't known to be on");
        return BODY_POWER_UNKNOWN;
    }
    uint8_t want = (uint8_t)(uvp | AXP2101_DC_UVP_OFF);   /* what goes back: the protection on */
    bool off = true, restored = true;
    if (uvp != want) {
        /* Left off (an interrupted earlier switch-on, or another firmware): back on first, whatever comes next. */
        ESP_LOGW(TAG, "the AXP2101's DCDC under-voltage power-off was off (REG 23H 0x%02x): it goes back on", uvp);
        restored = axp2101_uvp_set(pmu, want);
        if (!restored && !body_recover(NULL, aw, pmu, want, &off, &restored)) {
            ESP_LOGE(TAG, "the AXP2101's DCDC under-voltage power-off not confirmed back (REG 23H 0x%02x)", want);
            return BODY_POWER_UNKNOWN;
        }
    }
    /* The BSP's expander, reset on its first use, only now: the protection is known on. (A failed reset doesn't
     * come back here: the BSP's error check, on in this profile, stops the firmware, as it would at the display's
     * start.) */
    esp_io_expander_handle_t io = bsp_io_expander_init();
    if (!io || !aw) {
        ESP_LOGW(TAG, "IO expander unavailable: the body's 5 V, and its LEDs, stay off");
        return BODY_POWER_OFF;
    }
    bool held = axp2101_uvp_set(pmu, (uint8_t)(want & ~AXP2101_DC_UVP_OFF)), on = false;
    uint32_t out = 0;
    if (!held) {
        /* Without the hold-off a dip as the bus switches on could power the robot off: the bus is left off. */
        ESP_LOGW(TAG, "the AXP2101's under-voltage power-off not held off: the body's 5 V, and its LEDs, stay off");
    } else if (esp_io_expander_set_dir(io, BODY_BOOST_EN | BODY_BUS_OUT_EN, IO_EXPANDER_OUTPUT) == ESP_OK &&
               body_pin_set(io, aw, BODY_BUS_OUT_EN, false) && body_pin_set(io, aw, BODY_BOOST_EN, true) &&
               io->read_output_reg(io, &out) == ESP_OK) {
        /* The switch open and the boost on, both read back: it settles, the pulses precharge the body, and the
         * switch closes only while the boost still reads on (never written low here, so never restarted). */
        vTaskDelay(pdMS_TO_TICKS(50));
        on = true;
        for (int pulse = 0; pulse < 8 && on; pulse++) {
            on = body_pulse(aw, (uint8_t)(out & 0xFF), BODY_PULSE_BASE_US + (uint32_t)pulse * 16);
            if (on) {
                esp_rom_delay_us(1000);
            }
        }
        on = on && body_pin_is(aw, BODY_BOOST_EN, true) && body_pin_set(io, aw, BODY_BUS_OUT_EN, true);
    }
    if (held && !on) {
        off = body_off(io, aw);
    }
    vTaskDelay(pdMS_TO_TICKS(100));   /* the bus settles before the protection comes back */
    restored = axp2101_uvp_set(pmu, want);
    if (on && !restored) {
        /* The body counts as on only with the protection confirmed back: off again. */
        off = body_off(io, aw);
        on = false;
    }
    (void)body_recover(io, aw, pmu, want, &off, &restored);
    if (!off) {
        ESP_LOGE(TAG, "the body's 5 V switch-off not confirmed");
    }
    if (!restored) {
        ESP_LOGE(TAG, "the AXP2101's DCDC under-voltage power-off not confirmed back (REG 23H 0x%02x)", want);
    }
    if (on) {
        ESP_LOGI(TAG, "the body's 5 V on (boost and bus switch read back on; REG 23H back to 0x%02x)", want);
        return BODY_POWER_ON;
    }
    if (held && off) {
        ESP_LOGW(TAG, "the body's 5 V not switched on: the LEDs stay off");
    }
    return off && restored ? BODY_POWER_OFF : BODY_POWER_UNKNOWN;
}

static body_power_t body_power_on(void)
{
    i2c_master_dev_handle_t pmu = body_dev(AXP2101_I2C_ADDR), aw = body_dev(AW9523_I2C_ADDR);
    body_power_t state = body_power_on_with(pmu, aw);
    if (pmu) {
        i2c_master_bus_rm_device(pmu);
    }
    if (aw) {
        i2c_master_bus_rm_device(aw);
    }
    return state;
}

/* The body's 5 V off again, the protection already back (no body answered): whether that's confirmed, asked again
 * for BODY_RECOVER_US. Without a handle for the latches, the driver is still told both pins off, unconfirmed. */
static bool body_power_off(void)
{
    esp_io_expander_handle_t io = bsp_io_expander_init();
    i2c_master_dev_handle_t aw = body_dev(AW9523_I2C_ADDR);
    bool off = false;
    if (!aw) {
        (void)body_pin_write(io, BODY_BUS_OUT_EN, false);
        (void)body_pin_write(io, BODY_BOOST_EN, false);
    } else {
        int64_t until = esp_timer_get_time() + BODY_RECOVER_US;
        while (!(off = body_off(io, aw)) && esp_timer_get_time() < until) {
            vTaskDelay(pdMS_TO_TICKS(BODY_RECOVER_MS));
        }
        i2c_master_bus_rm_device(aw);
    }
    return off;
}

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
    (void)stackchan_set_leds_rgb(0, 0, 0);

    ESP_LOGI(TAG, "PY32 base IO expander initialized (ver=0x%02X, servo power on, 12 LEDs ready)", version);
}

static esp_err_t stackchan_set_leds_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_py32_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Convert RGB888 to RGB565 */
    uint16_t c565 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
    uint8_t ram[PY32_LED_COUNT * 2];
    for (int i = 0; i < PY32_LED_COUNT; i++) {
        ram[i * 2] = (uint8_t)(c565 & 0xFF);
        ram[i * 2 + 1] = (uint8_t)((c565 >> 8) & 0xFF);
    }
    esp_err_t err = py32_write_reg(PY32_REG_LED_RAM_START, ram, sizeof(ram));
    /* Trigger refresh: bit 6 of REG_LED_CFG */
    return err != ESP_OK ? err : py32_write_reg8(PY32_REG_LED_CFG, (PY32_LED_COUNT & 0x3F) | (1 << 6));
}

/* Between the motion task's writes: parked while a power-off holds the servo
 * bus and the LEDs (s_motion_req). It acknowledges each request word it loads
 * and goes on only once the word is 0. Returns the last word it parked on;
 * 0: it didn't park. */
static unsigned motion_park(void)
{
    unsigned req = atomic_load(&s_motion_req), parked = 0;
    while (req) {
        parked = req;
        muse_cancel();   /* Muse's moves and light end with a power-off, before it may write */
        atomic_store(&s_motion_ack, req);   /* this word, the one it parks on */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* the power-off writes now; it wakes us if it fails */
        req = atomic_load(&s_motion_req);
    }
    return parked;
}

/* -------------------------------------------------------------------------
 * Muse's head moves and light (stackchan_commands.h)
 * ------------------------------------------------------------------------- */

/* Under s_muse_lock: ends the plans (the light too, if light), true if one was on. */
static bool muse_cancel_locked(bool light)
{
    atomic_fetch_add(&s_muse_gen, 1);
    bool on = sc_head_busy(&s_muse_head) || (light && s_muse_light.on);
    sc_head_cancel(&s_muse_head);
    if (light) {
        sc_light_cancel(&s_muse_light);
    }
    return on;
}

static void muse_log_cancel(bool on, bool light, const char *why)
{
    if (on) {
        ESP_LOGI(TAG, "Muse's moves%s ended: %s", light ? " and colour" : "", why);
    }
}

/* Ends Muse's moves and light at once (a power-off). The light's end comes
 * out of the next muse_light(). */
static void muse_cancel(void)
{
    taskENTER_CRITICAL(&s_muse_lock);
    bool on = muse_cancel_locked(true);
    taskEXIT_CRITICAL(&s_muse_lock);
    s_muse_pose_tries = 0;   /* the next move asks the servos from its first try */
    muse_log_cancel(on, true, "a power-off");
}

static bool muse_head_still(muse_mode_t mode);

/* Ends Muse's head moves if it listens (muse_head_still), decided under the plans' lock with the state as it is
 * now, as the commands are taken: a talk that ended meanwhile leaves a move taken after it. True if it listens. */
static bool muse_cancel_if_still(void)
{
    taskENTER_CRITICAL(&s_muse_lock);
    bool still = muse_head_still(muse_state_mode(NULL));
    bool on = still && muse_cancel_locked(false);
    taskEXIT_CRITICAL(&s_muse_lock);
    muse_log_cancel(on, false, "listening");
    return still;
}

/* Muse's pose for now, while a plan has the head (sc_head_step): from the
 * last goals while torque holds them, else (torque off when the move came,
 * even if the mode has taken torque since) from where both servos say they
 * are (the head may have been moved by hand meanwhile), asked again next
 * loop while one doesn't answer, MUSE_POSE_TRIES loops at most. A move queued
 * after that question waits for the next loop's. */
static bool muse_head(int64_t now, bool torque, int last_yaw, int last_pitch, int auto_yaw, int auto_pitch,
                      int *yaw, int *pitch, unsigned *gen)
{
    static unsigned tries_gen;   /* the plans the pose tries are for: a cancel since starts them again */
    taskENTER_CRITICAL(&s_muse_lock);
    bool needs = sc_head_needs_pose(&s_muse_head);
    unsigned g = atomic_load(&s_muse_gen);
    taskEXIT_CRITICAL(&s_muse_lock);
    if (g != tries_gen) {
        tries_gen = g;
        s_muse_pose_tries = 0;
        s_muse_fresh = false;
    }
    if (!needs) {
        s_muse_pose_tries = 0;
        s_muse_fresh = false;
    } else if (!torque) {
        s_muse_fresh = true;   /* until it starts, even if the mode takes torque meanwhile */
    }
    int head_yaw = last_yaw, head_pitch = last_pitch;
    bool yaw_read = false, pitch_read = false;   /* which came from the servos' feedback */
    if (needs && s_muse_fresh) {
        int pos, load, current;
        if (scs_read_feedback(SERVO_ID_YAW, &pos, &load, &current)) {
            head_yaw = pos;
            yaw_read = true;
        }
        if (scs_read_feedback(SERVO_ID_PITCH, &pos, &load, &current)) {
            head_pitch = pos;
            pitch_read = true;
        }
        bool answered = yaw_read && pitch_read;
        if (!answered && ++s_muse_pose_tries < MUSE_POSE_TRIES) {
            return false;
        }
        if (!answered) {
            ESP_LOGW(TAG, "Muse's move: the %s servo didn't say where it is; its last goal instead",
                     !yaw_read && !pitch_read ? "yaw and pitch" : !yaw_read ? "yaw" : "pitch");
        }
    }
    s_muse_pose_tries = 0;
    taskENTER_CRITICAL(&s_muse_lock);
    if (atomic_load(&s_muse_gen) != g) {
        /* Cancelled during the servos' reads (a wake, say): the reads were for the old plans; the new ones start
         * next loop, from their own reads. */
        taskEXIT_CRITICAL(&s_muse_lock);
        return false;
    }
    bool on = false;
    unsigned starts = s_muse_head.starts;
    if (needs || torque || !sc_head_needs_pose(&s_muse_head)) {
        on = sc_head_step(&s_muse_head, now, head_yaw, head_pitch, auto_yaw, auto_pitch, yaw, pitch);
    }
    *gen = atomic_load(&s_muse_gen);   /* this frame's plans: a cancel after it drops the frame */
    bool started = s_muse_head.starts != starts;
    int kind = (int)s_muse_head.cur.kind, from_yaw = s_muse_head.from_yaw, from_pitch = s_muse_head.from_pitch;
    taskEXIT_CRITICAL(&s_muse_lock);
    if (started) {
        ESP_LOGI(TAG, "Muse's move %d starts from yaw %d (%s), pitch %d (%s)", kind, from_yaw,
                 yaw_read ? "read" : "last goal", from_pitch, pitch_read ? "read" : "last goal");
    }
    static bool had;
    if (had && !on) {
        ESP_LOGI(TAG, "Muse's moves done, blended back: last goals yaw %d, pitch %d", last_yaw, last_pitch);
    }
    had = on;
    return on;
}

/* Something else turned the LEDs off: Muse's colour, if it's on, goes back up at the next muse_light(). */
static void muse_light_redraw(void)
{
    taskENTER_CRITICAL(&s_muse_lock);
    sc_light_redraw(&s_muse_light);
    taskEXIT_CRITICAL(&s_muse_lock);
}

/* The LEDs dark: true once the write went; until then s_leds_black_unsent. A Muse colour still on shows again
 * at its next muse_light(). */
static bool leds_black(void)
{
    bool ok = stackchan_set_leds_rgb(0, 0, 0) == ESP_OK;
    s_leds_black_unsent = !ok;
    if (ok && s_muse_lit) {
        s_muse_lit = false;
        muse_light_redraw();
    }
    return ok;
}

/* A pattern's colour (or its black): once it goes, the LEDs show neither Muse's colour nor a pending black. */
static void leds_pattern(uint8_t r, uint8_t g, uint8_t b)
{
    if (stackchan_set_leds_rgb(r, g, b) == ESP_OK) {
        s_muse_lit = false;
        s_leds_black_unsent = false;
    }
}

/* Muse's colour for this loop, written once each time it's set (or redrawn), again next loop while the write
 * fails. Once it's off (ended or cancelled), LEDs still showing it go dark, written again each loop until the
 * write goes, unless the patterns draw their own this loop (others_draw). SC_LIGHT_SHOW and SC_LIGHT_HOLD: the
 * patterns leave the LEDs alone. */
static sc_light_step_t muse_light(int64_t now, bool others_draw)
{
    uint8_t rgb[3];
    taskENTER_CRITICAL(&s_muse_lock);
    sc_light_step_t step = sc_light_step(&s_muse_light, now, rgb);
    taskEXIT_CRITICAL(&s_muse_lock);
    static bool failed_logged;
    if (step == SC_LIGHT_SHOW) {
        s_muse_lit = true;   /* some of it may show, whatever the write says */
        esp_err_t err = stackchan_set_leds_rgb(rgb[0], rgb[1], rgb[2]);
        if (err != ESP_OK) {
            muse_light_redraw();   /* again next loop */
            if (!failed_logged) {
                ESP_LOGW(TAG, "Muse's colour: the LED write failed (%s); trying again", esp_err_to_name(err));
                failed_logged = true;
            }
        } else {
            s_leds_black_unsent = false;
            failed_logged = false;
            taskENTER_CRITICAL(&s_muse_lock);
            bool first = !s_muse_shown_logged;
            s_muse_shown_logged = true;
            taskEXIT_CRITICAL(&s_muse_lock);
            if (first) {
                ESP_LOGI(TAG, "Muse's colour shown: %u,%u,%u", rgb[0], rgb[1], rgb[2]);
            }
        }
    } else if (step != SC_LIGHT_HOLD && s_muse_lit && !others_draw) {
        (void)leds_black();   /* the patterns' own write clears it when they draw */
    }
    if (step == SC_LIGHT_END) {
        ESP_LOGI(TAG, "Muse's colour ended");
    }
    return step;
}

/* The screen dark: Muse's colour never shows, and LEDs that may still show a colour (Muse's, or a black that
 * didn't go) go dark, written again each loop until the write goes. A colour that's still on shows again once
 * the screen is back. */
static void muse_light_dark(void)
{
    if (s_muse_lit || s_leds_black_unsent) {
        (void)leds_black();
    }
}

/* The head stays still while Stack-Chan listens: from a talk press (the mic ring is on while the mic captures for
 * it, from the press, before the mode turns to listening) to its end, and while the mode is listening. */
static bool muse_head_still(muse_mode_t mode)
{
    return mode == MUSE_MODE_LISTENING || muse_mic_ring_on();
}

/* The screen dark, off, a power-off asked or listening since this loop looked, or the frame's plans cancelled
 * since (gen): the frame doesn't go. A stop it sees ends the frame's plans there and then (the head's for a talk,
 * both for the rest), under the lock and only if they're still the frame's, so a stop that is over by the next loop
 * doesn't leave them to resume. */
static bool muse_stale(unsigned gen)
{
    taskENTER_CRITICAL(&s_muse_lock);
    muse_mode_t mode = muse_state_mode(NULL);
    bool dark = muse_state_asleep() || mode == MUSE_MODE_OFF || atomic_load(&s_motion_req);
    bool still = muse_head_still(mode), moved = atomic_load(&s_muse_gen) != gen, ended = false;
    if (!moved && (dark || still)) {
        ended = muse_cancel_locked(dark);
    }
    taskEXIT_CRITICAL(&s_muse_lock);
    muse_log_cancel(ended, dark, dark ? "the screen went dark" : "listening");
    return dark || still || moved;
}

/* Why Muse can't move the head (head) or light the LEDs now; NULL: it can.
 * The battery's verdict and a power-off are checked again with the plan's
 * lock as it's queued. */
static const char *muse_refusal(bool head)
{
    if (s_body_fault) {
        return "the body's power couldn't be confirmed at start-up: head and light commands are off until the next boot";
    }
    if (!s_py32_dev) {
        return "no Stack-Chan base answered at start-up: the CoreS3 runs on its own";
    }
    if (!s_motion_task) {
        return "Stack-Chan's motion task didn't start: head and light commands are off this boot";
    }
    if (head && !s_servos_ready) {
        return "the servos are off this boot";
    }
    if (!head && !s_body_5v) {
        return "the LEDs have no power: the body's 5 V didn't come on at start-up";
    }
    muse_mode_t mode = muse_state_mode(NULL);
    if (atomic_load(&s_motion_req) || mode == MUSE_MODE_OFF) {
        return "Stack-Chan is powering off";
    }
    taskENTER_CRITICAL(&s_muse_lock);
    bool low = s_muse_low;
    taskEXIT_CRITICAL(&s_muse_lock);
    if (low) {
        return MUSE_LOW_BATTERY;
    }
    if (head && muse_head_still(mode)) {
        return MUSE_LISTENING;
    }
    return NULL;
}

/* A dark screen wakes for Muse's command, as for a touch. What was planned before it went dark ends first (the motion
 * task may not have seen it dark yet), so no frame of it plays once the screen is awake. */
static void muse_wake(void)
{
    if (!muse_state_asleep()) {
        return;
    }
    taskENTER_CRITICAL(&s_muse_lock);
    bool ended = muse_cancel_locked(true);
    taskEXIT_CRITICAL(&s_muse_lock);
    muse_log_cancel(ended, true, "the screen was dark");
    muse_state_set_asleep(false);
}

esp_err_t stackchan_move(stackchan_move_kind_t kind, int yaw_deg, int pitch_deg, int move_ms, int hold_ms, int count,
                         stackchan_move_result_t *out, const char **why)
{
    static const sc_move_kind_t kinds[] = {
        [STACKCHAN_LOOK] = SC_MOVE_LOOK, [STACKCHAN_NOD] = SC_MOVE_NOD,
        [STACKCHAN_SHAKE] = SC_MOVE_SHAKE, [STACKCHAN_LOOK_AROUND] = SC_MOVE_LOOK_AROUND,
    };
    *why = NULL;
    if ((unsigned)kind >= sizeof(kinds) / sizeof(kinds[0])) {
        *why = "no such move";
        return ESP_ERR_INVALID_ARG;
    }
    const char *no = muse_refusal(true);
    if (no) {
        *why = no;
        return ESP_ERR_INVALID_STATE;
    }
    /* The advertised range (inside the servos' window), in whole degrees. */
    int yaw = clamp_int(yaw_deg, -STACKCHAN_YAW_LIMIT_DEG, STACKCHAN_YAW_LIMIT_DEG);
    int pitch = clamp_int(pitch_deg, -STACKCHAN_PITCH_DOWN_DEG, STACKCHAN_PITCH_UP_DEG);
    sc_move_t m = {
        .kind = kinds[kind],
        .yaw = clamp_int(YAW_CENTER + sc_deg_to_steps(yaw), YAW_MIN, YAW_MAX),
        .pitch = clamp_int(PITCH_CENTER + sc_deg_to_steps(pitch), PITCH_MIN, PITCH_MAX),
        .move_ms = clamp_int(move_ms, 1, 10000),
        .hold_ms = clamp_int(hold_ms, 0, 600000),
        .count = clamp_int(count, 1, 5),
    };
    taskENTER_CRITICAL(&s_muse_lock);
    bool full = !sc_head_has_room(&s_muse_head);
    taskEXIT_CRITICAL(&s_muse_lock);
    if (full) {
        *why = "busy: four moves are waiting already";
        return ESP_ERR_NO_MEM;
    }
    muse_wake();   /* Muse asked: the screen wakes, as for a touch */
    int starts = 0;
    taskENTER_CRITICAL(&s_muse_lock);
    muse_mode_t mode = muse_state_mode(NULL);   /* as it queues: listening or the goodbye may have begun */
    bool low = s_muse_low, off = atomic_load(&s_motion_req) != 0 || mode == MUSE_MODE_OFF;
    bool listening = muse_head_still(mode);
    bool queued = !low && !off && !listening && sc_head_push(&s_muse_head, m, esp_timer_get_time(), &starts);
    taskEXIT_CRITICAL(&s_muse_lock);
    if (low || off || listening) {
        *why = low ? MUSE_LOW_BATTERY : off ? "Stack-Chan is powering off" : MUSE_LISTENING;
        return ESP_ERR_INVALID_STATE;
    }
    if (!queued) {
        *why = "busy: four moves are waiting already";
        return ESP_ERR_NO_MEM;
    }
    if (out) {
        out->yaw_deg = yaw;
        out->pitch_deg = pitch;
        out->clamped = kind == STACKCHAN_LOOK && (yaw != yaw_deg || pitch != pitch_deg);
        out->starts_in_ms = starts;
        out->duration_ms = sc_move_duration_ms(&m);
    }
    ESP_LOGI(TAG, "Muse's move %d queued: yaw %d, pitch %d, count %d, starts in %d ms", (int)kind, m.yaw, m.pitch,
             m.count, starts);
    return ESP_OK;
}

/* A colour level scaled to MUSE_LIGHT_MAX, and a dim one no dimmer than the LEDs' RGB565 step (least). */
static int muse_light_level(int v, int least)
{
    v = clamp_int(v, 0, 255);
    int scaled = v * MUSE_LIGHT_MAX / 255;
    return v > 0 && scaled < least ? least : scaled;
}

esp_err_t stackchan_lights(int r, int g, int b, int hold_ms, const char **why)
{
    *why = NULL;
    const char *no = muse_refusal(false);
    if (no) {
        *why = no;
        return ESP_ERR_INVALID_STATE;
    }
    if (hold_ms > 0) {
        muse_wake();
    }
    /* Red and blue keep 5 bits in RGB565, green 6. */
    r = muse_light_level(r, 8);
    g = muse_light_level(g, 4);
    b = muse_light_level(b, 8);
    taskENTER_CRITICAL(&s_muse_lock);
    muse_mode_t mode = muse_state_mode(NULL);   /* as it's set: the goodbye may have begun */
    bool low = s_muse_low, off = atomic_load(&s_motion_req) != 0 || mode == MUSE_MODE_OFF;
    if (!low && !off) {
        sc_light_set(&s_muse_light, (uint8_t)r, (uint8_t)g, (uint8_t)b, hold_ms, esp_timer_get_time());
        s_muse_shown_logged = false;
    }
    taskEXIT_CRITICAL(&s_muse_lock);
    if (low || off) {
        *why = low ? MUSE_LOW_BATTERY : "Stack-Chan is powering off";
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Muse's colour %d,%d,%d asked for %d ms", r, g, b, hold_ms);
    return ESP_OK;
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
    muse_power_t power0 = muse_state_power();   /* the start-up colour on USB, or on a battery known not to be low */
    if (power0.usb || (power0.battery_pct > 20 && (power0.battery_mv <= 0 || power0.battery_mv > 3500))) {
        (void)stackchan_set_leds_rgb(0, 30, 45);
    }

    uint32_t tick = 0;
    muse_mode_t prev_mode = MUSE_MODE_BOOT;
    bool torque_active = true;
    uint32_t idle_settle_ticks = 0;
    uint32_t idle_led_ticks = 0;   /* idle's own LED dark: on time, whatever Muse's moves do to the head's settle */
    bool quiet = false;   /* asleep or off: torque and LEDs off, and nothing written */
    bool low_pct = false;   /* the last percentage's verdict (20 % or less), kept across a reading without one */
    int sent_yaw = YAW_CENTER, sent_pitch = PITCH_CENTER;   /* the goals last sent (the centring above) */

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(40)); /* 25 Hz loop */
        unsigned parked = motion_park();
        if (parked && atomic_load(&s_motion_released) == parked) {
            quiet = true;   /* the power-off released torque and turned the LEDs off, as far as its black went */
            torque_active = false;
            if (atomic_load(&s_motion_release_lit)) {
                s_leds_black_unsent = true;   /* written again by what keeps the LEDs dark */
            } else {
                s_muse_lit = false;
            }
        }   /* else nothing was written for it: the task's own state stands */
        tick++;
        int64_t now = esp_timer_get_time();

        float secs_in_mode = 0.0f;
        muse_mode_t mode = muse_state_mode(&secs_in_mode);

        /* Check battery power on every loop, asleep or not, so a low percentage read while the screen is
         * dark still keeps torque off when it wakes. */
        muse_power_t power = muse_state_power();
        bool on_battery = !power.usb;
        if (!on_battery || power.battery_pct >= 0) {
            low_pct = on_battery && power.battery_pct <= 20;
        }   /* else no percentage (the gauge off, or its control unread): the last one's verdict stands */
        bool low_battery = on_battery && (low_pct || (power.battery_mv > 0 && power.battery_mv <= 3500));
        bool unread = on_battery && power.battery_pct < 0 && power.battery_mv <= 0;   /* no reading yet */
        /* Muse moves nothing and lights nothing on a low battery: its plans end, and none queue, together. */
        taskENTER_CRITICAL(&s_muse_lock);
        s_muse_low = low_battery;
        bool low_ended = low_battery && muse_cancel_locked(true);
        taskEXIT_CRITICAL(&s_muse_lock);
        if (low_battery) {
            s_muse_pose_tries = 0;
        }
        muse_log_cancel(low_ended, true, "a low battery");

        /* Asleep (the screen dark) or powered off: torque and LEDs off once,
         * then no servo or LED writes until it wakes (but a black that didn't go). */
        if (mode == MUSE_MODE_OFF || muse_state_asleep()) {
            /* Dark ends Muse's moves and light, unless a command has woken the screen since this loop looked (it
             * wakes it before it queues). */
            taskENTER_CRITICAL(&s_muse_lock);
            bool still = muse_state_mode(NULL) == MUSE_MODE_OFF || muse_state_asleep();
            bool dark_ended = still && muse_cancel_locked(true);
            taskEXIT_CRITICAL(&s_muse_lock);
            if (still) {
                s_muse_pose_tries = 0;
            }
            muse_log_cancel(dark_ended, true, mode == MUSE_MODE_OFF ? "powering off" : "the screen is dark");
            if (!quiet) {
                scs_set_torque(SERVO_ID_YAW, false);
                scs_set_torque(SERVO_ID_PITCH, false);
                (void)leds_black();
                pitch_stall_reset();
                torque_active = false;
                quiet = true;
            }
            muse_light_dark();
            continue;
        }
        bool woke = quiet;   /* as on a mode change: the mode takes torque back */
        quiet = false;
        bool torque_was_on = torque_active;   /* a Muse move this loop starts from where the servos say, if not */
        float level = muse_state_level();
        float t = (float)(esp_timer_get_time() % 31415926) / 1000000.0f;

        /* Low battery safety guard: release servo torque and turn off LEDs to protect battery cell */
        if (low_battery && torque_active) {
            ESP_LOGW(TAG, "Battery LOW (%d%%, %d mV): releasing servo torque",
                     power.battery_pct, power.battery_mv);
            scs_set_torque(SERVO_ID_YAW, false);
            scs_set_torque(SERVO_ID_PITCH, false);
            (void)leds_black();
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
            idle_led_ticks = 0;
            prev_mode = mode;
        }

        /* Muse's colour, while it's on, takes the LEDs from the patterns below; its end gives them back (idle's
         * dark). */
        sc_light_step_t light = muse_light(now, mode != MUSE_MODE_IDLE);
        bool lit = light == SC_LIGHT_SHOW || light == SC_LIGHT_HOLD;

        int target_yaw = YAW_CENTER;
        int target_pitch = PITCH_CENTER;

        switch (mode) {
        case MUSE_MODE_BOOT: {
            target_yaw = YAW_CENTER;
            target_pitch = PITCH_CENTER;
            float pulse = 0.5f + 0.5f * sinf(t * 4.0f);
            if (low_battery || unread) {
                pulse = 0.0f;   /* dark, as in the other modes */
            }
            if (!lit) {
                leds_pattern((uint8_t)(40 * pulse), (uint8_t)(30 * pulse), (uint8_t)(5 * pulse));
            }
            break;
        }

        case MUSE_MODE_IDLE: {
            target_pitch = PITCH_CENTER;
            target_yaw = YAW_CENTER;
            if (idle_settle_ticks <= IDLE_SETTLE_LOOPS) {
                idle_settle_ticks++;   /* it stops one past the settle: no wrap */
            }

            /* Settled in center after IDLE_SETTLE_LOOPS (~1.4s): release servo torque if it's on (saves ~500mA!).
             * The head then stays still until the mode leaves idle. The LEDs go dark once on their own count, which
             * Muse's moves don't hold up. */
            if (idle_settle_ticks > IDLE_SETTLE_LOOPS && torque_active) {
                scs_set_torque(SERVO_ID_YAW, false);
                scs_set_torque(SERVO_ID_PITCH, false);
                pitch_stall_reset();
                torque_active = false;
            }
            bool led_settle = false;   /* this loop ends idle's LED settle */
            if (idle_led_ticks <= IDLE_SETTLE_LOOPS) {
                led_settle = ++idle_led_ticks > IDLE_SETTLE_LOOPS;
            }
            if (!lit && (led_settle || (s_leds_black_unsent && idle_led_ticks > IDLE_SETTLE_LOOPS))) {
                (void)leds_black(); /* LEDs off in idle saves ~80mA; again while that didn't go */
            }
            break;
        }

        case MUSE_MODE_LISTENING: {
            if (low_battery) {
                if (!lit) {
                    leds_pattern(0, 0, 0);
                }
                break;
            }
            /* No tilt or nod: the goals last sent stay (a move already under way finishes). PWR and the screen
             * are on the head, so this helps a held press stay under the finger. Muse's moves end below. */
            target_yaw = sent_yaw;
            target_pitch = sent_pitch;

            /* Soft glowing blue LEDs indicating active listening */
            float pulse = 0.6f + 0.4f * sinf(t * 3.5f);
            if (!lit) {
                leds_pattern(0, (uint8_t)(25 * pulse), (uint8_t)(90 * pulse));
            }
            break;
        }

        case MUSE_MODE_THINKING: {
            if (low_battery) {
                if (!lit) {
                    leds_pattern(0, 0, 0);
                }
                break;
            }
            /* Curious tilted posture while reasoning / thinking */
            float tilt = sinf(t * 2.8f) * 25.0f;
            float nod = cosf(t * 2.8f) * 12.0f;
            target_yaw = YAW_CENTER + (int)tilt;
            target_pitch = PITCH_CENTER + 20 + (int)nod;

            /* Soft purple / magenta shimmer */
            float pulse = 0.5f + 0.5f * sinf(t * 4.0f);
            if (!lit) {
                leds_pattern((uint8_t)(70 * pulse), (uint8_t)(15 * pulse), (uint8_t)(75 * pulse));
            }
            break;
        }

        case MUSE_MODE_SPEAKING: {
            if (low_battery) {
                if (!lit) {
                    leds_pattern(0, 0, 0);
                }
                break;
            }
            /* Expressive conversational micro-movements synced with voice level */
            float nod = sinf(t * 7.5f) * (10.0f + 22.0f * level);
            float tilt = sinf(t * 3.2f) * (12.0f + 28.0f * level);
            target_pitch = PITCH_CENTER + 10 + (int)nod;
            target_yaw = YAW_CENTER + (int)tilt;

            /* Cheerful friendly turquoise LEDs reacting to speech level */
            uint8_t brightness = (uint8_t)(35 + 75.0f * level);
            if (!lit) {
                leds_pattern(0, brightness, (uint8_t)(brightness * 0.75f));
            }
            break;
        }

        default:
            target_yaw = YAW_CENTER;
            target_pitch = PITCH_CENTER;
            if (!lit) {
                leds_pattern(0, 0, 0);
            }
            break;
        }

        /* Muse's moves take the head over the patterns' goal, which they blend back to when done. While it listens,
         * from the talk press on (looked at now, not with this loop's mode), they end and the head holds where it
         * is, the patterns' goals too. */
        int muse_yaw = 0, muse_pitch = 0;
        unsigned gen = 0;
        bool still = muse_cancel_if_still();
        if (still) {
            target_yaw = sent_yaw;
            target_pitch = sent_pitch;
        }
        bool muse = !low_battery && !still &&
                    muse_head(now, torque_was_on, sent_yaw, sent_pitch, target_yaw, target_pitch, &muse_yaw,
                              &muse_pitch, &gen);
        if (muse && muse_stale(gen)) {
            continue;   /* it came while the servos were asked where they are */
        }
        if (muse) {
            target_yaw = muse_yaw;
            target_pitch = muse_pitch;
            idle_settle_ticks = 0;   /* an idle after Muse's moves settles again, from where they left the head */
        }

        /* Apply safety clamps (including runtime pitch stall limits) */
        target_yaw = clamp_int(target_yaw, YAW_MIN, YAW_MAX);
        target_pitch = clamp_int(target_pitch, s_pitch_stall.runtime_min, s_pitch_stall.runtime_max);

        if (muse) {
            /* Muse's, every loop (its gestures are quicker): the stall check's read first (with torque on), then
             * torque if it's off and the goals, unless something came during that read. */
            int hold = 0;
            bool stalled = torque_active && pitch_stall_found(target_pitch, &hold);
            if (muse_stale(gen)) {
                continue;
            }
            if (!torque_active) {
                scs_set_torque(SERVO_ID_YAW, true);
                scs_set_torque(SERVO_ID_PITCH, true);
                pitch_stall_reset();
                torque_active = true;
            }
            scs_write_pos(SERVO_ID_YAW, (uint16_t)target_yaw, 40, 0);
            if (stalled) {
                target_pitch = hold;   /* held where it stalled */
                scs_write_pos(SERVO_ID_PITCH, (uint16_t)hold, 20, 0);
            } else {
                scs_write_pos(SERVO_ID_PITCH, (uint16_t)target_pitch, 40, 0);
            }
            sent_yaw = target_yaw;
            sent_pitch = target_pitch;
        } else if (torque_active && !low_battery && (tick % 2 == 0)) {
            /* Update servo positions smoothly only when torque is active and not low battery */
            if (!still && muse_cancel_if_still()) {
                target_yaw = sent_yaw;   /* a talk began during Muse's servo reads this loop: the head holds */
                target_pitch = sent_pitch;
            }
            scs_write_pos(SERVO_ID_YAW, (uint16_t)target_yaw, 35, 0);
            if (!pitch_check_stall(&target_pitch)) {
                scs_write_pos(SERVO_ID_PITCH, (uint16_t)target_pitch, 35, 0);
            }
            sent_yaw = target_yaw;
            sent_pitch = target_pitch;   /* what went out: the goal, or a stall's hold */
        }
    }
}

/* -------------------------------------------------------------------------
 * Muse Board Interface Implementation
 * ------------------------------------------------------------------------- */

static void key_hold_sync(void);

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c init");

    /* Initialize AXP2101 PMU first for power sensing and power key */
    esp_err_t err = muse_pmu_init(bsp_i2c_get_handle(), true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PMU unavailable (%s): no talk button or battery status", esp_err_to_name(err));
    } else {
        s_pmu = true;
        key_hold_sync();   /* the hold-to-off on (PWR up); a write that fails is tried again from the first read */
    }

    /* The body's 5 V, which its LEDs run on, then the PY32L020 IO expander that drives them (with boot retry): with no
     * body answering the bus goes off again. With the body's power not confirmed (its 5 V not confirmed off, or the
     * AXP2101's protection not confirmed on), nothing this boot drives the body: the CoreS3's screen and voice carry
     * on. */
    body_power_t body = body_power_on();
    if (body != BODY_POWER_UNKNOWN) {
        py32_init(bsp_i2c_get_handle());
        if (body == BODY_POWER_ON && !s_py32_dev && !body_power_off()) {
            ESP_LOGE(TAG, "no body answered, and the 5 V bus's switch-off wasn't confirmed");
            body = BODY_POWER_UNKNOWN;
        }
    }
    s_body_5v = body == BODY_POWER_ON;
    if (body == BODY_POWER_UNKNOWN) {
        s_body_fault = true;
        /* The servos are still told to let go (their UART puts no load on the bus): the PY32 keeps the servo power
         * an earlier boot left across a CoreS3 restart, and nothing else this boot would release their torque. */
        scs_uart_init();
        scs_set_torque(SERVO_ID_YAW, false);
        scs_set_torque(SERVO_ID_PITCH, false);
        ESP_LOGE(TAG, "the body's power couldn't be confirmed: the servos are told to let go and nothing else drives "
                      "the body this boot (the LEDs stay as they were)");
        return ESP_OK;
    }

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
    /* One write. With CONFIG_BSP_ERROR_CHECK (the default) a level the PMU refuses aborts in the BSP; an error
     * returned here is its LDO-enable step's, after the level was written. */
    esp_err_t err = bsp_display_brightness_set(pct);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "backlight %d%%: %s", pct, esp_err_to_name(err));
    }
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

static void keys_stale(void)
{
    s_keys_stale = true;
    s_stale_release_sent = false;
}

/* The hold-off follows the key, as for any edge a read saw: off at a lone
 * press, on at a lone release (both edges in one read leave it as it was). */
static void key_hold_follows(unsigned key)
{
    bool press = key & MUSE_PMU_KEY_PRESS, release = key & MUSE_PMU_KEY_RELEASE;
    if (press != release) {
        s_hold_wanted = release;
    }
}

/* The PMU takes the wanted hold-off unless it already has it (I2C: it may
 * take a while, or time out). A write that fails leaves it not known, and
 * each read after tries again, an empty latch's too, until one succeeds; no
 * key edge comes of it. */
static void key_hold_sync(void)
{
    if (s_hold_applied != s_hold_wanted) {
        s_hold_applied = muse_pmu_set_key_shutdown(s_hold_wanted) == ESP_OK ? s_hold_wanted : -1;
    }
}

/* What one read saw while the latch is stale (its hold-off already
 * followed): a press is no press now (the key goes up and down again for the
 * next one); a release ends what it ends, reported once, even when the clear
 * after its read failed. */
static unsigned stale_edges(unsigned key)
{
    bool release = key & MUSE_PMU_KEY_RELEASE;
    if (!release || s_stale_release_sent) {
        return 0;
    }
    s_stale_release_sent = true;
    return MUSE_BTN_TALK_RELEASE;
}

/* Empties the PMU's key latch of edges of unknown age: a complete read (read
 * and cleared), then a complete read that finds it empty, which starts the
 * next fresh read's window. Until both succeed it stays stale. */
static unsigned stale_keys_drain(void)
{
    static bool logged;
    unsigned key = 0, again = 0;
    int64_t at = 0;
    esp_err_t err = muse_pmu_poll_key_witnessed(&key);
    if (err == ESP_OK) {
        at = esp_timer_get_time();
        err = muse_pmu_poll_key_witnessed(&again);
        if (err == ESP_OK && again) {
            err = ESP_ERR_INVALID_STATE;   /* latched since the first read: not empty yet */
        }
    }
    key_hold_follows(key);
    key_hold_follows(again);
    key_hold_sync();
    unsigned ev = stale_edges(key);
    ev |= stale_edges(again);
    if (err == ESP_OK) {
        s_keys_stale = logged = false;
        s_key_read_us = at;
    } else if (!logged) {
        logged = true;
        ESP_LOGW(TAG, "power key's latch not emptied yet (%s): no press counts", esp_err_to_name(err));
    }
    return ev;
}

static unsigned poll_buttons(void)
{
    static unsigned tick;
    if (!s_pmu || tick++ % PMU_KEY_EVERY) {
        return 0;
    }
    if (s_keys_stale) {
        return stale_keys_drain();
    }
    int64_t at = esp_timer_get_time();
    unsigned key = 0;
    esp_err_t err = muse_pmu_poll_key_witnessed(&key);
    key_hold_follows(key);
    key_hold_sync();
    /* The last step before a press goes out, after everything here that may block: a failed read or clear, or
     * edges that may be older than a press may be by now, are drained first, so none of them counts as a
     * press. */
    if (err != ESP_OK || !s_key_read_us || esp_timer_get_time() - s_key_read_us > (int64_t)KEY_FRESH_MS * 1000) {
        keys_stale();
        return stale_edges(key);
    }
    s_key_read_us = at;
    bool press = key & MUSE_PMU_KEY_PRESS, release = key & MUSE_PMU_KEY_RELEASE;
    return (press ? MUSE_BTN_TALK_PRESS : 0) | (release ? MUSE_BTN_TALK_RELEASE : 0);
}

static esp_err_t read_power(muse_power_t *out)
{
    /* The percentage only while the gauge reads back on: it decides the low-battery shutdown. */
    return s_pmu ? muse_pmu_read_power_gauged(out) : ESP_ERR_INVALID_STATE;
}

/* A power-off's last writes before the PMU's: torque off, the LEDs off, for
 * the request it holds the motion task with (s_motion_released). */
static void motion_release(void)
{
    scs_set_torque(SERVO_ID_YAW, false);
    scs_set_torque(SERVO_ID_PITCH, false);
    atomic_store(&s_motion_release_lit, stackchan_set_leds_rgb(0, 0, 0) != ESP_OK);
    atomic_store(&s_motion_released, atomic_load(&s_motion_req));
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
    motion_release();
    return muse_pmu_power_off();
}

/* A new stop request, published: its word (never 0). */
static unsigned motion_request(void)
{
    if (!++s_motion_gen) {
        ++s_motion_gen;
    }
    atomic_store(&s_motion_req, s_motion_gen);
    return s_motion_gen;
}

/* The motion task stops between writes first, so a power-off's own servo
 * and LED writes are the last ones. True once it has acknowledged this
 * request's word within MOTION_STOP_WAIT_MS of asking (esp_timer, read before
 * the request goes out); an older word's acknowledgement, or one seen only
 * after the deadline, is no stop. */
static bool motion_pause(void)
{
    if (!s_motion_task) {
        return true;
    }
    int64_t deadline = esp_timer_get_time() + (int64_t)MOTION_STOP_WAIT_MS * 1000;
    unsigned req = motion_request();
    for (;;) {
        bool acked = atomic_load(&s_motion_ack) == req;
        if (esp_timer_get_time() > deadline) {
            return false;
        }
        if (acked) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* Not powered off after all: the motion task carries on. */
static void motion_resume(void)
{
    atomic_store(&s_motion_req, 0);
    if (s_motion_task) {
        xTaskNotifyGive(s_motion_task);
    }
}

static esp_err_t power_off(void)
{
    ESP_RETURN_ON_FALSE(s_pmu, ESP_ERR_INVALID_STATE, TAG, "no PMU");
    (void)motion_pause();   /* a person asked: it goes ahead after the wait either way */
    esp_err_t err = power_off_now();
    motion_resume();   /* only reached if it didn't power off */
    return err;
}

/* muse_board_t.power_off_low_battery: the display, codecs and Muse stay as
 * they are until the AXP2101 cuts, and it cuts only while it still reads no
 * VBUS and a battery the rechecks keep the shutdown for (below
 * BATTERY_OFF_BELOW_PCT + MUSE_BATTERY_SHUTDOWN_HYSTERESIS_PCT), so a cut it
 * calls off needs nothing put back. A motion task that hasn't stopped calls
 * it off too, with nothing written. */
static esp_err_t power_off_low_battery(void)
{
    ESP_RETURN_ON_FALSE(s_pmu, ESP_ERR_INVALID_STATE, TAG, "no PMU");
    esp_err_t err = ESP_ERR_TIMEOUT;
    if (motion_pause()) {
        motion_release();
        err = muse_pmu_power_off_if_battery_below(BATTERY_OFF_BELOW_PCT + MUSE_BATTERY_SHUTDOWN_HYSTERESIS_PCT);
    }
    motion_resume();   /* only reached if it didn't power off */
    return err;
}

/* Clears bit in one of the AW9523's output latches, keeping its other outputs, up to three tries: whether the latch
 * reads it clear. */
static bool safe_latch_clear(i2c_master_dev_handle_t aw, uint8_t reg, uint8_t bit)
{
    for (int i = 0; i < 3; i++) {
        uint8_t v;
        if (body_reg_read(aw, reg, &v) != ESP_OK) {
            continue;
        }
        if (!(v & bit)) {
            return true;
        }
        uint8_t buf[2] = { reg, (uint8_t)(v & ~bit) };
        (void)i2c_master_transmit(aw, buf, sizeof(buf), 50);
    }
    uint8_t v;
    return body_reg_read(aw, reg, &v) == ESP_OK && !(v & bit);
}

/* SAFE mode (muse_board_t.safe_display_off), nothing else of the board up. First the body: an earlier boot may have
 * left its servos holding (the PY32 keeps their power across a CoreS3 restart), its 5 V on (the LEDs lit in their
 * last colour), or the AXP2101's DCDC under-voltage power-off off (a crash inside the switch-on). The servos are
 * told to let go; the bus switch opens, then the boost goes off once the switch reads open (never the boost off
 * under a closed switch), straight to the AW9523's latches; the protection goes back on. Then the backlight. */
static void safe_display_off(void)
{
    scs_uart_init();   /* the servos first: their UART needs no I2C */
    scs_set_torque(SERVO_ID_YAW, false);
    scs_set_torque(SERVO_ID_PITCH, false);
    if (bsp_i2c_init() != ESP_OK) {
        ESP_LOGE(TAG, "SAFE mode: no I2C: the body's 5 V and the AXP2101's protection not checked");
        return;
    }
    i2c_master_dev_handle_t aw = body_dev(AW9523_I2C_ADDR);
    if (!aw || !safe_latch_clear(aw, AW9523_REG_OUTPUT_P0, (uint8_t)BODY_BUS_OUT_EN) ||
        !safe_latch_clear(aw, AW9523_REG_OUTPUT_P0 + 1, (uint8_t)(BODY_BOOST_EN >> 8))) {
        ESP_LOGE(TAG, "SAFE mode: the body's 5 V switch-off not confirmed");
    }
    if (aw) {
        i2c_master_bus_rm_device(aw);
    }
    i2c_master_dev_handle_t pmu = body_dev(AXP2101_I2C_ADDR);
    uint8_t uvp;
    if (!pmu || !axp2101_uvp_read(pmu, &uvp)) {
        ESP_LOGE(TAG, "SAFE mode: the AXP2101's DCDC under-voltage power-off can't be read");
    } else if ((uvp & AXP2101_DC_UVP_OFF) != AXP2101_DC_UVP_OFF &&
               !axp2101_uvp_set(pmu, (uint8_t)(uvp | AXP2101_DC_UVP_OFF))) {
        ESP_LOGE(TAG, "SAFE mode: the AXP2101's DCDC under-voltage power-off not confirmed back");
    }
    if (pmu) {
        i2c_master_bus_rm_device(pmu);
    }
    bsp_display_backlight_off();   /* the AXP2101's backlight LDO off (the BSP opens the PMU itself) */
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
    .screen_on_external_power = true,
    .power_off = power_off,
    .power_off_low_battery = power_off_low_battery,
    .battery_shutdown_below_pct = BATTERY_OFF_BELOW_PCT,
    .keys_stale = keys_stale,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
