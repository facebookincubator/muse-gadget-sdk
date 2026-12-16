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

/* The Home Link commands on the AI Toy (docs/linkcmds.md): ble.*, device.discover, display.*, voice.configure. */
#ifndef MG_LINKCMDS_H
#define MG_LINKCMDS_H

#ifdef __cplusplus
extern "C" {
#endif

/* After the BLE glue and the eyes are up (mg_app.c): registers the commands, starts the command task. */
void mg_linkcmds_start(void);

#ifdef __cplusplus
}
#endif

#endif
