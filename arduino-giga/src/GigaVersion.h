/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// One source for setup, Device Information, cloud registration and local status.
#define MG_GIGA_FIRMWARE_VERSION "0.6.0"
#ifndef MG_GIGA_BUILD_SHA
#define MG_GIGA_BUILD_SHA "uncommitted"
#endif
inline constexpr const char *giga_firmware_version() { return MG_GIGA_FIRMWARE_VERSION; }
inline constexpr const char *giga_build_sha() { return MG_GIGA_BUILD_SHA; }
