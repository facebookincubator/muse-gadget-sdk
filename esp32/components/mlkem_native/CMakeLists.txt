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

# ML-KEM-1024 encapsulation (FIPS 203) for pairing v6, from mlkem-native
# (Apache-2.0 OR ISC OR MIT, upstream/LICENSE). See UPSTREAM.md.
# mlkem1024_encaps.c finds its configuration and upstream/ through this
# directory on the include path.
idf_component_register(SRCS "mlkem1024_encaps.c" INCLUDE_DIRS ".")
# It runs once per pairing: build for size (8.7 KB instead of 10.8 KB at -O2).
target_compile_options(${COMPONENT_LIB} PRIVATE -Os)
