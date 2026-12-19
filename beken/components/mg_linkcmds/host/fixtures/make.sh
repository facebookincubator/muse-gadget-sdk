#!/usr/bin/env bash
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Makes the ffmpeg fixtures for test_img.c from ffmpeg's own test sources (make.py makes the others, with Pillow).
# Checked in, so the tests need neither.
#
#     ./make.sh
set -euo pipefail
cd "$(dirname "$0")"
mk() { ffmpeg -loglevel error -y -f lavfi -i "$1" -frames:v 1 -pix_fmt "$2" -q:v "$3" "$4"; }
mk "testsrc2=size=320x160" yuvj420p 3 wide.jpg
mk "color=c=red:size=160x160" yuvj420p 3 red.jpg
mk "testsrc2=size=1280x960" yuvj420p 8 photo.jpg
mk "color=c=white:size=64x64" yuvj420p 3 tiny.jpg
mk "smptebars=size=1920x400" yuvj420p 3 banner.jpg
mk "testsrc2=size=160x160" yuvj422p 3 odd422.jpg
mk "testsrc2=size=1600x1200" yuvj422p 8 odd_big.jpg
