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

/* Host shim: the console API the bench console (src/mg_bench.c) reads its
 * keys and lines with; the test feeds them (test_bench.c). */

#ifndef HOST_SHIM_CONSOLE_H_
#define HOST_SHIM_CONSOLE_H_

int console_init(void);
int console_getchar(void);

#endif
