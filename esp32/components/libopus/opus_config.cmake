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

# How the firmware builds libopus (xplat/libopus, the xiph.org 1.6.1 release as
# it ships: VENDORED.md): its CELT layer only, in fixed point. This component
# compiles the library, and components/muse_gadget_ble compiles mg_opus.c, which
# calls that layer (celt.h, not part of libopus's public API), with the same
# configuration, so both include this file.
set(MG_OPUS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../xplat/libopus")
# celt_sources.mk's CELT_SOURCES: the CELT encoder and decoder in generic C (no
# SILK, no Opus API or mode switching, no DNN, no x86/Arm/MIPS code).
set(MG_OPUS_CELT_SOURCES
    celt/bands.c celt/celt.c celt/celt_encoder.c celt/celt_decoder.c celt/cwrs.c celt/entcode.c celt/entdec.c
    celt/entenc.c celt/kiss_fft.c celt/laplace.c celt/mathops.c celt/mdct.c celt/modes.c celt/pitch.c
    celt/celt_lpc.c celt/quant_bands.c celt/rate.c celt/vq.c)
# Fixed point, integer only (FIXED_POINT; DISABLE_FLOAT_API drops the float
# entry points), and the codec's scratch arrays as C99 variable-length arrays on
# the caller's stack (VAR_ARRAYS): the capture and playback tasks size theirs
# for it (MG_OPUS_ENCODE_STACK, MG_OPUS_DECODE_STACK in mg_opus.h). The C
# library has lrint() and lrintf() (HAVE_LRINT, HAVE_LRINTF: what upstream's
# configure finds; without them float_cast.h warns).
set(MG_OPUS_DEFS OPUS_BUILD FIXED_POINT DISABLE_FLOAT_API VAR_ARRAYS HAVE_LRINT HAVE_LRINTF)
# celt/vq.c takes SILK's fixed-point macros from silk/SigProc_FIX.h (headers only).
set(MG_OPUS_INCLUDES "${MG_OPUS_DIR}/include" "${MG_OPUS_DIR}/celt" "${MG_OPUS_DIR}/silk" "${MG_OPUS_DIR}")
