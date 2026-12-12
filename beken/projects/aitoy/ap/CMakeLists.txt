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

# The AP image's start (ap_main.c): the board up, then the Muse Gadget layer.
armino_component_register(SRCS ap_main.c
	PRIV_REQUIRES media_service multimedia bk_bluetooth muse_gadget aitoy_motion)

# The SDK's own reduced mbedTLS configuration plus config/bk7258_ap/mbedtls_user_config.h, for every component that
# reads mbedTLS's headers.
armino_component_get_property(psa_lib psa_mbedtls COMPONENT_LIB)
target_compile_definitions(${psa_lib} PUBLIC MBEDTLS_USER_CONFIG_FILE="mbedtls_user_config.h")
