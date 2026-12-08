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
 * What an app includes for LVGL: LVGL's own lvgl.h (from the release the
 * gadget runs, which build.py puts on the include path as lvgl/), then the
 * functions the gadget serves, declared again as imports from its "lvgl"
 * module (gadget_lvgl_imports.h, which build.py writes from
 * lvgl.capabilities.json). Calling one the gadget doesn't serve fails at link
 * time, naming it.
 */
#ifndef GADGET_LVGL_H
#define GADGET_LVGL_H

#include "lvgl/lvgl.h"
#include "gadget_lvgl_imports.h"

/* An object is the same one to gadget.h's ui_* calls (ui_on, ui_animate) and
 * to LVGL's: these convert between an lv_obj_t * and a ui_* handle. */
#define GADGET_LV_HANDLE(obj) ((int32_t)(uintptr_t)(obj))
#define GADGET_LV_OBJ(handle) ((lv_obj_t *)(uintptr_t)(handle))

#endif /*GADGET_LVGL_H*/
