/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <Arduino.h>
bool giga_log_begin();
Print &giga_log();
uint32_t giga_log_dropped();
uint32_t giga_log_stalls();
uint32_t giga_log_stack_peak();
