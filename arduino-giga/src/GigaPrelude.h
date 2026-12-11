/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// Arduino's abs/min/max macros must not be present while GCC7 parses the
// C++17 standard library. Force-include this before Arduino/Mbed headers;
// leave the core/library macros unchanged afterward.
#ifdef __cplusplus
#include <chrono>
#include <optional>
#include <string_view>
#include <algorithm>
#include <cmath>
#include <memory>
#endif
