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
 * The AI Toy's camera (docs/camera.md): one still JPEG at a time from the board's DVP camera (GC2145, found by
 * the SDK's sensor table), through the hardware JPEG encoder, buffers in PSRAM. The sensor is powered only while
 * it captures; the eyes show the camera indicator and the red LED is on exactly then.
 *
 * Pins:
 *   DVP_PWR_CTL  P49  enables the camera's 2.8 V and DVDD regulators; a pull-down keeps it off at boot
 *   DVP_RST      P28  the sensor's reset (pulled up)
 *   PWDNB             strapped low: no GPIO, on whenever powered
 *   I2C SCL/SDA  P42/P43, the SDK's simulated I2C 0 (CONFIG_SIM_I2C0_SCL/SDA_GPIO, CONFIG_DVP_CAMERA_I2C_ID 2)
 *   DVP_MCLK P27, PCLK P29, HSYNC P30, VSYNC P31, D0-D7 P32-P39 (the SDK's usr_gpio_cfg.h maps them)
 *
 * camera.capture (Muse; only with CONFIG_MG_CAMERA_COMMAND) and the console words share one capture task:
 *   cam?                  state, sensor, the last capture
 *   cam probe             power the sensor, read its id, power it off (no picture)
 *
 * The picture goes only to a central that passed this connection's token proof, or to the owner's Muse over the
 * gadget's own Wi-Fi session (mg_bk_cmd_output_ok); bench builds open it to any central.
 *
 * camera.capture's picture goes into Muse's files (CAM_UPLOAD_DIR) and the result names its path: a link.result
 * payload reaches Muse as text only. When the upload can't go, a smaller picture goes inline (under CAM_INLINE_MAX).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cache.h"
#include <common/bk_include.h>
#include <components/bk_camera_ctlr.h>
#include <components/dvp_camera.h>
#include <components/log.h>
#include <driver/aon_rtc.h>
#include <driver/gpio.h>
#include <driver/jpeg_enc.h>
#include <os/mem.h>
#include <os/os.h>

#include "bk_private/bk_cli.h"
#include "gpio_driver.h"
#include "mgls_crypto.h"

#include "aitoy_camera.h"
#include "aitoy_ui.h"
#include "aitoy_motion.h"
#include "cam_core.h"
#include "mg_bk.h"
#include "mg_bk_cmd.h"

#define TAG "cam"

#define CAM_PWR_GPIO GPIO_49
#define CAM_RST_GPIO 28
#define CAM_SCL_GPIO GPIO_42
#define CAM_SDA_GPIO GPIO_43
#define CAM_FRAMES 3            /* buffers the DVP driver cycles through */
#define CAM_WARMUP_FRAMES 6     /* frames skipped while exposure and white balance settle */
#define CAM_WARMUP_MS 700
#define CAM_SETTLE_MS 1500      /* then frames are watched until their luma holds (auto exposure), this long at most */
#define CAM_TIMEOUT_MS 5000
#define CAM_INDICATOR_MS 400    /* the camera indicator must be on a lit panel by then, or nothing is captured */
#define CAM_POWER_MS 20         /* both LDOs up after the enable (ME6211: ~50 us; the DVDD LDO's caps) */
#define CAM_STACK 4096
#define CAM_PRIO BEKEN_APPLICATION_PRIORITY
#define FB_ALIGN 32

typedef enum { REQ_MUSE = 1, REQ_PROBE } req_kind_t;

#define UPLOAD_WAIT_MS 10000     /* for a session to open (the invoke came on one: it's there) */
#define UPLOAD_DONE_MS 40000     /* the whole upload, leaving the inline fallback time within the 60 s call */

int64_t mg_unix_ms_now(void);   /* mg_bk_ble.c: the phone's clock, 0 before the first sync */
/* The storage component's USB (ait_usb.c): each capture holds off a host's 1200-baud restart, and none starts once it
 * is decided (false). */
bool aitoy_restart_hold(void);
void aitoy_restart_release(void);

typedef struct {
	uint8_t kind;
	uint32_t call;
	uint16_t w, h;
	uint8_t quality;
	bool bound;             /* a probe a Nordic UART line asked for: it goes only for that line's owner */
	uint32_t gen;           /* then the owner generation the line came under */
} req_t;

typedef struct {
	frame_buffer_t fb;
	uint8_t *mem;
	volatile bool out;      /* handed to the driver */
} slot_t;

static struct {
	beken_queue_t q;
	beken_thread_t task;
	beken_semaphore_t got;
	volatile bool busy;
	/* the capture in progress */
	slot_t slot[CAM_FRAMES];
	uint32_t frame_bytes;
	volatile uint32_t frames_seen, frames_dropped;
	volatile frame_buffer_t *kept;
	volatile bool want;
	uint32_t opened_at;
	/* what's known */
	char sensor[16];
	uint32_t chip_id;
	uint32_t captures, failures;
	char last[200];
	/* the upload in progress (its done runs on the mg worker) */
	beken_semaphore_t up_sem;
	volatile int up_status;
	char up_path[200];
	uint32_t uploads, upload_fails;
} C;

static uint32_t now_ms(void)
{
	return (uint32_t)(bk_aon_rtc_get_us() / 1000);
}

/* ---- the frame pool (the driver's malloc runs in its JPEG interrupt) ---- */

static frame_buffer_t *fb_malloc(image_format_t format, uint32_t size)
{
	(void)format;
	if (size > C.frame_bytes) {
		return NULL;
	}
	frame_buffer_t *got = NULL;
	uint32_t irq = rtos_enter_critical();
	for (int i = 0; i < CAM_FRAMES && !got; i++) {
		if (C.slot[i].mem && !C.slot[i].out) {
			C.slot[i].out = true;
			got = &C.slot[i].fb;
		}
	}
	rtos_exit_critical(irq);
	if (got) {
		got->length = 0;
		got->sequence = 0;
		got->size = C.frame_bytes;
	}
	return got;
}

static slot_t *slot_of(frame_buffer_t *f)
{
	for (int i = 0; i < CAM_FRAMES; i++) {
		if (&C.slot[i].fb == f) {
			return &C.slot[i];
		}
	}
	return NULL;
}

static void fb_release(frame_buffer_t *f)
{
	slot_t *s = slot_of(f);
	if (s) {
#if CONFIG_CACHE_ENABLE
		/* clean the lines a CPU read may have pulled in, so the next DMA's bytes are what gets read */
		flush_dcache(s->fb.frame, (long)C.frame_bytes);
#endif
		s->out = false;
	}
}

/* The driver's work thread: a frame done (or dropped at close). */
static void fb_complete(image_format_t format, frame_buffer_t *f, int result)
{
	(void)format;
	if (result != 0 || !f->length || !C.want || C.kept) {
		if (result == 0 && f->length) {
			C.frames_seen++;
		} else {
			C.frames_dropped++;
		}
		fb_release(f);
		return;
	}
	C.frames_seen++;
	if (C.frames_seen <= CAM_WARMUP_FRAMES || now_ms() - C.opened_at < CAM_WARMUP_MS) {
		fb_release(f);
		return;
	}
	C.kept = f;
	rtos_set_semaphore(&C.got);
}

static const bk_dvp_callback_t s_cbs = {
	.malloc = fb_malloc,
	.complete = fb_complete,
};

static bool pool_alloc(uint32_t bytes)
{
	C.frame_bytes = bytes;
	for (int i = 0; i < CAM_FRAMES; i++) {
		slot_t *s = &C.slot[i];
		memset(s, 0, sizeof(*s));
		s->mem = psram_malloc(bytes + FB_ALIGN);
		if (!s->mem) {
			return false;
		}
		s->fb.frame = (uint8_t *)(((uintptr_t)s->mem + FB_ALIGN - 1) & ~(uintptr_t)(FB_ALIGN - 1));
		s->fb.size = bytes;
		s->fb.fmt = PIXEL_FMT_JPEG;
#if CONFIG_CACHE_ENABLE
		flush_dcache(s->fb.frame, (long)bytes);
#endif
	}
	return true;
}

static void pool_free(void)
{
	int held = 0;
	for (int i = 0; i < CAM_FRAMES; i++) {
		held += C.slot[i].out;
		if (C.slot[i].mem) {
			psram_free(C.slot[i].mem);
		}
		memset(&C.slot[i], 0, sizeof(C.slot[i]));
	}
	if (held) {
		BK_LOGW(TAG, "%d frame(s) still with the driver at close\r\n", held);
	}
}

/* ---- power and pins ---- */

static void pin_low(gpio_id_t g)
{
	gpio_dev_unmap(g);
	bk_gpio_disable_pull(g);
	bk_gpio_enable_output(g);
	bk_gpio_set_output_low(g);
}

static void pin_float(gpio_id_t g)
{
	gpio_dev_unmap(g);
	bk_gpio_disable_output(g);
	bk_gpio_disable_pull(g);
	bk_gpio_enable_input(g);
}

/* On: the regulators' enable only; the caller waits CAM_POWER_MS before the sensor is used. */
static void power(bool on)
{
	if (on) {
		gpio_dev_unmap(CAM_PWR_GPIO);
		bk_gpio_disable_pull(CAM_PWR_GPIO);
		bk_gpio_enable_output(CAM_PWR_GPIO);
		bk_gpio_set_output_high(CAM_PWR_GPIO);
		return;
	}
	/* nothing drives a pin into the unpowered sensor's rails */
	pin_low((gpio_id_t)CAM_RST_GPIO);
	pin_float(CAM_SCL_GPIO);
	pin_float(CAM_SDA_GPIO);
	pin_low(CAM_PWR_GPIO);   /* R31 holds it low too */
}

/* ---- one capture ---- */

typedef struct {
	uint8_t *jpeg;          /* PSRAM, owned */
	uint32_t len;
	uint16_t w, h;
	uint32_t open_ms, total_ms, frames;
	int luma;               /* the picture's mean luma 0-255, -1 unknown */
	int first_luma;         /* the first frame watched */
	uint32_t ae_frames, ae_ms;
	bool ae_settled;
} shot_t;

/* Work for this request may go on: its call still waits, and Muse's or a Nordic UART line's ends with its owner
 * (mg_bk_cmd_left_ms); a probe a Nordic UART line asked for goes only for that line's owner; the wired consoles'
 * requests always. */
static bool req_live(const req_t *r)
{
	if (r->call) {
		return mg_bk_cmd_left_ms(r->call) > 0;
	}
	return !r->bound || r->gen == mg_bk_setup_owner_gen();
}

#define NOT_LIVE "cancelled: the call ended or the gadget's owner changed"

static int capture(const req_t *r, shot_t *out, const char **err)
{
	uint32_t t0 = now_ms();
	memset(out, 0, sizeof(*out));
	out->luma = out->first_luma = -1;
	if (!req_live(r)) {
		*err = NOT_LIVE;
		return -1;
	}
	uint32_t fbytes = cam_frame_bytes(r->w, r->h);
	if (fbytes < CONFIG_JPEG_FRAME_SIZE) {
		fbytes = (CONFIG_JPEG_FRAME_SIZE + 4095) & ~4095u;   /* what the driver asks its malloc for */
	}
	if (rtos_get_psram_free_heap_size() < CAM_FRAMES * fbytes + 512 * 1024) {
		*err = "not enough memory for the picture";
		return -1;
	}
	if (!pool_alloc(fbytes)) {
		pool_free();
		*err = "not enough memory for the picture";
		return -1;
	}
	if (!aitoy_restart_hold()) {
		pool_free();
		*err = "the gadget is restarting";
		return -1;
	}
	C.frames_seen = C.frames_dropped = 0;
	C.kept = NULL;
	C.want = r->kind != REQ_PROBE;
	while (rtos_get_semaphore(&C.got, 0) == BK_OK) {
	}

	aitoy_ui_set_camera(true);   /* the indicator before the sensor powers */
	aitoy_leds_privacy(true);    /* and the red LED */
	bk_camera_ctlr_handle_t h = NULL;
	int rc = -1;
	if (!aitoy_ui_wait_camera(CAM_INDICATOR_MS)) {
		/* fail closed: no picture without the indicator on a lit panel */
		*err = "the camera indicator didn't show";
		goto done;
	}
	/* the request still holds as the sensor powers, in one hold of the lock an owner change takes */
	mg_bk_setup_owner_lock();
	bool live = req_live(r);
	if (live) {
		power(true);
	}
	mg_bk_setup_owner_unlock();
	if (!live) {
		*err = NOT_LIVE;
		goto done;
	}
	rtos_delay_milliseconds(CAM_POWER_MS);

	bk_dvp_ctlr_config_t cfg = {
		.config = BK_DVP_864X480_30FPS_MJPEG_CONFIG(),
		.cbs = &s_cbs,
	};
	cfg.config.i2c_config.id = CONFIG_DVP_CAMERA_I2C_ID;
	cfg.config.reset_pin = CAM_RST_GPIO;
	cfg.config.pwdn_pin = 0xFF;
	cfg.config.width = r->w;
	cfg.config.height = r->h;
	cfg.config.fps = r->w > 864 ? FPS15 : FPS20;   /* the GC2145 table runs 1600x1200 at 10 fps whatever is asked */
	cfg.config.img_format = IMAGE_MJPEG;

	if (bk_camera_dvp_ctlr_new(&h, &cfg) != AVDK_ERR_OK) {
		*err = "the camera controller didn't start";
		h = NULL;
		goto done;
	}
	C.opened_at = now_ms();
	if (bk_camera_open(h) != AVDK_ERR_OK) {
		const dvp_sensor_config_t *s = bk_dvp_get_sensor_auto_detect();
		*err = s ? "the sensor doesn't take this size" : "no camera sensor answered";
		bk_camera_delete(h);
		h = NULL;
		goto done;
	}
	out->open_ms = now_ms() - t0;
	const dvp_sensor_config_t *s = bk_dvp_get_sensor_auto_detect();
	snprintf(C.sensor, sizeof(C.sensor), "%s", s && s->name ? s->name : "unknown");
	dvp_sensor_reg_val_t hb = {.reg = 0xF0}, lb = {.reg = 0xF1};
	if (bk_camera_ioctl(h, DVP_IOCTL_CMD_SENSOR_READ_REGISTER, &hb) == AVDK_ERR_OK &&
	    bk_camera_ioctl(h, DVP_IOCTL_CMD_SENSOR_READ_REGISTER, &lb) == AVDK_ERR_OK) {
		C.chip_id = (hb.val & 0xFF) << 8 | (lb.val & 0xFF);
	}
	if (r->kind == REQ_PROBE) {
		rc = 0;
		goto close;
	}
	uint32_t up, low;
	cam_target(r->w, r->h, r->quality, C.frame_bytes - C.frame_bytes / 5, &up, &low);
	bk_jpeg_enc_encode_config(1, up, low);   /* applied at the next frame's end */

	/* Auto exposure: after the warmup, each frame's mean luma (its DC coefficients) until three in a row agree
	 * within CAM_SETTLE_DELTA of the one before, CAM_SETTLE_MS at most: a dim room takes the GC2145 longer
	 * than the warmup. */
	frame_buffer_t *f = NULL;
	uint32_t n = 0, ae_t0 = 0;
	int prev = -1, steady = 0;
	for (;;) {
		if (rtos_get_semaphore(&C.got, CAM_TIMEOUT_MS) != BK_OK || !C.kept) {
			*err = C.frames_seen ? "no good frame in time" : "the camera sent no frames";
			goto close;
		}
		f = (frame_buffer_t *)C.kept;
#if CONFIG_CACHE_ENABLE
		invalidate_dcache(f->frame, (long)C.frame_bytes);
#endif
		n = f->length;
		bool whole = n >= 4 && n <= C.frame_bytes && f->frame[0] == 0xFF && f->frame[1] == 0xD8 &&
			     f->frame[n - 2] == 0xFF && f->frame[n - 1] == 0xD9;
		uint32_t t = now_ms();
		if (!ae_t0) {
			ae_t0 = t;
		}
		int luma = whole ? cam_jpeg_luma(f->frame, n) : -1;
		out->ae_frames++;
		if (out->first_luma < 0) {
			out->first_luma = luma;
		}
		bool over = t - ae_t0 >= CAM_SETTLE_MS;
		steady = cam_settled(prev, luma) ? steady + 1 : 0;
		out->ae_settled = steady >= 2;
		if (whole && (out->ae_settled || over)) {   /* an unread luma waits out the limit */
			out->luma = luma;
			out->ae_ms = t - ae_t0;
			break;
		}
		if (!whole && over) {
			*err = "the frame isn't a whole JPEG";
			fb_release(f);
			goto close;
		}
		if (whole) {
			prev = luma;
		}
		C.kept = NULL;   /* before the release: the driver's next frame is kept */
		fb_release(f);
	}
	BK_LOGI(TAG, "exposure: luma %d -> %d over %u frames, %u ms (%s)\r\n", out->first_luma, out->luma,
		(unsigned)out->ae_frames, (unsigned)out->ae_ms,
		out->ae_settled ? "settled" : out->luma < 0 ? "luma unread" : "still moving at the limit");
	out->jpeg = psram_malloc(n);
	if (!out->jpeg) {
		*err = "not enough memory for the picture";
		fb_release(f);
		goto close;
	}
	memcpy(out->jpeg, f->frame, n);
	out->len = n;
	if (!cam_jpeg_size(out->jpeg, n, &out->w, &out->h)) {
		out->w = r->w;
		out->h = r->h;
	}
	fb_release(f);
	rc = 0;
close:
	C.want = false;
	out->frames = C.frames_seen;
	bk_camera_close(h);
	bk_camera_delete(h);
	h = NULL;
done:
	power(false);
	aitoy_ui_set_camera(false);
	aitoy_leds_privacy(false);
	aitoy_restart_release();
	pool_free();
	C.kept = NULL;
	out->total_ms = now_ms() - t0;
	return rc;
}

/* ---- the task ---- */

static void hex(const uint8_t *d, int n, char *out)
{
	for (int i = 0; i < n; i++) {
		sprintf(out + i * 2, "%02x", d[i]);
	}
}

#if CONFIG_MG_CAMERA_COMMAND
/* ---- the picture into Muse's files (POST /fs/upload over the device session) ---- */

static void up_done(int status, const uint8_t *body, size_t len, void *arg)
{
	(void)arg;
	/* the VM's answer names where it put the file: keep it if it does */
	cJSON *j = len ? cJSON_ParseWithLength((const char *)body, len) : NULL;
	const cJSON *p = cJSON_GetObjectItem(j, "path");
	if (status >= 200 && status < 300 && cJSON_IsString(p) && p->valuestring[0] &&
	    strlen(p->valuestring) < sizeof(C.up_path)) {
		strcpy(C.up_path, p->valuestring);
	}
	cJSON_Delete(j);
	C.up_status = status;
	rtos_set_semaphore(&C.up_sem);
}

/* Uploads the JPEG for this call: the HTTP status (2xx: saved, its path in C.up_path), or < 0 (mgc_request's; -6 the
 * call is gone or the gadget's owner changed since it came: nothing goes). */
static int upload(uint32_t call, const uint8_t *jpeg, size_t n, uint32_t wait_ms, uint32_t *ms)
{
	uint32_t t0 = now_ms();
	*ms = 0;
	cam_upload_path(C.up_path, sizeof(C.up_path), mg_bk_short_name(), mg_unix_ms_now(), now_ms());
	char ctype[96];
	size_t need = cam_upload_body(ctype, sizeof(ctype), NULL, 0, C.up_path, jpeg, n);
	uint8_t *body = need ? psram_malloc(need) : NULL;
	if (!body) {
		return -5;
	}
	cam_upload_body(ctype, sizeof(ctype), body, need, C.up_path, jpeg, n);
	const char *hdrs[] = {"content-type", ctype};
	while (rtos_get_semaphore(&C.up_sem, 0) == BK_OK) {
	}
	C.up_status = 0;
	int id = mg_bk_cmd_call_request(call, "POST", "/fs/upload", hdrs, 1, body, need, wait_ms, up_done, NULL);
	int status = id;
	if (id > 0) {
		if (rtos_get_semaphore(&C.up_sem, UPLOAD_DONE_MS) == BK_OK) {
			status = C.up_status;
		} else {
			mg_bk_cmd_request_cancel(id);
			status = -4;
		}
	}
	psram_free(body);   /* the request is over (done, or cancelled): nothing reads it now */
	*ms = now_ms() - t0;
	if (status >= 200 && status < 300) {
		C.uploads++;
	} else {
		C.upload_fails++;
	}
	return status;
}

static const char *up_why(int status, char *buf, size_t cap)
{
	switch (status) {
	case -1: return "the session ended or the VM reset the upload";
	case -2: return "no device session";
	case -3: return "too many requests";
	case -4: return "no answer in time";
	case -5: return "no memory for the upload";
	case -6: return "the gadget's owner changed";
	default:
		snprintf(buf, cap, "HTTP %d", status);
		return buf;
	}
}

static void answer_inline(uint32_t call, const shot_t *s, const char *note)
{
	size_t need = cam_payload(NULL, 0, s->jpeg, s->len, s->w, s->h) + strlen(note) + 48;
	char *p = mg_bk_cmd_alloc(need);
	if (!p) {
		mg_bk_cmd_error(call, "not enough memory for the picture");
		return;
	}
	size_t k = cam_payload(p, need, s->jpeg, s->len, s->w, s->h);
	if (k > 1) {
		/* the payload ends with its "}" */
		char luma[24] = "";
		if (s->luma >= 0) {
			snprintf(luma, sizeof(luma), ",\"luma\":%d", s->luma);
		}
		snprintf(p + k - 1, need - k + 1, "%s,\"note\":\"%s\"}", luma, note);
	}
	mg_bk_cmd_ok(call, p);
}

static void muse_answer(const req_t *r, int rc, shot_t *s, const char *err)
{
	if (rc) {
		mg_bk_cmd_error(r->call, err);
		return;
	}
	bool local = mg_bk_cmd_local(r->call);
	/* the proof may have gone while the camera ran: the picture is dropped unsent */
	if (!local && !mg_bk_cmd_output_ok()) {
		psram_free(s->jpeg);
		mg_bk_cmd_error(r->call, "camera output needs this connection's token proof");
		return;
	}
	/* Into Muse's files, the path in the result: link.result's payload reaches Muse as text (the VM's control stream
	 * carries no files), where a picture's base64 is only characters to it. */
	int status = -2;
	uint32_t ms = 0;
	if (!local || mg_bk_cmd_session_open()) {
		status = upload(r->call, s->jpeg, s->len, local ? 0 : UPLOAD_WAIT_MS, &ms);
	}
	if (status == -6) {
		/* taken for the gadget's former owner: not for the new one's files, nor inline */
		psram_free(s->jpeg);
		mg_bk_cmd_error(r->call, "the gadget's owner changed: the picture was dropped");
		return;
	}
	if (status >= 200 && status < 300) {
		BK_LOGI(TAG, "camera.capture: %ux%u, %u bytes, luma %d, saved to Muse's files as %s (upload %u ms)\r\n", s->w,
			s->h, (unsigned)s->len, s->luma, C.up_path, (unsigned)ms);
		size_t cap = 6 * strlen(C.up_path) + 128;   /* every character escaped, and the rest */
		char *p = mg_bk_cmd_alloc(cap);
		size_t k = p ? cam_path_payload(p, cap, C.up_path, s->w, s->h, s->len, s->luma) : 0;
		psram_free(s->jpeg);
		if (!k) {
			mg_bk_cmd_free(p);
			mg_bk_cmd_error(r->call, "not enough memory for the answer");
			return;
		}
		mg_bk_cmd_ok(r->call, p);
		return;
	}
	if (!req_live(r)) {
		/* the call ended or its owner changed meanwhile (an owner change fails its upload with -1): no smaller
		 * pictures for it */
		psram_free(s->jpeg);
		mg_bk_cmd_error(r->call, NOT_LIVE);
		return;
	}
	char why[24];
	const char *w = up_why(status, why, sizeof(why));
	BK_LOGW(TAG, "camera.capture: the upload didn't go (%s, %u ms): sending it inline, under %u KB\r\n", w, (unsigned)ms,
		(unsigned)(CAM_INLINE_MAX / 1024));
	/* inline, small: this picture if it's under CAM_INLINE_MAX, else smaller ones until one is */
	char note[120];
	snprintf(note, sizeof(note), "not saved to your files (%s); sent inline", w);
	for (int i = 0; s->len > CAM_INLINE_MAX; i++) {
		req_t q = *r;
		if (!cam_inline_step(i, &q.w, &q.h, &q.quality)) {
			psram_free(s->jpeg);
			mg_bk_cmd_error(r->call, "the picture couldn't be saved to Muse's files and is too large to send inline");
			return;
		}
		psram_free(s->jpeg);
		const char *e2 = "failed";
		if (capture(&q, s, &e2)) {
			mg_bk_cmd_error(r->call, e2);
			return;
		}
		BK_LOGI(TAG, "camera.capture: inline try %ux%u q %u: %u bytes\r\n", s->w, s->h, q.quality, (unsigned)s->len);
	}
	if (!local && !mg_bk_cmd_output_ok()) {
		psram_free(s->jpeg);
		mg_bk_cmd_error(r->call, "camera output needs this connection's token proof");
		return;
	}
	answer_inline(r->call, s, note);
	psram_free(s->jpeg);
}
#endif /* CONFIG_MG_CAMERA_COMMAND */

static void cam_task(void *arg)
{
	(void)arg;
	for (;;) {
		req_t r;
		if (rtos_pop_from_queue(&C.q, &r, BEKEN_WAIT_FOREVER) != BK_OK) {
			continue;
		}
		C.busy = true;
		shot_t s;
		const char *err = "failed";
		int rc = capture(&r, &s, &err);
		if (rc) {
			C.failures++;
			snprintf(C.last, sizeof(C.last), "failed: %s (%u ms)", err, (unsigned)s.total_ms);
			BK_LOGW(TAG, "capture %ux%u failed: %s (%u ms, %u frames)\r\n", r.w, r.h, err, (unsigned)s.total_ms,
				(unsigned)s.frames);
		} else if (r.kind != REQ_PROBE) {
			uint8_t sha[32];
			char sh[17];
			mglsc_sha256(s.jpeg, s.len, sha);
			hex(sha, 8, sh);
			C.captures++;
			snprintf(C.last, sizeof(C.last), "%ux%u %u bytes sha256 %s... luma %d in %u ms (open %u ms, %u frames, "
				 "exposure %u frames %u ms%s)", s.w, s.h, (unsigned)s.len, sh, s.luma, (unsigned)s.total_ms,
				 (unsigned)s.open_ms, (unsigned)s.frames, (unsigned)s.ae_frames, (unsigned)s.ae_ms,
				 s.ae_settled ? "" : ", not settled");
			BK_LOGI(TAG, "capture %s\r\n", C.last);
		}
		if (r.kind == REQ_PROBE) {
			BK_LOGI("mg.con", "@cam probe %s: sensor %s, id 0x%04x (GC2145 reads 2145) in %u ms\r\n", rc ? err : "ok",
				C.sensor, (unsigned)C.chip_id, (unsigned)s.total_ms);
		}
#if CONFIG_MG_CAMERA_COMMAND
		if (r.kind == REQ_MUSE) {
			muse_answer(&r, rc, &s, err);
		}
#endif
		C.busy = false;
	}
}

static int submit(const req_t *r)
{
	if (C.busy || !C.q) {
		return -1;
	}
	return rtos_push_to_queue(&C.q, (void *)r, 0) == BK_OK ? 0 : -1;
}

#if CONFIG_MG_CAMERA_COMMAND
/* ---- camera.capture ---- */

static void capture_cmd(uint32_t call, const cJSON *params, void *arg)
{
	(void)arg;
	int w = 0, h = 0, q = CAM_DEFAULT_QUALITY;
	const cJSON *jw = cJSON_GetObjectItem(params, "width"), *jh = cJSON_GetObjectItem(params, "height");
	const cJSON *jq = cJSON_GetObjectItem(params, "quality");
	if ((jw && !cJSON_IsNumber(jw)) || (jh && !cJSON_IsNumber(jh)) || (jq && !cJSON_IsNumber(jq))) {
		mg_bk_cmd_error(call, "width, height and quality are numbers");
		return;
	}
	w = jw ? jw->valueint : 0;
	h = jh ? jh->valueint : 0;
	q = jq ? jq->valueint : q;
	if (w < 0 || w > 4096 || h < 0 || h > 4096 || q < 1 || q > 100) {
		mg_bk_cmd_error(call, "width/height 0-4096, quality 1-100");
		return;
	}
	if (!mg_bk_cmd_local(call) && !mg_bk_cmd_output_ok()) {
		mg_bk_cmd_error(call, "camera output needs this connection's token proof");
		return;
	}
	cam_size_t sz = cam_size_pick(w, h);
	req_t r = {.kind = REQ_MUSE, .call = call, .w = sz.w, .h = sz.h, .quality = (uint8_t)q};
	if (submit(&r)) {
		mg_bk_cmd_error(call, "busy: the camera is taking another picture");
	}
	/* answered by the capture task */
}

static const mg_bk_cmd_t CAPTURE = {
	.name = "camera.capture",
	.description = "Take one still picture with the AI Toy's camera. It is saved as a JPEG in your files: the "
		       "payload's path names it (with format, width, height, bytes, and luma: its mean brightness 0-255, "
		       "under about 40 is dark); open that file to see the picture. "
		       "If it can't be saved, a small one comes inline as data_base64 instead. The camera powers only for "
		       "the picture and the toy's eyes show a camera sign meanwhile. Default 640x480; larger takes longer.",
	.params = "{\"optional\":{"
		  "\"width\":{\"type\":\"number\",\"description\":\"pixels: 480, 640 (default), 800, 864, 1280 or 1600\"},"
		  "\"height\":{\"type\":\"number\",\"description\":\"pixels: 320, 480 (default), 720 or 1200\"},"
		  "\"quality\":{\"type\":\"number\",\"description\":\"JPEG quality 1-100 (default 50)\"}}}",
	.timeout_ms = 60000,
	.fn = capture_cmd,
};
#endif /* CONFIG_MG_CAMERA_COMMAND */

/* cam?'s line, without the "@cam ". */
static void cam_status(char *out, size_t cap)
{
	snprintf(out, cap, "%s, sensor %s id 0x%04x, captures %u, failures %u, uploads %u (%u failed), last: %s",
		 C.busy ? "busy" : "off", C.sensor[0] ? C.sensor : "not yet seen", (unsigned)C.chip_id, (unsigned)C.captures,
		 (unsigned)C.failures, (unsigned)C.uploads, (unsigned)C.upload_fails, C.last[0] ? C.last : "none");
}

/* ---- console ---- */

static bool line(const char *l)
{
	if (strncmp(l, "cam", 3) || (l[3] && l[3] != ' ' && l[3] != '?')) {
		return false;
	}
	if (!strcmp(l, "cam?") || !strcmp(l, "cam")) {
		char s[360];
		cam_status(s, sizeof(s));
		BK_LOGI("mg.con", "@cam %s\r\n", s);
		return true;
	}
	if (!strcmp(l, "cam probe")) {
		/* a Nordic UART line's probe goes only for the owner it came under: read before the line's check, so a
		 * change after it leaves the request's stale */
		req_t r = {.kind = REQ_PROBE, .w = CAM_DEFAULT_W, .h = CAM_DEFAULT_H, .quality = CAM_DEFAULT_QUALITY,
			   .bound = mg_bk_console_from_nus(), .gen = mg_bk_setup_owner_gen()};
		if (r.bound && !mg_bk_console_owner_ok()) {
			BK_LOGI("mg.con", "@cam probe: the gadget's owner changed since this line came: refused\r\n");
		} else if (submit(&r)) {
			BK_LOGI("mg.con", "@cam probe error busy\r\n");
		} else {
			BK_LOGI("mg.con", "@cam probe started\r\n");
		}
		return true;
	}
	BK_LOGI("mg.con", "@cam error usage: cam? | cam probe\r\n");
	return true;
}

static void cli_word(char *buf, int len, int argc, char **argv)
{
	(void)buf;
	(void)len;
	char l[160];
	size_t n = 0;
	l[0] = 0;
	for (int i = 0; i < argc && n < sizeof(l) - 1; i++) {
		n += (size_t)snprintf(l + n, sizeof(l) - n, "%s%s", i ? " " : "", argv[i]);
	}
	line(l);
}

static const struct cli_command s_words[] = {
	{"cam", "cam? | cam probe", cli_word},
	{"cam?", "the camera's state", cli_word},
};

void aitoy_camera_start(void)
{
	if (rtos_init_semaphore(&C.got, 1) != BK_OK || rtos_init_semaphore(&C.up_sem, 1) != BK_OK ||
	    rtos_init_queue(&C.q, "cam_q", sizeof(req_t), 2) != BK_OK ||
	    rtos_create_thread(&C.task, CAM_PRIO, "camera", cam_task, CAM_STACK, NULL) != BK_OK) {
		BK_LOGE(TAG, "the camera task didn't start\r\n");
		return;
	}
	power(false);
	cli_register_commands(s_words, sizeof(s_words) / sizeof(s_words[0]));
	mg_bk_console_set_ext(line);
#if CONFIG_MG_CAMERA_COMMAND
	mg_bk_cmd_register(&CAPTURE);
	BK_LOGI(TAG, "camera ready (DVP, powered only while it captures)\r\n");
#else
	BK_LOGI(TAG, "camera ready for the console words; no camera.capture in this build (CONFIG_MG_CAMERA_COMMAND)\r\n");
#endif
}
