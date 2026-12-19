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

include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/mg_paths.cmake)
# The AI Toy's camera (DVP GC2145 and the hardware JPEG encoder, through the SDK's bk_camera / bk_dvp):
# camera.capture for Muse over the command path (mg_cmd) and the cam console words. core/ is portable and
# host-tested (host/run.sh).
armino_component_register(SRCS aitoy_camera.c core/cam_core.c
	INCLUDE_DIRS include
	PRIV_INCLUDE_DIRS core
	PRIV_REQUIRES bk_common bk_cli bk_camera bk_dvp bk_peripheral multimedia media_utils driver json mg_cmd mg_setup aitoy_motion
		muse_gadget aitoy_ui)
