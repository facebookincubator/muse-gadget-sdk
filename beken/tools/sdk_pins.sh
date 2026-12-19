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

# What the firmware builds with: fetch_sdk.sh fetches it, build.sh checks it.
AVDK_URL=https://github.com/bekencorp/bk_avdk_smp.git
AVDK_REV=a4a71ea1482d4c42d0e1bfc4f983b30f529b7be4 # tag release/v3.1.1.11
SOL_URL=https://github.com/bekencorp/bk_solution_ai.git
SOL_REV=0aeec6b57ad0fea8defdfaacb2005865f78916a0 # tag release/v3.1.1.11
TC_VER=10.3.1-2.3
TC_NAME=xpack-arm-none-eabi-gcc-$TC_VER
TC_FILE=$TC_NAME-linux-x64.tar.gz
TC_URL=https://github.com/xpack-dev-tools/arm-none-eabi-gcc-xpack/releases/download/v$TC_VER/$TC_FILE
TC_SHA256=559dcf1c2dfddac513110fe23da0ef254032c09967eaa901f075515d51818719
# The patches fetch_sdk.sh applies to the SDK, and each file they change: "patch file SHA-256 once patched" (what
# build.sh builds). sdk_usb_ep0.patch bounds the USB device port's control endpoint, enables the TX interrupt on
# non-EP0 zero-length writes and keeps a refused control request's stall standing; sdk_camera_close.patch keeps the
# DVP camera's work thread off its handle once it has woken the close that frees it; sdk_wifi_sae_only.patch holds a
# station config's network to its security: SAE alone with protected management frames required for
# WIFI_SECURITY_WPA3_SAE, WPA2-Personal or better (never WPA, WEP or open) for a WPA2 or WPA2/WPA3 value;
# sdk_lwip_icmp_quote.patch bounds lwIP's ICMP error quote to the bytes the packet has;
# sdk_bt_host_read_multiple.patch (a git binary delta) makes the prebuilt Bluetooth host archive refuse ATT Read
# Multiple and Prepare Write, whose handlers overran their tables and underflowed a truncated PDU's length,
# bounds Find By Type Value's retry loop, which refetched forever when its last type match mismatched in value,
# makes its value and type compares take the stored lengths rather than the request's (exact value match; type
# UUIDs only 2 or 16 bytes),
# stubs the ATT authorization walk, which indexed the attribute table by attacker-supplied handles before dispatch
# where this firmware registers no ATT-level authorization at all, answers a request shorter than its opcode's
# fixed header Invalid PDU before any of it is read, where the handlers read their handles, offsets and types from
# past the PDU's end, and reads an Error Response's or an Exchange MTU Response's parameters only from a PDU that
# holds them (a shorter Error Response is dropped, a shorter Exchange MTU Response refused), where the ATT layer read
# them from past it (the patch file says exactly which bytes).
AVDK_PATCHES=(sdk_usb_ep0.patch sdk_camera_close.patch sdk_wifi_sae_only.patch sdk_lwip_icmp_quote.patch sdk_bt_host_read_multiple.patch)
AVDK_PATCHED=(
	"sdk_usb_ep0.patch ap/components/bk_usb/CherryUSB/port/beken_musb/usb_dc_beken_musb_mhdrc.c 732ae65e89fd69b02647d561db532785b019cdf8fcdd752a90ecb564ee82408c"
	"sdk_camera_close.patch ap/components/bk_dvp/src/bk_dvp.c 6ab8942a7b1b63c45d1307f5416d720a62e701b82c55cf20da6ac981498178b5"
	"sdk_bt_host_read_multiple.patch ap/components/bk_libs/bk7258_ap/libs/libbluetooth_host_dm_dual_ap.a 22f025394c55b63048e47b7ea2c12733f16f103ce329bef2fd748a2cc9ef5972"
	"sdk_bt_host_read_multiple.patch ap/components/bk_libs/bk7258_ap/hash/libs_hash.txt bf642020d3072ae3cd53cb62cf0df1cb1801415126988f63a289da8c84f62bd6"
	"sdk_wifi_sae_only.patch cp/components/bk_wifi/src/wifi_v2.c 834f8e13419680870c760c0fc7386bc12134784083d31c0f45b0ebe76ee69fea"
	"sdk_wifi_sae_only.patch cp/components/wpa_supplicant-2.10/wpa_supplicant/config_none.c b0a1b305cca929d5705ead2fcd51183b8ed667b92c8343e3950754c1ac1de233"
	"sdk_lwip_icmp_quote.patch ap/components/lwip_intf_v2_1/lwip-2.1.2/src/core/ipv4/icmp.c 59fb595245b88267eb10abaeaadd2c9b15263c6c70ee34161fe19e62134c70b3"
	"sdk_lwip_icmp_quote.patch cp/components/lwip_intf_v2_1/lwip-2.1.2/src/core/ipv4/icmp.c 584d145ce41ebe6e0db134d4e60a5f79089e130d7643c393e3a0e2c7a47e8ff8"
)

# The files one of AVDK_PATCHES changes, one per line.
sdk_patch_files() {
	local e p f h
	for e in "${AVDK_PATCHED[@]}"; do
		read -r p f h <<<"$e"
		if [ "$p" = "$1" ]; then
			echo "$f"
		fi
	done
}

# A checkout's tracked files against its pin: "pinned" (as fetched), "patched" (the SDK with every AVDK patch, nothing
# else changed), "partial" (the SDK with some of them whole, every file of the others as fetched, nothing else
# changed) or "changed" (anything else, a patch with some of its files done and others not included).
sdk_tree() {
	local dir=$1 e p q f h ex=() whole=0 done_n todo_n
	if git -C "$dir" --no-optional-locks diff --quiet HEAD; then
		echo pinned
		return
	fi
	if [ "$(basename "$dir")" = bk_avdk_smp ]; then
		for e in "${AVDK_PATCHED[@]}"; do
			read -r p f h <<<"$e"
			ex+=(":(exclude)$f")
		done
		if git -C "$dir" --no-optional-locks diff --quiet HEAD -- . "${ex[@]}"; then
			for p in "${AVDK_PATCHES[@]}"; do
				done_n=0
				todo_n=0
				for e in "${AVDK_PATCHED[@]}"; do
					read -r q f h <<<"$e"
					if [ "$q" != "$p" ]; then
						continue
					elif [ "$(sha256sum <"$dir/$f" 2>/dev/null | cut -c1-64)" = "$h" ]; then
						done_n=$((done_n + 1))
					elif git -C "$dir" --no-optional-locks diff --quiet HEAD -- "$f"; then
						todo_n=$((todo_n + 1))
					else
						echo changed
						return
					fi
				done
				if [ "$done_n" -gt 0 ] && [ "$todo_n" -gt 0 ]; then
					echo changed   # the patch half applied: checked out again, then applied whole
					return
				elif [ "$done_n" -gt 0 ]; then
					whole=$((whole + 1))
				fi
			done
			if [ "$whole" -eq "${#AVDK_PATCHES[@]}" ]; then
				echo patched
				return
			elif [ "$whole" -gt 0 ]; then
				echo partial
				return
			fi
		fi
	fi
	echo changed
}
