/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
/* GIGA build wrapper: compiles the SDK's conservative white-background
 * matte, esp32/components/muse/muse_avatar_matte.c, unmodified (pure C, no
 * allocation or I/O). The avatar client uses it only when
 * AvatarLimits::white_matte is set, exactly as avatar_sync.c's new_image()
 * does with CONFIG_MUSE_AVATAR_WHITE_MATTE. */
#include "../../../third_party/sdk_avatar/muse_avatar_matte.c"
