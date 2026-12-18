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
 * LVGL's configuration as an app sees it. build.py compiles apps against
 * LVGL's own headers with this file, so the types, enums and declarations
 * are the gadget firmware's (devices/sdkconfig.muse and sdkconfig.muse-apps).
 * Anything not set here is LVGL's default.
 *
 * Only what reaches the app's own code differs from the firmware: no
 * logging, asserts or OS, which would pull LVGL internals into the module.
 * gen_lvgl.py records the sizes of the types that cross into the gadget, and
 * the firmware checks them against its own when it's built.
 */
#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_FORMAT_DEFAULT LV_COLOR_FORMAT_RGB565
#define LV_DPI_DEF 130

#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_STRING LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB
#define LV_USE_OS LV_OS_NONE

#define LV_USE_LOG 0
#define LV_USE_ASSERT 0
#define LV_USE_ASSERT_NULL 0
#define LV_USE_ASSERT_MALLOC 0
#define LV_USE_ASSERT_STYLE 0
#define LV_USE_ASSERT_MEM_INTEGRITY 0
#define LV_USE_ASSERT_OBJ 0

/* The fonts the gadget has (sdkconfig.muse-apps); gadget_lvgl.c stands in for them. */
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_FONT_DEFAULT &lv_font_montserrat_20
#define LV_USE_FONT_PLACEHOLDER 1

#define LV_TXT_BREAK_CHARS " ,.;:-_)}"
#define LV_WIDGETS_HAS_DEFAULT_VALUE 1

/* Not on the gadget, or not for apps. */
#define LV_USE_LODEPNG 0
#define LV_USE_TJPGD 0
#define LV_USE_SYSMON 0
#define LV_BUILD_EXAMPLES 0
#define LV_BUILD_DEMOS 0

#endif /*LV_CONF_H*/
