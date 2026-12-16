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
/* A firmware's muse_voice_call_handsfree() (CONFIG_MUSE_REALTIME_VOICE_CALL_HOOKS), in its own translation unit as a
 * firmware's would be, linked from an archive member nothing else references (test_muse_ptt_ui.py): the hook has no
 * default, so the link pulls it in. */
#include <stdbool.h>

extern bool harness_handsfree;
extern int harness_handsfree_asks;

bool muse_voice_call_handsfree(void);

bool muse_voice_call_handsfree(void)
{
    ++harness_handsfree_asks;
    return harness_handsfree;
}
