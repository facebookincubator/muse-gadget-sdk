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


# The receive ring and frame format every video transport shares (Wi-Fi in
# components/muse/muse_video_wifi.c), built from xplat/muse_vstream.
get_filename_component(src_dir "${CMAKE_CURRENT_LIST_DIR}/../../../xplat/muse_vstream" ABSOLUTE)
idf_component_register(SRCS "${src_dir}/src/muse_vstream.c" INCLUDE_DIRS "${src_dir}/include")
# ESP-IDF maps __FILE__ only under the project and IDF: the ring's asserts name
# their file as this component's, as they did when it lived here, never by the
# build machine's absolute path.
target_compile_options(${COMPONENT_LIB} PRIVATE "-fmacro-prefix-map=${src_dir}/src=./components/muse_vstream")
