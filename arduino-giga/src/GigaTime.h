/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stdint.h>
struct GigaClockStatus {
    bool valid=false;
    const char *source="unset";
    const char *error="none";
    uint32_t attempts=0,failures=0;
    uint64_t unix_seconds=0;
};
// Network worker only: RTC first, otherwise a bounded SNTP exchange on Wi-Fi.
// Certificate-chain and hostname verification remain mandatory afterwards.
bool giga_clock_ensure();
// Local wired clock seed; public time only, never connectivity/account data.
bool giga_clock_seed(uint64_t unixSeconds);
void giga_clock_status(GigaClockStatus &out);
