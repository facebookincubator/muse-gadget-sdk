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
 * LVGL's TJpgDec (R0.03) under private names, for apps' JPEG images: muse_apps_tjpgd.c compiles it, with LVGL's own
 * copy (CONFIG_LV_USE_TJPGD) left off. That copy's global jd_prepare and jd_decomp take another JDEC than the ROM's
 * that the face, display.draw_url and the Watcher's camera decode with, and on the ESP32, S3 and C3 they replace the
 * ROM's (cmake/rom_tjpgd.cmake).
 */
#pragma once

#define jd_prepare muse_apps_jd_prepare
#define jd_decomp muse_apps_jd_decomp
#define jd_mcu_load muse_apps_jd_mcu_load
#define jd_mcu_output muse_apps_jd_mcu_output
#define jd_restart muse_apps_jd_restart

#if LV_USE_TJPGD
#include "src/libs/tjpgd/tjpgd.h"
#else
#undef LV_USE_TJPGD
#define LV_USE_TJPGD 1   /* tjpgd.h declares nothing without it */
#include "src/libs/tjpgd/tjpgd.h"
#undef LV_USE_TJPGD
#define LV_USE_TJPGD 0
#endif
