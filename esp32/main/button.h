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
#include <stdint.h>

typedef void (*button_cb)(void);

bool button_init(button_cb on_short_press, button_cb on_double_press,
                 button_cb on_long_press);

// A Muse Gadget's setup prompt (app.c): at a press's down edge, confirm() says
// whether the prompt took the press (it confirms, however long the press is
// held). A taken press is no tap, double tap or long press (the 5 s setup
// reset). up_seq: link_pairing_confirm_seq() read before the button's last up
// poll before this press. Set before button_init().
typedef bool (*button_claim_cb)(uint32_t up_seq);
void button_set_confirm(button_claim_cb confirm);

// From the short-press callback: link_pairing_confirm_seq() read before the
// button's last up poll before that press began.
uint32_t button_press_up_seq(void);

// A prompt armed (Link's setup prompt, or the update's once its light shows):
// the button is read at once, not at its next poll, so one up as it armed
// counts as seen up after it and its first press confirms. Any task. False if
// it couldn't be read now (a read under way, a failed read): the button task
// reads it at once instead.
bool button_read_now(void);

// For a setup button that isn't a GPIO (one read over I2C, say): set before
// button_init(), which then reads it with `read` instead of
// CONFIG_HOMEHUB_BUTTON_GPIO. `read` stores whether the button is down and
// returns true, or returns false, leaving it alone, if it couldn't read it: a
// failed read is neither a press nor a release.
typedef bool (*button_read_cb)(bool *pressed);

void button_set_reader(button_read_cb read);

// Called from the button task on each press and release. Returning true from
// a press claims it: it then counts as neither a tap nor a hold, and its
// release is reported too. Must not block.
typedef bool (*button_press_cb)(bool pressed);

void button_set_press_cb(button_press_cb cb);

// The way into SAFE (muse_bootguard_entry_watch): call at the boot's start,
// before button_init(). A press it watches (the boot's first 3 s) doesn't run
// the 5 s long press.
void button_safe_entry_watch(void);
