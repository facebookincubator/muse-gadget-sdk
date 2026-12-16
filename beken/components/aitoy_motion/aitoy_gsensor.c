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
 * The SC7A20H accelerometer (Silan; LIS3DH-compatible registers), lean: on IIC1 = the hardware I2C0 (P20 SCL,
 * P21 SDA, 4.7K pull-ups R42-R44) at address 0x18, G_INT1 on P48 (active low, falling edge). It stands in for
 * the SDK's bk_gsensor demo, which polls the sensor's FIFO (CONFIG_GSENSOR_ENABLE stays off).
 *
 * Mode: 100 Hz low-power (8-bit), +-4 g. The chip's own engines raise INT1, latched until read: a double click
 * on any axis, and motion (any axis past 128 mg on its high-pass filtered output). Nothing polls at rest: the
 * motion task reads samples only while the toy moves (aitoy_motion.c).
 */
#include <string.h>
#include <stdio.h>

#include <driver/gpio.h>
#include <driver/i2c.h>
#include <os/os.h>
#include "gpio_driver.h"

#include "aitoy_motion_priv.h"

#define GS_I2C I2C_ID_0
#define GS_INT GPIO_48
#define GS_ADDR 0x18
#define GS_ID 0x11                  /* WHO_AM_I */
#define GS_I2C_MS 20
#define GS_IDLE_MS 20               /* a failed transfer's bus going idle, at most */

#define R_WHO_AM_I 0x0F
#define R_CTRL1 0x20
#define R_CTRL2 0x21
#define R_CTRL3 0x22
#define R_CTRL4 0x23
#define R_CTRL5 0x24
#define R_CTRL6 0x25
#define R_OUT_X_L 0x28
#define R_INT1_CFG 0x30
#define R_INT1_SRC 0x31
#define R_INT1_THS 0x32
#define R_INT1_DUR 0x33
#define R_CLICK_CFG 0x38
#define R_CLICK_SRC 0x39
#define R_CLICK_THS 0x3A
#define R_TIME_LIMIT 0x3B
#define R_TIME_LATENCY 0x3C
#define R_TIME_WINDOW 0x3D
#define AUTO_INC 0x80

#define LSB_PER_G 8192.f            /* +-4 g, left-justified 16-bit */

static uint8_t s_tap_ths = 0x18;    /* 0.75 g (1/32 g a step at +-4 g) */
static void (*s_isr)(void);
static bool s_up;

/* One transfer at a time, into this file's own buffer. The SDK's hardware I2C keeps one transfer's state per bus
 * with no lock of its own, and when its wait times out it returns BK_OK with the transfer possibly still running
 * into the buffer it was given: a transfer that took the whole wait is a failure here, and its buffer is never a
 * stack frame that has gone. Its completion is a binary semaphore with no abort: a late one stays given and the
 * next transfer of that direction would take it at once, before its own bytes. So after any failed transfer the
 * controller is reset (resync) before the next one starts. */
static beken_mutex_t s_bus;
static uint8_t s_xfer[8];
static i2c_config_t s_cfg;
static bool s_stale;                /* a failed transfer's reset hasn't succeeded yet */

/* Under s_bus: waits (bounded) for the bus to go idle, then deinit and init the controller, which stops it,
 * drops its interrupt and makes new completion semaphores. The pause after idle lets the interrupt that signals
 * the stop finish first. */
static bool resync(void)
{
	for (int i = 0; i < GS_IDLE_MS && bk_i2c_is_bus_busy(GS_I2C); i++) {
		rtos_delay_milliseconds(1);
	}
	rtos_delay_milliseconds(2);
	bk_i2c_deinit(GS_I2C);
	s_stale = bk_i2c_init(GS_I2C, &s_cfg) != BK_OK;
	return !s_stale;
}

static bool xfer(bool read, uint8_t reg, uint8_t *buf, uint32_t n)
{
	if (!s_bus || n > sizeof(s_xfer)) {
		return false;
	}
	rtos_lock_mutex(&s_bus);
	if (s_stale && !resync()) {
		rtos_unlock_mutex(&s_bus);
		return false;
	}
	i2c_mem_param_t p = {0};
	p.dev_addr = GS_ADDR;
	p.mem_addr = reg;
	p.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
	p.data = s_xfer;
	p.data_size = n;
	p.timeout_ms = GS_I2C_MS;
	if (!read) {
		memcpy(s_xfer, buf, n);
	}
	uint32_t t0 = rtos_get_time();
	bk_err_t rc = read ? bk_i2c_memory_read(GS_I2C, &p) : bk_i2c_memory_write(GS_I2C, &p);
	bool ok = rc == BK_OK && rtos_get_time() - t0 < GS_I2C_MS;
	if (ok && read) {
		memcpy(buf, s_xfer, n);
	} else if (!ok) {
		resync();
	}
	rtos_unlock_mutex(&s_bus);
	return ok;
}

static bool rd(uint8_t reg, uint8_t *buf, uint32_t n)
{
	return xfer(true, reg, buf, n);
}

static bool wr(uint8_t reg, uint8_t v)
{
	return xfer(false, reg, &v, 1);
}

static void int_isr(gpio_id_t id)
{
	(void)id;
	if (s_isr) {
		s_isr();
	}
}

/* The active configuration: 100 Hz low power, +-4 g, double click and motion on INT1 (latched, active low). */
static bool configure(void)
{
	static const uint8_t seq[][2] = {
		{R_CTRL1, 0x5F},        /* ODR 100 Hz, low power, x y z */
		{R_CTRL2, 0x05},        /* high-pass (normal) on the click and INT1 engines only, not the data */
		{R_CTRL4, 0x90},        /* block data update, +-4 g */
		{R_CTRL5, 0x08},        /* latch INT1 until INT1_SRC is read */
		{R_CTRL6, 0x02},        /* interrupts active low */
		{R_INT1_THS, 0x04},     /* motion: 4 x 32 mg */
		{R_INT1_DUR, 0x00},
		{R_INT1_CFG, 0x2A},     /* OR of x, y, z high events */
		{R_CLICK_CFG, 0x2A},    /* double click on x, y, z */
		{R_TIME_LIMIT, 0x08},   /* a click is over in 80 ms */
		{R_TIME_LATENCY, 0x0A}, /* then 100 ms quiet */
		{R_TIME_WINDOW, 0x1E},  /* and the second within 300 ms */
		{R_CTRL3, 0xC0},        /* click and motion to INT1 */
	};
	for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
		if (!wr(seq[i][0], seq[i][1])) {
			return false;
		}
	}
	return wr(R_CLICK_THS, 0x80 | (s_tap_ths & 0x7F));   /* latched until CLICK_SRC is read */
}

int gs_init(void (*isr)(void))
{
	if (!s_bus && rtos_init_mutex(&s_bus) != BK_OK) {
		return -1;
	}
	s_cfg.baud_rate = 400000;
	s_cfg.addr_mode = I2C_ADDR_MODE_7BIT;
	s_cfg.slave_addr = GS_ADDR;
	bk_i2c_driver_init();
	if (bk_i2c_init(GS_I2C, &s_cfg) != BK_OK) {
		SAY("motion: I2C0 (P20/P21) refused\r\n");
		return -1;
	}
	uint8_t id = 0;
	if (!rd(R_WHO_AM_I, &id, 1)) {
		SAY("motion: no answer from the SC7A20 at 0x%02x on I2C0\r\n", GS_ADDR);
		return -2;
	}
	if (id != GS_ID) {
		SAY("motion: WHO_AM_I 0x%02x, not the SC7A20's 0x%02x\r\n", id, GS_ID);
		return -3;
	}
	wr(R_CTRL5, 0x80);   /* reboot the trim memory: a known start whatever ran before */
	rtos_delay_milliseconds(5);
	if (!configure()) {
		SAY("motion: SC7A20 configuration write failed\r\n");
		return -4;
	}
	gs_events();   /* clear anything latched */
	s_isr = isr;
	gpio_dev_unmap(GS_INT);
	bk_gpio_enable_input(GS_INT);
	bk_gpio_enable_pull(GS_INT);
	bk_gpio_pull_up(GS_INT);
	bk_gpio_register_isr(GS_INT, int_isr);
	bk_gpio_set_interrupt_type(GS_INT, GPIO_INT_TYPE_FALLING_EDGE);
	bk_gpio_enable_interrupt(GS_INT);
	s_up = true;
	return 0;
}

bool gs_read(am_vec_t *g)
{
	uint8_t b[6];
	if (!s_up || !rd(R_OUT_X_L | AUTO_INC, b, sizeof(b))) {
		return false;
	}
	g->x = (int16_t)(b[0] | b[1] << 8) / LSB_PER_G;
	g->y = (int16_t)(b[2] | b[3] << 8) / LSB_PER_G;
	g->z = (int16_t)(b[4] | b[5] << 8) / LSB_PER_G;
	return true;
}

unsigned gs_events(void)
{
	uint8_t click = 0, src = 0;
	unsigned ev = 0;
	if (rd(R_CLICK_SRC, &click, 1) && (click & 0x40) && (click & 0x20)) {
		ev |= GS_TAP2;   /* IA and DClick */
	}
	if (rd(R_INT1_SRC, &src, 1) && (src & 0x40)) {
		ev |= GS_ACT;
	}
	return ev;
}

bool gs_int_active(void)
{
	return s_up && bk_gpio_get_input(GS_INT) == 0;
}

void gs_set_tap(uint8_t ths)
{
	s_tap_ths = ths < 1 ? 1 : ths > 127 ? 127 : ths;
	if (s_up) {
		wr(R_CLICK_THS, 0x80 | s_tap_ths);
	}
}

uint8_t gs_tap(void)
{
	return s_tap_ths;
}

void gs_power_down(void)
{
	if (!s_up) {
		return;
	}
	bk_gpio_disable_interrupt(GS_INT);
	wr(R_CTRL3, 0x00);
	wr(R_CTRL1, 0x08);   /* power down (the SDK driver's close) */
	s_up = false;
}

int gs_regs(char *out, size_t n)
{
	uint8_t c[6] = {0}, i1[4] = {0}, k[6] = {0};
	if (!s_up || !rd(R_CTRL1 | AUTO_INC, c, 6) || !rd(R_INT1_CFG | AUTO_INC, i1, 4) ||
	    !rd(R_CLICK_CFG | AUTO_INC, k, 6)) {
		return snprintf(out, n, "SC7A20 not answering");
	}
	return snprintf(out, n,
			"CTRL1-6 %02x %02x %02x %02x %02x %02x, INT1 cfg %02x src %02x ths %02x dur %02x, CLICK cfg %02x src "
			"%02x ths %02x limit %02x latency %02x window %02x, INT1 pin %s",
			c[0], c[1], c[2], c[3], c[4], c[5], i1[0], i1[1], i1[2], i1[3], k[0], k[1], k[2], k[3], k[4], k[5],
			gs_int_active() ? "low (asserted)" : "high");
}
