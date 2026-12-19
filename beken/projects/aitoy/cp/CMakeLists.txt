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

# The CP image: Beken's controllers and this project's start (cp_main.c).
armino_component_register(SRCS cp_main.c cp_rx_psram.c INCLUDE_DIRS .
	PRIV_REQUIRES controller_if lwip_intf_v2_1 bt bk_wifi bk_pm bk_cli driver)
# Received frames' lwIP buffers from PSRAM (cp_rx_psram.c): lwIP's own allocator, redirected by a forced header
# rather than a change to Beken's lwIP sources.
armino_component_get_property(cp_lwip_lib lwip_intf_v2_1 COMPONENT_LIB)
target_compile_options(${cp_lwip_lib} PRIVATE "-include" "${CMAKE_CURRENT_LIST_DIR}/cp_lwip_mem.h")
