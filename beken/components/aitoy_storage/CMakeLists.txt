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
# The AI Toy's SD NAND, MFRC522 NFC reader and USB device port (docs/storage.md). core/ is portable
# and host-tested (host/run.sh): NDEF, the MFRC522 / ISO 14443 A path, USB mass storage, text helpers,
# the eyes' JPEG frame check and their AVIs' RIFF walk.
set(srcs
	ait_sd.c ait_eyes.c ait_nfc.c ait_usb.c ait_storage_cmd.c
	core/ait_ndef.c core/ait_rc522.c core/ait_msc.c core/ait_text.c core/ait_jpeg.c
	core/ait_avi.c)
# mg_bk_ota.h (an update under way: the 1200-baud restart is refused, as during a recording or a capture) is
# muse_gadget's private header.
armino_component_register(SRCS "${srcs}" INCLUDE_DIRS include core
	PRIV_INCLUDE_DIRS ${MG_CORE_INCS}
	PRIV_REQUIRES bk_common bk_cli bk_usb bk_vfs fatfs bk_video_player driver multimedia media_service
		aitoy_ui aitoy_audio aitoy_motion muse_gadget mg_cmd json)
