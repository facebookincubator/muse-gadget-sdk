#!/usr/bin/env bash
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

# Fetches what the Beken firmware builds with, at the revisions sdk_pins.sh
# names, into one directory outside this repository:
#   bk_avdk_smp/     Beken's Armino SMP SDK (Apache-2.0; ships Beken's
#                    Wi-Fi, Bluetooth and PHY libraries as binaries)
#   bk_solution_ai/  Beken's AI solution components (Apache-2.0)
#   toolchain/       xPack's build of Arm's GNU Arm Embedded Toolchain
#                    10.3-2021.10, the release Beken's SDK names
#   venv/            a Python venv with the SDK build scripts' packages
#
#   tools/fetch_sdk.sh [DIR]    DIR defaults to $BEKEN_SDK_ROOT, else ~/beken-sdk
#
# Linux x86_64 only (Beken's toolchain and build run there). Safe to run
# again: what is already at its pin is kept. Five patches change the SDK:
# the USB device port (control endpoint, zero-length writes, refused-request stalls), the DVP camera's close, the
# station's hold on a network's security and lwIP's ICMP error quote
# (sdk_usb_ep0.patch, sdk_camera_close.patch, sdk_wifi_sae_only.patch and
# sdk_lwip_icmp_quote.patch say why); nothing else in the SDK changes.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=sdk_pins.sh
. "$here/sdk_pins.sh"

root=${1:-${BEKEN_SDK_ROOT:-$HOME/beken-sdk}}
mkdir -p "$root"
root=$(cd "$root" && pwd)

case "$(uname -s)-$(uname -m)" in
Linux-x86_64) ;;
*) echo "fetch_sdk.sh: Beken's toolchain and build run on Linux x86_64 only" >&2; exit 1 ;;
esac
for tool in git curl sha256sum tar python3 cmake ninja make flock; do
	command -v "$tool" >/dev/null || { echo "fetch_sdk.sh: $tool is missing" >&2; exit 1; }
done
# one fetch at a time into a directory
exec 9>"$root/.fetch.lock"
flock 9

# One repository at one commit, shallow; a clone at another commit, or with
# changes to its tracked files (but the SDK's patches), is checked out at the
# pin again.
fetch_repo() {
	local dir=$1 url=$2 rev=$3
	if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$rev" ]; then
		if [ "$(sdk_tree "$dir")" != changed ]; then
			echo "$dir: at $rev"
			return
		fi
		echo "$dir: its tracked files differ from $rev: checking it out again"
	fi
	[ -d "$dir/.git" ] || git init -q "$dir"
	git -C "$dir" fetch -q --depth 1 "$url" "$rev"
	git -C "$dir" -c advice.detachedHead=false checkout -q --force FETCH_HEAD
	[ "$(git -C "$dir" rev-parse HEAD)" = "$rev" ] || { echo "$dir: not at $rev" >&2; exit 1; }
	echo "$dir: fetched $rev"
}
fetch_repo "$root/bk_avdk_smp" "$AVDK_URL" "$AVDK_REV"
fetch_repo "$root/bk_solution_ai" "$SOL_URL" "$SOL_REV"
# Until Beken's own SDK has them: the USB device port copied a control request's OUT data past its 1024-byte buffer
# (a host sending more than its wLength), bounded at the armed length and stalled beyond it, and omitted MUSB_INTRTXE
# on non-EP0 zero-length writes so their completion never fired, and acknowledged a refused control request's
# status stage over its stall (sdk_usb_ep0.patch); the prebuilt Bluetooth host archive overran its ATT Read
# Multiple handle table before checking its size and its authorization walk could spin forever, so Read Multiple
# is refused and the counter widened, and it read a request's parameters from past a PDU shorter than its fixed
# header, so such a request is answered Invalid PDU first, and an Error Response's and an Exchange MTU Response's
# the same way, so a shorter one is dropped or refused unread (sdk_bt_host_read_multiple.patch, a git binary delta on
# the archive); the
# DVP camera's work thread wrote into its handle after waking the close that frees it (sdk_camera_close.patch); the
# station fitted a network to any BSS of its name, so an open one joined a WPA2 network's name as open and a
# WPA2-only one got a handshake from an SAE-only network to guess the password from (sdk_wifi_sae_only.patch); lwIP's
# ICMP errors quoted 28 bytes of the packet they answer whatever its length, bytes from past a short one included
# (sdk_lwip_icmp_quote.patch). Each patch goes on files still as fetched.
for p in "${AVDK_PATCHES[@]}"; do
	mapfile -t files < <(sdk_patch_files "$p")
	if git -C "$root/bk_avdk_smp" --no-optional-locks diff --quiet HEAD -- "${files[@]}"; then
		git -C "$root/bk_avdk_smp" apply "$here/$p"
		echo "$root/bk_avdk_smp: $p applied"
	fi
done
[ "$(sdk_tree "$root/bk_avdk_smp")" = patched ] ||
	{ echo "fetch_sdk.sh: $root/bk_avdk_smp isn't the pin with ${AVDK_PATCHES[*]}" >&2; exit 1; }

# The toolchain is extracted beside its place, checked, stamped with the
# archive's SHA-256 and moved there whole: an interrupted extraction is never
# taken for an installed toolchain.
tc=$root/toolchain/$TC_NAME
if [ "$(cat "$tc/.sha256" 2>/dev/null)" != "$TC_SHA256" ]; then
	mkdir -p "$root/toolchain"
	tmp=$(mktemp -d "$root/toolchain/.fetch.XXXXXX")
	trap 'rm -rf "$tmp"' EXIT
	curl -fsSL -o "$tmp/$TC_FILE" "$TC_URL"
	echo "$TC_SHA256  $tmp/$TC_FILE" | sha256sum -c --quiet -
	tar -xzf "$tmp/$TC_FILE" -C "$tmp"
	echo 'int f(void) { return 0; }' | "$tmp/$TC_NAME/bin/arm-none-eabi-gcc" -mcpu=cortex-m33 -x c -c - -o "$tmp/check.o"
	echo "$TC_SHA256" >"$tmp/$TC_NAME/.sha256"
	rm -rf "$tc"
	mv "$tmp/$TC_NAME" "$tc"
	rm -rf "$tmp"
	trap - EXIT
fi
"$tc/bin/arm-none-eabi-gcc" --version | head -1

[ -x "$root/venv/bin/python3" ] || python3 -m venv "$root/venv"
"$root/venv/bin/python3" -m pip install -q --disable-pip-version-check --require-hashes -r "$here/requirements.txt"
echo "Beken SDK ready: export BEKEN_SDK_ROOT=$root"
