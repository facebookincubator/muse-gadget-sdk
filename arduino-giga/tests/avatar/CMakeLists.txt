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

# Host build of the GIGA avatar module and its native tests (no network).
#
#   cmake -S arduino-giga/tests/avatar -B build-avatar -G Ninja \
#         [-DMUSE_SDK_ROOT=<repo root>] [-DGIGA_AVATAR_IDENTITY_SOURCE=<main's avatar_identity.c>] \
#         [-DGIGA_SANITIZE=ON]
#   cmake --build build-avatar && ctest --test-dir build-avatar --output-on-failure
#
# The wrappers in src/avatar/shared reach the SDK by relative paths that hold
# in the repository (arduino-giga/ beside esp32/). To build them from any
# checkout layout, this harness compiles them through a staging tree in the
# build directory: real directories with per-file symlinks for arduino-giga's
# sources, and directory symlinks for esp32/ and third_party/ (".." never
# walks back through a symlink). Nothing is copied or edited.

cmake_minimum_required(VERSION 3.16)
project(giga_avatar C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(GIGA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
get_filename_component(GIGA_ROOT "${GIGA_ROOT}" ABSOLUTE)
set(MUSE_SDK_ROOT "${GIGA_ROOT}/.." CACHE PATH "Repository root holding esp32/")
set(GIGA_AVATAR_IDENTITY_SOURCE "" CACHE FILEPATH
    "main's esp32/main/avatar_identity.c (Gadget API) when the tree's own is older")
option(GIGA_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
if(NOT EXISTS "${GIGA_ROOT}/third_party/sdk_avatar/avatar_webp.c")
  message(FATAL_ERROR "Pinned sdk_avatar subset not found under GIGA_ROOT=${GIGA_ROOT}")
endif()

# ---- Staging tree --------------------------------------------------------------------------
set(STAGE "${CMAKE_CURRENT_BINARY_DIR}/stage")
file(MAKE_DIRECTORY "${STAGE}/arduino-giga/src")
if(NOT EXISTS "${STAGE}/esp32")
  file(CREATE_LINK "${MUSE_SDK_ROOT}/esp32" "${STAGE}/esp32" SYMBOLIC)
endif()
if(NOT EXISTS "${STAGE}/arduino-giga/third_party")
  file(CREATE_LINK "${GIGA_ROOT}/third_party" "${STAGE}/arduino-giga/third_party" SYMBOLIC)
endif()
if(NOT EXISTS "${STAGE}/arduino-giga/src/core")
  file(CREATE_LINK "${GIGA_ROOT}/src/core" "${STAGE}/arduino-giga/src/core" SYMBOLIC)
endif()
file(GLOB_RECURSE avatar_files CONFIGURE_DEPENDS RELATIVE "${GIGA_ROOT}/src/avatar"
     "${GIGA_ROOT}/src/avatar/*.c" "${GIGA_ROOT}/src/avatar/*.cpp" "${GIGA_ROOT}/src/avatar/*.h")
set(staged_c "")
set(staged_cpp "")
foreach(rel IN LISTS avatar_files)
  get_filename_component(dir "${STAGE}/arduino-giga/src/avatar/${rel}" DIRECTORY)
  file(MAKE_DIRECTORY "${dir}")
  set(dst "${STAGE}/arduino-giga/src/avatar/${rel}")
  if(NOT EXISTS "${dst}")
    file(CREATE_LINK "${GIGA_ROOT}/src/avatar/${rel}" "${dst}" SYMBOLIC)
  endif()
  if(rel MATCHES "\\.c$")
    list(APPEND staged_c "${dst}")
  elseif(rel MATCHES "\\.cpp$" AND NOT rel MATCHES "link_transport")
    list(APPEND staged_cpp "${dst}")
  endif()
endforeach()

set(LIBWEBP "${GIGA_ROOT}/third_party/libwebp")
set(CJSON "${GIGA_ROOT}/third_party/cjson")
if(GIGA_SANITIZE)
  set(san -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()

add_library(giga_avatar_cjson STATIC "${CJSON}/cJSON.c")
target_include_directories(giga_avatar_cjson SYSTEM PUBLIC "${CJSON}")
target_compile_options(giga_avatar_cjson PRIVATE ${san})

# The wrappers: libwebp and SDK sources compiled unmodified, with their own
# (upstream) warnings; our own C (giga_avatar_alloc.c) strictly.
add_library(giga_avatar STATIC ${staged_c} ${staged_cpp})
target_include_directories(giga_avatar SYSTEM PRIVATE "${LIBWEBP}" "${LIBWEBP}/src")
target_include_directories(giga_avatar PUBLIC "${STAGE}/arduino-giga/src/avatar")
target_link_libraries(giga_avatar PUBLIC giga_avatar_cjson)
if(GIGA_AVATAR_IDENTITY_SOURCE)
  set_property(SOURCE "${STAGE}/arduino-giga/src/avatar/shared/giga_avatar_identity.c"
               APPEND PROPERTY COMPILE_DEFINITIONS "GIGA_AVATAR_IDENTITY_SOURCE=\"${GIGA_AVATAR_IDENTITY_SOURCE}\"")
endif()
target_compile_options(giga_avatar PRIVATE ${san})
set_property(SOURCE "${STAGE}/arduino-giga/src/avatar/giga_avatar_alloc.c" APPEND PROPERTY
             COMPILE_OPTIONS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Werror)
set_property(SOURCE "${STAGE}/arduino-giga/src/avatar/giga_avatar_client.cpp" APPEND PROPERTY
             COMPILE_OPTIONS -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow
             -Wconversion -Wsign-conversion -Wold-style-cast -Wnull-dereference -Werror)
foreach(src IN LISTS staged_c)
  if(src MATCHES "/shared/")
    set_property(SOURCE "${src}" APPEND PROPERTY COMPILE_OPTIONS -Wall -Wno-unused-parameter)
  endif()
endforeach()

add_executable(giga_avatar_tests avatar_test_support.cpp test_avatar.cpp)
target_link_libraries(giga_avatar_tests PRIVATE giga_avatar)
target_compile_definitions(giga_avatar_tests PRIVATE
  GIGA_SDK_FIXTURES="${MUSE_SDK_ROOT}/esp32/tests/avatar_webp/fixtures"
  GIGA_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
target_compile_options(giga_avatar_tests PRIVATE ${san} -fno-exceptions -fno-rtti -Wall -Wextra -Werror)
target_link_options(giga_avatar_tests PRIVATE ${san})

enable_testing()
add_test(NAME giga_avatar_tests COMMAND giga_avatar_tests)

# ---- End to end over the Link core (needs OpenSSL 3 for the test crypto) ------------------
set(GIGA_CRYPTO_LIB "" CACHE FILEPATH "libcrypto (3.x) for the e2e test instead of find_package(OpenSSL)")
set(GIGA_CRYPTO_INCLUDE_AFTER "" CACHE PATH "OpenSSL headers, added with -idirafter")
set(crypto_target "")
if(GIGA_CRYPTO_LIB)
  add_library(giga_avatar_test_crypto UNKNOWN IMPORTED)
  set_target_properties(giga_avatar_test_crypto PROPERTIES IMPORTED_LOCATION "${GIGA_CRYPTO_LIB}")
  set(crypto_target giga_avatar_test_crypto)
else()
  find_package(OpenSSL 3.0 COMPONENTS Crypto)
  if(OpenSSL_FOUND)
    set(crypto_target OpenSSL::Crypto)
  endif()
endif()
set(NOISE_CORE "${MUSE_SDK_ROOT}/esp32/components/noise_core")
if(crypto_target AND EXISTS "${NOISE_CORE}/src/ClientSession.cpp")
  add_library(giga_avatar_noise_core STATIC
    "${NOISE_CORE}/src/ClientSession.cpp" "${NOISE_CORE}/src/InitiatorHandshake.cpp"
    "${NOISE_CORE}/src/ServiceCodec.cpp" "${NOISE_CORE}/src/Status.cpp"
    "${NOISE_CORE}/src/Transport.cpp" "${NOISE_CORE}/src/TransportFrameCodec.cpp"
    "${GIGA_ROOT}/src/core/giga_ws.cpp" "${GIGA_ROOT}/src/core/giga_link.cpp")
  target_include_directories(giga_avatar_noise_core SYSTEM PUBLIC "${NOISE_CORE}/include")
  target_include_directories(giga_avatar_noise_core PUBLIC "${GIGA_ROOT}/src/core")
  target_compile_options(giga_avatar_noise_core PRIVATE ${san} -fno-exceptions -fno-rtti)
  add_executable(giga_avatar_e2e_tests avatar_test_support.cpp test_link_e2e.cpp
    "${STAGE}/arduino-giga/src/avatar/giga_avatar_link_transport.cpp"
    "${GIGA_ROOT}/tests/core/test_support.cpp" "${GIGA_ROOT}/tests/core/openssl_backend.cpp")
  target_include_directories(giga_avatar_e2e_tests PRIVATE "${GIGA_ROOT}/tests/core")
  target_link_libraries(giga_avatar_e2e_tests PRIVATE giga_avatar giga_avatar_noise_core ${crypto_target})
  if(GIGA_CRYPTO_INCLUDE_AFTER)
    target_compile_options(giga_avatar_e2e_tests PRIVATE "-idirafter${GIGA_CRYPTO_INCLUDE_AFTER}")
  endif()
  target_compile_definitions(giga_avatar_e2e_tests PRIVATE
    GIGA_SDK_FIXTURES="${MUSE_SDK_ROOT}/esp32/tests/avatar_webp/fixtures"
    GIGA_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
  target_compile_options(giga_avatar_e2e_tests PRIVATE ${san} -fno-exceptions -fno-rtti -Wall -Wextra -Werror)
  target_link_options(giga_avatar_e2e_tests PRIVATE ${san})
  add_test(NAME giga_avatar_e2e_tests COMMAND giga_avatar_e2e_tests)
else()
  message(STATUS "OpenSSL 3 or noise_core not found: the end-to-end avatar test is not built")
endif()
