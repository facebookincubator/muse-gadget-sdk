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

# Host build of the GIGA account module and its native tests (no network).
#
#   cmake -S arduino-giga/tests/account -B build-giga-account -G Ninja [-DGIGA_SANITIZE=ON] [-DGIGA_M32=ON]
#   cmake --build build-giga-account && ctest --test-dir build-giga-account --output-on-failure

cmake_minimum_required(VERSION 3.16)
project(giga_account CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(GIGA_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(GIGA_M32 "Build 32-bit (pointer/size_t width of the Cortex-M7)" OFF)

set(GIGA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(CJSON_DIR "${GIGA_ROOT}/third_party/cjson")
set(ACCOUNT_DIR "${GIGA_ROOT}/src/account")

set(arch_flags "")
if(GIGA_M32)
  set(arch_flags -m32)
endif()
if(GIGA_SANITIZE)
  set(san -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
endif()

# cJSON 1.7.19 exactly as supplied (its own C, its own warnings).
add_library(giga_cjson STATIC "${CJSON_DIR}/cJSON.c")
target_include_directories(giga_cjson SYSTEM PUBLIC "${CJSON_DIR}")
set_target_properties(giga_cjson PROPERTIES C_STANDARD 99)
target_compile_options(giga_cjson PRIVATE ${arch_flags} ${san})

add_library(giga_account STATIC
  "${ACCOUNT_DIR}/giga_account_json.cpp"
  "${ACCOUNT_DIR}/giga_vm_api.cpp"
  "${ACCOUNT_DIR}/giga_credentials.cpp"
  "${ACCOUNT_DIR}/giga_register.cpp")
target_include_directories(giga_account PUBLIC "${ACCOUNT_DIR}")
target_link_libraries(giga_account PUBLIC giga_cjson)
target_compile_options(giga_account PRIVATE ${arch_flags} ${san}
  -fno-exceptions -fno-rtti
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wcast-align
  -Wnon-virtual-dtor -Wold-style-cast -Wnull-dereference -Wformat=2 -Werror)

add_executable(giga_account_tests
  account_test_support.cpp
  test_parsers.cpp
  test_vm_api.cpp
  test_credentials.cpp
  test_register.cpp)
target_link_libraries(giga_account_tests PRIVATE giga_account)
target_compile_options(giga_account_tests PRIVATE ${arch_flags} ${san} -fno-exceptions -fno-rtti
  -Wall -Wextra -Werror)
target_link_options(giga_account_tests PRIVATE ${arch_flags} ${san})

enable_testing()
add_test(NAME giga_account_tests COMMAND giga_account_tests)
