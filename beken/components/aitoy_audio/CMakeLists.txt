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
# The AI Toy's audio path (aitoy_audio.c), the reply player (aitoy_player.c), push-to-talk
# (aitoy_voice.c on core/aitoy_ptt.c), its glue to the musegadgets layer (aitoy_mg.c) and the
# console words (aitoy_audio_cli.c). core/ is portable and host-tested (test/run_host.sh).
# Bench builds also take the stored-clip mic source (core/aitoy_clip.c, AITOY_CLIP).
set(srcs
	aitoy_audio.c aitoy_player.c aitoy_voice.c aitoy_mg.c aitoy_audio_cli.c
	core/aitoy_ptt.c core/aitoy_talk.c core/aitoy_dsp.c)
if(CONFIG_MG_AUTOMATION)
	list(APPEND srcs core/aitoy_clip.c)
endif()
# mg_play.h and mg_proto.h are the BLE core's private headers: read with muse_gadget's include
# dirs and options, so mg_play_t and mg_dec_t have its layout.
armino_component_register(SRCS "${srcs}" INCLUDE_DIRS include
	PRIV_INCLUDE_DIRS core . ${MG_CORE_INCS}
	PRIV_REQUIRES bk_common bk_cli bk_pm driver audio_pipeline aec_v3_algorithm muse_gadget mg_codecs aitoy_ui)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format)
if(CONFIG_MG_AUTOMATION)
	target_compile_definitions(${COMPONENT_LIB} PRIVATE AITOY_CLIP=1)
endif()
