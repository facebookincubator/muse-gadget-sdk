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

// Automated setup tests on boards without the Muse UI, dev builds only (CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE): the
// wired console takes the setup button's press, as boards with the Muse UI do (tools/mg_confirm.py).
//
// ">pair.confirm" does what the button's short press does while a Link setup waits for it, and answers
// "@pair.confirm confirmed", "@pair.confirm consumed" when a setup waits but its prompt isn't on show yet, or
// "@pair.confirm none" when nothing waits. ">crash" is a deliberate panic.

// Handles one console line, without its leading '>'. False if it isn't one of these words. The SDK-token console's
// reader calls it (sdk_token_console.c); without that console, pair_confirm_console_start() reads the lines itself.
bool pair_confirm_console_command(const char *line);

// Prints "@pair.pending": a confirmation has started waiting.
void pair_confirm_console_pending(void);

// Says the build is a test rig's, and, without the SDK-token console (CONFIG_GADGET_SDK_TOKEN_CONSOLE off), reads
// '>' lines on the console UART and the chip's own USB Serial/JTAG port itself.
void pair_confirm_console_start(void);
