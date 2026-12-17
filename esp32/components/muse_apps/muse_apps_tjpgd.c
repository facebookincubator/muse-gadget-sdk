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

/* LVGL's TJpgDec under private names (muse_apps_tjpgd.h says why), built as LVGL builds it (its tjpgdcnf.h). */
#define LV_USE_TJPGD 1   /* LVGL's config sets it only when unset; its own copy stays off */
#include "muse_apps_tjpgd.h"
#include "src/libs/tjpgd/tjpgd.c"
