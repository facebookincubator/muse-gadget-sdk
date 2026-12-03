<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# mlkem-native

`upstream/` is an unmodified subset of
[mlkem-native](https://github.com/pq-code-package/mlkem-native) v2.1.0
(commit 4d69d6b; release tarball SHA-256
`7061c9415a99fce5f447c11be67497be5168e4efbfb7edba99f90981140538e5`):
`LICENSE`, `mlkem/mlkem_native.c`, `mlkem/mlkem_native.h`, and the C sources
and headers in `mlkem/src/` and `mlkem/src/fips202/`. The assembly backends
(`mlkem/src/native/`, `mlkem/src/fips202/native/`) and everything outside
`mlkem/` are left out.

License: Apache-2.0 OR ISC OR MIT (`upstream/LICENSE`).

`mlkem1024_encaps.c` builds it as one translation unit, for ML-KEM-1024
encapsulation only. To update, replace the files above from a new release
and run the known-answer test against `link_pairing_v6.json`.
