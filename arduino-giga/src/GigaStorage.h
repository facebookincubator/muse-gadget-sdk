/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stdint.h>
bool giga_storage_probe();
bool giga_storage_mount();
const char *giga_storage_status();
uint32_t giga_bootloader_crc();
uint32_t giga_wifi_partition_crc();
uint32_t giga_user_partition_bytes();
