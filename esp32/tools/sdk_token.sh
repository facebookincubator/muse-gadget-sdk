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
# shellcheck shell=bash

# The build directory and SDK token of a build, for tools/board.sh and
# tools/muse/board.sh (they source this; AGENTS.md, Muse Gadgets SDK token).
# A build gets the token of the protected fragment, or none without one, and
# its "SDK token: ..." line says what its app image holds. The token only
# passes through files and pipes: never a shell variable, a command line, the
# shell's trace or the output.
#
# ESP-IDF applies SDKCONFIG_DEFAULTS, the fragment included, only to options a
# build directory's sdkconfig doesn't have yet: without sdk_token_sync, the
# token a directory was first built with stays in every later image after the
# fragment is rotated or removed.

# A token as the firmware takes one (main/identity.c, tools/mg_ble_client.py).
SDK_TOKEN_ERE='mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]'

# muse_build_root TREE: makes and prints the private (0700) directory the
# helpers build the esp32 tree TREE in: MUSE_BUILD_ROOT (a relative one from
# the directory the command runs in), or
# ~/.cache/muse-gadgets/builds/<checkout>-<cksum of TREE's real path>/, outside
# the tree. tools/muse/avatar.py's build_root() names the same one. One inside
# the checkout is refused before anything is made (muse_outside_checkout).
muse_build_root() {
    local tree root
    tree=$(cd "$1" && pwd -P) || return 1
    root=${MUSE_BUILD_ROOT:-$HOME/.cache/muse-gadgets/builds/$(basename "$(dirname "$tree")")-$(printf %s "$tree" | cksum | cut -d' ' -f1)}
    muse_outside_checkout "$tree" "$root" || return 1
    mkdir -p "$root" && chmod 700 "$root" && (cd "$root" && pwd)
}

# muse_outside_checkout TREE DIR: fails, saying so, if DIR (there yet or not)
# is inside the checkout of the esp32 tree TREE (its parent): builds hold the
# token. Same place by the file system's word, not by name: a link, a case
# variant or a macOS firmlink to it counts.
muse_outside_checkout() {
    local checkout p
    checkout=$(cd "$1" && pwd -P) || return 1
    checkout=${checkout%/*}; checkout=${checkout:-/}
    p=$(muse_real_path "$2") || { echo "error: can't tell where $2 leads (a loop of links?)" >&2; return 1; }
    while :; do
        if [ "$p" -ef "$checkout" ]; then
            echo "error: $2 is inside this checkout ($checkout), but builds hold your SDK token: set" \
                 "MUSE_BUILD_ROOT to a private directory outside it" >&2
            return 1
        fi
        [ "$p" = / ] && return 0
        p=${p%/*}; p=${p:-/}
    done
}

# muse_real_path PATH: PATH (a relative one from here) with its links resolved,
# as Python's os.path.realpath (and so idf.py) gives it, also where it doesn't
# exist yet, through links to nothing yet too: the directory a build there makes.
muse_real_path() {
    local p="" rest=$1 part target hops=0
    case $rest in /*) ;; *) rest=$PWD/$rest ;; esac
    while [ -n "$rest" ]; do
        rest=${rest#/}; part=${rest%%/*}
        case $rest in */*) rest=/${rest#*/} ;; *) rest="" ;; esac
        case $part in
            ""|.) ;;
            ..) p=${p%/*} ;;
            *) p=$p/$part
               if [ -d "$p" ]; then
                   p=$(cd -P "$p" && pwd -P) || return 1; p=${p%/}
               elif [ -L "$p" ]; then   # a link to nothing yet: where it leads
                   hops=$((hops + 1)); [ "$hops" -le 40 ] || return 1
                   target=$(readlink "$p") || return 1
                   case $target in /*) ;; *) target=${p%/*}/$target ;; esac
                   rest=$target$rest; p=""
               fi ;;
        esac
    done
    printf '%s\n' "${p:-/}"
}

# sdk_token_fragment TREE: prints the fragment a build of the esp32 tree TREE
# takes its token from: MUSE_SDK_TOKEN_FRAGMENT (a relative one from here), or
# ~/.config/muse-gadgets/sdkconfig.sdk_token when it isn't set. Set but empty
# is no token (TREE/tools/sdkconfig.no_sdk_token), never the default fragment.
sdk_token_fragment() {
    local f=${MUSE_SDK_TOKEN_FRAGMENT-$HOME/.config/muse-gadgets/sdkconfig.sdk_token}
    f=${f:-$1/tools/sdkconfig.no_sdk_token}
    case $f in /*) ;; *) f=$PWD/$f ;; esac
    printf '%s\n' "$f"
}

# What FILE (a fragment or an sdkconfig) sets CONFIG_GADGET_SDK_TOKEN to, as
# kconfgen reads a defaults file (quotes and all: the last such line, without
# blanks around it), or "" if FILE is missing or sets none.
sdk_token_value() {
    if [ -r "$1" ]; then sed -n 's/^[[:space:]]*CONFIG_GADGET_SDK_TOKEN=//p' "$1"; fi |
        awk '{ sub(/[ \t\r]+$/, "") } $0 != "" { v = $0 } END { print (v == "" ? "\"\"" : v) }'
}

# The token FILE sets: the quoted string the value starts with, as kconfgen
# takes it, without its quotes; nothing if none.
sdk_token_text() { sdk_token_value "$1" | sed -nE 's/^"(([^"\\]|\\.)*)".*/\1/p'; }

# sdk_token_fragment_ok FRAGMENT, before anything is built: fails, saying so
# and showing none of it, if MUSE_SDK_TOKEN_FRAGMENT is itself a token, or
# FRAGMENT sets a token that isn't a valid one, or holds one but no
# CONFIG_GADGET_SDK_TOKEN="..." line (a bare token file, a misspelled or
# unquoted line).
sdk_token_fragment_ok() {
    case $1 in *mgst_*)
        echo "error: MUSE_SDK_TOKEN_FRAGMENT holds a token, not the path of a fragment: nothing of it is shown" >&2
        return 1 ;;
    esac
    [ -r "$1" ] || return 0
    if sdk_token_text "$1" | grep . >/dev/null; then
        sdk_token_text "$1" | LC_ALL=C grep -xE "$SDK_TOKEN_ERE" >/dev/null && return 0
        echo "error: $1 sets CONFIG_GADGET_SDK_TOKEN to something that isn't a valid token (not shown):" \
             "copy it again from gadgets.muse.ai" >&2
        return 1
    fi
    LC_ALL=C awk '/mgst_/ && !/^[ \t]*#/ { bad = 1 } END { exit bad }' "$1" && return 0
    echo "error: $1 holds a token, but its last CONFIG_GADGET_SDK_TOKEN=\"...\" line doesn't set it (a file" \
         "holding just the token won't do: the owner's fragment is sdkconfig.sdk_token beside it). Nothing of it" \
         "is shown or built." >&2
    return 1
}

# sdk_token_defaults FRAGMENT BUILD_DIR: what goes last in SDKCONFIG_DEFAULTS,
# after every overlay. FRAGMENT's token, when it sets one, alone in one plain
# line in BUILD_DIR/sdkconfig.sdk_token (written through a pipe): kconfgen never
# reads FRAGMENT's own lines, so it can't print one (it prints a line it can't
# read and both values of an option set twice). Without one, no token as the
# final word, tools/sdkconfig.no_sdk_token (relative to the esp32 tree, as the
# overlays are), so no other defaults file brings one back.
sdk_token_defaults() {
    local copy=$2/sdkconfig.sdk_token tmp
    if [ "$1" -ef "$copy" ]; then
        echo "error: $1 is the copy the build makes of a fragment's token: name your own fragment" >&2
        return 1
    fi
    if sdk_token_text "$1" | LC_ALL=C grep -xE "$SDK_TOKEN_ERE" >/dev/null; then
        # A new private file renamed into the place of whatever was there: never
        # written through a link.
        mkdir -p "$2" && tmp=$(mktemp "$2/.sdk_token.XXXXXX") &&
            { sdk_token_text "$1" | sed 's/.*/CONFIG_GADGET_SDK_TOKEN="&"/' > "$tmp" && rm -f "$copy" &&
              mv "$tmp" "$copy" || { rm -f "$tmp"; false; }; } &&
            printf ';%s' "$copy"
    else
        rm -f "$copy" && printf ';%s' tools/sdkconfig.no_sdk_token
    fi
}

# sdk_token_unasked FILE FRAGMENT: 0 if FILE holds a token FRAGMENT doesn't
# give (any token, when it gives none), 1 if not, 2 if FILE couldn't be read.
sdk_token_unasked() {
    if sdk_token_text "$2" | LC_ALL=C grep -xE "$SDK_TOKEN_ERE" >/dev/null; then
        LC_ALL=C grep -aoE "$SDK_TOKEN_ERE" "$1" | LC_ALL=C grep -vxF -f <(sdk_token_text "$2") >/dev/null
        set -- "${PIPESTATUS[@]}"
        [ "$1" -le 1 ] && [ "$2" -le 1 ] || return 2
        return "$2"
    fi
    LC_ALL=C grep -aE "$SDK_TOKEN_ERE" "$1" >/dev/null
}

# sdk_token_check_file FILE FRAGMENT: fails, saying so, unless FILE can be read
# and holds no token FRAGMENT doesn't give.
sdk_token_check_file() {
    local rc
    if [ -f "$1" ] && [ -r "$1" ]; then sdk_token_unasked "$1" "$2"; rc=$?; else rc=2; fi
    case $rc in
        1) return 0 ;;
        0) echo "error: $1 holds an SDK token that $2 doesn't give (with no token there, any token)," \
                "so it isn't used: build it again; if the build still has it, look for" \
                "CONFIG_GADGET_SDK_TOKEN in the build's sdkconfig and SDKCONFIG_DEFAULTS files" >&2 ;;
        *) echo "error: can't read $1 to check its SDK token, so it isn't used" >&2 ;;
    esac
    return 1
}

# sdk_token_check BUILD_DIR FRAGMENT, after a build and before a flash: the
# app image in BUILD_DIR, as sdk_token_check_file.
sdk_token_check() { sdk_token_check_file "$1/muse-gadget.bin" "$2"; }

# sdk_token_sync BUILD_DIR FRAGMENT, before a build: unless BUILD_DIR/sdkconfig
# already has the token FRAGMENT gives (none without it), takes the token, and
# the "# default:" mark ESP-IDF puts before an option at its default, out of
# it, so the build sets it from FRAGMENT, as a first build would. Nothing else
# in the file changes, and with the right token it isn't touched.
sdk_token_sync() {
    local config=$1/sdkconfig
    [ -f "$config" ] || return 0
    cmp -s <(sdk_token_text "$config") <(sdk_token_text "$2") && return 0
    (umask 077 && awk 'held != "" { if ($0 !~ /^[ \t]*CONFIG_GADGET_SDK_TOKEN=/) print held; held = "" }
                       /^# default:$/ { held = $0; next }
                       /^[ \t]*CONFIG_GADGET_SDK_TOKEN=/ { next }
                       { print }
                       END { if (held != "") print held }' "$config" > "$config.tmp") &&
        mv -f "$config.tmp" "$config"
}

# sdk_token_status BUILD_DIR FRAGMENT: what the app image in BUILD_DIR holds,
# as one "SDK token: ..." line.
sdk_token_status() {
    local image=$1/muse-gadget.bin
    if [ ! -f "$image" ]; then
        echo "SDK token: no app image in $1"
    elif [ ! -r "$image" ]; then
        echo "SDK token: unknown (can't read $image)"
    elif sdk_token_unasked "$image" "$2"; then
        echo "SDK token: the image holds one other than $2's (an older build, or one set in a config file)"
    elif sdk_token_text "$2" | LC_ALL=C grep -qxE "$SDK_TOKEN_ERE" &&
         LC_ALL=C grep -aqF -f <(sdk_token_text "$2") "$image"; then
        echo "SDK token: from $2"
    elif sdk_token_text "$2" | LC_ALL=C grep -qxE "$SDK_TOKEN_ERE"; then
        echo "SDK token: none (this build doesn't keep the one in $2)"
    elif sdk_token_text "$2" | grep -q .; then
        echo "SDK token: none ($2 sets one that isn't a valid token)"
    elif [ -r "$2" ]; then
        echo "SDK token: none ($2 sets no token)"
    elif [ -e "$2" ]; then
        echo "SDK token: none (can't read $2)"
    else
        echo "SDK token: none ($2 not found; AGENTS.md, Muse Gadgets SDK token)"
    fi
}
