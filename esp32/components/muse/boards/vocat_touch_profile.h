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
#include "two_pad_gestures.h"

/* Measured raw counts for the VoCat electrodes, in front-to-rear order.
 * Keep the controller settings and calibration together when porting a board. */
enum { VOCAT_TOUCH_CHARGE_CYCLES = 2000, VOCAT_TOUCH_MEAS_INTERVAL_US = 5000 };
static const two_pad_calibration_t vocat_pad_calibration = {
    .active_threshold = {2800, 10500},
    .gain = {4900, 15900},
};
