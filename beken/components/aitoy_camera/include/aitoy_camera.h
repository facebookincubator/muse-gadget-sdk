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

/* The AI Toy's camera: camera.capture for Muse (with CONFIG_MG_CAMERA_COMMAND) and the cam console words
 * (aitoy_camera.c, docs/camera.md). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* The capture task, camera.capture in the command table (with CONFIG_MG_CAMERA_COMMAND), the console words. After
 * the eyes UI. */
void aitoy_camera_start(void);

#ifdef __cplusplus
}
#endif
