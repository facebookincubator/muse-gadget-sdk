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
 * Faces and eye animations from the SD card on the resting eyes (aitoy_ui_set_face_source):
 *   .avi  MJPEG video through the SDK's AVI player (hardware JPEG decoder, then DMA2D to RGB565 in the
 *         panels' byte order): 320x160 = both eyes side by side (left half on the left eye, as the
 *         SDK's dual-screen player splits it), or 160x160 = the same picture on both eyes.
 *   .rgb / .rgb565  a still: raw RGB565, high byte first, 160x160 or 320x160.
 * The decoder runs on its own task, one frame ahead of the UI: the UI's call copies the newest
 * frame and asks for the next, so nothing decodes while the drawn face is up. Every frame's JPEG
 * header is checked before the hardware decodes it, the first frame's too: the player is opened here
 * on the SDK's own buffers and decode steps rather than by its open, which decodes frame 0 itself
 * (ait_jpeg_frame_fix: a frame with one quantization table gets table 1 as its copy). Before the SDK's
 * libavi.a parses a file at all, its RIFF chunks are walked here with every step checked (ait_avi_riff_ok):
 * libavi's own walk loops for good on a chunk length that wraps its offset, or reads past its buffers.
 *
 * One player at a time, whoever asks (the consoles, Muse's eyes.play, the Home Link's pictures): play and stop
 * take E.op, and the Home Link sets its picture under it right after the stop (aitoy_eyes_stop_and). An AVI
 * task owns the SDK's player (a single instance) and E's playback fields until it ends; a stop that times out
 * leaves them with it, and play answers busy until it has ended. The UI's face source is set and cleared under
 * E.lock with E.face saying whether it is this player's: the stop clears it before it waits, and a task that
 * ends late never clears a face someone set since.
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "avi_player.h"
#include "avi_player_jpeg_decode.h"
#include "bk_posix.h"

#include "aitoy_storage.h"
#include "aitoy_ui.h"
#include "ait_avi.h"
#include "ait_jpeg.h"
#include "ait_storage_priv.h"
#include "mg_bk.h"

#define TAG "ait.eyes"
#define EYE_W 160
#define EYE_H 160
#define EYE_BYTES (EYE_W * EYE_H * 2)

/* The hardware decoder reads up to a frame's length plus this much: the pinned SDK programs its read length as
 * length + 2048 (bk_avdk_smp/ap/middleware/soc/common/hal/jpeg_dec_hal.c, jpg_dec_config:
 * jpeg_dec_ll_set_reg0x5a_value(length + 2048)). The frame buffer carries it, zeroed after each frame. */
#define DEC_READ_PAD 2048

/* The SDK's newer AVI parser's limits that its legacy player (used here) doesn't check. */
#define FPS_MIN 0.1
#define FPS_MAX 60.0

static struct {
	beken_mutex_t lock;     /* the frame, and what face_fill reads */
	beken_mutex_t op;       /* one play or stop at a time */
	beken_semaphore_t want;
	volatile bool worker;   /* an AVI task runs: it clears this last, when it has let go of the player and E */
	uint16_t *front;        /* the newest frame: 320x160 (pair) or 160x160 */
	bool pair, avi, loop, playing, stop, eof;
	bool face;              /* face_fill is the UI's face source (under lock) */
	uint32_t period_ms, frames, shown, decoded, errors;
	uint32_t gen;           /* the owner the playing file is the card of: taken in the owner lock that admitted the
				 * play and took the card, published with path under lock */
	char path[96];
} E;

static uint32_t face_fill(uint16_t *left, uint16_t *right, void *arg)
{
	(void)arg;
	rtos_lock_mutex(&E.lock);
	if (E.front) {
		if (E.pair) {
			const uint16_t *src = E.front;
			for (int y = 0; y < EYE_H; y++) {
				memcpy(left + y * EYE_W, src + y * EYE_W * 2, EYE_W * 2);
				memcpy(right + y * EYE_W, src + y * EYE_W * 2 + EYE_W, EYE_W * 2);
			}
		} else {
			memcpy(left, E.front, EYE_BYTES);
			memcpy(right, E.front, EYE_BYTES);
		}
		E.shown++;
	}
	bool more = E.avi && !E.eof;
	uint32_t period = E.period_ms;
	rtos_unlock_mutex(&E.lock);
	if (more) {
		rtos_set_semaphore(&E.want);
		return period;
	}
	return AITOY_UI_FACE_STILL;
}

/* A card file's name, for a log line (ait_owner_log_ok). */
static const char *shown(const char *path)
{
	return ait_owner_log_ok() ? path : "a file on the card";
}

static bool ends_with(const char *s, const char *suf)
{
	size_t a = strlen(s), b = strlen(suf);
	if (a < b) {
		return false;
	}
	for (size_t i = 0; i < b; i++) {
		char c = s[a - b + i];
		if (c >= 'A' && c <= 'Z') {
			c = (char)(c - 'A' + 'a');
		}
		if (c != suf[i]) {
			return false;
		}
	}
	return true;
}

static int load_raw(const char *path)
{
	uint64_t size = 0;
	bool dir = false;
	if (ait_sd_stat(path, &size, &dir) || dir) {
		return -2;
	}
	if (size != EYE_BYTES && size != 2u * EYE_BYTES) {
		BK_LOGW(TAG, "@eyes %s: %u bytes; a raw face is 160x160 or 320x160 RGB565 (51200 or 102400)\r\n",
			shown(path), (unsigned)size);
		return -3;
	}
	uint16_t *buf = psram_malloc((size_t)size);
	if (!buf) {
		return -4;
	}
	int fd = open(path, O_RDONLY);
	int n = fd >= 0 ? read(fd, buf, (uint32_t)size) : -1;
	if (fd >= 0) {
		close(fd);
	}
	if (n != (int)size) {
		psram_free(buf);
		return -5;
	}
	rtos_lock_mutex(&E.lock);
	E.front = buf;
	E.pair = size == 2u * EYE_BYTES;
	E.avi = false;
	E.frames = 1;
	rtos_unlock_mutex(&E.lock);
	return 0;
}

static int riff_read(void *ctx, uint32_t off, void *buf, uint32_t n)
{
	int fd = *(const int *)ctx;
	return lseek(fd, (off_t)off, SEEK_SET) == (off_t)off && read(fd, buf, n) == (int)n ? 0 : -1;
}

/* The file's RIFF chunks walked as libavi walks them, every step checked, before AVI_open_input_file. */
static bool riff_ok(const char *path)
{
	uint64_t size = 0;
	bool dir = false;
	if (ait_sd_stat(path, &size, &dir) || dir) {
		return false;
	}
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return false;
	}
	bool ok = ait_avi_riff_ok(riff_read, &fd, size);
	close(fd);
	return ok;
}

/* The legacy player allocates from the header and reads each frame into a fixed AVI_VIDEO_MAX_JPEG_FRAME_LEN buffer
 * with the index's length as the limit: so the file is checked first, as the SDK's newer parser checks it: MJPEG,
 * the eyes' size, a frame rate, and every frame's length within the buffer. The player reads the next frame instead
 * of an empty one, once: so no empty frame is last or followed by another. Each frame's header is checked as it's
 * decoded (frame_decode). The RIFF walk (riff_ok) comes first. 0, -3 (size) or -6. */
static int avi_check(const char *path)
{
	if (!riff_ok(path)) {
		return -6;   /* never parsed by libavi */
	}
	avi_t *a = AVI_open_input_file(path, 1, AVI_MEM_PSRAM);
	if (!a) {
		return -6;
	}
	int rc = 0;
	const char *codec = AVI_video_compressor(a);
	long n = AVI_video_frames(a);
	int w = AVI_video_width(a), h = AVI_video_height(a);
	double fps = AVI_video_frame_rate(a);
	if (!codec || (strncmp(codec, "MJPG", 4) && strncmp(codec, "mjpg", 4)) || n <= 0 || !(fps > 0)) {
		rc = -6;
	} else if (!((w == 2 * EYE_W || w == EYE_W) && h == EYE_H)) {
		BK_LOGW(TAG, "@eyes %s: %dx%d; eyes videos are 320x160 (both eyes) or 160x160\r\n", shown(path), w, h);
		rc = -3;
	}
	long prev = -1;
	for (long i = 0; !rc && i < n; i++) {
		long len = -1;
		if (AVI_set_video_read_index(a, i, &len) != 0 || len < 0 || len > AVI_VIDEO_MAX_JPEG_FRAME_LEN ||
		    (len == 0 && (i == n - 1 || prev == 0))) {
			rc = -6;
		}
		prev = len;
	}
	AVI_close(a);
	return rc;
}

/* The player's parse step for the frame at h->pos, with the frame checked between its read and its decode: the
 * frame (the next one when that one is empty, as the player reads it; that one mustn't be empty too) is read whole
 * into the player's buffer, and the hardware decodes it only as ait_jpeg_frame_fix passes it (table 1 supplied inside
 * the buffer when the frame has table 0 alone). The frames it used (1 or 2), or 0: refused, nothing decoded. */
static uint32_t frame_decode(bk_avi_player_t *h)
{
	long len = 0;
	uint32_t used = 0;
	while (len == 0 && used < 2) {
		if (h->pos + used >= h->video_num || AVI_set_video_read_index(h->avi, (long)(h->pos + used), &len) != 0 ||
		    len < 0 || len > AVI_VIDEO_MAX_JPEG_FRAME_LEN) {
			return 0;
		}
		used++;
	}
	size_t n = 0;
	if (len == 0 || AVI_read_next_video_frame(h->avi, (char *)h->video_frame, len) != len ||
	    !(n = ait_jpeg_frame_fix(h->video_frame, (size_t)len, AVI_VIDEO_MAX_JPEG_FRAME_LEN, (uint32_t)h->avi->width,
				     (uint32_t)h->avi->height))) {
		return 0;
	}
	memset(h->video_frame + n, 0, DEC_READ_PAD);   /* what the decoder reads past it: nothing of an earlier frame */
	h->video_len = (uint32_t)n;
	return avi_player_jpeg_hw_decode_start(h) == BK_OK ? used : 0;
}

/* The player, as the SDK's bk_avi_player_open sets it up (RGB565 in the panels' byte order, one buffer of
 * AVI_VIDEO_MAX_JPEG_FRAME_LEN for a frame, here with the decoder's read past it, DEC_READ_PAD; the decoder and its
 * DMA2D), with frame 0 decoded through frame_decode:
 * the SDK's open decodes it unchecked. 0 with *out and *used (the frames frame 0's decode took), -4 (no memory) or -6
 * (the file didn't open, or frame 0, frame 1 when 0 is empty, was refused). */
static bk_avi_player_t s_player;
static bool s_dec_up;

static void player_close(bk_avi_player_t *h)
{
	if (s_dec_up) {
		avi_player_jpeg_hw_decode_deinit(h->output_format);
		s_dec_up = false;
	}
	if (h->avi) {
		AVI_close(h->avi);
	}
	if (h->video_frame) {
		psram_free(h->video_frame);
	}
	if (h->framebuffer) {
		psram_free(h->framebuffer);
	}
	memset(h, 0, sizeof(*h));
}

static int player_open(const char *path, bk_avi_player_t **out, uint32_t *used)
{
	bk_avi_player_t *h = &s_player;
	memset(h, 0, sizeof(*h));
	h->avi = AVI_open_input_file(path, 1, AVI_MEM_PSRAM);
	if (!h->avi) {
		return -6;
	}
	h->video_num = (uint32_t)AVI_video_frames(h->avi);
	h->frame_size = (uint32_t)(h->avi->width * h->avi->height * 2);
	h->output_format = AVI_PLAYER_OUTPUT_FORMAT_RGB565;
	h->swap_flag = true;   /* the panels take the high byte first (AIT_FB_SWAP) */
	h->video_frame = psram_malloc(AVI_VIDEO_MAX_JPEG_FRAME_LEN + DEC_READ_PAD);
	h->framebuffer = psram_malloc(h->frame_size);
	if (!h->video_frame || !h->framebuffer ||
	    avi_player_jpeg_hw_decode_init(h->output_format, (uint32_t)h->avi->width) != BK_OK) {
		player_close(h);
		return -4;
	}
	s_dec_up = true;
	if (!(*used = frame_decode(h))) {
		player_close(h);
		return -6;
	}
	*out = h;
	return 0;
}

/* Under E.lock: the UI's face source goes back to the drawn eyes, if it is still this player's. */
static void clear_face(void)
{
	if (E.face) {
		aitoy_ui_clear_face_source(face_fill);
		E.face = false;
	}
}

static void eyes_task(beken_thread_arg_t arg)
{
	(void)arg;
	bk_avi_player_t *h = NULL;
	uint32_t first = 0;
	int rc = avi_check(E.path);
	if (rc == 0) {
		rc = player_open(E.path, &h, &first);
	}
	if (rc == -6) {
		BK_LOGW(TAG, "@eyes %s: not an AVI the player opens (well-formed RIFF chunks, MJPEG video, baseline frames "
			     "of the video's size up to 100 KB: docs/storage.md)\r\n", shown(E.path));
	}
	if (rc) {
		goto out;
	}
	int w = (int)h->avi->width, ht = (int)h->avi->height;
	double fps = h->avi->fps;
	fps = !(fps >= FPS_MIN) ? FPS_MIN : fps > FPS_MAX ? FPS_MAX : fps;
	uint16_t *front = psram_malloc(h->frame_size);
	if (!front) {
		rc = -4;
		goto out;
	}
	/* frame 0 (or 1) was decoded by the open */
	memcpy(front, h->framebuffer, h->frame_size);
	rtos_lock_mutex(&E.lock);
	E.front = front;
	E.pair = w == 2 * EYE_W;
	E.avi = true;
	E.frames = h->video_num;
	E.period_ms = (uint32_t)(1000.0 / fps + 0.5);
	E.eof = h->video_num <= first;
	if (!E.stop) {          /* a stop that came meanwhile has already cleared the face */
		aitoy_ui_set_face_source(face_fill, NULL);
		E.face = true;
	}
	rtos_unlock_mutex(&E.lock);
	h->pos = first;
	BK_LOGI(TAG, "@eyes playing %s: %dx%d, %u frames at %u fps%s\r\n", shown(E.path), w, ht, (unsigned)h->video_num,
		(unsigned)(fps + 0.5), E.loop ? ", looping" : "");
	while (!E.stop) {
		rtos_get_semaphore(&E.want, 1000);
		if (E.stop) {
			break;
		}
		if (E.eof) {
			continue;
		}
		if (h->pos >= h->video_num) {
			if (!E.loop) {
				E.eof = true;
				continue;
			}
			h->pos = 0;
		}
		uint32_t used = frame_decode(h);
		if (!used) {
			E.errors++;
			h->pos++;
			continue;
		}
		h->pos += used;
		E.decoded++;
		rtos_lock_mutex(&E.lock);
		memcpy(E.front, h->framebuffer, h->frame_size);
		rtos_unlock_mutex(&E.lock);
	}
out:
	rtos_lock_mutex(&E.lock);
	clear_face();
	if (E.front) {
		psram_free(E.front);
		E.front = NULL;
	}
	rtos_unlock_mutex(&E.lock);
	if (h) {
		player_close(h);
	}
	if (rc) {
		BK_LOGW(TAG, "@eyes stopped (%d)\r\n", rc);
	} else {
		BK_LOGI(TAG, "@eyes stopped: %u frames decoded, %u shown, %u errors\r\n", (unsigned)E.decoded,
			(unsigned)E.shown, (unsigned)E.errors);
	}
	E.playing = false;
	aitoy_sd_release("eyes");
	E.worker = false;   /* the last touch of E: a play may start now */
	rtos_delete_thread(NULL);
}

void ait_eyes_init(void)
{
	if (E.op) {
		return;
	}
	if (rtos_init_mutex(&E.lock) != BK_OK || rtos_init_semaphore(&E.want, 1) != BK_OK ||
	    rtos_init_mutex(&E.op) != BK_OK) {
		BK_LOGE(TAG, "no mutex: faces from the card are off\r\n");
	}
}

/* Under E.op: nothing plays now (true), or the AVI task hasn't ended within the wait (false: it keeps the
 * player and E, and lets them go itself). */
static bool stop_locked(void)
{
	if (E.worker) {
		rtos_lock_mutex(&E.lock);
		E.stop = true;
		clear_face();
		rtos_unlock_mutex(&E.lock);
		rtos_set_semaphore(&E.want);
		for (int i = 0; i < 100 && E.worker; i++) {
			rtos_delay_milliseconds(20);
		}
		return !E.worker;
	}
	if (!E.playing) {
		return true;
	}
	/* a still */
	rtos_lock_mutex(&E.lock);
	clear_face();
	if (E.front) {
		psram_free(E.front);
		E.front = NULL;
	}
	rtos_unlock_mutex(&E.lock);
	E.playing = false;
	aitoy_sd_release("eyes");
	BK_LOGI(TAG, "@eyes stopped\r\n");
	return true;
}

static int play_locked(const char *full, bool loop)
{
	if (!stop_locked()) {
		BK_LOGW(TAG, "@eyes the last animation hasn't stopped yet\r\n");
		return -9;
	}
	/* a Nordic UART line's or a Muse call's play only while the owner it came under holds, checked as it takes the
	 * card */
	mg_bk_setup_owner_lock();
	int r = !ait_job_owner_ok() ? -20 : aitoy_sd_acquire("eyes") ? 0 : -7;
	uint32_t gen = mg_bk_setup_owner_gen();   /* the owner this play was admitted for, before a change can land */
	mg_bk_setup_owner_unlock();
	if (r) {
		if (r == -7) {
			BK_LOGW(TAG, "@eyes the card isn't mounted\r\n");
		}
		return r;
	}
	rtos_lock_mutex(&E.lock);
	memset(&E.path, 0, sizeof(E.path));
	snprintf(E.path, sizeof(E.path), "%s", full);
	E.gen = gen;
	rtos_unlock_mutex(&E.lock);
	E.loop = loop;
	E.stop = false;
	E.eof = false;
	E.decoded = E.shown = E.errors = 0;
	E.playing = true;
	if (ends_with(full, ".rgb") || ends_with(full, ".rgb565")) {
		r = load_raw(full);
		if (r) {
			E.playing = false;
			aitoy_sd_release("eyes");
			return r;
		}
		BK_LOGI(TAG, "@eyes showing %s (%s)\r\n", shown(full),
			E.pair ? "320x160, one picture per eye" : "160x160 on both eyes");
		rtos_lock_mutex(&E.lock);
		aitoy_ui_set_face_source(face_fill, NULL);
		E.face = true;
		rtos_unlock_mutex(&E.lock);
		return 0;
	}
	beken_thread_t t;
	E.worker = true;
	if (rtos_create_thread(&t, AIT_PRIO_EYES, "ait_eyes", eyes_task, 4096, NULL) != BK_OK) {
		E.worker = false;
		E.playing = false;
		aitoy_sd_release("eyes");
		return -8;
	}
	return 0;
}

int aitoy_eyes_play(const char *path, bool loop)
{
	char full[96];
	if (!E.op) {
		return -1;
	}
	if (!aitoy_sd_path(path, full, sizeof(full))) {
		return -2;
	}
	rtos_lock_mutex(&E.op);
	int r = play_locked(full, loop);
	rtos_unlock_mutex(&E.op);
	return r;
}

bool aitoy_eyes_stop(void)
{
	return aitoy_eyes_stop_and(NULL, NULL);
}

bool aitoy_eyes_stop_and(void (*then)(void *arg), void *arg)
{
	if (!E.op) {
		if (then) {
			then(arg);   /* no player at all */
		}
		return true;
	}
	rtos_lock_mutex(&E.op);
	bool ok = stop_locked();
	if (ok && then) {
		then(arg);
	}
	rtos_unlock_mutex(&E.op);
	return ok;
}

bool aitoy_eyes_status(char *line, size_t cap)
{
	if (!E.playing) {
		snprintf(line, cap, "idle");
		return false;
	}
	/* the file's name only while its owner is the gadget's: a play that outlived an owner change shows none. Read
	 * in the owner lock, so no change lands between the check and the line. */
	mg_bk_setup_owner_lock();
	rtos_lock_mutex(&E.lock);
	bool mine = E.gen == mg_bk_setup_owner_gen();
	snprintf(line, cap, "%s %s: %s, %u frames, %u decoded, %u shown%s", E.avi ? "playing" : "showing",
		 mine ? E.path : "an earlier owner's file", E.pair ? "320x160" : "160x160", (unsigned)E.frames,
		 (unsigned)E.decoded, (unsigned)E.shown, E.avi ? (E.loop ? ", looping" : E.eof ? ", at the end" : "") : "");
	rtos_unlock_mutex(&E.lock);
	mg_bk_setup_owner_unlock();
	return true;
}
