/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
/* Two SDK headers share this name, and the GIGA builds both libraries on one
 * global include path (tools/build.sh puts this directory first): the Link
 * setup core's token proof (portable/mg_link_setup: mgtp_*, which derives K at
 * provisioning) and the musegadgets protocol's token proof crypto
 * (esp32/components/muse_gadget_ble: mg_token_proof_*, the per-connection
 * proof in mg_proto.c). Their names and macros are disjoint: every unit sees
 * both, unchanged. */
#include "../../../../portable/mg_link_setup/include/mg_token_proof.h"
#include "../../../../esp32/components/muse_gadget_ble/include/mg_token_proof.h"
