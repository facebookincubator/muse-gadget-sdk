#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${GIGA_TEST_OUT:-$(mktemp -d)}/network
mkdir -p "$OUT"
CXX=${CXX:-c++}
FLAGS=(-std=c++17 -Wall -Wextra -Werror -I"$ROOT/src")
if [[ ${GIGA_TEST_SANITIZE:-0} == 1 ]]; then FLAGS+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
"$CXX" "${FLAGS[@]}" "$ROOT/tests/network/test_bootstrap.cpp" -o "$OUT/test_bootstrap"
"$OUT/test_bootstrap"
