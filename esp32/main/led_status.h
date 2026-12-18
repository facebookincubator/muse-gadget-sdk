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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    LED_STATE_BOOT,
    LED_STATE_SETUP_IDLE,
    LED_STATE_BLE_ADVERTISING,
    LED_STATE_BLE_CONNECTED,
    LED_STATE_PAIRING_CONFIRM_REQUIRED,
    LED_STATE_WIFI_CONNECTING,
    LED_STATE_WIFI_CONNECTED,
    LED_STATE_AUTH_OK,
    LED_STATE_VM_SWITCHING,
    LED_STATE_VM_OK,
    LED_STATE_WS_CONNECTED,
    LED_STATE_WS_DISCONNECTED,
    LED_STATE_UNPAIRED,
    LED_STATE_ERROR,
    // Device-key session failures (none erases the key; the device keeps retrying).
    // The VM does not know the key (close 4404) or revoked it (4410): re-pair.
    LED_STATE_DEVICE_RELINK_NEEDED,
    // The VM's device store is locked until the owner unlocks it (4423).
    LED_STATE_DEVICE_WAITING_UNLOCK,
    // The VM refused the device session (4403).
    LED_STATE_DEVICE_REJECTED,
    // The VM's auth service is unavailable (4503).
    LED_STATE_DEVICE_AUTH_UNAVAILABLE,
    // The VM could not prove it holds the device key.
    LED_STATE_VM_PROOF_MISMATCH,
    // The VM's attestation did not verify.
    LED_STATE_ATTESTATION_FAILED,
} led_state_t;

bool led_status_init(void);
void led_status_set_state(led_state_t state);
// Show a short title (the agent's name) on backends with a display; NULL or ""
// clears it. Other backends ignore it.
void led_status_set_title(const char *title);

// Display backends only: the screen size in pixels. Returns false without a
// display.
bool led_status_display_info(int *width, int *height);
// Bits per pixel the screen shows: 16 for the RGB565 colour LCDs, 4 for
// six-colour e-paper (the reTerminal E1002's Spectra 6), 2 for four-colour or
// four-gray e-paper, 1 for black and white e-paper and LED matrices, 0
// without a display.
int led_status_display_bits(void);
// Whether the screen is round (corners cut off): the full UI's round panels.
bool led_status_display_round(void);
// Draw w x h pixels at (x, y). `pixels` holds RGB565, 2 bytes each with the
// high byte first, left to right and top to bottom; at most 23 full rows'
// worth per call. The first call replaces the animation and title until
// led_status_show_animation(); the status bars and dot stay on top. E-paper
// dithers colour to its inks (black and white, or the E1002's six), and shows
// it only at led_status_draw_done().
bool led_status_draw_rect(int x, int y, int w, int h, const uint16_t *pixels);
// The image is complete: e-paper refreshes now, and returns once it has
// (a second or two in black and white, about 30 s in six colours). LCDs have
// shown each draw already. False when the screen couldn't show it (a failed
// e-paper refresh).
bool led_status_draw_done(void);

#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
// Commit a decoded image or discard its staged pixels on fetch failure.
bool epd420_begin_image(void);
bool epd420_finish_image(bool decoded);
#endif
// Clear the image and bring back the animation and title.
void led_status_show_animation(void);

// What the voice chat is doing, shown on the LED ring in place of the
// connection status until it is back to idle. An error flashes red three
// times and then returns to idle by itself.
typedef enum {
    LED_VOICE_IDLE,
    LED_VOICE_LISTENING,     // blue level meter (led_status_set_level)
    LED_VOICE_TRANSCRIBING,  // amber comet
    LED_VOICE_THINKING,      // purple comet: waiting for the agent
    LED_VOICE_BUFFERING,     // green comet: the reply is being synthesised
    LED_VOICE_SPEAKING,      // green breathing
    LED_VOICE_ERROR,
} led_voice_t;

void led_status_set_voice(led_voice_t voice);
// Microphone level for LED_VOICE_LISTENING, 0 to 1.
void led_status_set_level(float level);
// Show the speaker volume (0 to 100) on the ring for a moment, over whatever
// it shows.
void led_status_show_volume(int percent);
// Show for a moment that the wake word was turned on (the whole ring blue)
// or off (one blue LED at the top), over whatever the ring shows.
void led_status_show_wake_word(bool on);
// Whether the board is listening for "Hey Muse" now: while it is, a
// connected ring shows a faint blue instead of going dark.
void led_status_set_wake_listening(bool on);

// The bench switch is on for the connected central (bench.out=1, the
// USB console's or the Nordic UART's): while on, screenless boards' "Bench"
// mark: a blue double flash
// 30/100/30 ms every 4 s at the lowest priority (only over a steady
// connection colour; the voice states, the volume and any blinking or
// breathing state win); "Bench - " before the status text on e-paper. Any
// task. No-op on the Muse UI and on boards with no light.
void led_status_set_bench(bool on);
