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

# Host build of the GIGA Link core and its native tests.
#
#   cmake -S arduino-giga/tests/core -B build-giga-core -G Ninja \
#         [-DMUSE_SDK_ROOT=<repo root>] [-DGIGA_SANITIZE=ON] [-DGIGA_M32=ON]
#   cmake --build build-giga-core && ctest --test-dir build-giga-core --output-on-failure
#
# noise_core is compiled from the SDK's own tree (unmodified, no copies):
# ${MUSE_SDK_ROOT}/esp32/components/noise_core. The default root assumes this
# directory sits at <repo>/arduino-giga/tests/core.

cmake_minimum_required(VERSION 3.16)
project(giga_link_core CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(MUSE_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." CACHE PATH
    "Root of the muse-gadget-sdk checkout (holds esp32/components/noise_core)")
option(GIGA_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(GIGA_M32 "Build 32-bit (size_t/pointer width of the Cortex-M7)" OFF)

set(NOISE_CORE "${MUSE_SDK_ROOT}/esp32/components/noise_core")
if(NOT EXISTS "${NOISE_CORE}/src/ClientSession.cpp")
  message(FATAL_ERROR "noise_core not found under MUSE_SDK_ROOT=${MUSE_SDK_ROOT}")
endif()
set(GIGA_CORE "${CMAKE_CURRENT_SOURCE_DIR}/../../src/core")
set(GIGA_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../../src")

set(common_flags -fno-exceptions -fno-rtti)
set(strict_warnings -Wall -Wextra -Wpedantic -Wshadow -Wconversion
    -Wsign-conversion -Wcast-align -Wnon-virtual-dtor -Wold-style-cast
    -Wnull-dereference -Wdouble-promotion -Wformat=2 -Werror)
set(test_warnings -Wall -Wextra -Werror)
if(GIGA_M32)
  list(APPEND common_flags -m32)
  set(link_m32 -m32)
endif()
if(GIGA_SANITIZE)
  set(san -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()

# The SDK's noise_core, built as the ESP32 SDK builds it (its own warnings).
add_library(noise_core STATIC
  "${NOISE_CORE}/src/ClientSession.cpp"
  "${NOISE_CORE}/src/InitiatorHandshake.cpp"
  "${NOISE_CORE}/src/ServiceCodec.cpp"
  "${NOISE_CORE}/src/Status.cpp"
  "${NOISE_CORE}/src/Transport.cpp"
  "${NOISE_CORE}/src/TransportFrameCodec.cpp")
target_include_directories(noise_core SYSTEM PUBLIC "${NOISE_CORE}/include")
target_compile_options(noise_core PRIVATE ${common_flags} ${san} -Wall -Wextra)

# The GIGA Link core: strict warnings as errors.
add_library(giga_link_core STATIC
  "${GIGA_CORE}/giga_ws.cpp"
  "${GIGA_CORE}/giga_link.cpp")
target_include_directories(giga_link_core PUBLIC "${GIGA_CORE}")
target_link_libraries(giga_link_core PUBLIC noise_core)
target_compile_options(giga_link_core PRIVATE ${common_flags} ${san} ${strict_warnings})

# The push-to-talk voice client and its LinkCore transport (src/voice).
add_library(giga_voice STATIC
  "${GIGA_SRC}/voice/giga_voice.cpp"
  "${GIGA_SRC}/voice/giga_voice_event_decoder.cpp"
  "${GIGA_SRC}/voice/giga_voice_link_transport.cpp")
target_include_directories(giga_voice PUBLIC "${GIGA_SRC}")
target_link_libraries(giga_voice PUBLIC giga_link_core)
target_compile_options(giga_voice PRIVATE ${common_flags} ${san} ${strict_warnings})

# Test-only crypto: the host's OpenSSL 3.x. GIGA_CRYPTO_LIB (+ optional
# GIGA_CRYPTO_INCLUDE_AFTER for headers searched after the toolchain's own)
# overrides find_package, e.g. for a clang toolchain with its own sysroot.
set(GIGA_CRYPTO_LIB "" CACHE FILEPATH "libcrypto (3.x) for the tests instead of find_package(OpenSSL)")
set(GIGA_CRYPTO_INCLUDE_AFTER "" CACHE PATH "OpenSSL headers, added with -idirafter")
if(GIGA_CRYPTO_LIB)
  add_library(giga_test_crypto UNKNOWN IMPORTED)
  set_target_properties(giga_test_crypto PROPERTIES IMPORTED_LOCATION "${GIGA_CRYPTO_LIB}")
  set(crypto_target giga_test_crypto)
else()
  find_package(OpenSSL 3.0 COMPONENTS Crypto)
  if(NOT OpenSSL_FOUND)
    message(WARNING "OpenSSL libcrypto 3.x not found: the native tests are not built "
                    "(the core libraries still build).")
    return()
  endif()
  set(crypto_target OpenSSL::Crypto)
endif()

add_executable(giga_link_core_tests
  test_main.cpp
  test_support.cpp
  openssl_backend.cpp
  test_vectors.cpp
  test_ws.cpp
  test_link.cpp
  test_voice_link.cpp)
target_link_libraries(giga_link_core_tests PRIVATE giga_link_core giga_voice ${crypto_target})
if(GIGA_CRYPTO_INCLUDE_AFTER)
  target_compile_options(giga_link_core_tests PRIVATE "-idirafter${GIGA_CRYPTO_INCLUDE_AFTER}")
endif()
target_compile_options(giga_link_core_tests PRIVATE ${common_flags} ${san} ${test_warnings})
target_link_options(giga_link_core_tests PRIVATE ${san} ${link_m32})

enable_testing()
add_test(NAME giga_link_core_tests COMMAND giga_link_core_tests)
