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
 * AI Toy (AIT1) eyes UI: the avatar's two eyes on the board's two round
 * 160x160 panels, as one character. The protocol side sets states and live
 * values; the UI task draws only when something visible changes.
 *
 * All calls are safe from any task; none of them block on the panels except
 * aitoy_ui_wait_mic_dot() and aitoy_ui_wait_camera().
 */
#ifndef AITOY_UI_H
#define AITOY_UI_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	AITOY_UI_BOOT = 0,      /* eyes open (the boot splash), then idle */
	AITOY_UI_NOT_SET_UP,    /* one eye shows "Add in Muse app" and the name */
	AITOY_UI_PAIR_CONFIRM,  /* "Pair with Muse?": press the confirm key */
	AITOY_UI_PAIRED,        /* the confirm screen's done state, then idle */
	AITOY_UI_CONNECTING,    /* set up, no app ready: idle eyes that look around */
	AITOY_UI_IDLE,          /* slow blinks, an occasional glance; nothing redrawn in between */
	AITOY_UI_LISTENING,     /* attentive; eyes follow the mic level */
	AITOY_UI_THINKING,      /* looking up and aside, slowly */
	AITOY_UI_SPEAKING,      /* pulses with the speaker level */
	AITOY_UI_FINISHED,      /* a happy squint, then idle */
	AITOY_UI_ERROR,         /* a short worried shake, then idle */
	AITOY_UI_OFF,           /* power-off accepted: eyes shut at once, panels dark */
	AITOY_UI_STATE_COUNT,
} aitoy_ui_state_t;

/* Long key gestures the screen shows progress for. */
typedef enum {
	AITOY_UI_HOLD_NONE = 0,
	AITOY_UI_HOLD_POWER_OFF,
	AITOY_UI_HOLD_RESET_PAIRING,
} aitoy_ui_hold_t;

/* Brings up both panels, the backlight and the UI task, and shows BOOT.
 * LDO_3V3 must already be on. Returns 0 on success. */
int aitoy_ui_init(void);

void aitoy_ui_set_state(aitoy_ui_state_t state);
aitoy_ui_state_t aitoy_ui_get_state(void);

/* Live level 0-100: the mic level while listening, the speaker level while
 * speaking. Call it as often as levels arrive (10-50 Hz is plenty). */
void aitoy_ui_set_level(int level);

/* The camera indicator (a camera on a green disc, right eye), exactly while the camera is powered. It
 * lights a dark screen and keeps it on. aitoy_ui_wait_camera() blocks until it is on a lit panel (or
 * timeout_ms). */
void aitoy_ui_set_camera(bool on);
bool aitoy_ui_wait_camera(uint32_t timeout_ms);
/* The red mic dot (left eye), exactly while the mic captures for the app. It lights a dark screen and
 * keeps it on. */
void aitoy_ui_set_mic(bool capturing);
/* Blocks until a frame with the dot has gone to a lit panel, or timeout_ms.
 * Returns true when the dot is visible; outbound audio waits for it. */
bool aitoy_ui_wait_mic_dot(uint32_t timeout_ms);

/* Link: Bluetooth link to a phone up (else advertising) and the device token
 * stored (set up). The status line's Bluetooth glyph follows ble_linked. */
void aitoy_ui_set_link(bool ble_linked, bool set_up);
/* The name the phone lists, "AIT1-XXXXXX" (the BLE name without MuseGadget-). */
void aitoy_ui_set_name(const char *name);

/* Status line. percent < 0 hides the battery; charger = external power present. */
void aitoy_ui_set_battery(int percent, bool charger);
/* Speaker volume 0-100: 0 shows the muted glyph in the link slot. */
void aitoy_ui_set_volume(int volume);
/* Wi-Fi (docs/wifi.md): 0 off or not joined, 1 joining, 2 joined; rssi in dBm sets the bars. The link slot
 * shows the link in use: Bluetooth while a phone is linked, else Wi-Fi when joined (flashing while joining),
 * else the advertising Bluetooth flash. */
void aitoy_ui_set_wifi(int wifi, int rssi);

/* A brief caption on the right eye ("Connecting", "Open Muse app", "Hold to
 * talk", "Try again"...); ms 0 uses the default 2.5 s; NULL clears it. */
void aitoy_ui_caption(const char *text, uint32_t ms);
/* Whether a caption of text shows it whole (no cut): what a longer text's pages are broken by. */
bool aitoy_ui_caption_fits(const char *text);
/* A warning that owns the screen ("Installing, don't remove", "Restarting"), on the right eye for ms (0: 2.5 s; NULL
 * clears it): over every face, captions, a hold ring and a pairing prompt. A prompt waits under it, not drawn and so not
 * armed; a ring it covers, or one that starts under it, is spent until its gesture ends. It lights a dark screen and
 * keeps it on. */
void aitoy_ui_warning(const char *text, uint32_t ms);
/* A warning is up now (whatever the screen): nothing else on the right eye is seen meanwhile. */
bool aitoy_ui_warning_up(void);
/* A key tap that sends nothing: the happy bounce (idle, connecting and not set up faces only). */
void aitoy_ui_bounce(void);
/* The ring of a long gesture held held_ms so far of total_ms: it keeps
 * filling by itself until AITOY_UI_HOLD_NONE (or total_ms 0) hides it, and it
 * lights a dark screen. */
void aitoy_ui_set_hold(aitoy_ui_hold_t kind, uint32_t held_ms, uint32_t total_ms);
/* That ring: 1 on the lit right eye, 0 not yet, -1 spent: it was covered (a pairing prompt or a warning over it, from
 * before its first frame on), or it was there and left (a dark screen, a failed frame). A spent ring stays off until
 * AITOY_UI_HOLD_NONE. */
int aitoy_ui_hold_shown(void);
/* The toy's tilt: both eyes ease (250 ms) toward this offset, px (+x the person's right, +y down; at most
 * 12 x 10), on the resting and turn faces only (not prompts, text or boot). 0, 0 looks straight out. */
void aitoy_ui_set_gaze(float x, float y);
/* The key named by the pair prompt ("S3"); NULL or "": any key. */
void aitoy_ui_set_confirm_key(const char *key_name);
/* A pairing prompt is up (Link setup's "press to pair"): PAIR_CONFIRM's screens over every face while on (the state
 * underneath goes on; only a warning covers it), and it lights a dark screen. aitoy_ui_prompt_shown(): 1 once a
 * frame of it completed on both lit panels; 0 not yet; -1 it was there and left (a warning over it, a frame that
 * didn't reach the panel), 1 again once a frame of it lands again. aitoy_ui_set_prompt_seq(): Link setup's showing
 * (mgls_prompt_seq(), 0 while none can be confirmed); while the prompt is on the lit panels (1) the keys take it as the
 * board's shown (aitoy_keys_show), and 0 otherwise, in the same step as each change. */
void aitoy_ui_set_prompt(bool on);
void aitoy_ui_set_prompt_seq(uint32_t seq);
int aitoy_ui_prompt_shown(void);

/* Screen power and backlight brightness 1-100. Off puts both panels to sleep
 * and stops all drawing, except while the mic dot, the camera indicator, a
 * pairing prompt or a warning is due: they turn the screen on and keep it on.
 * A hold ring turns it back on. */
void aitoy_ui_screen(bool on);
void aitoy_ui_set_brightness(int percent);
bool aitoy_ui_screen_is_on(void);

/* An outside picture standing in for the drawn eyes while the face rests (IDLE, or CONNECTING with no phone linked,
 * with nothing over it):
 * an avatar or an animation from the SD card (docs/storage.md). The UI task calls fn when it draws:
 * fn copies each eye's picture into left and right (AIT_W x AIT_H RGB565, the panels' byte order) and
 * returns the ms to its next picture (AITOY_UI_FACE_STILL: none). The status line, the mic dot and the
 * camera indicator draw over it; every other face (listening, prompts, captions, rings, a bounce, off)
 * is the drawn one. The UI keeps the pictures in two buffers of its own (2 x 51,200 B of PSRAM, taken the
 * first time a face source draws).
 * NULL goes back to the drawn eyes. */
typedef uint32_t (*aitoy_ui_face_fn)(uint16_t *left, uint16_t *right, void *arg);
#define AITOY_UI_FACE_STILL 0xFFFFFFFFu
void aitoy_ui_set_face_source(aitoy_ui_face_fn fn, void *arg);
/* Back to the drawn eyes only if fn is still the face source: a source never clears another's face set since. */
void aitoy_ui_clear_face_source(aitoy_ui_face_fn fn);

/* Frame costs since the last reset, in microseconds: render (both panels) and
 * flush (the panels' DMA, which run in parallel). */
typedef struct {
	uint32_t frames;
	uint32_t skipped;       /* frames due but identical to the last one */
	uint32_t render_us_avg, render_us_max;
	uint32_t flush_us_avg, flush_us_max;
	uint32_t panels_sent;
} aitoy_ui_stats_t;
void aitoy_ui_get_stats(aitoy_ui_stats_t *out);
void aitoy_ui_reset_stats(void);

/* The "ui" console command's words (a release build refuses the bench build words). */
int aitoy_ui_console(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif
