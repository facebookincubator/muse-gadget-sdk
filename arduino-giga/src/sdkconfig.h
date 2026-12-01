/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#define CONFIG_MUSE_AVATAR_SYNC 1
#define CONFIG_MUSE_AVATAR_WHITE_MATTE 1
#define CONFIG_MUSE_AVATAR_ANIMATIONS 0
#define CONFIG_MUSE_PIXEL_AVATAR 0
#define CONFIG_MUSE_VIDEO 0
#define CONFIG_MUSE_APP_VIEW 0
// Microphone: 0 the GIGA Display Shield PDM microphone (default), 1 the
// legacy external A7 jack (tools/build.sh passes it; this is the fallback).
#ifndef CONFIG_GIGA_MIC_JACK
#define CONFIG_GIGA_MIC_JACK 0
#endif
