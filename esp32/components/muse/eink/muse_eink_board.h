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
namespace muse_eink {
// Optional board renderer; callbacks run on the UI task after begin().
struct BoardRendering {
    void (*begin)(void *display);
    /* clean asks for a full refresh; the board may pick one itself too (its cleaning cadence, after an invalidate).
     * It calls whole_refresh() as any refresh that redraws the whole panel starts, before it drives the panel. */
    void (*present)(bool clean, void (*whole_refresh)(void));
    void (*invalidate)();
    bool (*pending)();
    unsigned settle_presents;   // presents a changed pixel takes to be fully drawn while pending() is true
};
const BoardRendering *board_rendering();
}
