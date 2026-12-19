#!/bin/bash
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

# The build time tools/build.sh gives the SDK's build (SOURCE_DATE_EPOCH, which GCC writes as __DATE__ and __TIME__):
# this tree's build.sh, run in a scratch tree over a stand-in SDK and a stand-in make that records what it was given:
# the caller's value, else the time of the commit the tree is at (uncommitted changes and all), else, outside a git
# checkout, build.sh's own file time.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
beken=$(cd "$here/../.." && pwd)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
unset SOURCE_DATE_EPOCH BUILD_JOBS MG_SIGNING_KEY
g() { git -c user.name=test -c user.email=test@example.com -c commit.gpgsign=false "$@"; }
commit() { GIT_AUTHOR_DATE="@$2 +0000" GIT_COMMITTER_DATE="@$2 +0000" g -C "$1" commit -q --allow-empty -m test; }

# The SDK: both checkouts at a commit build.sh's pins name, a toolchain and a venv in name only, the board files
sdk=$t/sdk
mkdir -p "$sdk/bk_avdk_smp" "$sdk/toolchain/tc/bin" "$sdk/venv/bin"
: >"$sdk/venv/bin/activate"
printf '#!/bin/sh\n' >"$sdk/toolchain/tc/bin/arm-none-eabi-gcc"
chmod +x "$sdk/toolchain/tc/bin/arm-none-eabi-gcc"
for f in ap/config/bk7258_ap/usr_gpio_cfg.h cp/config/bk7258/usr_gpio_cfg.h partitions/bk7258/auto_partitions.csv \
	partitions/bk7258/ram_regions.csv; do
	mkdir -p "$(dirname "$sdk/bk_solution_ai/projects/beken_genie/$f")"
	: >"$sdk/bk_solution_ai/projects/beken_genie/$f"
done
for d in bk_avdk_smp bk_solution_ai; do
	g -C "$sdk/$d" init -q
	g -C "$sdk/$d" add -A
	commit "$sdk/$d" 1000000000
done

# The tree: this build.sh, stand-ins for the files it reads, the build id's inputs
src=$t/src
mkdir -p "$src/beken/tools" "$src/beken/projects/aitoy/ap/config/bk7258_ap" "$src/beken/projects/aitoy/cp/config/bk7258" \
	"$src/xplat" "$src/protocols" "$src/esp32/components" "$src/esp32/main"
cp "$beken/tools/build.sh" "$src/beken/tools/"
cat >"$src/beken/tools/sdk_pins.sh" <<EOF
AVDK_REV=$(git -C "$sdk/bk_avdk_smp" rev-parse HEAD)
SOL_REV=$(git -C "$sdk/bk_solution_ai" rev-parse HEAD)
TC_NAME=tc
sdk_tree() { case \$1 in */bk_avdk_smp) echo patched ;; *) echo pinned ;; esac; }
EOF
echo 'import sys; print("/* key */", file=open(sys.argv[-1], "w"))' >"$src/beken/tools/package_ota.py"
echo CONFIG_MG_DEV_SIGNING_KEY=y >"$src/beken/projects/aitoy/ap/config/bk7258_ap/defconfig"
: >"$src/beken/projects/aitoy/cp/config/bk7258/defconfig"
: >"$src/beken/projects/aitoy/overlay-bench.config"
for f in net_discovery.c net_discovery.h wifi_mgr.h wifi_known_auth.h; do : >"$src/esp32/main/$f"; done
mkdir -p "$t/bin"
cat >"$t/bin/make" <<'EOF'
#!/bin/sh
echo "${SOURCE_DATE_EPOCH-unset}" >"$MAKE_SAW"
exit 3
EOF
chmod +x "$t/bin/make"
cp -a "$src" "$t/archive"
g -C "$src" init -q
g -C "$src" add -A
commit "$src" 1234567890

fails=0
# expect <what> <tree> <want> [VAR=value...]: what make got from build.sh in <tree>
expect() {
	local what=$1 tree=$2 want=$3 got rc=0
	shift 3
	rm -f "$t/saw"
	env "$@" PATH="$t/bin:$PATH" BEKEN_SDK_ROOT="$sdk" MAKE_SAW="$t/saw" GIT_CEILING_DIRECTORIES="$t" bash "$tree/beken/tools/build.sh" \
		>"$t/log" 2>&1 || rc=$?
	got=$(cat "$t/saw" 2>/dev/null || echo "no make (build.sh exit $rc: $(tail -n 1 "$t/log"))")
	if [ "$got" = "$want" ]; then
		echo "ok   $what: $got"
	else
		echo "FAIL $what: make got SOURCE_DATE_EPOCH=$got, want $want"
		fails=$((fails + 1))
	fi
}
expect "the commit's time" "$src" 1234567890
expect "the caller's value" "$src" 1500000000 SOURCE_DATE_EPOCH=1500000000
expect "an empty value is none" "$src" 1234567890 SOURCE_DATE_EPOCH=
echo changed >>"$src/beken/projects/aitoy/overlay-bench.config"
echo new >"$src/xplat/new.c"
expect "uncommitted changes keep the commit's time" "$src" 1234567890
g -C "$src" add -A
commit "$src" 1234567999
expect "a new commit, its time" "$src" 1234567999
# A signed commit with log.showSignature on: git log prints the signature's check ("No signature" here, with no
# allowed signers) before the format line.
ssh-keygen -q -t ed25519 -N '' -C test -f "$t/key" >/dev/null
GIT_AUTHOR_DATE="@1234568000 +0000" GIT_COMMITTER_DATE="@1234568000 +0000" g -C "$src" -c gpg.format=ssh \
	-c user.signingkey="$t/key" commit -q -S --allow-empty -m signed
g -C "$src" config log.showSignature true
expect "a signed commit with log.showSignature on, its time" "$src" 1234568000
g -C "$src" config --unset log.showSignature
touch -d @1111111111 "$t/archive/beken/tools/build.sh"
expect "outside a git checkout, build.sh's time" "$t/archive" 1111111111
expect "outside a git checkout, the caller's value" "$t/archive" 1500000000 SOURCE_DATE_EPOCH=1500000000
[ "$fails" -eq 0 ] || exit 1
echo "PASS build time (SOURCE_DATE_EPOCH): the caller's, else the commit's, else build.sh's own"
