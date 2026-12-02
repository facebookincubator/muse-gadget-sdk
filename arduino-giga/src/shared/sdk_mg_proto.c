/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
/* The musegadgets BLE protocol for one connection (no BLE stack in it), unchanged. */
/* The video credit it reports comes from the GIGA's window (GigaGadget.cpp
 * giga_vstream_window: the ring's room, capped while the link is slow), this
 * unit only: the SDK source is unchanged. */
#define muse_vstream_available giga_vstream_window
#include "../../../esp32/components/muse_gadget_ble/mg_proto.c"
