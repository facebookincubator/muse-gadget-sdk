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
 * The eyes UI on the board: both GC9D01 panels on their own SPI buses, the
 * backlight, and the task that draws a panel only when its picture changes.
 *
 * Panel 0 (the left eye as seen from the front) is the vendor's lcd0: SPI0,
 * D/C P7, reset P6 (the schematic's LCD2 connector). Panel 1 is lcd1: SPI1,
 * D/C P5, reset P45 (LCD1). Both share the backlight on P25 (PWM5). The
 * panels' init sequence is the Beken SDK's GC9D01 driver (lcd_device_gc9d01).
 *
 * The "ui" console word comes from the wired consoles (the UART shell and the
 * USB serial console). Words that stand in for the protocol, the keys or the
 * screen's owner are bench build words (CONFIG_MG_AUTOMATION).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <os/os.h>
#include <os/mem.h>
#include <components/log.h>
#include <driver/gpio.h>
#include <driver/pwm.h>
#include <driver/lcd_spi.h>
#include <driver/aon_rtc.h>
#include <driver/dma.h>
#include <driver/pwr_clk.h>
#include <modules/pm.h>
#include "gpio_driver.h"
#include "lcd_panel_devices.h"
#include "cli.h"
#if CONFIG_CACHE_ENABLE
#include "cache.h"
#endif

#include "aitoy_ui.h"
#include "aitoy_keys.h"
#include "ait_gfx.h"
#include "ait_scene.h"

#define TAG "aitoy_ui"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define BL_GPIO      GPIO_25
#define BL_PWM       5
#define BL_PERIOD    1300           /* 20 kHz at the 26 MHz PWM clock */
#define FB_BYTES     (AIT_W * AIT_H * 2)
#define WAKE_MS      120            /* GC9D01 sleep out */
#define REBUILD_MS   500            /* a channel whose rebuild failed: the next one after this, doubling each time */
#define REBUILDS     6              /* then it stays down until a restart */

typedef struct {
	uint8_t spi, dc, rst;
} panel_io_t;

static const panel_io_t panel_io[AIT_PANELS] = {
	{ 0, GPIO_7, GPIO_6 },
	{ 1, GPIO_5, GPIO_45 },
};

static struct {
	beken_mutex_t lock;
	beken_semaphore_t kick, dot_sem;
	beken_thread_t task;
	uint16_t *fb[AIT_PANELS];
	bool ready, panels_on, lit, want_on;
	bool swap, test, pwm_ok;
	int brightness;
	volatile bool dot_visible, cam_visible;
	uint32_t mic_gen, cam_gen;      /* a change of the mic dot or the camera indicator: an older frame never acks it */
	/* the pairing prompt on the lit panels: 0 not yet, 1 there, -1 there and gone again (covered by a warning, a
	 * failed frame) until a frame of it lands again (1); the long gesture's ring: 0 not yet, 1 there (gone again: the
	 * scene's spent) */
	int8_t prompt_seen, hold_seen;
	/* Link setup's showing (aitoy_ui_set_prompt_seq), and the board's shown handed to the keys: the showing while
	 * the prompt is on the lit panels (prompt_seen 1), else 0 */
	uint32_t prompt_seq, keys_shown;
	aitoy_ui_hold_t hold_kind;
	uint32_t flush_fails;
	/* each controller's driver channel (by its index in panel_io): up (ctrl_up passed since its last init), else
	 * rebuilt at rebuild_at, the rebuilds-th time; dead: never touched again */
	bool chan_ok[AIT_PANELS], chan_dead[AIT_PANELS];
	uint8_t rebuilds[AIT_PANELS];
	uint32_t rebuild_at[AIT_PANELS];
	uint8_t madctl[AIT_PANELS], madctl_pending;
	/* an outside face (aitoy_ui_set_face_source): its pictures, kept clean
	 * under the status line and the indicators */
	aitoy_ui_face_fn face_fn;
	void *face_arg;
	uint16_t *face_fb[AIT_PANELS];
	bool face_on, face_nomem;
	uint32_t face_next;
#if CONFIG_MG_AUTOMATION
	/* the state walk (ui demo) */
	int demo;
	uint32_t demo_at;
#endif
	/* stats */
	aitoy_ui_stats_t st;
	uint64_t render_sum, flush_sum;
} U = {
	.brightness = 80,
	.want_on = true,
};

static void aitoy_ui_cli_init(void);

static inline uint32_t now_ms(void)
{
	return rtos_get_time();
}

static inline uint32_t now_us(void)
{
	return (uint32_t)bk_aon_rtc_get_us();
}

/* a is earlier than b (b may be AIT_NEVER) */
static bool dt_before(uint32_t a, uint32_t b)
{
	return b == AIT_NEVER || (int32_t)(a - b) < 0;
}

static void lock(void)
{
	if (U.lock) {
		rtos_lock_mutex(&U.lock);
	}
}

static void unlock(void)
{
	if (U.lock) {
		rtos_unlock_mutex(&U.lock);
	}
}

static void kick(void)
{
	if (U.kick) {
		rtos_set_semaphore(&U.kick);
	}
}

/* ---- backlight ----------------------------------------------------------- */

static void backlight(int percent)
{
	if (U.pwm_ok) {
		if (percent <= 0) {
			bk_pwm_stop(BL_PWM);
			return;
		}
		pwm_period_duty_config_t cfg = { 0 };
		cfg.period_cycle = BL_PERIOD;
		cfg.duty_cycle = (uint32_t)(BL_PERIOD * percent / 100);
		cfg.duty_cycle = cfg.duty_cycle < 1 ? 1 : (cfg.duty_cycle > BL_PERIOD - 1 ? BL_PERIOD - 1 : cfg.duty_cycle);
		bk_pwm_set_period_duty(BL_PWM, &cfg);
		bk_pwm_start(BL_PWM);
		return;
	}
	/* no PWM: on or off, as the vendor demo drives it */
	if (percent > 0) {
		bk_gpio_set_output_high(BL_GPIO);
	} else {
		bk_gpio_set_output_low(BL_GPIO);
	}
}

static void backlight_init(void)
{
	pwm_init_config_t cfg = { 0 };

	cfg.period_cycle = BL_PERIOD;
	cfg.duty_cycle = 0;
	bk_pwm_driver_init();
	U.pwm_ok = bk_pwm_init(BL_PWM, &cfg) == BK_OK;
	if (!U.pwm_ok) {
		LOGW("backlight PWM unavailable, using on/off\n");
		gpio_dev_unmap(BL_GPIO);
		bk_gpio_disable_pull(BL_GPIO);
		bk_gpio_enable_output(BL_GPIO);
		bk_gpio_set_output_low(BL_GPIO);
	} else {
		bk_pwm_stop(BL_PWM);
	}
}

/* ---- panels ---------------------------------------------------------------- */

/* Panel p's controller (its index in panel_io) on the mapping swap (U.swap as read under the lock for the frame). */
static int io_index(int p, bool swap)
{
	return swap ? 1 - p : p;
}

static const panel_io_t *io_as(int p, bool swap)
{
	return &panel_io[io_index(p, swap)];
}

static void panel_cmd(const panel_io_t *io, uint8_t cmd, const uint8_t *data, int n)
{
	bk_lcd_spi_send_cmd(io->spi, cmd);
	if (n) {
		bk_lcd_spi_send_data(io->spi, (uint8_t *)data, (uint32_t)n);
	}
}

/* The DMA channels the DMA driver has given the LCD driver's user (DMA_DEV_DTCM) now, a bit each. */
static uint32_t lcd_dma_chans(void)
{
	uint32_t m = 0;
	for (int c = DMA_ID_0; c < DMA_ID_MAX; c++) {
		if (bk_dma_user((dma_id_t)c) == (uint32_t)DMA_DEV_DTCM) {
			m |= 1u << c;
		}
	}
	return m;
}

/* Controller i's driver from scratch, then one frame of fb on it alone, waited on. The pinned driver's init returns
 * nothing, so the channel counts as up only once the DMA driver shows the init took one DMA channel of its own, which
 * it allocates only after it made its completion semaphore: a frame's wait then answers only once that channel's
 * completion came. An init that took none (or not one alone: another user's may hide it) leaves the driver with no
 * semaphore to wait on or a channel number it no longer owns, which a frame or its deinit would program: that
 * controller is never touched again (dead), its frames all failed, until a restart.
 * The SDK gives no way to tell which channel this controller got: lcd_spi_driver.c keeps it and the semaphore in a
 * static with no accessor, and the DMA driver tells only a channel's user (bk_dma_user). So this is a count of the
 * DMA_DEV_DTCM channels before and after the init, and it tells an allocation failure only while no other task
 * allocates or frees a channel for that user during the init (which sleeps through the panel's reset and init
 * commands; the SDK's dma_memcpy and its camera's YUV path use that user): one that does can hide this init's failure,
 * or make its success look like none or two (then the controller counts as dead). */
static bool ctrl_up(int i, uint16_t *fb)
{
	const panel_io_t *io = &panel_io[i];
	(void)bk_dma_driver_init();   /* so the count before reads the driver's channels (the init makes it at most once) */
	uint32_t before = lcd_dma_chans();
	bk_lcd_spi_init(io->spi, &lcd_device_gc9d01, io->rst, io->dc);
	uint32_t got = lcd_dma_chans() & ~before;
	if (!got || (got & (got - 1))) {
		U.chan_dead[i] = true;
		LOGE("panel controller %d: its driver took no DMA channel of its own: dark until a restart\n", i);
		return false;
	}
#if CONFIG_CACHE_ENABLE
	flush_dcache(fb, FB_BYTES);
#endif
	return bk_lcd_spi_frame_display(io->spi, (uint8_t *)fb, FB_BYTES) == BK_OK &&
	       bk_lcd_spi_wait_display_complete(io->spi) == BK_OK;
}

static void panels_init(void)
{
	bk_pm_module_vote_psram_ctrl(PM_POWER_PSRAM_MODULE_NAME_VIDP_LCD, PM_POWER_MODULE_STATE_ON);
	bk_pm_module_vote_cpu_freq(PM_DEV_ID_DISP, PM_CPU_FRQ_480M);
	for (int i = 0; i < AIT_PANELS; i++) {
		U.chan_ok[i] = ctrl_up(i, U.fb[i]);   /* the buffers are still black */
		U.rebuild_at[i] = now_ms();
	}
	U.panels_on = true;
}

/* Both panels asleep or awake (the controllers keep their settings): the same commands to each, so no mapping. */
static void panels_power(bool on)
{
	if (on == U.panels_on) {
		return;
	}
	if (on) {
		bk_pm_module_vote_psram_ctrl(PM_POWER_PSRAM_MODULE_NAME_VIDP_LCD, PM_POWER_MODULE_STATE_ON);
		bk_pm_module_vote_cpu_freq(PM_DEV_ID_DISP, PM_CPU_FRQ_480M);
		for (int p = 0; p < AIT_PANELS; p++) {
			panel_cmd(&panel_io[p], 0x11, NULL, 0);
		}
		rtos_delay_milliseconds(WAKE_MS);
		for (int p = 0; p < AIT_PANELS; p++) {
			panel_cmd(&panel_io[p], 0x29, NULL, 0);
		}
	} else {
		for (int p = 0; p < AIT_PANELS; p++) {
			panel_cmd(&panel_io[p], 0x28, NULL, 0);
			panel_cmd(&panel_io[p], 0x10, NULL, 0);
		}
		bk_pm_module_vote_cpu_freq(PM_DEV_ID_DISP, PM_CPU_FRQ_DEFAULT);
		bk_pm_module_vote_psram_ctrl(PM_POWER_PSRAM_MODULE_NAME_VIDP_LCD, PM_POWER_MODULE_STATE_OFF);
	}
	U.panels_on = on;
}

/* Sends the panels in mask, on the panel mapping swap (one for the whole frame); both DMAs run at once. *ok gets
 * the panels whose transfer completed. Returns the time to the last one's end in us. A transfer that didn't complete
 * takes its controller's channel down: rebuild() gets it from scratch before another frame on it. */
static uint32_t flush(int mask, bool swap, int *ok)
{
	uint32_t t0 = now_us();
	int sent = 0, failed = 0, down = 0;

	for (int p = 0; p < AIT_PANELS; p++) {
		if (!(mask & (1 << p))) {
			continue;
		}
		if (!U.chan_ok[io_index(p, swap)]) {
			down |= 1 << p;
			continue;
		}
#if CONFIG_CACHE_ENABLE
		flush_dcache(U.fb[p], FB_BYTES);
#endif
		if (bk_lcd_spi_frame_display(io_as(p, swap)->spi, (uint8_t *)U.fb[p], FB_BYTES) == BK_OK) {
			sent |= 1 << p;
		} else {
			failed |= 1 << p;
		}
	}
	for (int p = 0; p < AIT_PANELS; p++) {
		if ((sent & (1 << p)) && bk_lcd_spi_wait_display_complete(io_as(p, swap)->spi) != BK_OK) {
			failed |= 1 << p;
		}
	}
	*ok = mask & ~failed & ~down;
	uint32_t dt = now_us() - t0;
	if (failed && !(U.flush_fails++ & 63)) {
		LOGW("a panel frame didn't complete (mask %x, done %x): its channel set up again, drawn again\n", mask, *ok);
	}
	for (int p = 0; p < AIT_PANELS; p++) {
		int i = io_index(p, swap);
		if ((failed & (1 << p)) && U.chan_ok[i]) {
			U.chan_ok[i] = false;   /* at once, then backing off */
			U.rebuilds[i] = 0;
			U.rebuild_at[i] = now_ms();
		}
	}
	return dt;
}

/* After a frame's outcome is published (track): each controller whose channel is down and whose time came gets it
 * from scratch. The deinit stops its DMA, masks and clears its completion interrupt and deletes its completion
 * semaphore, so a failed transfer can't complete a later frame; ctrl_up makes them anew and resets and sets up the
 * controller (MADCTL back to 0: the panel's next frame sends its own). A rebuild that fails waits REBUILD_MS, doubling,
 * and after REBUILDS the channel stays down. *next (may be NULL) gets the earliest rebuild still due. Returns the
 * panels whose channel came up. */
static int rebuild(bool swap, uint32_t *next)
{
	int up = 0;
	for (int i = 0; i < AIT_PANELS; i++) {
		int p = io_index(i, swap);   /* the panel on controller i */
		if (U.chan_ok[i] || U.chan_dead[i]) {
			continue;
		}
		if ((int32_t)(now_ms() - U.rebuild_at[i]) >= 0) {
			const panel_io_t *io = &panel_io[i];
			bk_lcd_spi_deinit(io->spi, io->rst, io->dc);
			U.chan_ok[i] = ctrl_up(i, U.fb[p]);
			if (U.chan_ok[i]) {
				U.rebuilds[i] = 0;
				lock();
				U.madctl_pending |= (uint8_t)(1 << p);
				unlock();
				up |= 1 << p;
				continue;
			}
			if (U.chan_dead[i]) {
				continue;
			}
			if (++U.rebuilds[i] >= REBUILDS) {
				U.chan_dead[i] = true;
				LOGE("panel controller %d: its channel didn't come back: dark until a restart\n", i);
				continue;
			}
			U.rebuild_at[i] = now_ms() + (REBUILD_MS << (U.rebuilds[i] - 1));
		}
		if (next && dt_before(U.rebuild_at[i], *next)) {
			*next = U.rebuild_at[i];
		}
	}
	return up;
}

/* Under the lock, in the same step as every change of the prompt, its showing or whether it is on the lit panels: the
 * board's shown to the keys (xplat/mg_link_setup/INTEGRATION.md section 5), each new value read by their next sample
 * (its baseline). */
static void keys_shown(void)
{
	uint32_t shown = ait_scene_prompt() && U.prompt_seen == 1 ? U.prompt_seq : 0;
	if (shown != U.keys_shown) {
		U.keys_shown = shown;
		aitoy_keys_show(shown);
	}
}

/* Under the lock, after a frame or a change of the backlight: whether the pairing prompt and the gesture's ring are
 * on the lit panels now. A ring that was there and went (a dark screen, a failed frame) is spent, as one a prompt or a
 * warning covers: it stays off until the caller ends its gesture. */
static void track(void)
{
	if (ait_scene_prompt()) {
		/* a frame drawn before a warning took the screen arms nothing once it's up */
		bool vis = U.lit && ait_scene_shown_prompt() && !ait_scene_warning_up();
		if (vis && U.prompt_seen != 1) {
			/* its frame landed, the first or the next after it was gone: the keys take the showing, from 0 (a new
			 * baseline: a key held while it was gone needs a release) */
			U.prompt_seen = 1;
		} else if (!vis && U.prompt_seen == 1) {
			U.prompt_seen = -1;
		}
	}
	keys_shown();
	if (U.hold_kind != AITOY_UI_HOLD_NONE && !ait_scene_hold_spent()) {
		bool vis = U.lit && ait_scene_shown_hold() == U.hold_kind;
		if (vis && U.hold_seen == 0) {
			U.hold_seen = 1;
		} else if (!vis && U.hold_seen == 1) {
			ait_scene_spend_hold();
		}
	}
}

/* ---- orientation test pattern -------------------------------------------- */

/* The pattern on both panels, with the mic dot and the camera indicator over
 * it while they are due. */
static void draw_test(int p, bool swap)
{
	static const char *const names[AIT_PANELS] = { "LEFT", "RIGHT" };
	char buf[32];   /* "panel %d  spi%d" with any int fits */

	ait_gfx_target(U.fb[p]);
	ait_clear(0);
	ait_ring(79.5f, 79.5f, 80.f, 3.f, AIT_HEX(0x5CB8FF));
	/* an arrow at the top: up is up */
	for (int i = 0; i < 14; i++) {
		ait_fill(80 - i, 14 + i, 2 * i + 1, 1, AIT_HEX(0xFFB45C));
	}
	ait_text_center(&ait_font_m16, 80, 60, names[p], AIT_HEX(0xF2EFFF));
	snprintf(buf, sizeof(buf), "panel %d  spi%d", p, io_as(p, swap)->spi);
	ait_text_center(&ait_font_m11, 80, 92, buf, AIT_HEX(0x8B84A8));
	/* a dot at the panel's left edge, as drawn */
	ait_disc(14.f, 80.f, 6.f, AIT_HEX(0x6FF0BF));
}

/* ---- the task -------------------------------------------------------------- */

static void account(uint32_t render_us, uint32_t flush_us, int mask)
{
	U.st.frames++;
	U.render_sum += render_us;
	U.flush_sum += flush_us;
	if (render_us > U.st.render_us_max) {
		U.st.render_us_max = render_us;
	}
	if (flush_us > U.st.flush_us_max) {
		U.st.flush_us_max = flush_us;
	}
	U.st.panels_sent += (mask & 1) + ((mask >> 1) & 1);
}

#if CONFIG_MG_AUTOMATION
static const aitoy_ui_state_t demo_seq[] = {
	AITOY_UI_BOOT, AITOY_UI_NOT_SET_UP, AITOY_UI_PAIR_CONFIRM, AITOY_UI_PAIRED, AITOY_UI_CONNECTING, AITOY_UI_IDLE,
	AITOY_UI_LISTENING, AITOY_UI_THINKING, AITOY_UI_SPEAKING, AITOY_UI_FINISHED, AITOY_UI_ERROR,
};
#define DEMO_N (int)(sizeof(demo_seq) / sizeof(demo_seq[0]))
#define DEMO_STEP_MS 3500

/* A synthetic level for the demo: a voice-like wobble. */
static int fake_level(uint32_t now)
{
	uint32_t a = now % 1300, b = now % 470;
	int v = (int)(a < 650 ? a : 1300 - a) / 9 + (int)(b < 235 ? b : 470 - b) / 6;
	return v > 100 ? 100 : v;
}

/* Under the lock: advances the demo; tightens *next for the level feed. */
static void demo_tick(uint32_t now, uint32_t *next)
{
	if (U.demo) {
		if ((int32_t)(now - U.demo_at) >= 0) {
			if (U.demo > DEMO_N) {
				U.demo = 0;
				ait_scene_set_mic(false, now);
				ait_scene_wake(now);
				ait_scene_set_state(AITOY_UI_IDLE, now);
			} else {
				aitoy_ui_state_t st = demo_seq[U.demo - 1];
				if (st == AITOY_UI_BOOT || st == AITOY_UI_NOT_SET_UP) {
					ait_scene_wake(now);
				}
				ait_scene_set_mic(st == AITOY_UI_LISTENING, now);
				ait_scene_set_state(st, now);
				U.demo++;
				U.demo_at = now + DEMO_STEP_MS;
			}
		}
		if (U.demo && (*next == AIT_NEVER || (int32_t)(U.demo_at - *next) < 0)) {
			*next = U.demo_at;
		}
	}
	aitoy_ui_state_t st = ait_scene_state();
	if (U.demo && (st == AITOY_UI_LISTENING || st == AITOY_UI_SPEAKING)) {
		ait_scene_set_level(fake_level(now), now);
		if (*next == AIT_NEVER || (int32_t)(now + 50 - *next) < 0) {
			*next = now + 50;
		}
	}
}
#else
static void demo_tick(uint32_t now, uint32_t *next)
{
	(void)now;
	(void)next;
}
#endif

/* The outside face's own buffers, taken from PSRAM the first time a face
 * source draws and kept. */
static bool face_buffers(void)
{
	if (U.face_fb[0] && U.face_fb[1]) {
		return true;
	}
	if (U.face_nomem) {
		return false;
	}
	for (int p = 0; p < AIT_PANELS; p++) {
		if (!U.face_fb[p]) {
			U.face_fb[p] = psram_malloc(FB_BYTES);
		}
		if (!U.face_fb[p]) {
			LOGE("no PSRAM for the face pictures: the drawn eyes stay\n");
			U.face_nomem = true;
			return false;
		}
		memset(U.face_fb[p], 0, FB_BYTES);
	}
	return true;
}

static void ui_task(beken_thread_arg_t arg)
{
	(void)arg;
	panels_init();
	backlight_init();
	U.ready = true;
	/* the boot splash starts when the panels can show it */
	lock();
	if (ait_scene_state() == AITOY_UI_BOOT) {
		ait_scene_set_state(AITOY_UI_BOOT, now_ms());
	}
	unlock();
	LOGI("panels up, swap %d, PWM %d\n", U.swap, U.pwm_ok);

	for (;;) {
		uint32_t now = now_ms(), next = AIT_NEVER, dnext = AIT_NEVER;
		uint8_t madctl_mask;
		int mask, ok;
		uint32_t mgen, cgen;
		bool on, test, face, due, swap;
		aitoy_ui_face_fn face_fn;
		void *face_arg;

		lock();
		demo_tick(now, &dnext);
		mask = ait_scene_step(now, &next);
		if (dnext != AIT_NEVER && (next == AIT_NEVER || (int32_t)(dnext - next) < 0)) {
			next = dnext;
		}
		/* the mic dot, the camera indicator, a pairing prompt and a warning keep the screen on */
		due = ait_scene_mic() || ait_scene_camera() || ait_scene_prompt() || ait_scene_warning_up();
		on = (U.want_on || due) && !ait_scene_wants_dark();
		/* the pattern waits while a pairing prompt or a warning is up */
		test = U.test && !ait_scene_prompt() && !ait_scene_warning_up();
		swap = U.swap;
		mgen = U.mic_gen;
		cgen = U.cam_gen;
		madctl_mask = U.madctl_pending;
		U.madctl_pending = 0;
		face_fn = U.face_fn;
		face_arg = U.face_arg;
		face = face_fn && ait_scene_resting();
		unlock();

		if (!on) {
			if (U.lit) {
				backlight(0);
				lock();
				U.lit = false;
				U.dot_visible = false;
				U.cam_visible = false;
				track();
				unlock();
			}
			panels_power(false);
			uint32_t n = now_ms();
			rtos_get_semaphore(&U.kick, next == AIT_NEVER ? BEKEN_WAIT_FOREVER :
						    ((int32_t)(next - n) > 0 ? next - n : 1));
			continue;
		}
		if (!U.panels_on) {
			panels_power(true);
			lock();
			ait_scene_invalidate();
			unlock();
			continue;
		}
		for (int p = 0; p < AIT_PANELS; p++) {
			if (madctl_mask & (1 << p)) {
				panel_cmd(io_as(p, swap), 0x36, &U.madctl[p], 1);
				mask |= 1 << p;
			}
		}
		if (test) {
			for (int p = 0; p < AIT_PANELS; p++) {
				draw_test(p, swap);
				ait_scene_draw_indicators(p, U.fb[p]);
			}
			flush(3, swap, &ok);
			if (!U.lit) {
				backlight(U.brightness);
				U.lit = true;
			}
			lock();
			ait_scene_invalidate();   /* the pattern is on the panels now, not the scene */
			bool again = ok != 3 || mgen != U.mic_gen || cgen != U.cam_gen;
			if (mgen == U.mic_gen) {
				U.dot_visible = (ok & (1 << AIT_DOT_PANEL)) && ait_scene_has_dot(AIT_DOT_PANEL);
			}
			if (cgen == U.cam_gen) {
				U.cam_visible = (ok & (1 << AIT_CAM_PANEL)) && ait_scene_has_cam(AIT_CAM_PANEL);
			}
			track();
			unlock();
			rtos_set_semaphore(&U.dot_sem);
			(void)rebuild(swap, NULL);
			/* a panel that failed, or an indicator that changed during the frame: the pattern again soon */
			rtos_get_semaphore(&U.kick, again ? AIT_FRAME_MS : BEKEN_WAIT_FOREVER);
			lock();
			ait_scene_invalidate();
			unlock();
			continue;
		}
		if (U.face_on && !face) {
			U.face_on = false;      /* back to the drawn eyes: both panels again */
			lock();
			ait_scene_invalidate();
			unlock();
			continue;
		}
		if (face && !face_buffers()) {
			face = false;
		}
		if (face) {
			if (!U.face_on || (int32_t)(now - U.face_next) >= 0) {
				uint32_t dt = face_fn(U.face_fb[0], U.face_fb[1], face_arg);
				U.face_next = dt == AITOY_UI_FACE_STILL ? now + 0x7FFFFFFFu : now + (dt ? dt : 1);
				U.face_on = true;
				mask = 3;
			} else if (mask) {
				mask = 3;       /* the status line or an indicator changed: the same picture under it */
			}
			if (dt_before(U.face_next, next)) {
				next = U.face_next;
			}
		}
		for (int p = 0; p < AIT_PANELS; p++) {
			if (U.chan_dead[io_index(p, swap)]) {
				mask &= ~(1 << p);   /* dark until a restart: nothing to draw it for */
			}
		}
		if (mask) {
			uint32_t t0 = now_us();
			for (int p = 0; p < AIT_PANELS; p++) {
				if (face) {
					memcpy(U.fb[p], U.face_fb[p], FB_BYTES);
					ait_scene_draw_over(p, U.fb[p]);
				} else if (mask & (1 << p)) {
					ait_scene_draw(p, U.fb[p]);
				}
			}
			uint32_t r = now_us() - t0;
			uint32_t f = flush(mask, swap, &ok);
			if (!U.lit) {
				backlight(U.brightness);
				U.lit = true;
			}
			lock();
			for (int p = 0; p < AIT_PANELS; p++) {
				if (ok & (1 << p)) {
					ait_scene_drawn(p);
				} else if (mask & (1 << p)) {
					ait_scene_lost(p);
				}
			}
			/* the dot and the indicator count as shown once a frame with them completed on a lit panel, and
			 * only a frame drawn after their last change; one that changed during the frame gets its panel
			 * drawn again at once, even when the picture is the same */
			bool again = false;
			if (mask & (1 << AIT_DOT_PANEL)) {
				if (mgen == U.mic_gen) {
					U.dot_visible = (ok & (1 << AIT_DOT_PANEL)) && ait_scene_has_dot(AIT_DOT_PANEL);
				} else {
					ait_scene_redraw(AIT_DOT_PANEL);
					again = true;
				}
			}
			if (mask & (1 << AIT_CAM_PANEL)) {
				if (cgen == U.cam_gen) {
					U.cam_visible = (ok & (1 << AIT_CAM_PANEL)) && ait_scene_has_cam(AIT_CAM_PANEL);
				} else {
					ait_scene_redraw(AIT_CAM_PANEL);
					again = true;
				}
			}
			track();
			unlock();
			if (mask & (1 << AIT_DOT_PANEL)) {
				rtos_set_semaphore(&U.dot_sem);
			}
			/* a failed panel's channel comes back (now, or later backing off): drawn again soon */
			if (rebuild(swap, &next)) {
				again = true;
			}
			if (again) {
				next = now_ms();
			}
			account(r, f, mask);
		} else {
			U.st.skipped++;
		}
		now = now_ms();
		if (next == AIT_NEVER) {
			rtos_get_semaphore(&U.kick, BEKEN_WAIT_FOREVER);
		} else if ((int32_t)(next - now) > 0) {
			rtos_get_semaphore(&U.kick, next - now);
		}
	}
}

/* ---- API ------------------------------------------------------------------- */

int aitoy_ui_init(void)
{
	if (U.lock) {
		return 0;
	}
	if (rtos_init_mutex(&U.lock) != BK_OK || rtos_init_semaphore_ex(&U.kick, 1, 0) != BK_OK ||
	    rtos_init_semaphore_ex(&U.dot_sem, 1, 0) != BK_OK) {
		LOGE("init: no semaphores\n");
		return -1;
	}
	for (int p = 0; p < AIT_PANELS; p++) {
		U.fb[p] = psram_malloc(FB_BYTES);
		if (!U.fb[p]) {
			LOGE("init: no PSRAM for the frame buffers\n");
			return -1;
		}
		memset(U.fb[p], 0, FB_BYTES);
	}
	ait_scene_init(now_ms());
	aitoy_ui_cli_init();
	if (rtos_create_thread(&U.task, BEKEN_APPLICATION_PRIORITY, "aitoy_ui", ui_task, 4096, NULL) != BK_OK) {
		LOGE("init: no task\n");
		return -1;
	}
	return 0;
}

#define WITH_LOCK(stmt) do { lock(); stmt; unlock(); kick(); } while (0)

void aitoy_ui_set_state(aitoy_ui_state_t state)
{
	WITH_LOCK(ait_scene_set_state(state, now_ms()));
}

aitoy_ui_state_t aitoy_ui_get_state(void)
{
	aitoy_ui_state_t st;

	lock();
	st = ait_scene_state();
	unlock();
	return st;
}

void aitoy_ui_set_level(int level)
{
	WITH_LOCK(ait_scene_set_level(level, now_ms()));
}

void aitoy_ui_set_mic(bool capturing)
{
	lock();
	if (capturing != ait_scene_mic()) {
		U.mic_gen++;
		ait_scene_redraw(AIT_DOT_PANEL);   /* acked only by a frame drawn after this, even one that looks the same */
	}
	ait_scene_set_mic(capturing, now_ms());
	if (capturing && (!U.want_on || ait_scene_wants_dark())) {
		/* a capture lights a dark screen so the dot shows */
		U.want_on = true;
		ait_scene_wake(now_ms());
	}
	if (!capturing) {
		U.dot_visible = false;
	}
	unlock();
	kick();
}

void aitoy_ui_set_camera(bool on)
{
	lock();
	if (on != ait_scene_camera()) {
		U.cam_gen++;
		ait_scene_redraw(AIT_CAM_PANEL);   /* acked only by a frame drawn after this, even one that looks the same */
	}
	ait_scene_set_camera(on, now_ms());
	if (on && (!U.want_on || ait_scene_wants_dark())) {
		U.want_on = true;   /* the indicator lights a dark screen, as the mic dot does */
		ait_scene_wake(now_ms());
	}
	if (!on) {
		U.cam_visible = false;
	}
	unlock();
	kick();
}

bool aitoy_ui_wait_camera(uint32_t timeout_ms)
{
	uint32_t start = now_ms();
	while (!U.cam_visible) {
		uint32_t spent = now_ms() - start;
		if (!ait_scene_camera() || spent >= timeout_ms) {
			return false;
		}
		rtos_delay_milliseconds(10);
	}
	return true;
}

bool aitoy_ui_wait_mic_dot(uint32_t timeout_ms)
{
	uint32_t start = now_ms();

	while (!U.dot_visible) {
		uint32_t spent = now_ms() - start;
		if (!ait_scene_mic() || spent >= timeout_ms) {
			return false;
		}
		rtos_get_semaphore(&U.dot_sem, timeout_ms - spent);
	}
	return true;
}

void aitoy_ui_set_link(bool ble_linked, bool set_up)
{
	WITH_LOCK(ait_scene_set_link(ble_linked, set_up, now_ms()));
}

void aitoy_ui_set_name(const char *name)
{
	WITH_LOCK(ait_scene_set_name(name));
}

void aitoy_ui_set_battery(int percent, bool charger)
{
	WITH_LOCK(ait_scene_set_battery(percent, charger));
}

void aitoy_ui_set_volume(int volume)
{
	WITH_LOCK(ait_scene_set_volume(volume));
}

void aitoy_ui_set_wifi(int wifi, int rssi)
{
	WITH_LOCK(ait_scene_set_wifi(wifi, rssi));
}

void aitoy_ui_caption(const char *text, uint32_t ms)
{
	WITH_LOCK(ait_scene_caption(text, ms, now_ms()));
}

bool aitoy_ui_caption_fits(const char *text)
{
	bool fits;

	lock();
	fits = ait_scene_caption_fits(text);
	unlock();
	return fits;
}

void aitoy_ui_warning(const char *text, uint32_t ms)
{
	lock();
	ait_scene_set_warning(text, ms, now_ms());
	if (text && *text && ait_scene_prompt() && U.prompt_seen == 1) {
		U.prompt_seen = -1;   /* it owns the screen from now, before its frame: a press only dismisses the prompt */
		keys_shown();
		/* both panels drawn again, the prompt too if the warning goes before its frame: that frame shows it again */
		ait_scene_redraw(0);
		ait_scene_redraw(1);
	}
	if (text && *text && (!U.want_on || ait_scene_wants_dark())) {
		U.want_on = true;   /* it owns the screen: a dark one lights for it, as for a prompt */
		ait_scene_wake(now_ms());
	}
	unlock();
	kick();
}

bool aitoy_ui_warning_up(void)
{
	lock();
	bool up = ait_scene_warning_up();
	unlock();
	return up;
}

void aitoy_ui_bounce(void)
{
	WITH_LOCK(ait_scene_bounce(now_ms()));
}

void aitoy_ui_set_hold(aitoy_ui_hold_t kind, uint32_t held_ms, uint32_t total_ms)
{
	lock();
	if (kind == AITOY_UI_HOLD_NONE || !total_ms) {
		U.hold_kind = AITOY_UI_HOLD_NONE;   /* the gesture ended: the next one starts afresh */
		U.hold_seen = 0;
		ait_scene_set_hold(AITOY_UI_HOLD_NONE, 0, 0, now_ms());
	} else if (!ait_scene_hold_spent()) {   /* a ring that was covered stays off until its gesture ends */
		if (kind != U.hold_kind) {
			U.hold_kind = kind;
			U.hold_seen = 0;
		}
		ait_scene_set_hold(kind, held_ms, total_ms, now_ms());   /* spent at once under a prompt or a warning */
		if (!ait_scene_hold_spent() && (!U.want_on || ait_scene_wants_dark())) {
			U.want_on = true;   /* its gesture acts only once the ring was seen: a dark screen lights for it */
			ait_scene_wake(now_ms());
		}
	}
	unlock();
	kick();
}

int aitoy_ui_hold_shown(void)
{
	lock();
	int r = U.hold_kind == AITOY_UI_HOLD_NONE ? 0 : ait_scene_hold_spent() ? -1 : U.hold_seen;
	unlock();
	return r;
}

void aitoy_ui_set_prompt(bool on)
{
	lock();
	if (on != ait_scene_prompt()) {   /* a new prompt starts unshown */
		U.prompt_seen = 0;
		ait_scene_set_prompt(on, now_ms());
		keys_shown();
		if (on) {
			/* both panels drawn again, an earlier prompt's picture still on them too: that frame shows this one */
			ait_scene_redraw(0);
			ait_scene_redraw(1);
		}
	}
	if (on && (!U.want_on || ait_scene_wants_dark())) {
		U.want_on = true;   /* a prompt lights a dark screen, as the mic dot does */
		ait_scene_wake(now_ms());
	}
	unlock();
	kick();
}

void aitoy_ui_set_prompt_seq(uint32_t seq)
{
	lock();
	U.prompt_seq = seq;
	keys_shown();
	unlock();
}

int aitoy_ui_prompt_shown(void)
{
	lock();
	int r = ait_scene_prompt() ? U.prompt_seen : 0;
	unlock();
	return r;
}

void aitoy_ui_set_gaze(float x, float y)
{
	WITH_LOCK(ait_scene_set_gaze(x, y, now_ms()));
}

void aitoy_ui_set_confirm_key(const char *key_name)
{
	WITH_LOCK(ait_scene_set_confirm_key(key_name));
}

void aitoy_ui_screen(bool on)
{
	lock();
	U.want_on = on;
	if (on) {
		ait_scene_wake(now_ms());
	}
	unlock();
	kick();
}

void aitoy_ui_set_face_source(aitoy_ui_face_fn fn, void *arg)
{
	lock();
	U.face_fn = fn;
	U.face_arg = arg;
	U.face_next = now_ms();
	unlock();
	kick();
}

void aitoy_ui_clear_face_source(aitoy_ui_face_fn fn)
{
	lock();
	bool mine = U.face_fn == fn;
	if (mine) {
		U.face_fn = NULL;
		U.face_arg = NULL;
		U.face_next = now_ms();
	}
	unlock();
	if (mine) {
		kick();
	}
}

void aitoy_ui_set_brightness(int percent)
{
	U.brightness = percent < 1 ? 1 : (percent > 100 ? 100 : percent);
	if (U.lit) {
		backlight(U.brightness);
	}
}

bool aitoy_ui_screen_is_on(void)
{
	return U.lit;
}

void aitoy_ui_get_stats(aitoy_ui_stats_t *out)
{
	lock();
	*out = U.st;
	if (U.st.frames) {
		out->render_us_avg = (uint32_t)(U.render_sum / U.st.frames);
		out->flush_us_avg = (uint32_t)(U.flush_sum / U.st.frames);
	}
	unlock();
}

void aitoy_ui_reset_stats(void)
{
	lock();
	memset(&U.st, 0, sizeof(U.st));
	U.render_sum = U.flush_sum = 0;
	unlock();
}

/* ---- console --------------------------------------------------------------- */

static void print_stats(void)
{
	aitoy_ui_stats_t s;

	aitoy_ui_get_stats(&s);
	LOGI("ui stats: %u frames, %u panels sent, %u wakes with nothing to draw; render avg %u us max %u us; "
	     "flush avg %u us max %u us\n",
	     s.frames, s.panels_sent, s.skipped, s.render_us_avg, s.render_us_max, s.flush_us_avg, s.flush_us_max);
}

static void usage(void)
{
	LOGI("ui                          status and frame counters\n");
	LOGI("ui stats [reset]            frame counters\n");
	LOGI("ui keys <1|0>               log key events\n");
	LOGI("ui test <1|0>               orientation pattern on both panels\n");
	LOGI("ui swap                     swap which panel is the left eye\n");
	LOGI("ui rot <panel> <0|90|180|270>  rotate a panel\n");
#if CONFIG_MG_AUTOMATION
	LOGI("bench build words:\n");
	LOGI("ui state <name>             boot not_set_up pair_confirm paired connecting idle listening\n");
	LOGI("                            thinking speaking finished error off\n");
	LOGI("ui level <0-100>            ui mic <0|1>        ui link <linked 0|1> <set_up 0|1>\n");
	LOGI("ui name <AIT1-XXXXXX>       ui key <S1|S2|S3>\n");
	LOGI("ui batt <pct> [charger]     ui vol <0-100>\n");
	LOGI("ui cap <text|->             ui bounce           ui hold <power|reset|none> [total_ms] [held_ms]\n");
	LOGI("ui warn <text|->            a warning over everything for 3 s (- takes it down)\n");
	LOGI("ui screen <0|1>             ui bright <1-100>   ui wifi <0|1|2> [rssi]\n");
	LOGI("ui demo                     walk every state\n");
#endif
}

#if CONFIG_MG_AUTOMATION
/* The words after argv[2], space separated, into buf. */
static void join_args(char *buf, size_t cap, int argc, char **argv)
{
	buf[0] = 0;
	for (int i = 2; i < argc; i++) {
		if (i > 2) {
			strncat(buf, " ", cap - strlen(buf) - 1);
		}
		strncat(buf, argv[i], cap - strlen(buf) - 1);
	}
}

/* The words that stand in for the protocol, the keys or the screen's owner.
 * Returns 1 when it ran one, 0 when argv[1] is none of them, -1 on bad
 * arguments. */
static int bench_word(int argc, char **argv)
{
	const char *w = argv[1];
	int a = argc > 2 ? atoi(argv[2]) : 0, b = argc > 3 ? atoi(argv[3]) : 0;

	if (!strcmp(w, "state")) {
		int st = argc > 2 ? ait_state_from_name(argv[2]) : -1;
		if (st < 0) {
			return -1;
		}
		aitoy_ui_set_state((aitoy_ui_state_t)st);
	} else if (!strcmp(w, "level")) {
		aitoy_ui_set_level(a);
	} else if (!strcmp(w, "mic")) {
		aitoy_ui_set_mic(a != 0);
	} else if (!strcmp(w, "link")) {
		aitoy_ui_set_link(a != 0, b != 0);
	} else if (!strcmp(w, "name")) {
		if (argc < 3) {
			return -1;
		}
		aitoy_ui_set_name(argv[2]);
	} else if (!strcmp(w, "key")) {
		if (argc < 3) {
			return -1;
		}
		aitoy_ui_set_confirm_key(argv[2]);
	} else if (!strcmp(w, "batt")) {
		aitoy_ui_set_battery(argc > 2 ? a : -1, b != 0);
	} else if (!strcmp(w, "vol")) {
		aitoy_ui_set_volume(a);
	} else if (!strcmp(w, "wifi")) {
		aitoy_ui_set_wifi(a, argc > 3 ? b : -50);
	} else if (!strcmp(w, "cap")) {
		char buf[64];
		join_args(buf, sizeof(buf), argc, argv);
		aitoy_ui_caption(strcmp(buf, "-") ? buf : NULL, 0);
	} else if (!strcmp(w, "warn")) {
		char buf[64];
		join_args(buf, sizeof(buf), argc, argv);
		if (!buf[0]) {
			return -1;
		}
		aitoy_ui_warning(strcmp(buf, "-") ? buf : NULL, 3000);   /* the update's own length */
	} else if (!strcmp(w, "bounce")) {
		aitoy_ui_bounce();
	} else if (!strcmp(w, "hold")) {
		if (argc < 3) {
			return -1;
		}
		aitoy_ui_hold_t k = !strcmp(argv[2], "power") ? AITOY_UI_HOLD_POWER_OFF :
				    !strcmp(argv[2], "reset") ? AITOY_UI_HOLD_RESET_PAIRING : AITOY_UI_HOLD_NONE;
		aitoy_ui_set_hold(k, argc > 4 ? (uint32_t)atoi(argv[4]) : 0, argc > 3 ? (uint32_t)b : 3000);
	} else if (!strcmp(w, "screen")) {
		aitoy_ui_screen(a != 0);
	} else if (!strcmp(w, "bright")) {
		aitoy_ui_set_brightness(a);
	} else if (!strcmp(w, "demo")) {
		lock();
		U.demo = 1;
		U.demo_at = now_ms();
		unlock();
		kick();
	} else {
		return 0;
	}
	return 1;
}

static int bench_console(int argc, char **argv)
{
	int r = bench_word(argc, argv);

	if (r < 0) {
		usage();
	}
	return r;
}
#else
/* A release build has none of the words that stand in for the protocol, the
 * keys or the screen's owner; it refuses them by name. Returns -1 for one of
 * them, 0 for any other word. */
static const char *const bench_words[] = {
	"state", "level", "mic", "link", "name", "key", "batt", "vol", "wifi",
	"cap", "warn", "bounce", "hold", "screen", "bright", "demo",
};

static int bench_console(int argc, char **argv)
{
	(void)argc;
	for (size_t i = 0; i < sizeof(bench_words) / sizeof(bench_words[0]); i++) {
		if (!strcmp(argv[1], bench_words[i])) {
			LOGW("ui %s is a bench build word\n", argv[1]);
			return -1;
		}
	}
	return 0;
}
#endif

int aitoy_ui_console(int argc, char **argv)
{
	const char *w = argc > 1 ? argv[1] : "";
	int a = argc > 2 ? atoi(argv[2]) : 0, b = argc > 3 ? atoi(argv[3]) : 0;

	if (argc < 2) {
		lock();
		LOGI("ui: state %s, screen %s, brightness %d, mic %d (dot %s), camera %d (indicator %s), panels %s\n",
		     ait_state_name(ait_scene_state()), U.lit ? "on" : "off", U.brightness, ait_scene_mic(),
		     U.dot_visible ? "shown" : "not shown", ait_scene_camera(), U.cam_visible ? "shown" : "not shown",
		     U.swap ? "swapped" : "as wired");
		unlock();
		print_stats();
	} else if (!strcmp(w, "stats")) {
		print_stats();
		if (argc > 2 && !strcmp(argv[2], "reset")) {
			aitoy_ui_reset_stats();
		}
	} else if (!strcmp(w, "keys")) {
		aitoy_keys_set_log(argc > 2 ? a != 0 : true);
	} else if (!strcmp(w, "test")) {
		lock();
		U.test = argc > 2 ? a != 0 : true;
		unlock();
		kick();
	} else if (!strcmp(w, "swap")) {
		lock();
		U.swap = !U.swap;
		bool swap = U.swap;
		ait_scene_invalidate();
		unlock();
		kick();
		LOGI("ui: panel 0 now on spi%d\n", io_as(0, swap)->spi);
	} else if (!strcmp(w, "rot") && argc > 3 && a >= 0 && a < AIT_PANELS) {
		/* GC9D01 MADCTL: MY MX MV */
		uint8_t v = b == 90 ? 0x60 : b == 180 ? 0xC0 : b == 270 ? 0xA0 : 0x00;
		lock();
		U.madctl[a] = v;
		U.madctl_pending |= (uint8_t)(1 << a);
		unlock();
		kick();
	} else {
		int r = bench_console(argc, argv);
		if (r <= 0) {
			if (r == 0) {
				usage();
			}
			return -1;
		}
	}
	return 0;
}

static void cli_ui(char *buf, int len, int argc, char **argv)
{
	(void)buf;
	(void)len;
	aitoy_ui_console(argc, argv);
}

static const struct cli_command ui_cmds[] = {
	{ "ui", "eyes UI: ui help", cli_ui },
};

static void aitoy_ui_cli_init(void)
{
	cli_register_commands(ui_cmds, sizeof(ui_cmds) / sizeof(ui_cmds[0]));
}
