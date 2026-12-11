/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include "SDKHeaders.h"
#include <stddef.h>
#include <stdint.h>
enum class GigaAvatarOrigin : uint8_t { DevelopmentStill, AuthenticatedSync };
bool giga_avatar_publish(uint8_t *owned, size_t bytes, int width, int height,
                         bool alpha, uint32_t crc, GigaAvatarOrigin origin);
// Publishes pixels another owner keeps alive (the network worker's avatar
// client): no copy. When the facade drops its last reference, from whichever
// thread, it calls release(ctx, token) exactly once; that callback must only
// queue the token back to its owner. False: nothing was kept and release is
// never called. AuthenticatedSync only for a completed Gadget-API sync.
bool giga_avatar_publish_borrowed(const uint16_t *pixels, const uint8_t *alpha, int width, int height,
                                  GigaAvatarOrigin origin, void (*release)(void *ctx, const void *token),
                                  void *ctx, const void *token);
const char *giga_avatar_origin();
void giga_avatar_set_refresh(void (*refresh)());
void giga_avatar_set_files(bool (*mount)());
