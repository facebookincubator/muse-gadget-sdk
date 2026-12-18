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
 * The AI Toy's wiring: the Muse Gadget state drives the eyes (aitoy_ui),
 * and the three keys drive Link setup, talk and volume (docs/ui.md):
 *   S2 (P12, the wake key)  talk: hold to talk (the audio path's hold rule); a tap bounces
 *   S1                      volume down; held 10 s alone: reset pairing
 *   S3                      volume up; the confirm key on prompts
 *   S1 + S3                 held 3 s: power off (the ring from 0.6 s; aitoy_power_off)
 * A pairing prompt takes a press once it is on the lit eyes: any key confirms a first setup's ("Press any key to
 * pair"), only S3 a re-setup's ("Press S3 to pair"; S1 and S2 dismiss it). A long gesture whose ring a prompt or
 * anything else covered does nothing at its end, and its keys count for nothing until they're up. Any key stops a
 * vibration test that plays (and is spent on it).
 */
#include <stdio.h>

#include <components/log.h>
#include <os/os.h>

#include "aitoy_keys.h"
#include "aitoy_ui.h"
#include "mg_link_setup.h"
#include "mgcommands.h"

#include "mg_bk.h"
#include "mg_bk_priv.h"
#include "mg_press_src.h"

#define TAG "mg.board"

#define VOLUME_STEP 10
#define TAP_MS 250
#define SHORT_MS 600
#define RESET_PAIRING_MS 10000
#define RING_FROM_MS 3000
#define POWER_RING_MS 600
#define POWER_OFF_MS 3000
#define CHORD ((uint8_t)(1u << AITOY_KEY_S1 | 1u << AITOY_KEY_S3))

static uint8_t s_consumed;   /* keys whose press belongs to setup or a long gesture, ignored until up */
static int s_chord_key = -1;  /* the key whose press completed S1 + S3: its hold marks time the power off */
static volatile bool s_listening;
static volatile uint8_t s_assist = mg_assistant_state_idle;
static volatile bool s_ui_on;
static volatile int8_t s_wifi;
static volatile int16_t s_wifi_rssi;

static void setup_cue(int ev);

static bool turn_state(aitoy_ui_state_t st)
{
	return st == AITOY_UI_LISTENING || st == AITOY_UI_THINKING || st == AITOY_UI_SPEAKING ||
	       st == AITOY_UI_FINISHED || st == AITOY_UI_ERROR;
}

static void refresh(void)
{
	if (!s_ui_on) {
		return;
	}
	aitoy_ui_set_link(mg_bk_connected(), mg_bk_set_up());
	aitoy_ui_state_t cur = aitoy_ui_get_state();
	if (cur == AITOY_UI_PAIRED || cur == AITOY_UI_BOOT) {
		return;   /* they go idle on their own; the next change lands after */
	}
	if (s_listening) {
		aitoy_ui_set_state(AITOY_UI_LISTENING);
	} else if (!mg_bk_set_up()) {
		aitoy_ui_set_state(AITOY_UI_NOT_SET_UP);
		if (mg_bk_setup_storage_fault() && !aitoy_ui_warning_up()) {
			aitoy_ui_warning("Storage fault", 10000);   /* can't be set up (docs/storage.md) */
		}
	} else if (!mg_bk_ready()) {
		aitoy_ui_set_state(AITOY_UI_CONNECTING);
	} else if (!turn_state(cur) || cur == AITOY_UI_LISTENING) {
		aitoy_ui_set_state(AITOY_UI_IDLE);
	}
}

void mg_bk_ui_link_changed(void)
{
	refresh();
}

/* The prompt names the key that confirms it: S3 on a re-setup, any key on a first setup (mg_bk_setup_press). */
void mg_bk_ui_prompt(bool on)
{
	if (!s_ui_on) {
		return;
	}
	if (on) {
		aitoy_ui_set_confirm_key(mg_bk_set_up() ? "S3" : NULL);
	}
	aitoy_ui_set_prompt(on);
}

/* Under mg_lock, after each poll: the eyes hear only a change. Without them the keys never take a showing, so no press
 * confirms (fail closed). */
void mg_bk_ui_prompt_seq(uint32_t seq)
{
	static uint32_t told;
	if (s_ui_on && seq != told) {
		told = seq;
		aitoy_ui_set_prompt_seq(seq);
	}
}

int mg_bk_ui_prompt_shown(void)
{
	return s_ui_on ? aitoy_ui_prompt_shown() : 0;
}

void mg_bk_ui_setup_event(int ev)
{
	setup_cue(ev);
	if (!s_ui_on) {
		return;
	}
	if (ev == MGLS_EV_CONFIRMED) {
		aitoy_ui_set_state(AITOY_UI_PAIRED);
	}
}

/* One tap when the physical confirmation registers (even with the eyes off). */
static void setup_cue(int ev)
{
	if (ev == MGLS_EV_CONFIRMED) {
		aitoy_haptics_setup_cue();
	}
}

void mg_bk_ui_assistant_state(uint8_t state)
{
	mg_bk_audio_assistant_state(state);
	s_assist = state;   /* responding holds Wi-Fi's reconnects and scans back (mg_bk_turn_streaming) */
	if (!s_ui_on || s_listening) {
		return;
	}
	switch (state) {
	case mg_assistant_state_thinking:
		aitoy_ui_set_state(AITOY_UI_THINKING);
		break;
	case mg_assistant_state_responding:
		aitoy_ui_set_state(AITOY_UI_SPEAKING);
		break;
	case mg_assistant_state_done:
		aitoy_ui_set_state(AITOY_UI_FINISHED);
		break;
	case mg_assistant_state_error:
		aitoy_ui_set_state(AITOY_UI_ERROR);
		break;
	default:
		if (turn_state(aitoy_ui_get_state())) {
			aitoy_ui_set_state(AITOY_UI_IDLE);
		}
		refresh();
		break;
	}
}

void mg_bk_ui_listening(bool on)
{
	aitoy_leds_mic(on);   /* the red LED with the mic dot */
	s_listening = on;
	if (!s_ui_on) {
		return;
	}
	aitoy_ui_set_mic(on);
	/* After stop_mic the device shows thinking on its own (mgcommands.h assistant_state). */
	aitoy_ui_set_state(on ? AITOY_UI_LISTENING : mg_bk_ready() ? AITOY_UI_THINKING : AITOY_UI_IDLE);
}

void mg_bk_ui_level(int level)
{
	if (s_ui_on) {
		aitoy_ui_set_level(level);
	}
}

/* A firmware update's progress on the eyes. */
void mg_bk_ui_update(uint8_t phase, uint8_t pct)
{
	char s[20];
	if (!s_ui_on) {
		return;
	}
	switch (phase) {
	case MG_BK_UPDATE_RECEIVING:
		if (!aitoy_ui_screen_is_on()) {
			aitoy_ui_screen(true);
		}
		snprintf(s, sizeof(s), "Updating %u%%", pct);
		aitoy_ui_caption(s, 3000);
		break;
	case MG_BK_UPDATE_INSTALLING:
		aitoy_ui_warning("Installing, don't remove", 3000);   /* owns the screen: a pair prompt or a ring waits */
		break;
	case MG_BK_UPDATE_RESTARTING:
		aitoy_ui_warning("Restarting", 60000);
		break;
	default:
		aitoy_ui_warning(NULL, 0);
		aitoy_ui_caption("Update stopped", 3000);
		break;
	}
}

void mg_bk_ui_assistant_unproven(void)
{
	if (s_assist == mg_assistant_state_responding) {
		s_assist = mg_assistant_state_idle;   /* the eyes keep their own timer */
	}
}

/* A voice turn streams: the mic is open for the app, or Muse is answering. */
bool mg_bk_turn_streaming(void)
{
	return s_listening || s_assist == mg_assistant_state_responding;
}

void mg_bk_ui_wifi(int wifi, int rssi)
{
	s_wifi = (int8_t)wifi;
	s_wifi_rssi = (int16_t)rssi;
	if (s_ui_on) {
		aitoy_ui_set_wifi(wifi, rssi);
	}
}

/* A speaker change: stored, reported to the app, shown (the keys, and Muse's voice.configure, mg_bk.h). */
void mg_bk_volume_changed(uint8_t v)
{
	mg_bk_set_speaker_volume(v, true);
	mg_lock();
	mg_proto_report_setting(mg_proto_get(), mg_setting_parameter_speaker_volume);
	mg_unlock();
	aitoy_ui_set_volume(v);
}

static void volume_step(int delta)
{
	int v = (int)mg_bk_speaker_volume() + delta;
	v = v < 0 ? 0 : v > 100 ? 100 : v;
	mg_bk_volume_changed((uint8_t)v);
	BK_LOGI(TAG, "volume %d\r\n", v);
}

static void on_key(const aitoy_key_info_t *k, void *arg)
{
	(void)arg;
	uint8_t bit = (uint8_t)(1u << k->key);
	if (k->event == AITOY_KEY_DOWN) {
		mg_cmd_user_action();   /* a press may lead to an agent action: the device session for a while */
		int role = k->key == AITOY_KEY_S2 ? MG_BK_KEY_TALK : k->key == AITOY_KEY_S3 ? MG_BK_KEY_CONFIRM : MG_BK_KEY_OTHER;
		if (mg_bk_setup_press(role, k->up_seq)) {
			s_consumed |= bit;
			return;
		}
		if (aitoy_haptics_key()) {
			s_consumed |= bit;
			return;
		}
		/* the app's start_mic rule: a press of our own (one spent on a prompt or a vibration test isn't) */
		mg_lock();
		mg_proto_press(mg_proto_get(), MG_PRESS_SRC_KEY);
		mg_unlock();
		if (k->down_mask == CHORD) {
			s_chord_key = k->key;   /* S1 + S3 (the ring shows the hold) */
			s_consumed |= CHORD;    /* neither key's own press counts: no volume step, no reset ring */
			aitoy_ui_set_hold(AITOY_UI_HOLD_NONE, 0, 0);
			return;
		}
		if (k->key == AITOY_KEY_S2) {
			mg_bk_audio_talk(true, k->t_ms);
		}
		return;
	}
	bool end = k->event == AITOY_KEY_UP || k->event == AITOY_KEY_STUCK;
	if (s_chord_key >= 0 && (bit & CHORD)) {
		if (end) {
			s_chord_key = -1;   /* a key let go before 3 s: no power off */
			aitoy_ui_set_hold(AITOY_UI_HOLD_NONE, 0, 0);
		} else if ((int)k->key == s_chord_key && k->event == AITOY_KEY_HOLD && k->down_mask == CHORD) {
			if (k->held_ms >= POWER_OFF_MS) {
				bool shown = aitoy_ui_hold_shown() > 0;   /* its ring on the eyes all along */
				s_chord_key = -1;
				aitoy_ui_set_hold(AITOY_UI_HOLD_NONE, 0, 0);
				if (!shown) {
					BK_LOGI(TAG, "S1+S3 held 3 s, its ring covered or never shown: no power off\r\n");
				} else {
					BK_LOGI(TAG, "S1+S3 held 3 s: power off\r\n");
					aitoy_power_off(0);
				}
			} else if (k->held_ms >= POWER_RING_MS) {
				aitoy_ui_set_hold(AITOY_UI_HOLD_POWER_OFF, k->held_ms, POWER_OFF_MS);
			}
		}
	}
	if (s_consumed & bit) {
		if (end) {
			s_consumed &= (uint8_t)~bit;
		}
		return;
	}
	if (k->key == AITOY_KEY_S2) {
		if (end) {
			mg_bk_audio_talk(false, k->t_ms);
			if (k->event == AITOY_KEY_UP && k->held_ms < TAP_MS) {
				aitoy_ui_bounce();
			}
		} else if (k->event == AITOY_KEY_HOLD) {
			mg_bk_audio_talk_held(k->t_ms, k->held_ms);
		}
		return;
	}
	if (k->key == AITOY_KEY_S1 && k->event == AITOY_KEY_HOLD && k->down_mask == bit) {
		if (k->held_ms >= RESET_PAIRING_MS) {
			bool shown = aitoy_ui_hold_shown() > 0;   /* its ring on the eyes all along */
			aitoy_ui_set_hold(AITOY_UI_HOLD_NONE, 0, 0);
			s_consumed |= bit;
			if (!shown) {
				BK_LOGI(TAG, "S1 held 10 s, its ring covered or never shown: no reset\r\n");
				return;
			}
			BK_LOGI(TAG, "S1 held 10 s: reset pairing\r\n");
			mg_lock();
			int rc = mg_bk_setup_reset();
			mg_unlock();
			if (rc == -2) {
				/* refused (the setup log says why: a settings copy that can't be read, a record that didn't take):
				 * shown on the eyes, so the hold doesn't look as if it did nothing */
				BK_LOGW(TAG, "S1 reset refused: the setup stays\r\n");
				aitoy_ui_warning("Reset not done", 3000);
			} else if (rc != 0) {
				BK_LOGW(TAG, "S1 reset under way: it finishes on its own\r\n");
			}
		} else if (k->held_ms >= RING_FROM_MS) {
			aitoy_ui_set_hold(AITOY_UI_HOLD_RESET_PAIRING, k->held_ms, RESET_PAIRING_MS);
		}
		return;
	}
	if (k->event == AITOY_KEY_UP) {
		aitoy_ui_set_hold(AITOY_UI_HOLD_NONE, 0, 0);
		if (k->held_ms < SHORT_MS && k->down_mask == 0) {
			volume_step(k->key == AITOY_KEY_S1 ? -VOLUME_STEP : VOLUME_STEP);
		}
	}
}

void aitoy_ui_start(void)
{
	if (aitoy_ui_init() != 0) {
		BK_LOGE(TAG, "eyes didn't start\r\n");
		return;
	}
	aitoy_ui_set_name(mg_bk_short_name());
	aitoy_ui_set_confirm_key("S3");
	aitoy_ui_set_volume(mg_bk_speaker_volume());
	aitoy_ui_set_wifi(s_wifi, s_wifi_rssi);
	s_ui_on = true;
	refresh();
}

void aitoy_keys_start(void)
{
	if (aitoy_keys_init(on_key, NULL) != 0) {
		BK_LOGE(TAG, "keys didn't start\r\n");
	}
}
