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

#include <cstdio>
#include <cstring>

#include "test_registry.h"
#include "test_support.h"

namespace giga::test {
std::vector<TestCase>& Registry() {
  static std::vector<TestCase> tests;
  return tests;
}
}  // namespace giga::test

int main(int argc, char** argv) {
  using namespace giga::test;
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int ran = 0;
  int failedTests = 0;
  for (const auto& t : Registry()) {
    if (filter != nullptr && std::strstr(t.name, filter) == nullptr) {
      continue;
    }
    g_test = t.name;
    const int before = g_failures;
    t.fn();
    ++ran;
    const bool ok = g_failures == before;
    failedTests += ok ? 0 : 1;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", t.name);
  }
  std::printf("%d tests, %d failed, %d failed checks\n", ran, failedTests, g_failures);
  return g_failures == 0 && ran > 0 ? 0 : 1;
}
