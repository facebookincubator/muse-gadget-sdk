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

# Builds the AI Toy firmware against the SDK tools/fetch_sdk.sh fetched.
#
#   tools/build.sh            a release build
#   tools/build.sh --bench    a bench build: the release config with
#                             projects/aitoy/overlay-bench.config after it
#                             (open output and the automation words; bench
#                             units only)
#
#   BEKEN_SDK_ROOT  where fetch_sdk.sh put the SDK (default ~/beken-sdk)
#   BUILD_JOBS      cores to build on (default: every core)
#   MG_SIGNING_KEY  the ECDSA P-256 key (PEM) update files are signed with
#                   (default dev_signing_key.pem, the public development key,
#                   which only a build with CONFIG_MG_DEV_SIGNING_KEY=y, the
#                   AI Toy defconfig's, signs with)
#   SOURCE_DATE_EPOCH  the build time the image carries, in seconds since 1970
#                   (default: the time of the commit the tree is at)
#
# Prints IMAGE <all-app.bin> <sha256> <size>, the whole flash image for the
# UART download, and SMP <file> <sha256> <size>, the update the Muse apps
# and mcumgr upload over Bluetooth.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck source=sdk_pins.sh
. "$here/tools/sdk_pins.sh"
variant=release
case "${1:-}" in
"") ;;
--bench) variant=bench ;;
*) echo "usage: tools/build.sh [--bench]" >&2; exit 2 ;;
esac

root=${BEKEN_SDK_ROOT:-$HOME/beken-sdk}
root=$(cd "$root" && pwd) || { echo "build.sh: no SDK at $root: run tools/fetch_sdk.sh" >&2; exit 1; }
# Absolute from here on: make later changes directory (projects/aitoy), so a relative BEKEN_SDK_ROOT would
# resolve SDK and toolchain paths against the wrong directory there.
# Each checkout at its pin, with its tracked files as fetch_sdk.sh leaves them: the solution untouched, the SDK with
# its patches (sdk_usb_ep0.patch, sdk_camera_close.patch, sdk_wifi_sae_only.patch, sdk_lwip_icmp_quote.patch) and
# nothing else.
check_rev() {
	local have
	have=$(git -C "$root/$1" rev-parse HEAD 2>/dev/null || echo none)
	[ "$have" = "$2" ] || { echo "build.sh: $root/$1 is at $have, not $2: run tools/fetch_sdk.sh" >&2; exit 1; }
	[ "$(sdk_tree "$root/$1")" = "$3" ] ||
		{ echo "build.sh: $root/$1's tracked files aren't what fetch_sdk.sh leaves ($3): run tools/fetch_sdk.sh" >&2; exit 1; }
}
check_rev bk_avdk_smp "$AVDK_REV" patched
check_rev bk_solution_ai "$SOL_REV" pinned
tc=$root/toolchain/$TC_NAME/bin
[ -x "$tc/arm-none-eabi-gcc" ] || { echo "build.sh: no toolchain in $tc: run tools/fetch_sdk.sh" >&2; exit 1; }
export SDK_DIR=$root/bk_avdk_smp
export BK_SOLUTION_DIR=$root/bk_solution_ai
# shellcheck disable=SC1091
. "$root/venv/bin/activate"

project=$here/projects/aitoy
# The board's GPIO tables and flash layout are those of Beken's own AI toy project (bk_solution_ai's
# beken_genie, for this board), taken from the pinned solution rather than copied into this repository.
genie=$BK_SOLUTION_DIR/projects/beken_genie
for f in ap/config/bk7258_ap/usr_gpio_cfg.h cp/config/bk7258/usr_gpio_cfg.h partitions/bk7258/auto_partitions.csv \
	partitions/bk7258/ram_regions.csv; do
	mkdir -p "$(dirname "$project/$f")"
	cmp -s "$genie/$f" "$project/$f" || cp "$genie/$f" "$project/$f"
done
# Armino reads one full config file per core, which it also writes back as it
# fills in the defaults: build.sh generates them from the tracked defconfig
# files (the bench one with the overlay after it: the last value wins), so a
# build leaves the tree as it was.
ap=$project/ap/config/bk7258_ap
cp_=$project/cp/config/bk7258
if [ "$variant" = bench ]; then
	cat "$ap/defconfig" "$project/overlay-bench.config" >"$ap/bench.config"
else
	cp "$ap/defconfig" "$ap/release.config"
fi
cp "$cp_/defconfig" "$cp_/$variant.config"
name=aitoy_$variant

# The key update files are signed with: its public half goes into the image
# (mg_bk_sign_key.h, mg_bk_ota.c), which then takes only files signed with it.
export MG_GEN_DIR=$project/build/gen/$name
mkdir -p "$MG_GEN_DIR" "$project/build/tmp"
# A build that doesn't say it's for development (CONFIG_MG_DEV_SIGNING_KEY, the last value in its config) stops
# here with the development key or with no readable key, before anything is built.
key=${MG_SIGNING_KEY:-$here/dev_signing_key.pem}
dev_key=()
[ "$(grep -E '^(# )?CONFIG_MG_DEV_SIGNING_KEY[= ]' "$ap/$variant.config" | tail -n 1)" = CONFIG_MG_DEV_SIGNING_KEY=y ] &&
	dev_key=(--dev-ok)
python3 "$here/tools/package_ota.py" key-header --key "$key" "${dev_key[@]}" "$MG_GEN_DIR/mg_bk_sign_key.h"
# The image's build id (mg_bk_smp.c): a hash of the sources, the variant and
# the signing key, so two different images never share one and one tree
# always builds the same. The update envelope carries it (package_ota.py).
repo=$(git -C "$here" rev-parse --show-toplevel 2>/dev/null || true)
inputs=(beken xplat protocols esp32/components esp32/main/net_discovery.c esp32/main/net_discovery.h
	esp32/main/wifi_mgr.h esp32/main/wifi_known_auth.h)
if [ -n "$repo" ]; then
	bid=$({ echo "$variant"; cat "$MG_GEN_DIR/mg_bk_sign_key.h"; git -C "$repo" rev-parse HEAD; cd "$repo"
		git diff HEAD --binary -- "${inputs[@]}"
		git ls-files -o --exclude-standard -z -- "${inputs[@]}" | xargs -0 -r sha256sum; } | sha256sum | cut -c1-8)
else
	# a source archive: every file of the inputs but what builds and tests write there
	bid=$({ echo "$variant"; cat "$MG_GEN_DIR/mg_bk_sign_key.h"; cd "$here/.."; find "${inputs[@]}" \( -name build \
		-o -name __pycache__ -o -name .tmp -o -path beken/projects/aitoy/partitions \
		-o -path 'beken/projects/aitoy/*/config/*/*.config' -o -path 'beken/projects/aitoy/*/config/*/usr_gpio_cfg.h' \) \
		-prune -o -type f -print0 | LC_ALL=C sort -z | xargs -0 -r sha256sum; } | sha256sum | cut -c1-8)
fi
[ "$bid" = 00000000 ] && bid=00000001
want="#define MG_BK_BUILD_ID 0x${bid}u"
[ "$(cat "$MG_GEN_DIR/mg_bk_build_id.h" 2>/dev/null)" = "$want" ] || echo "$want" >"$MG_GEN_DIR/mg_bk_build_id.h"
# The time the SDK stamps into each core's image (its build_version, __DATE__ " " __TIME__): the caller's
# SOURCE_DATE_EPOCH, else the time of the commit the tree is at, uncommitted changes and all (the build id tells
# those images apart), else, in a source archive, this file's own time (git archive gives every file its commit's).
# GCC takes it from the environment, so one tree always builds the same all-app.bin, byte for byte.
if [ -z "${SOURCE_DATE_EPOCH:-}" ]; then
	if [ -n "$repo" ]; then
		SOURCE_DATE_EPOCH=$(git -C "$repo" log -1 --no-show-signature --format=%ct)   # log.showSignature adds lines
	else
		SOURCE_DATE_EPOCH=$(stat -c %Y "$here/tools/build.sh")
	fi
fi
export SOURCE_DATE_EPOCH

export TMPDIR=$project/build/tmp
# Armino's ninja takes every core it sees: BUILD_JOBS pins it to fewer.
pin=()
[ -n "${BUILD_JOBS:-}" ] && pin=(taskset -c "0-$((BUILD_JOBS - 1))")
(cd "$project" && "${pin[@]}" make bk7258 SDK_DIR="$SDK_DIR" COMPILER_TOOLCHAIN_PATH="$tc" BK_CONFIG_FILE="$variant")
out=$project/build/bk7258/$name
img=$out/package/all-app.bin
echo "IMAGE $img $(sha256sum "$img" | cut -c1-64) $(stat -c %s "$img")"
rm -f "$out"/package/*.smp.bin   # an earlier build's update file
python3 "$here/tools/package_ota.py" --build-dir "$out" --key "$key" | sed 's/^PACKAGE /SMP /'
