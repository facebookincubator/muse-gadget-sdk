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

/* Real presses vs injected input: whether a press came from the button's
 * GPIO is set at the source (mg_button.c's input callback) and travels with
 * that event, never read from a shared "last input" variable. What follows
 * serves both confirm prompts (Link setup's and the update's): an event
 * counts for a prompt only if it was queued after the prompt armed, and the
 * button's own press only if the button was seen up after the arm. The
 * boot's holds (SAFE, reset) read the GPIO directly and have no injection
 * path. Host test_press_bound, test_button_sw0. */

#ifndef MG_INPUT_POLICY_H
#define MG_INPUT_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* A prompt's arm (mg_button_arm_prompt()): seq, the first sequence number
 * queued after it; held, the button read down at the arm (or couldn't be
 * read): down from before the prompt, so no real press counts until a real
 * release queued after the arm shows it came up. */
struct mg_input_arm {
	uint32_t seq;
	bool held;
};

/* Whether a button event, taken out of the queue in order, came after the
 * prompt armed: queued after the arm, and for the real button's press, with
 * the button seen up since (at the arm, or by a real release queued after
 * it; that release clears held). When an event is reported says nothing of
 * when its press began, so no time is compared. Injected events go by their
 * order alone. */
static inline bool mg_input_after_arm(struct mg_input_arm *a, uint32_t seq, bool real,
				      bool pressed)
{
	if ((int32_t)(seq - a->seq) < 0) {
		return false; /* queued before the prompt */
	}
	if (!real) {
		return true;
	}
	if (!pressed) {
		a->held = false; /* the button came up after the arm */
		return true;
	}
	return !a->held;
}

/* At the queue's exit: injected events queued before the prompt are dropped;
 * real ones always go through, in order (a release must follow its press). */
static inline bool mg_input_keep_at_prompt(bool real, bool after_arm)
{
	return real || after_arm;
}

#endif /* MG_INPUT_POLICY_H */
