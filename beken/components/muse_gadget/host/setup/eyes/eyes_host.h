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

/* The eyes (aitoy_ui.c, built whole) on the host for the setup test (eyes_host.c). */
#pragma once
#include <stdint.h>

/* aitoy_ui_init(), and its task up to its first wait (the boot frame on both panels). */
void eyes_start(void);
/* The eyes' clock ms on, then their task runs until it waits with nothing due (no kick, no timeout passed). Returns
 * the frames it sent to the panels, or -1 if it never came to rest. */
int eyes_run(uint32_t ms);
/* The next n transfers to the panel controller ctrl (0 or 1: panel 0 or 1 as wired) fail, a channel rebuild's first
 * frame included. */
void eyes_fail(int ctrl, int n);
