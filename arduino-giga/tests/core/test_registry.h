/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Minimal test registry: TEST(name) { ... } in any test_*.cpp; this main runs
// them all (or those whose name contains argv[1]) and exits non-zero on any
// failed CHECK/REQUIRE.

#pragma once

#include <vector>

namespace giga::test {

struct TestCase {
  const char* name;
  void (*fn)();
};

std::vector<TestCase>& Registry();

struct Register {
  Register(const char* name, void (*fn)()) { Registry().push_back({name, fn}); }
};

}  // namespace giga::test

#define TEST(name)                                                     \
  static void test_##name();                                           \
  static ::giga::test::Register register_##name(#name, &test_##name); \
  static void test_##name()
