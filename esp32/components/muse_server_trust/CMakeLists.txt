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

# Which certificates a TLS connection trusts: the pinned roots for Muse's own
# servers, ESP-IDF's CA bundle for any other (docs/server-certificates.md).
idf_component_register(
    SRCS "muse_server_trust.c" "muse_server_trust_pinned.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES mbedtls
)

# The pinned roots as a C table, generated from pinned_roots.pem.
idf_build_get_property(python PYTHON)
set(pinned_roots_c "${CMAKE_CURRENT_BINARY_DIR}/muse_pinned_roots.c")
add_custom_command(
    OUTPUT "${pinned_roots_c}"
    COMMAND "${python}" "${COMPONENT_DIR}/gen_pinned_roots.py"
            "${COMPONENT_DIR}/pinned_roots.pem" "${pinned_roots_c}"
    DEPENDS "${COMPONENT_DIR}/gen_pinned_roots.py" "${COMPONENT_DIR}/pinned_roots.pem"
    COMMENT "Generating the pinned root table"
    VERBATIM
)
target_sources(${COMPONENT_LIB} PRIVATE "${pinned_roots_c}")
target_include_directories(${COMPONENT_LIB} PRIVATE "${COMPONENT_DIR}")
