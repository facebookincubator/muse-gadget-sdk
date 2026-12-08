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

# How the firmware builds libopus: xiph.org's libopus 1.6.1 release, fetched at
# build time from its archive (not vendored) and checked against its SHA-256,
# the one Xiph's SHA256SUMS.txt lists. Only its CELT layer is compiled, in
# fixed point. This component compiles the library, and
# components/muse_gadget_ble compiles mg_opus.c, which calls that layer
# (celt.h, not part of libopus's public API, which is why the release is
# pinned), with the same configuration, so both include this file. The host
# tests fetch the same archive (tests/host_opus.py reads the pin from here).
set(MG_OPUS_VERSION 1.6.1)
set(MG_OPUS_URLS
    "https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz"
    "https://ftp.osuosl.org/pub/xiph/releases/opus/opus-1.6.1.tar.gz")
set(MG_OPUS_SHA256 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1)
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

# Fetches the release once per build (FetchContent checks the archive's SHA-256
# before it extracts anything) and sets MG_OPUS_DIR to its source and
# MG_OPUS_INCLUDES to what the CELT layer includes (celt/vq.c takes SILK's
# fixed-point macros from silk/SigProc_FIX.h, headers only). Offline, pass
# -DMUSE_OPUS_TARBALL=<a local opus-1.6.1.tar.gz>: checked the same way.
function(mg_opus_fetch)
    include(FetchContent)
    if(MUSE_OPUS_TARBALL)
        set(urls "${MUSE_OPUS_TARBALL}")
    else()
        set(urls ${MG_OPUS_URLS})
    endif()
    FetchContent_Declare(mg_libopus
        URL ${urls}
        URL_HASH "SHA256=${MG_OPUS_SHA256}"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SOURCE_SUBDIR mg-no-subproject)   # never upstream's own build
    FetchContent_MakeAvailable(mg_libopus)
    FetchContent_GetProperties(mg_libopus)
    set(d "${mg_libopus_SOURCE_DIR}")
    set(MG_OPUS_DIR "${d}" PARENT_SCOPE)
    set(MG_OPUS_INCLUDES "${d}/include" "${d}/celt" "${d}/silk" "${d}" PARENT_SCOPE)
endfunction()
