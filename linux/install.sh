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

# Install the Linux Device SDK in your own account, on Linux or macOS.
#
#   curl -fsSL <url>/install.sh | bash
#   bash install.sh [--from SOURCE] [--yes] [--no-pair] [--start-at-boot]
#                   [--proxy URL [--no-proxy HOSTS]]
#   bash install.sh --uninstall [--purge]
#
# On Linux it installs the system packages and BlueZ settings musegadget needs,
# with sudo only for what's missing; a pinned and checksum-verified uv, and
# musegadget, into ~/.local/share/musegadget; your SDK token into your
# credential store; and a systemd user service, which runs musegadget as you.
# Then it opens Bluetooth pairing for the Muse app. An earlier install that ran
# musegadget as root moves into your account (migrate_root_install), still
# paired. On macOS it installs in your own account too: see macos_main.

set -euo pipefail

UV_VERSION="0.9.9"
# musegadget runs in your own account (config.LINUX_HOME, config.MACOS_HOME);
# main stops without a HOME, which --help doesn't need.
PREFIX="${HOME-}/.local/share/musegadget"
if [ "$(uname -s 2>/dev/null)" = Darwin ]; then PREFIX="${HOME-}/Library/Application Support/musegadget"; fi
STATE_DIR="$PREFIX/state"
VENV="$PREFIX/venv"
BIN="${HOME-}/.local/bin/musegadget"
UNIT="${HOME-}/.config/systemd/user/musegadget.service"
# The service's proxy: a drop-in naming an env file only you can read.
PROXY_DIR="$UNIT.d"
PROXY_DROPIN="$PROXY_DIR/proxy.conf"
PROXY_ENV="$PROXY_DIR/proxy.env"
LINGER_DIR=/var/lib/systemd/linger   # a file for each user started at boot (loginctl enable-linger)
MACOS_AGENT="${HOME-}/Library/LaunchAgents/musegadget.plist"
MACOS_LOG="${HOME-}/Library/Logs/musegadget.log"
MACOS_CA_BUNDLE="/etc/ssl/cert.pem"
BLUEZ_CONF="/etc/bluetooth/main.conf"
BLUEZ_DROPIN="/etc/systemd/system/bluetooth.service.d/zz-musegadget.conf"
BLUEZ_CONFD="/etc/conf.d/bluetooth"
BLUEZ_DINIT="/etc/dinit.d/bluetoothd"
BLUEZ_DINIT_SYSTEM="/usr/lib/dinit.d/bluetoothd"
# An earlier install, which ran musegadget as root (migrate_root_install): its
# program, state and command, its service on each init, and the proxy each kept.
ROOT_PREFIX="/opt/musegadget"
ROOT_STATE_DIR="/var/lib/musegadget"
ROOT_RUN_DIR="/run/musegadget"
MACHINE_ID_FILE="/etc/machine-id"                 # systemd's, which ConditionHost= matches
DBUS_MACHINE_ID_FILE="/var/lib/dbus/machine-id"   # without systemd
OPENRC_DEFAULT="/etc/runlevels/default"   # OpenRC's default runlevel: a service there starts at boot
DINIT_BOOT_D="/etc/dinit.d/boot.d"        # dinit's boot service waits for what's linked here (dinitctl enable)
ROOT_MOVED_TO_NOTE="/var/lib/musegadget.moved-to"   # the account a move under way hands its device to
ROOT_RUN_AS_NOTE="/var/lib/musegadget.run-as"   # a plain --uninstall kept its state: and its command account
ROOT_BIN="/usr/local/bin/musegadget"
ROOT_UNITS=(/etc/systemd/system/musegadget.service /etc/init.d/musegadget /etc/dinit.d/musegadget)
ROOT_PROXY_DIR="/etc/systemd/system/musegadget.service.d"
ROOT_PROXY_CONFD="/etc/conf.d/musegadget"
ROOT_PROXY_DINIT_ENV="/etc/musegadget/proxy.env"
DEFAULT_SOURCE="git+https://github.com/facebookincubator/muse-gadget-sdk@main#subdirectory=linux"
APT_PACKAGES=(bluez python3 python3-dbus python3-gi python3-cryptography curl ca-certificates)
ARCH_PACKAGES=(bluez python python-dbus python-gobject python-cryptography curl ca-certificates)
FEDORA_PACKAGES=(bluez python3 python3-dbus python3-gobject python3-cryptography curl ca-certificates)
# python3-* are provided by the packages for the interpreter that owns
# /usr/bin/python3 (python313-* today), so they follow its version. The root
# CAs are in ca-certificates-mozilla, only a recommendation of ca-certificates.
SUSE_PACKAGES=(bluez python3 python3-dbus-python python3-gobject python3-cryptography curl ca-certificates ca-certificates-mozilla)
GENTOO_PACKAGES=(net-wireless/bluez dev-lang/python dev-python/dbus-python dev-python/pygobject dev-python/cryptography net-misc/curl app-misc/ca-certificates)
# bash is a runtime need, not just this script's interpreter: the service's
# system.run executes /bin/bash, which Chimera does not ship by default.
CHIMERA_PACKAGES=(bluez python python-dbus python-gobject python-cryptography curl ca-certificates bash)
# The root CAs musegadget won't run with, as COMPROMISED_ROOTS in
# src/musegadget/tls.py has them (tests/test_install_sh.py checks): the
# certificate's SHA-256, its SubjectPublicKeyInfo's SHA-256, then its name.
COMPROMISED_ROOTS=(
    "86a1ecba089c4a8d3bbe2734c612ba341d813e043cf9e8a862cd5c57a36bbe6b 8d417db2dd8bf5e3084d1e3f196d583849d81bdd4c00c70b9d39369e96b8c782 emSign ECC Root CA - G3"
    "d7a7a0fb5d7e2731d771e9484ebcdef71d5f0c3e0a2948782bc83ee0ea699ef4 bd153ed7b0434f6886b17bce8bbe84ed340c7132d702a8f4fa318f756ecbd6f3 Comodo AAA Services root"
)
# The distros' CA bundles: on Debian, Ubuntu and Arch; on Fedora and RHEL; on
# SUSE.
CA_BUNDLES=(/etc/ssl/certs/ca-certificates.crt /etc/pki/tls/certs/ca-bundle.crt /var/lib/ca-certificates/ca-bundle.pem)
CA_FILE=""   # The CA bundle downloads use, once checked: $PREFIX/ca-bundle.crt.
# On Debian, the roots update-ca-certificates puts in the store: one file
# under CA_CERTIFICATES_DIR per line, and '!' in front of a line deselects it.
CA_CERTIFICATES_CONF=/etc/ca-certificates.conf
CA_CERTIFICATES_DIR=/usr/share/ca-certificates
# update-ca-certificates also adds every .crt under this one.
CA_CERTIFICATES_LOCAL_DIR=/usr/local/share/ca-certificates
# Its links, one NAME.pem per certificate it adds, and OpenSSL's hash links.
CA_CERTIFICATES_LINK_DIR=/etc/ssl/certs
# An empty CA directory for curl and git, so that they look only in CA_FILE.
NO_CA_DIR="$PREFIX/no-ca-dir"
# The interpreter musegadget's venv is built on, with the distro's bindings
# and python3-cryptography.
SYSTEM_PYTHON=/usr/bin/python3

say() { printf '\033[1m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[33mwarning:\033[0m %s\n' "$*" >&2; }
die() { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }
# Stops with musegadget's own exit status for an unsafe trust store.
die_trust_store() { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 78; }
# Stops because the system trust store isn't safe, with how to fix it. An
# earlier install's service is stopped first, before the fix is worked out:
# with that store, newer musegadget refuses to run and older musegadget
# shouldn't connect.
refuse_trust_store() {
    if systemd_running && [ -e "$UNIT" ]; then
        systemctl --user stop musegadget.service >/dev/null 2>&1 || true
    fi
    if root_install; then stop_root_service; fi
    if [ "${DISTRO_FAMILY:-}" = macos ]; then
        launchctl bootout "gui/$(id -u)/musegadget" >/dev/null 2>&1 || true
    fi
    die_trust_store "$1 $(trust_store_fix "${2:-}")"
}

usage() {
    cat <<EOF
Usage: install.sh [options]

  --from SOURCE     Install musegadget from SOURCE: a local linux/ checkout, a
                    wheel file, or a URL (git+https://, https://, file:///),
                    alone or as NAME @ URL. Nothing else, so uv never misreads
                    a path. Default: $DEFAULT_SOURCE
  --yes             Don't ask for confirmation, or for the SDK token: set
                    MUSEGADGET_SDK_TOKEN to give it.
  --no-pair         Install without opening Bluetooth pairing.
  --start-at-boot   Start musegadget at boot, before anyone logs in, without
                    asking (Linux).
  --proxy URL       Reach the internet through this HTTP proxy, given as
                    http://[user:password@]host:port. This installer uses it,
                    and the service keeps using it; later runs reuse it.
                    --proxy none removes it.
  --no-proxy HOSTS  With --proxy: hosts to reach directly, comma-separated,
                    as in no_proxy.
  --uninstall       Remove musegadget. Keeps the device identity and pairing
                    in $STATE_DIR, and the SDK token, unless --purge is also
                    given.
  -h, --help        Show this help.

musegadget runs in your own account, and Muse's commands run as you, so they
can read the device's own credentials. The installer asks for your SDK token
from gadgets.muse.ai (or takes it from MUSEGADGET_SDK_TOKEN) and keeps it in
your login Keychain on a Mac; on Linux in your login keyring or systemd-creds,
else in a file only you can read. On Linux it asks for sudo only to install
system packages and settings that are missing, and runs musegadget as a systemd
user service: while you're logged in, or from boot if you choose. --proxy is
Linux only. Your Muse lists the device under this computer's hostname.
EOF
}

# Prompts read the terminal, not stdin, so `curl ... | bash` still works.
ask() {
    local prompt="$1" answer
    if [ "$ASSUME_YES" = 1 ]; then return 0; fi
    # A /dev/tty that exists can still fail to open, with no controlling terminal.
    if ! { : </dev/tty; } 2>/dev/null; then die "no terminal to confirm on; rerun with --yes"; fi
    printf '%s [Y/n] ' "$prompt" >/dev/tty
    read -r answer </dev/tty || return 1    # end of input (Ctrl-D) is not a yes
    case "$answer" in ""|y|Y|yes|YES) return 0 ;; *) return 1 ;; esac
}

# A question whose answer is no unless you say yes; --yes doesn't say it.
ask_no() {
    local answer
    if [ "$ASSUME_YES" = 1 ] || ! { : </dev/tty; } 2>/dev/null; then return 1; fi
    printf '%s [y/N] ' "$1" >/dev/tty
    read -r answer </dev/tty || return 1
    case "$answer" in y|Y|yes|YES) return 0 ;; *) return 1 ;; esac
}

# How the few root commands run (system packages and settings, an earlier
# root install's removal): sudo, or doas on Chimera, which does not ship sudo.
# Preset ELEVATE to choose; the tests do, and so does a caller who has both.
ELEVATE=""
pick_elevate() {
    if [ -n "$ELEVATE" ]; then return; fi
    if command -v sudo >/dev/null 2>&1; then ELEVATE=sudo;
    elif command -v doas >/dev/null 2>&1; then ELEVATE=doas;
    else ELEVATE=sudo; fi
}

# sudo drops the caller's environment, so with a proxy every root command
# gets it explicitly: the package manager needs it. It goes through the
# environment, not the command line, which other accounts can read (ps, sudo's
# log) and the URL can hold a password. doas has no --preserve-env, and the
# command line is the only other way through, so a proxied root command under
# doas is refused rather than leaked.
as_root() {   # with the usual umask, not the installer's own (main's 077)
    pick_elevate
    if [ -z "${PROXY:-}" ]; then (umask 022; "$ELEVATE" "$@"); return; fi
    [ "$ELEVATE" != doas ] ||
        die "a proxy cannot be handed to root commands through doas. Install sudo to use --proxy here."
    use_proxy
    (umask 022; sudo --preserve-env="http_proxy,https_proxy${NO_PROXY_HOSTS:+,no_proxy}" "$@")
}

# The proxy for the installer's own downloads and pairing, which run as you
# (as_root hands it to root's commands).
use_proxy() {
    [ -n "$PROXY" ] || return 0
    export http_proxy="$PROXY" https_proxy="$PROXY"
    if [ -n "$NO_PROXY_HOSTS" ]; then export no_proxy="$NO_PROXY_HOSTS"; fi
}

# Writes its input to the file $2 with mode $1, replacing any file there: into
# a new file beside it, then renamed over it, so a file another program reads
# is never half written. The input may be a secret; it never reaches a command
# line. A directory or a symbolic link there (a masked systemd unit links to
# /dev/null) is left alone and stops the installer. A subshell, so its cleanup
# trap never replaces the caller's.
write_file() (
    mode="$1" dest="$2" tmp=""
    trap 'if [ -n "$tmp" ]; then rm -f -- "$tmp"; fi' EXIT
    if [ -d "$dest" ] || [ -L "$dest" ]; then
        die "couldn't write $dest: it is a directory or a symbolic link. Move it away and rerun."
    fi
    if ! mkdir -p -- "${dest%/*}" || ! tmp="$(mktemp "${dest%/*}/.${dest##*/}.XXXXXX")"; then die "couldn't write $dest."; fi
    { cat >"$tmp" && chmod "$mode" "$tmp" && mv -f -- "$tmp" "$dest"; } || die "couldn't write $dest."
    tmp=""
)

systemd_running() { [ -d /run/systemd/system ]; }
openrc_running() { [ -f /run/openrc/softlevel ]; }
dinit_running() { [ -S /run/dinitctl ]; }
# dinit keeps a loaded service's description (its command, environment and
# env file) until it is reloaded: a restart alone runs the old one again.
dinit_reload() {
    if as_root dinitctl status "$1" >/dev/null 2>&1; then
        as_root dinitctl reload "$1"
    fi
}

# --- Proxy -------------------------------------------------------------------

# Values go into systemd's EnvironmentFile= and onto command lines unquoted,
# so refuse anything that would need quoting there.
plain_value() {
    [ -n "$1" ] || return 1
    case "$1" in *[[:space:]]*) return 1 ;; esac
    case "$1" in *[\"\'\\$\`]*) return 1 ;; esac
}

# HTTP CONNECT is the one kind of proxy that urllib, websockets and the setup
# probe all support. websockets refuses a path, query or fragment, and its
# error, which the service logs, shows the whole URL with any password. The
# port is required: without one, urllib uses 443 and websockets 80.
valid_proxy() {
    local rest="${1#http://}" port
    case "$1" in http://?*) ;; *) return 1 ;; esac
    rest="${rest%/}"
    case "$rest" in ""|*/*|*\?*|*\#*) return 1 ;; esac
    port="${rest##*:}"
    case "$port" in "$rest"|""|*[!0-9]*) return 1 ;; esac
    plain_value "$1"
}

# The proxy URL without credentials, for messages.
proxy_shown() { local rest="${1#http://}"; printf 'http://%s' "${rest##*@}"; }

# A later run without --proxy keeps using the saved proxy: yours, else the one
# the root install it moves kept for its service (MIGRATE), which only root
# can read: in the systemd unit's env file, the OpenRC conf.d file the
# installer wrote (its first line says so), or the dinit env file.
PROXY_CONFD_HEADER="# Written by the musegadget installer (--proxy)."
load_saved_proxy() {
    local saved line env_file="$PROXY_ENV" reader=(cat)
    if [ -n "$PROXY" ] || [ "$REMOVE_PROXY" = 1 ]; then return 0; fi
    if [ ! -f "$env_file" ] && [ "${MIGRATE:-0}" = 1 ]; then
        reader=(as_root cat) env_file="$ROOT_PROXY_DIR/proxy.env"
        if openrc_running; then env_file="$ROOT_PROXY_CONFD"; fi
        if dinit_running; then env_file="$ROOT_PROXY_DINIT_ENV"; fi
        [ -e "$env_file" ] || return 0
    fi
    [ -f "$env_file" ] || return 0
    saved="$("${reader[@]}" -- "$env_file")" || die "couldn't read the saved proxy in $env_file."
    if [ "$env_file" = "$ROOT_PROXY_CONFD" ] && [ "${saved%%$'\n'*}" != "$PROXY_CONFD_HEADER" ]; then
        return 0    # the admin's own conf.d file
    fi
    while IFS= read -r line; do
        case "$line" in
            https_proxy=*) PROXY="${line#https_proxy=}" ;;
            no_proxy=*) NO_PROXY_HOSTS="${line#no_proxy=}" ;;
        esac
    done <<<"$saved"
    if [ "$env_file" = "$ROOT_PROXY_CONFD" ]; then
        # The OpenRC file single-quotes its values for the shell that sources it.
        PROXY="${PROXY#\'}"; PROXY="${PROXY%\'}"
        NO_PROXY_HOSTS="${NO_PROXY_HOSTS#\'}"; NO_PROXY_HOSTS="${NO_PROXY_HOSTS%\'}"
        if [ -n "$NO_PROXY_HOSTS" ] && ! plain_value "$NO_PROXY_HOSTS"; then
            die "the saved no_proxy in $env_file is not valid. Rerun with --proxy URL, or --proxy none."
        fi
    fi
    [ -n "$PROXY" ] || return 0     # the dinit env file stays, empty, without a proxy
    valid_proxy "$PROXY" ||
        die "the saved proxy in $env_file is not valid. Rerun with --proxy URL, or --proxy none."
    say "Using the saved proxy $(proxy_shown "$PROXY")"
}

remove_proxy() {
    rm -f -- "$PROXY_DROPIN" "$PROXY_ENV"
    rmdir -- "$PROXY_DIR" 2>/dev/null || true
}

# The service reads the proxy from a drop-in, so reinstalling the unit keeps
# it. The URL can hold a password, so the drop-in names an env file only you
# can read rather than holding it.
save_proxy() {
    if [ "$REMOVE_PROXY" = 1 ]; then
        if [ -e "$PROXY_ENV" ] || [ -e "$PROXY_DROPIN" ]; then
            remove_proxy
            say "Removed the saved proxy; musegadget connects directly."
        fi
        return 0
    fi
    [ -n "$PROXY" ] || return 0
    { printf 'https_proxy=%s\n' "$PROXY"
      if [ -n "$NO_PROXY_HOSTS" ]; then printf 'no_proxy=%s\n' "$NO_PROXY_HOSTS"; fi
    } | write_file 0600 "$PROXY_ENV"
    # % doubled: systemd reads specifiers there.
    printf '%s\n[Service]\nEnvironmentFile=%s\n' "$PROXY_CONFD_HEADER" "${PROXY_ENV//%/%%}" | write_file 0644 "$PROXY_DROPIN"
    say "The service will use the proxy $(proxy_shown "$PROXY") ($PROXY_DROPIN)"
}

# --- Checks ------------------------------------------------------------------

check_system() {
    [ "$(uname -s)" = Linux ] || die "The Linux Device SDK runs on Linux and macOS."
    [ -r /etc/os-release ] || die "cannot identify this Linux distribution (/etc/os-release missing)."
    # shellcheck disable=SC1091
    . /etc/os-release
    local id="${ID:-}" version="${VERSION_ID:-0}" major="${VERSION_ID:-0}"
    major="${major%%.*}"
    case "$id" in
        debian|raspbian)
            DISTRO_FAMILY=debian
            [ "${major:-0}" -ge 11 ] 2>/dev/null ||
                die "$PRETTY_NAME is too old. Upgrade to Debian 11 (Raspberry Pi OS Bullseye) or later." ;;
        ubuntu)
            DISTRO_FAMILY=debian
            [ "$(printf '%s\n22.04\n' "$version" | sort -V | head -1)" = 22.04 ] ||
                die "$PRETTY_NAME is too old. Upgrade to Ubuntu 22.04 or later." ;;
        arch)
            DISTRO_FAMILY=arch ;;
        gentoo)
            DISTRO_FAMILY=gentoo ;;
        chimera)
            DISTRO_FAMILY=chimera ;;
        fedora)
            DISTRO_FAMILY=fedora ;;
        opensuse-tumbleweed)
            DISTRO_FAMILY=suse ;;
        opensuse-leap)
            DISTRO_FAMILY=suse
            [ "${major:-0}" -ge 16 ] 2>/dev/null ||
                die "$PRETTY_NAME is too old. Upgrade to openSUSE Leap 16 or later." ;;
        *)
            case " ${ID_LIKE:-} " in
                *" fedora "*|*" rhel "*)
                    DISTRO_FAMILY=fedora
                    warn "$PRETTY_NAME is untested; continuing because it is Fedora-based." ;;
                *" arch "*)
                    DISTRO_FAMILY=arch
                    warn "$PRETTY_NAME is untested; continuing because it is Arch-based." ;;
                *" debian "*|*" ubuntu "*)
                    DISTRO_FAMILY=debian
                    warn "$PRETTY_NAME is untested; continuing because it is Debian-based." ;;
                *" suse "*|*" opensuse "*)
                    DISTRO_FAMILY=suse
                    warn "$PRETTY_NAME is untested; continuing because it is SUSE-based." ;;
                *) die "$PRETTY_NAME is not supported. This installer needs Debian/Ubuntu, Arch, Fedora, SUSE, Gentoo or Chimera Linux." ;;
            esac ;;
    esac
    if [ "$DISTRO_FAMILY" = fedora ]; then
        command -v dnf >/dev/null || die "dnf not found."
        ARCH="$(uname -m)"
        case "$ARCH" in x86_64|aarch64) ;; *) die "unsupported Fedora architecture: $ARCH" ;; esac
    elif [ "$DISTRO_FAMILY" = arch ]; then
        command -v pacman >/dev/null || die "pacman not found."
        ARCH="$(uname -m)"
        case "$ARCH" in x86_64|aarch64) ;; *) die "unsupported Arch architecture: $ARCH" ;; esac
    elif [ "$DISTRO_FAMILY" = suse ]; then
        command -v zypper >/dev/null || die "zypper not found."
        ARCH="$(uname -m)"
        case "$ARCH" in x86_64|aarch64) ;; *) die "unsupported SUSE architecture: $ARCH" ;; esac
    elif [ "$DISTRO_FAMILY" = gentoo ]; then
        command -v emerge >/dev/null || die "emerge not found."
        ARCH="$(uname -m)"
        case "$ARCH" in x86_64|aarch64) ;; *) die "unsupported Gentoo architecture: $ARCH" ;; esac
    elif [ "$DISTRO_FAMILY" = chimera ]; then
        command -v apk >/dev/null || die "apk not found."
        ARCH="$(uname -m)"
        case "$ARCH" in x86_64|aarch64) ;; *) die "unsupported Chimera architecture: $ARCH" ;; esac
    else
        command -v apt-get >/dev/null || die "apt-get not found."
        # Many 32-bit Raspberry Pi installs run a 64-bit kernel, so ask dpkg,
        # which reports the userland architecture.
        ARCH="$(dpkg --print-architecture)"
        case "$ARCH" in armhf|arm64|amd64) ;; *) die "unsupported architecture: $ARCH" ;; esac
    fi
    if ! systemd_running; then
        warn "systemd isn't running here, so musegadget won't be a service: the installer ends by saying how to start it."
    fi
    if [ -z "$(ls /sys/class/bluetooth 2>/dev/null)" ]; then
        warn "no Bluetooth adapter found. You can install, but pairing with the Muse app needs Bluetooth LE."
    fi
}

# Muse's commands run as you: say what that means, administrator rights
# included, and ask.
confirm_access() {
    local admin=""
    # By its groups: asking sudo itself is logged, even mailed, as an incident for an account that isn't allowed.
    if id -nG | tr ' ' '\n' | grep -qxE 'sudo|wheel|admin'; then
        admin=" You're an administrator (sudo), so it will be able to do anything on this machine."
    fi
    say "Your Muse will be able to run any command on this $([ "${DISTRO_FAMILY:-}" = macos ] && echo Mac || echo machine) as you ('$(id -un)'), with your permissions, including reading this device's own credentials.$admin"
    ask "Continue?" || die "cancelled. Run this installer as the account Muse's commands should run as."
}

# --- Install -----------------------------------------------------------------

install_packages() {
    local missing=() pkg
    if [ "$DISTRO_FAMILY" = fedora ]; then
        for pkg in "${FEDORA_PACKAGES[@]}"; do
            rpm -q "$pkg" >/dev/null 2>&1 || missing+=("$pkg")
        done
    elif [ "$DISTRO_FAMILY" = arch ]; then
        for pkg in "${ARCH_PACKAGES[@]}"; do
            pacman -Qq "$pkg" >/dev/null 2>&1 || missing+=("$pkg")
        done
    elif [ "$DISTRO_FAMILY" = suse ]; then
        for pkg in "${SUSE_PACKAGES[@]}"; do
            rpm -q --whatprovides "$pkg" >/dev/null 2>&1 || missing+=("$pkg")
        done
    elif [ "$DISTRO_FAMILY" = gentoo ]; then
        for pkg in "${GENTOO_PACKAGES[@]}"; do
            portageq has_version / "$pkg" >/dev/null 2>&1 || missing+=("$pkg")
        done
    elif [ "$DISTRO_FAMILY" = chimera ]; then
        for pkg in "${CHIMERA_PACKAGES[@]}"; do
            apk info -e "$pkg" >/dev/null 2>&1 || missing+=("$pkg")
        done
    else
        for pkg in "${APT_PACKAGES[@]}"; do
            dpkg-query -W -f='${Status}' "$pkg" 2>/dev/null | grep -q 'install ok installed' || missing+=("$pkg")
        done
    fi
    if [ -z "${LOCAL_SOURCE:-}" ] && url_needs_git "${SOURCE_URL:-$SOURCE}" && ! command -v git >/dev/null; then
        if [ "$DISTRO_FAMILY" = gentoo ]; then missing+=(dev-vcs/git); else missing+=(git); fi
    fi
    if [ "${#missing[@]}" -eq 0 ]; then return; fi
    pick_elevate
    say "musegadget needs these system packages: ${missing[*]}. Installing them needs $ELEVATE."
    if [ "$DISTRO_FAMILY" = fedora ]; then
        as_root dnf install -y "${missing[@]}"
    elif [ "$DISTRO_FAMILY" = arch ]; then
        as_root pacman -S --needed --noconfirm "${missing[@]}"
    elif [ "$DISTRO_FAMILY" = suse ]; then
        as_root zypper --non-interactive install "${missing[@]}"
    elif [ "$DISTRO_FAMILY" = gentoo ]; then
        as_root emerge --noreplace "${missing[@]}"
    elif [ "$DISTRO_FAMILY" = chimera ]; then
        as_root apk add --no-cache "${missing[@]}"
    else
        apt_install "${missing[@]}"
    fi
}

# Whether uv fetches the URL $1 with git: a git+ URL, or one whose path
# ends in .git.
url_needs_git() {
    local path="${1%%#*}"
    case "$1" in git+*) return 0 ;; esac
    path="${path%%\?*}"
    while [ "${path%/}" != "$path" ]; do path="${path%/}"; done
    case "$path" in *.[gG][iI][tT]) return 0 ;; *) return 1 ;; esac
}

APT_UPDATED=0
# apt-get install, after an apt-get update the first time in a run.
apt_install() {
    if [ "$APT_UPDATED" = 0 ]; then
        as_root env DEBIAN_FRONTEND=noninteractive apt-get update -qq
        APT_UPDATED=1
    fi
    as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends "$@"
}

# uv reads a Python's install paths through distutils where pip would (before
# Python 3.10, unless the distro says otherwise), and Debian packages distutils
# separately, as python3-distutils, which Raspberry Pi OS Lite leaves out.
# True if the system Python needs it and can't import it, as uv decides.
python_lacks_distutils() {
    "$SYSTEM_PYTHON" -I - >/dev/null 2>&1 <<'EOF'
import sys, sysconfig
if getattr(sysconfig, "_PIP_USE_SYSCONFIG", sys.version_info >= (3, 10)):
    sys.exit(1)
try:    # setuptools may stand in for distutils; uv takes that shim out first
    __import__("_distutils_hack").remove_shim()
except (ImportError, AttributeError):
    pass
try:
    import distutils.dist
except ImportError:
    sys.exit(0)
sys.exit(1)
EOF
}

# Runs after the trust store check: only uv needs distutils, and a failed
# install here must not skip that check.
install_distutils() {
    if [ "$DISTRO_FAMILY" = debian ] && python_lacks_distutils; then
        pick_elevate
        say "uv needs python3-distutils for this Python. Installing it needs $ELEVATE."
        apt_install python3-distutils
    fi
}

# Debian 11 (Raspberry Pi OS Bullseye) gets no more ca-certificates updates,
# and its last one still has the compromised roots, which Debian 12 and later
# dropped. Without an update, Debian stops trusting a root by a '!' in front
# of its line in /etc/ca-certificates.conf, then update-ca-certificates. The
# installer changes nothing there: when the trust store check refuses the
# store and the conf selects a compromised root it has, the check's message
# gives the exact commands, worked out only then (a Debian 12 store passes).
guided_fix() {
    if [ "$DISTRO_FAMILY" != debian ] || [ ! -f "$CA_CERTIFICATES_CONF" ] || [ -L "$CA_CERTIFICATES_CONF" ]; then
        return 1    # sed -i would replace a symbolic link with a file
    fi
    pick_elevate
    compromised_conf_lines "$ELEVATE " 2>/dev/null
}

# Prints the commands that stop trusting the compromised roots the lines of
# $CA_CERTIFICATES_CONF select, matched as the trust store check matches
# them, each prefixed with $1 (sudo or doas): a sed that puts '!' in front of
# exactly those lines, then update-ca-certificates. A line is only taken
# when every certificate in its file is a compromised root, as deselecting a
# file drops all of them. Prints nothing, failing, when those commands would
# not do it exactly: bytes update-ca-certificates reads differently, a
# selected file with a compromised root the store lacks (an edit not yet
# applied, which a rebuild would apply too), or one a rebuild would keep (a
# .crt under $CA_CERTIFICATES_LOCAL_DIR, or a file the conf keeps selected
# beside other roots).
compromised_conf_lines() {
    # The same Python, and the same OpenSSL CA directory, as the check's.
    env -u SSL_CERT_FILE -u SSL_CERT_DIR -u SSL_CERT_URI "$SYSTEM_PYTHON" -I - "$1" \
        "$CA_CERTIFICATES_CONF" "$CA_CERTIFICATES_DIR" "${CA_BUNDLES[0]}" "$CA_CERTIFICATES_LOCAL_DIR" \
        "$CA_CERTIFICATES_LINK_DIR" "${COMPROMISED_ROOTS[@]}" <<'EOF'
import base64, hashlib, os, re, shlex, ssl, sys, warnings

from cryptography import x509
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

prefix, conf, directory, bundle, local, link_dir = sys.argv[1:7]
roots = [entry.split(" ", 2) for entry in sys.argv[7:]]
PEM = rb"^-----BEGIN CERTIFICATE-----\r?$(.*?)^-----END CERTIFICATE-----\r?$"


def names_of(der):
    # The compromised roots der is, by certificate or key hash.
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            key = x509.load_der_x509_certificate(der).public_key()
        spki = hashlib.sha256(key.public_bytes(Encoding.DER, PublicFormat.SubjectPublicKeyInfo)).hexdigest()
    except Exception:   # as in the check: an unparsable root matches no key hash
        spki = None
    cert = hashlib.sha256(der).hexdigest()
    return {name for pinned_cert, pinned_spki, name in roots if cert == pinned_cert or spki == pinned_spki}


def compromised(path):
    # The compromised roots in the file at path, if it holds nothing else.
    if not os.path.isfile(path):    # update-ca-certificates skips it too
        return set()
    try:
        with open(path, "rb") as pem:
            text = pem.read()
    except OSError:
        return set()
    if any(label != b"CERTIFICATE" for label in re.findall(rb"^-----BEGIN ([^\r\n]*?)-----", text, re.M)):
        return set()    # such as a TRUSTED CERTIFICATE, which OpenSSL also loads
    blocks = re.findall(PEM, text, re.M | re.S)
    if not blocks or len(blocks) != text.count(b"-----BEGIN "):
        return set()
    found = []
    for block in blocks:
        try:
            found.append(names_of(base64.b64decode(b"".join(block.split()), validate=True)))
        except ValueError:
            return set()
    return set().union(*found) if all(found) else set()


def leading(der):
    # The certificate in a TRUSTED CERTIFICATE block, which OpenSSL follows
    # with its trust settings.
    if len(der) < 2 or der[0] != 0x30:
        return der
    if der[1] < 0x80:
        return der[:2 + der[1]]
    size = der[1] & 0x7F
    return der[:2 + size + int.from_bytes(der[2:2 + size], "big")] if 0 < size <= 4 else der


def names_in(path):
    # The compromised roots in the file at path, whatever else it holds.
    if not os.path.isfile(path):    # never wait on a FIFO
        return set()
    try:
        with open(path, "rb") as pem:
            text = pem.read()
    except OSError:
        return set()
    found = set()
    for block in re.findall(rb"^-----BEGIN (?:TRUSTED )?CERTIFICATE-----\r?$(.*?)"
                            rb"^-----END (?:TRUSTED )?CERTIFICATE-----\r?$", text, re.M | re.S):
        try:
            found |= names_of(leading(base64.b64decode(b"".join(block.split()), validate=True)))
        except ValueError:
            pass
    return found


with open(conf, "rb") as source:
    data = source.read()
# Its read loop keeps a CR, drops a NUL and takes a backslash as an escape.
if re.search(rb"[\x00\r\\\x0b\x0c]", data):
    sys.exit(1)
lines, selected, deselected, contained, kept, removed = [], set(), set(), set(), set(), set()
for line in data.splitlines(keepends=True):
    # As update-ca-certificates reads it: each whole line (its read loop
    # drops a last one without a newline) that is not empty and does not
    # start with # names a file under the directory, deselected after a !.
    entry = line.strip(b" \t\n")
    if not line.endswith(b"\n") or not entry or line[:1] == b"#":
        continue
    if line[:1] == b"!":
        entry = entry[1:].strip(b" \t")
        found = compromised(directory.encode() + b"/" + entry)
        deselected |= found
    else:
        path = directory.encode() + b"/" + entry
        contained |= names_in(path)
        found = compromised(path)
        kept |= set() if found else names_in(path)     # a file it can't deselect alone
        if found:
            selected |= found
            lines.append(line[:-1])
    if found:
        # update-ca-certificates removes its link by the name with spaces,
        # commas and parentheses, but made it with them as _ or = (so the
        # link would stay).
        if re.search(rb"[ ,()]", entry):
            sys.exit(1)
        # The link it removes: NAME.pem, for NAME.crt, and only that one.
        name = os.path.basename(entry)
        removed.add((name[:-4] if name.endswith(b".crt") and len(name) > 4 else name) + b".pem")
present = names_in(bundle.encode())
# A rebuild adds the local ones back, and those the conf keeps selected.
seen = set()
for top, dirs, files in os.walk(local, followlinks=True):
    if os.path.realpath(top) in seen:     # a link loop: find -L stops there too
        dirs[:] = []
        continue
    seen.add(os.path.realpath(top))
    kept |= set().union(*(names_in(os.path.join(top, name)) for name in files if name.endswith(".crt")))
# And every compromised root the check finds in OpenSSL's CA directory,
# now or once update-ca-certificates rehashes it (a file of one certificate
# or CRL ending in .pem, .crt, .cer or .crl), comes through a link it
# removes: its own NAME.pem in its link directory, or a hash link to one of
# those; not another link to the same file, a PEM put there by hand or a
# link left from a line since commented out. Its CA file too must be the
# bundle.
paths = ssl.get_default_verify_paths()
if paths.cafile and names_in(paths.cafile.encode()) and \
        os.path.realpath(paths.cafile.encode()) != os.path.realpath(bundle.encode()):
    sys.exit(1)
listed = os.environ.get(paths.openssl_capath_env)
for ca_dir in listed.split(os.pathsep) if listed else [paths.capath] if paths.capath else []:
    try:
        names = os.listdir(ca_dir)
    except OSError:
        continue
    managed = os.path.realpath(ca_dir) == os.path.realpath(link_dir)
    for name in names:
        path = os.path.join(ca_dir, name).encode()
        if re.fullmatch(r"[0-9a-f]{8}\.r?[0-9]+", name, re.I):
            target = os.readlink(path) if os.path.islink(path) else b""
            goes = managed and b"/" not in target and target in removed
        else:
            if not name.lower().endswith((".pem", ".crt", ".cer", ".crl")) or not os.path.isfile(path):
                continue
            try:
                with open(path, "rb") as pem:
                    if len(re.findall(rb"^-----BEGIN ", pem.read(), re.M)) != 1:
                        continue    # rehash skips it
            except OSError:
                continue
            goes = managed and os.path.islink(path) and name.encode() in removed
        if names_in(path) and not goes:
            sys.exit(1)
if contained - present or kept or not (selected or deselected & present):
    sys.exit(1)
commands = []
if lines:
    expressions = []
    for line in lines:
        text = line.decode()
        if "'" in text:
            sys.exit(1)
        expressions.append("-e 's|^" + re.sub(r"([][\\.*^$|])", r"\\\1", text) + "$|!&|'")
    commands.append(prefix + "sed -i " + " ".join(expressions) + " " + shlex.quote(conf))
# Run as root, the installer gives what sudo would: no TMPDIR, TMP or TEMP,
# which update-ca-certificates stages the new bundle in.
commands.append(prefix + "update-ca-certificates" if prefix else "env -u TMPDIR -u TMP -u TEMP update-ca-certificates")
print("\n".join("    " + command for command in commands))
EOF
}

# How to fix the trust store on this distro, as a sentence.
# The fix for an unsafe trust store; with "guided", for one that still has a
# compromised root, the exact commands where they can be worked out.
trust_store_fix() {
    local fix
    if [ "$DISTRO_FAMILY" = chimera ]; then
        echo "Update ca-certificates, or put '!' in front of its line in /etc/ca-certificates.conf and run 'doas update-ca-certificates', then run this installer again."
    elif [ "$DISTRO_FAMILY" = suse ]; then
        echo "Update ca-certificates-mozilla, or put the root in /etc/pki/trust/blocklist/ and run 'sudo update-ca-certificates' (see \"Root CAs\" in the musegadget README), then run this installer again."
    elif [ "$DISTRO_FAMILY" = debian ] && [ "${1:-}" = guided ] && fix="$(guided_fix)" && [ -n "$fix" ]; then
        # Without exact commands to give, the general one below stands.
        printf 'Stop trusting them on this machine with these commands (see "Root CAs" in the musegadget README), then run this installer again:\n%s\n' "$fix"
    elif [ "$DISTRO_FAMILY" = debian ]; then
        echo "Update your ca-certificates package, or put '!' in front of its line in /etc/ca-certificates.conf and run 'sudo update-ca-certificates' (see \"Root CAs\" in the musegadget README), then run this installer again."
    elif [ "$DISTRO_FAMILY" = macos ]; then
        echo "Update macOS, then run this installer again."
    else
        echo "Update your ca-certificates package, then run this installer again."
    fi
}

# Runs before the installer downloads uv or musegadget, which can't be trusted
# while the system trust store still has a compromised root CA. musegadget
# isn't installed yet, so the system Python reads the store itself, as tls.py
# does and as the service will (without SSL_CERT_*): OpenSSL's default CA file
# and the hash-named files of its CA directory. Then it copies the distro's CA
# bundle (else OpenSSL's default file) to CA_FILE, checks that copy too, and
# curl, git and uv (run_uv) use only it. A problem with the service's store
# also stops an earlier install's service; one with the bundle doesn't.
check_trust_store_before_downloads() {
    local out status=0
    out="$(env -u SSL_CERT_FILE -u SSL_CERT_DIR -u SSL_CERT_URI "$SYSTEM_PYTHON" -I - \
        "$PREFIX/ca-bundle.crt" "${COMPROMISED_ROOTS[@]}" -- "${CA_BUNDLES[@]}" <<'EOF'
import base64, hashlib, os, re, ssl, sys, tempfile, warnings

try:    # python3-cryptography, which install_packages installs; a Mac has none until musegadget brings it
    from cryptography import x509
    from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat
except ImportError:
    if sys.platform != "darwin":
        print("python3-cryptography is missing")
        sys.exit(1)
    x509 = None


def der_spki(der):
    # Without cryptography: the SubjectPublicKeyInfo as encoded, the field of
    # tbsCertificate after its optional [0] version and five others.
    def element(i):     # (where the value of the element at i starts, where the element ends)
        size, i = der[i + 1], i + 2
        if size & 0x80:
            size, i = int.from_bytes(der[i:i + (size & 0x7F)], "big"), i + (size & 0x7F)
        return i, i + size
    i = element(element(0)[0])[0]
    if der[i] == 0xA0:
        i = element(i)[1]
    for _ in range(5):  # serialNumber, signature, issuer, validity, subject
        i = element(i)[1]
    return der[i:element(i)[1]]


def stop(status, message):
    # 3: the store the service uses is unreadable, 5: it has a compromised root;
    # 4: the CA bundle is unreadable, 6: it has a compromised root.
    print(message)
    sys.exit(status)


def spki_sha256(der):
    try:
        if x509 is None:
            return hashlib.sha256(der_spki(der)).hexdigest()
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            key = x509.load_der_x509_certificate(der).public_key()
        return hashlib.sha256(key.public_bytes(Encoding.DER, PublicFormat.SubjectPublicKeyInfo)).hexdigest()
    except Exception:   # as in tls.py: an unparsable root matches no key hash
        return None


def check(files, unreadable, compromised, shown=None, every_pem=False):
    # The CA certificates OpenSSL loads, as tls.py checks. With every_pem, also
    # every PEM certificate, as uv takes one that is not a CA as a trust anchor.
    store, ders = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT), []
    for path in files:
        try:
            store.load_verify_locations(cafile=path)
            if every_pem:
                with open(path, "rb") as pem:
                    ders += [base64.b64decode(b"".join(block.split()), validate=True) for block in re.findall(
                        rb"^-----BEGIN CERTIFICATE-----\r?$(.*?)^-----END CERTIFICATE-----\r?$", pem.read(),
                        re.M | re.S)]
        except (OSError, ssl.SSLError, ValueError):
            stop(unreadable, "can't read " + (shown or path))
    found = set()
    for der in store.get_ca_certs(binary_form=True) + ders:
        cert, spki = hashlib.sha256(der).hexdigest(), spki_sha256(der)
        found.update(name for pinned_cert, pinned_spki, name in roots
                     if cert == pinned_cert or spki == pinned_spki)
    if found:
        stop(compromised, ", ".join(sorted(found)))


snapshot, args = sys.argv[1], sys.argv[2:]
roots = [entry.split(" ", 2) for entry in args[:args.index("--")]]
paths = ssl.get_default_verify_paths()
# The store the service uses, read as tls.py reads it.
files = [paths.cafile] if paths.cafile else []
listed = os.environ.get(paths.openssl_capath_env)
for directory in listed.split(os.pathsep) if listed else [paths.capath] if paths.capath else []:
    if not os.path.isdir(directory):
        if directory and os.path.exists(directory):
            stop(3, "can't read " + directory)
        continue
    try:
        with os.scandir(directory) as entries:
            files += sorted(entry.path for entry in entries
                            if re.fullmatch(r"[0-9a-f]{8}\.r?[0-9]+", entry.name, re.I) and entry.is_file())
    except OSError:
        stop(3, "can't read " + directory)
if not files:
    stop(3, "found no CA file or CA directory")
check(files, 3, 5)
# The CA bundle for downloads, copied for them alone.
bundle = next((path for path in args[args.index("--") + 1:] + [paths.cafile]
               if path and os.path.isfile(path)), None)
if bundle is None:
    stop(4, "found no CA bundle")
try:
    with open(bundle, "rb") as source:
        data = source.read()
except OSError:
    stop(4, "can't read " + bundle)
fd, temporary = tempfile.mkstemp(prefix=".ca-bundle.", dir=os.path.dirname(snapshot))
try:
    with os.fdopen(fd, "wb") as copy:
        copy.write(data)
    check([temporary], 4, 6, shown=bundle, every_pem=True)
    os.chmod(temporary, 0o644)
    os.replace(temporary, snapshot)
finally:
    if os.path.exists(temporary):
        os.remove(temporary)
EOF
)" || status=$?
    case "$status" in
        0) CA_FILE="$PREFIX/ca-bundle.crt" ;;
        3) refuse_trust_store "not installing: can't read the system trust store: $out." ;;
        5) refuse_trust_store "not installing: the system trust store still trusts $out." guided ;;
        4) die_trust_store "not installing: can't read the system CA bundle: $out. $(trust_store_fix)" ;;
        6) die_trust_store "not installing: the system CA bundle still trusts $out. $(trust_store_fix guided)" ;;
        *) die "couldn't check the system trust store${out:+: $out}." ;;
    esac
}

# Your own directory for musegadget, without what a run stopped part way left.
# It, and every directory from your home down to it, its bin, run and state
# directories, the unit and the command link, is yours or root's, not a link,
# and no one else can change it:
# another account that could rename one could swap in what runs as you.
prepare_prefix() {
    local unit_dir="${UNIT%/*}" dropins="$PROXY_DIR"
    if [ "${DISTRO_FAMILY:-}" = macos ]; then unit_dir="" dropins=""; fi   # a LaunchAgent, not a systemd unit
    mkdir -p -- "$PREFIX" || die "couldn't make $PREFIX."
    "$SYSTEM_PYTHON" -I - "$HOME" "$PREFIX" "$PREFIX/bin" "$PREFIX/run" "$STATE_DIR" "${BIN%/*}" "$unit_dir" "$dropins" \
        <<'EOF' || exit 1
import grp, os, pwd, stat, sys
home, *paths = sys.argv[1:]

def private_group(gid):   # a user private group: yours by name, with no one else in it or having it as theirs
    try:
        me, group = pwd.getpwuid(os.getuid()), grp.getgrgid(gid)
        return (gid == me.pw_gid and group.gr_name == me.pw_name and set(group.gr_mem) <= {me.pw_name}
                and not any(p.pw_gid == gid and p.pw_uid != me.pw_uid for p in pwd.getpwall()))
    except KeyError:
        return False

seen = set()
for path in paths:
    while path.startswith(home + "/") or path == home:
        if path not in seen and os.path.lexists(path):
            seen.add(path)
            st = os.lstat(path)
            access = default = False
            try:   # with an access ACL, the group bits are its mask: others may write through it
                access = bool(os.getxattr(path, "system.posix_acl_access", follow_symlinks=False))
            except (AttributeError, OSError):
                pass
            try:   # a default ACL gives what's made in it to whomever it names
                default = bool(os.getxattr(path, "system.posix_acl_default", follow_symlinks=False))
            except (AttributeError, OSError):
                pass
            writable = default or st.st_mode & 0o002 or (st.st_mode & 0o020 and (access or not private_group(st.st_gid)))
            if stat.S_ISLNK(st.st_mode) or st.st_uid not in (0, os.getuid()) or writable:
                sys.exit(f"\033[31merror:\033[0m another account could change {path}: make it a directory of yours "
                         "that only you can write (chmod go-w; no ACLs: setfacl -b), then run this installer again.")
        if path == home:
            break
        path = os.path.dirname(path)
for leaf in (os.listdir(paths[-1]) if os.path.isdir(paths[-1]) else []):   # the unit's drop-ins, which systemd reads
    path = os.path.join(paths[-1], leaf)
    st = os.lstat(path)
    if stat.S_ISLNK(st.st_mode) or st.st_uid not in (0, os.getuid()) or st.st_mode & 0o022:
        sys.exit(f"\033[31merror:\033[0m another account could change {path}: remove it, or make it a file of yours "
                 "that only you can write, then run this installer again.")
EOF
    rm -rf -- "$PREFIX"/.uv.* "$PREFIX"/.venv.* "$PREFIX"/.ca-bundle.* "$NO_CA_DIR"
    mkdir -- "$NO_CA_DIR"
}

uv_target() {
    # Chimera is musl on every architecture; uv's musl builds are the ones
    # that run there.
    if [ "${DISTRO_FAMILY:-}" = chimera ]; then
        case "$ARCH" in
            x86_64) echo x86_64-unknown-linux-musl ;;
            aarch64) echo aarch64-unknown-linux-musl ;;
            *) die "no uv build for $ARCH." ;;
        esac
        return
    fi
    case "$ARCH" in
        amd64|x86_64) echo x86_64-unknown-linux-gnu ;;
        arm64|aarch64) echo aarch64-unknown-linux-gnu ;;
        armhf)
            # A Pi Zero or Pi 1 is ARMv6; newer boards run ARMv7 code.
            case "$(uname -m)" in
                armv6*) echo arm-unknown-linux-musleabihf ;;
                *) echo armv7-unknown-linux-gnueabihf ;;
            esac ;;
        *) die "no uv build for $ARCH." ;;
    esac
}

# SHA-256 of uv's release archive for each target, and of the uv binary in it.
uv_release() {
    case "$1" in
        x86_64-unknown-linux-gnu)
            UV_ARCHIVE_SHA256=9ec303873e00deed44d1b2b52b85ab7aa55d849588d7242298748390eaea07ef
            UV_BINARY_SHA256=83f28650272b5543e939debbc7a5578d087952399fd945e9267b1db0ccc27d33 ;;
        aarch64-unknown-linux-gnu)
            UV_ARCHIVE_SHA256=35cbad89f226a06cd8b295f946e7083e15cd6fa058e09c2e02bb388be39a8fe4
            UV_BINARY_SHA256=b5a863358779ca7f74488b9fb53c88a18851985858944807f198879383d0de49 ;;
        armv7-unknown-linux-gnueabihf)
            UV_ARCHIVE_SHA256=0390a683afc68c10c3cef45d80678015c6d097260a612ab6bca006ec68f75918
            UV_BINARY_SHA256=a2e16a8866ee99e14e0935a6fbc002504ba0eeea858d86fbd29774e80e7c1bf4 ;;
        arm-unknown-linux-musleabihf)
            UV_ARCHIVE_SHA256=0ac0dc5e822e8acc9bcd53d3854ebbeef80c806d5722ee8666b8fa49582c8ff3
            UV_BINARY_SHA256=9fde3996869c31d753441ee2e7d7cb2cb2b78dd2a7e3e1661970a40c722763fc ;;
        x86_64-unknown-linux-musl)
            UV_ARCHIVE_SHA256=b0e4530c1fed09720d7eb703703047f097fe23d6b266945a98422f0a0e5c74b4
            UV_BINARY_SHA256=02e944e96528342e3042dd64b7abecc5eb057c49a0ea39fda2fc1d8566b8dcd2 ;;
        aarch64-unknown-linux-musl)
            UV_ARCHIVE_SHA256=84675e9f81c7ec45b11761db4e1f047c64e772d96a7d99201507a10279f7f835
            UV_BINARY_SHA256=9264ea233b049dc2e214277c949ec1ce2af4184c359f7e6eeee909ed89337079 ;;
        *) die "no uv build for $1." ;;
    esac
}

sha256_of() { sha256sum -- "$1" | awk '{print $1}'; }

remove_uv_tmp() { if [ -n "${UV_TMP:-}" ]; then rm -rf -- "$UV_TMP"; UV_TMP=""; fi; }

# Installs the pinned uv. An existing uv is never run: a copy of it is kept
# only if it is exactly the pinned binary. Otherwise uv comes from its GitHub
# release, checked before it is unpacked.
install_uv() {
    local target bin="$PREFIX/bin/uv"
    target="$(uv_target)"
    uv_release "$target"
    mkdir -p -- "$PREFIX/bin"
    UV_TMP="$(mktemp -d "$PREFIX/.uv.XXXXXX")"
    trap remove_uv_tmp EXIT
    if [ -f "$bin" ] && [ ! -L "$bin" ]; then
        cp -- "$bin" "$UV_TMP/uv" || true
    fi
    rm -rf -- "$bin"
    if [ ! -f "$UV_TMP/uv" ] || [ "$(sha256_of "$UV_TMP/uv")" != "$UV_BINARY_SHA256" ]; then
        say "Installing uv $UV_VERSION"
        rm -f -- "$UV_TMP/uv"
        curl -q -fsSL --proto '=https' --tlsv1.2 --cacert "${CA_FILE:?the trust store is not checked}" \
            --capath "$NO_CA_DIR" -o "$UV_TMP/uv.tar.gz" \
            "https://github.com/astral-sh/uv/releases/download/$UV_VERSION/uv-$target.tar.gz" ||
            die "couldn't download uv $UV_VERSION."
        [ "$(sha256_of "$UV_TMP/uv.tar.gz")" = "$UV_ARCHIVE_SHA256" ] ||
            die "the uv $UV_VERSION download doesn't match its checksum."
        tar -xzf "$UV_TMP/uv.tar.gz" -C "$UV_TMP" --no-same-owner --no-same-permissions \
            --strip-components 1 "uv-$target/uv"
        [ "$(sha256_of "$UV_TMP/uv")" = "$UV_BINARY_SHA256" ] ||
            die "uv $UV_VERSION doesn't match its checksum."
    fi
    install -m 0755 "$UV_TMP/uv" "$bin"
    remove_uv_tmp
}

# BlueZ, which pairing needs, where a distro leaves it off; only then, with
# sudo.
enable_bluez() {
    if dinit_running; then   # started now, and at boot (the boot service waits for it)
        if [ -e "$DINIT_BOOT_D/bluetoothd" ] && pgrep -x bluetoothd >/dev/null 2>&1; then return 0; fi
    elif [ "$DISTRO_FAMILY" = gentoo ] && openrc_running; then   # running, and in the default runlevel
        if [ -e "$OPENRC_DEFAULT/bluetooth" ] && pgrep -x bluetoothd >/dev/null 2>&1; then return 0; fi
    elif { [ "$DISTRO_FAMILY" = arch ] || [ "$DISTRO_FAMILY" = fedora ] || [ "$DISTRO_FAMILY" = suse ] ||
           [ "$DISTRO_FAMILY" = gentoo ]; } && systemd_running; then
        if systemctl is-enabled --quiet bluetooth.service 2>/dev/null &&
            systemctl is-active --quiet bluetooth.service 2>/dev/null; then return 0; fi
    else
        return 0   # Debian and Ubuntu start BlueZ from its package
    fi
    pick_elevate
    say "Pairing needs the BlueZ service, which is off. Enabling it needs $ELEVATE."
    if dinit_running; then
        as_root dinitctl enable bluetoothd || true
        as_root dinitctl start bluetoothd || true
    elif openrc_running; then
        as_root rc-update add bluetooth default || true
        as_root rc-service bluetooth start || true
    else
        as_root systemctl enable --now bluetooth.service
    fi
}

# uv ignores uv.toml and pyproject.toml settings in or above the current
# directory, and copies files rather than linking them to its cache. It, and
# the git it runs, use only CA_FILE for CA certificates, rather than uv's own
# root CAs or git's CA settings, and settings that turn off verification are
# overridden where they can be (git 2.31 and later reads GIT_CONFIG_COUNT).
# Runs in / with a new cache, temporary and home directory in UV_TMP: before
# Python 3.10, uv reads the interpreter's install paths through distutils,
# which also reads a setup.cfg in the current directory and ~/.pydistutils.cfg
# (git reads ~/.gitconfig), and a cache would keep what it read.
run_uv() (
    cd /
    env -u SSL_CERT_DIR -u GIT_SSL_NO_VERIFY -u UV_INSECURE_HOST UV_NO_CONFIG=1 UV_LINK_MODE=copy \
        SSL_CERT_FILE="${CA_FILE:?the trust store is not checked}" GIT_SSL_CAINFO="$CA_FILE" \
        GIT_SSL_CAPATH="$NO_CA_DIR" GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=http.sslVerify GIT_CONFIG_VALUE_0=true \
        TMPDIR="${UV_TMP:?uv has no work directory}" UV_CACHE_DIR="$UV_TMP/cache" HOME="$UV_TMP" \
        "$PREFIX/bin/uv" "$@"
)

data_dir() {
    "$1/bin/python" -I -c 'import musegadget, os; print(os.path.join(os.path.dirname(musegadget.__file__), "data"))'
}

# uv reads --from through its requirement grammar, which trims spaces,
# expands ${VARIABLES} and normalizes paths, and it runs in / with its own
# HOME (run_uv). So uv is given only what it can't misread: a URL as it
# is, alone or as NAME @ URL, as before; and for a local checkout or wheel
# file, a link under UV_TMP with a safe name, to its physical path
# (LOCAL_SOURCE, LOCAL_NAME; see install_musegadget). Anything else is
# refused rather than guessed at.
LOCAL_SOURCE="" LOCAL_NAME="" SOURCE_URL=""
resolve_source() {
    local text cwd
    LOCAL_SOURCE="" LOCAL_NAME="" SOURCE_URL=""
    case "$SOURCE" in
        *[[:cntrl:]]* | *"\${"*) refuse_source ;;    # uv would expand a ${VARIABLE}
    esac
    # uv trims leading and trailing spaces before it reads one.
    text="${SOURCE#"${SOURCE%%[! ]*}"}"
    text="${text%"${text##*[! ]}"}"
    if is_url "$text"; then SOURCE_URL="$text"; return; fi
    if [[ "$text" =~ ^[A-Za-z0-9]([A-Za-z0-9._-]*[A-Za-z0-9])?\ *(\[[^]]*\])?\ *@\ *(.*)$ ]]; then
        SOURCE_URL="${BASH_REMATCH[3]}"
        if is_url "$SOURCE_URL"; then return; fi
        SOURCE_URL=""
    fi
    # A directory of that very name, spaces and all, as before; otherwise
    # what uv would read, without them.
    if [ -d "$SOURCE" ]; then
        text="$SOURCE" LOCAL_NAME=src
    elif [ -d "$text" ]; then
        LOCAL_NAME=src
    elif [ -f "$text" ]; then
        LOCAL_NAME="${text##*/}"
        [[ "$LOCAL_NAME" =~ ^[A-Za-z0-9][A-Za-z0-9_.+-]*\.whl$ ]] ||
            die "--from: $LOCAL_NAME is not a wheel's file name (letters, digits and ._+- only, ending in .whl)."
    else
        refuse_source
    fi
    if [ "${text:0:1}" = / ]; then
        LOCAL_SOURCE="$text"
    else
        # The x keeps a directory name that ends in a newline whole:
        # command substitution drops trailing newlines.
        cwd="$(pwd -P && echo x)" || die "couldn't resolve the current directory."
        LOCAL_SOURCE="${cwd%$'\n'x}/$text"
    fi
}

refuse_source() {
    die "--from takes a local linux/ checkout, a wheel file, or a URL (git+https://, https://, file:///), alone or as NAME @ URL; not $(printf '%q' "$SOURCE"). uv would read a path its own way, so it never gets one as given."
}

# Whether uv reads $1 as a URL: a scheme it knows, then a colon. A file: URL
# must be absolute as uv reads it, as a relative one would be read from /:
# uv drops a // and a //localhost before a /, and any other //.
is_url() {
    [[ "$1" =~ ^([A-Za-z][A-Za-z0-9+.-]*): ]] || return 1
    case "${BASH_REMATCH[1]}" in
        file)
            case "$1" in
                file:///* | file://localhost/*) ;;
                file://*) refuse_source ;;
                file:/*) ;;
                *) refuse_source ;;
            esac ;;
        git+* | http | https | bzr+http | bzr+https | bzr+ssh | bzr+sftp | bzr+ftp | bzr+lp | bzr+file | \
            hg+file | hg+http | hg+https | hg+ssh | hg+static-http | svn+ssh | svn+http | svn+https | \
            svn+svn | svn+file) ;;
        *) return 1 ;;
    esac
}

install_musegadget() {
    # A new venv each time, built beside the old one, which keeps working if
    # this fails. The system interpreter is required: dbus and gi come from
    # the distro and are built for it.
    local new
    say "Creating $VENV"
    new="$(mktemp -d "$PREFIX/.venv.XXXXXX")"
    chmod 0755 "$new"
    UV_TMP="$(mktemp -d "$PREFIX/.uv.XXXXXX")"
    trap remove_uv_tmp EXIT
    run_uv venv --quiet --relocatable --allow-existing --python "$SYSTEM_PYTHON" \
        --system-site-packages "$new"
    say "Installing musegadget from ${LOCAL_SOURCE:-$SOURCE}"
    if [ -n "$LOCAL_SOURCE" ]; then
        # The kernel, not uv, reads the caller's path: uv gets the link.
        mkdir -m 0700 "$UV_TMP/source"
        ln -s -- "$LOCAL_SOURCE" "$UV_TMP/source/$LOCAL_NAME"
        run_uv pip install --quiet --python "$new/bin/python" --no-deps --reinstall "$UV_TMP/source/$LOCAL_NAME"
    else
        run_uv pip install --quiet --python "$new/bin/python" --no-deps --reinstall "$SOURCE"
    fi
    run_uv pip install --quiet --python "$new/bin/python" --require-hashes \
        -r "$(data_dir "$new")/requirements.lock"
    remove_uv_tmp
    rm -rf -- "$VENV"
    mv -T -- "$new" "$VENV"
    mkdir -p -- "${BIN%/*}"
    ln -sfn "$VENV/bin/musegadget" "$BIN"
    DATA_DIR="$(data_dir "$VENV")"
}

# musegadget won't connect while the trust store can't be read or still has a
# compromised root CA, so stop before installing a service that can't start.
# A retired root CA only gets a warning.
check_trust_store() {
    local out problem
    # As the service runs it: without this shell's SSL_CERT_* settings (and,
    # with -I, without importing from the current directory).
    # Prints the problem, then the warning, one line each (empty for none).
    out="$(env -u SSL_CERT_FILE -u SSL_CERT_DIR -u SSL_CERT_URI "$VENV/bin/python" -I \
        -c 'from musegadget import tls; print(tls.trust_store_problem() or ""); print(tls.trust_store_warning() or "")')" ||
        die "couldn't check the system trust store."
    problem="${out%%$'\n'*}"
    if [ -z "$problem" ]; then
        warn_retired_roots "${out#$'\n'}"
        return
    fi
    refuse_trust_store "musegadget won't connect: $problem." guided
}

warn_retired_roots() {  # $1 = tls.trust_store_warning(), or empty
    [ -n "$1" ] || return 0
    if [ "$DISTRO_FAMILY" = debian ]; then
        warn "$1. musegadget still connects. To stop trusting a retired root, put '!' in front of its line in /etc/ca-certificates.conf (mozilla/emSign_Root_CA_-_C1.crt or mozilla/emSign_ECC_Root_CA_-_C3.crt), then run 'sudo update-ca-certificates'."
    elif [ "$DISTRO_FAMILY" = chimera ]; then
        warn "$1. musegadget still connects. To stop trusting a retired root, put '!' in front of its line in /etc/ca-certificates.conf (mozilla/emSign_Root_CA_-_C1.crt or mozilla/emSign_ECC_Root_CA_-_C3.crt), then run 'doas update-ca-certificates'."
    else
        warn "$1. musegadget still connects. To stop trusting a retired root, deselect it in the system trust store (see \"Root CAs\" in the musegadget README)."
    fi
}

# Runs the Python edit $2 of a system file as you first, to see whether the
# file needs it ("check"), and only then, saying why ($1), with sudo
# ("write"). EDITED is what it printed: changed, unchanged or skipped.
system_edit() {
    local why="$1" script="$2"
    shift 2
    if ! EDITED="$("$SYSTEM_PYTHON" -I -c "$script" check "$@" 2>/dev/null)"; then   # only root can read it
        pick_elevate
        say "$why Checking it needs $ELEVATE."
        EDITED="$(as_root "$SYSTEM_PYTHON" -I -c "$script" check "$@")" || die "couldn't read $1."
    fi
    if [ "$EDITED" = changed ]; then
        pick_elevate
        say "$why Changing it needs $ELEVATE."
        EDITED="$(as_root "$SYSTEM_PYTHON" -I -c "$script" write "$@")" || die "couldn't change $1."
    fi
}

configure_bluez() {
    # The Muse Android app writes (MTU - 3)-byte packets and fails above 512,
    # so keep the negotiated MTU at 256, as the ESP32 firmware does.
    system_edit "The Muse Android app needs BlueZ's ExchangeMTU = 256 in $BLUEZ_CONF." "$(cat <<'EOF'
import re, shutil, sys
mode, path = sys.argv[1:3]
try:
    text = open(path).read()
except FileNotFoundError:
    text = ""
active = re.search(r"^\s*ExchangeMTU\s*=\s*(\d+)\s*$", text, re.M)
if active and int(active.group(1)) <= 256:
    print("unchanged"); sys.exit()
line = "ExchangeMTU = 256"
if active:
    text = text[:active.start()] + line + text[active.end():]
elif re.search(r"^\s*#\s*ExchangeMTU\s*=.*$", text, re.M):
    text = re.sub(r"^\s*#\s*ExchangeMTU\s*=.*$", line, text, count=1, flags=re.M)
elif re.search(r"^\[GATT\]\s*$", text, re.M):
    text = re.sub(r"^\[GATT\]\s*$", "[GATT]\n" + line, text, count=1, flags=re.M)
else:
    text = text.rstrip("\n") + ("\n\n" if text else "") + "[GATT]\n" + line + "\n"
if mode == "check":
    print("changed"); sys.exit()
if text != "":
    try:
        shutil.copy2(path, path + ".pre-musegadget")
    except FileNotFoundError:
        pass
open(path, "w").write(text)
print("changed")
EOF
)" "$BLUEZ_CONF"
    if [ "$EDITED" = changed ]; then
        say "Set BlueZ ExchangeMTU = 256 (backup: $BLUEZ_CONF.pre-musegadget)"
        if systemd_running; then
            as_root systemctl restart bluetooth
        elif openrc_running; then
            as_root rc-service bluetooth restart
        elif dinit_running; then
            as_root dinitctl restart bluetoothd
        fi
    fi
    disable_bluez_battery
}

# BlueZ's battery plugin reads a connecting phone's battery level. iPhones
# answer that only over a bonded link, so BlueZ then asks the phone to bond,
# which this device refuses, and iOS pairing can drop. Gadgets never bond.
BATTERY_WHY="BlueZ's battery plugin asks iPhones to bond, which can drop pairing; turning it off"
disable_bluez_battery() {
    if dinit_running; then
        disable_bluez_battery_dinit
        return
    fi
    if openrc_running; then
        disable_bluez_battery_openrc
        return
    fi
    systemd_running || return 0
    local unit_text
    unit_text="$(systemctl cat bluetooth.service 2>/dev/null || true)"
    system_edit "$BATTERY_WHY in $BLUEZ_DROPIN." "$(cat <<'EOF'
import os, re, sys
mode, path, unit_text = sys.argv[1:4]
# The last non-empty ExecStart= across the unit and its drop-ins is the one
# systemd runs. Leave anything quoted alone rather than risk rewriting it.
lines = re.findall(r"^ExecStart=(.*)$", unit_text, re.M)
command = next((l.strip() for l in reversed(lines) if l.strip()), "")
if not command or any(c in command for c in "\"'\\$%;"):
    print("skipped"); sys.exit()
args = command.split()
for i, arg in enumerate(args):
    inline = arg.startswith("--noplugin=")
    if inline or (arg in ("-P", "--noplugin") and i + 1 < len(args)):
        names = arg.split("=", 1)[1] if inline else args[i + 1]
        if "battery" in names.split(","):
            print("unchanged"); sys.exit()
        names = names + ",battery" if names else "battery"
        if inline:
            args[i] = "--noplugin=" + names
        else:
            args[i + 1] = names
        break
else:
    args.append("--noplugin=battery")
if mode == "check":
    print("changed"); sys.exit()
os.makedirs(os.path.dirname(path), exist_ok=True)
with open(path, "w") as f:
    f.write("# Written by the musegadget installer: never ask phones to bond.\n"
            "[Service]\nExecStart=\nExecStart=" + " ".join(args) + "\n")
print("changed")
EOF
)" "$BLUEZ_DROPIN" "$unit_text"
    case "$EDITED" in
        changed)
            say "Turned off BlueZ's battery plugin so phones are never asked to bond ($BLUEZ_DROPIN)"
            as_root systemctl daemon-reload
            as_root systemctl restart bluetooth
            ;;
        skipped) say "Left BlueZ plugins as they are: could not read bluetooth.service's command line." ;;
    esac
}

# OpenRC has no service drop-ins: bluetoothd's arguments come from
# BLUETOOTH_OPTS in /etc/conf.d/bluetooth, which the init script passes on.
disable_bluez_battery_openrc() {
    system_edit "$BATTERY_WHY in $BLUEZ_CONFD." "$(cat <<'EOF'
import re, shutil, sys
mode, path = sys.argv[1:3]
try:
    text = open(path).read()
except FileNotFoundError:
    text = ""
lines = text.splitlines()
# The shell keeps the last assignment, so edit that one.
for i, line in reversed(list(enumerate(lines))):
    m = re.match(r"^\s*(export\s+)?BLUETOOTH_OPTS\s*=\s*(.*)$", line)
    if not m:
        continue
    raw = m.group(2).strip()
    quoted = len(raw) >= 2 and raw[0] == raw[-1] and raw[0] in "\"'"
    value = raw[1:-1] if quoted else raw
    # Leave anything we cannot rewrite safely alone: the init script runs
    # the value through eval. (\x60 is a backtick: a literal one in this
    # heredoc stops bash 3.2 parsing the script.)
    if any(c in value for c in "\"'\\$%;\x60#&|<>()"):
        print("skipped"); sys.exit()
    args = value.split()
    for j, arg in enumerate(args):
        inline = arg.startswith("--noplugin=")
        if inline or (arg in ("-P", "--noplugin") and j + 1 < len(args)):
            names = arg.split("=", 1)[1] if inline else args[j + 1]
            if "battery" in names.split(","):
                print("unchanged"); sys.exit()
            names = names + ",battery" if names else "battery"
            if inline:
                args[j] = "--noplugin=" + names
            else:
                args[j + 1] = names
            break
    else:
        args.append("--noplugin=battery")
    lines[i] = (m.group(1) or "") + 'BLUETOOTH_OPTS="' + " ".join(args) + '"'
    break
else:
    lines.append('BLUETOOTH_OPTS="--noplugin=battery"')
if mode == "check":
    print("changed"); sys.exit()
try:
    shutil.copy2(path, path + ".pre-musegadget")
except FileNotFoundError:
    pass
open(path, "w").write("\n".join(lines) + "\n")
print("changed")
EOF
)" "$BLUEZ_CONFD"
    case "$EDITED" in
        changed)
            say "Turned off BlueZ's battery plugin so phones are never asked to bond ($BLUEZ_CONFD)"
            as_root rc-service bluetooth restart
            ;;
        skipped) say "Left BlueZ plugins as they are: could not rewrite BLUETOOTH_OPTS in $BLUEZ_CONFD safely." ;;
    esac
}

# dinit has no drop-ins either: a service description in /etc/dinit.d
# replaces the one in /usr/lib/dinit.d whole. So the override is the
# distro's own description with bluetoothd's command line rewritten the
# way the systemd arm rewrites its unit, and nothing else touched. An
# /etc/dinit.d/bluetoothd of the admin's own is kept at .pre-musegadget.
disable_bluez_battery_dinit() {
    system_edit "$BATTERY_WHY in $BLUEZ_DINIT." "$(cat <<'EOF'
import os, re, shutil, sys
mode, path, system_path = sys.argv[1:4]
header = "# Written by the musegadget installer: never ask phones to bond."
try:
    text = open(path).read()
    own = text.startswith(header)
except FileNotFoundError:
    text, own = "", False
local_text = text if (text and not own) else ""
if not text:
    try:
        text = open(system_path).read()
    except FileNotFoundError:
        print("skipped"); sys.exit()
lines = text.splitlines()
for i, line in enumerate(lines):
    m = re.match(r"^\s*command\s*=\s*(.*)$", line)
    if not m:
        continue
    command = m.group(1).strip()
    # Leave anything quoted alone rather than risk rewriting it.
    if not command or any(c in command for c in "\"'\\$%;"):
        print("skipped"); sys.exit()
    args = command.split()
    for j, arg in enumerate(args):
        inline = arg.startswith("--noplugin=")
        if inline or (arg in ("-P", "--noplugin") and j + 1 < len(args)):
            names = arg.split("=", 1)[1] if inline else args[j + 1]
            if "battery" in names.split(","):
                print("unchanged"); sys.exit()
            names = names + ",battery" if names else "battery"
            if inline:
                args[j] = "--noplugin=" + names
            else:
                args[j + 1] = names
            break
    else:
        args.append("--noplugin=battery")
    lines[i] = "command = " + " ".join(args)
    break
else:
    print("skipped"); sys.exit()
if mode == "check":
    print("changed"); sys.exit()
if local_text:
    # A description the admin wrote was the effective one; keep the
    # original beside the override for the uninstall to restore. (No
    # apostrophes in this heredoc: one stops bash 3.2 parsing the script.)
    shutil.copy2(path, path + ".pre-musegadget")
os.makedirs(os.path.dirname(path), exist_ok=True)
lines = [line for line in lines if line != header]
with open(path, "w") as f:
    f.write(header + "\n" + "\n".join(lines) + "\n")
print("changed")
EOF
)" "$BLUEZ_DINIT" "$BLUEZ_DINIT_SYSTEM"
    case "$EDITED" in
        changed)
            say "Turned off BlueZ's battery plugin so phones are never asked to bond ($BLUEZ_DINIT)"
            dinit_reload bluetoothd || die "couldn't reload the bluetoothd service in dinit."
            as_root dinitctl restart bluetoothd
            ;;
        skipped) say "Left BlueZ plugins as they are: could not rewrite bluetoothd's command line safely." ;;
    esac
}

# The SDK token, into your credential store (config.save_sdk_token(), which
# also checks it): from MUSEGADGET_SDK_TOKEN, else asked for at a hidden prompt,
# three times at most (Enter keeps a valid one saved already), never on a
# command line or in a file another program reads. A saved one moves to the
# best store there is now (a root install's too: migrate_root_install). Fails
# with no valid token for a pairing to come, and the install then stops before
# pairing (NO_TOKEN), which the Muse app refuses without one; --no-pair, or a
# device paired already, carries on.
NO_TOKEN="no SDK token, so no pairing: get one at gadgets.muse.ai, then run this installer again."
store_sdk_token() {
    local prompt=0 status=0
    if [ "$ASSUME_YES" != 1 ] && [ "$NO_PAIR" != 1 ] && { : </dev/tty; } 2>/dev/null; then prompt=1; fi
    MUSEGADGET_SDK_TOKEN="${SDK_TOKEN_GIVEN:-${MUSEGADGET_SDK_TOKEN:-}}" "$VENV/bin/python" -I - "$prompt" "$NO_PAIR" <<'EOF' || status=$?
import getpass, os, pwd, sys
from musegadget import config
token, saved, locked = os.environ.pop(config.SDK_TOKEN_ENV, "").strip(), "", False
try:
    saved = config.sdk_token() or ""
except config.SdkTokenLocked:   # saved, in a keyring locked now: Enter keeps it there
    locked = True
except ValueError:  # one saved that can't be read or used: asked for again
    pass
KEPT_LOCKED = "Your SDK token stays in your login keyring, which is locked now."
try:
    if sys.argv[1] == "1" and not token:
        for _ in range(3):
            answer = getpass.getpass(f"Muse SDK token (mgst_...; input hidden{', Enter to keep' if saved or locked else ''}): ")
            if locked and not answer.strip():
                print(KEPT_LOCKED)
                sys.exit(0)
            try:
                store = config.save_sdk_token(answer.strip() or saved)
                break
            except ValueError as exc:
                print(f"\033[33mwarning:\033[0m {exc}.", file=sys.stderr)
        else:
            if saved or locked:   # three replacements that weren't tokens: the saved one isn't kept silently
                sys.exit(3)
            store = None
    elif token or saved:
        store = config.save_sdk_token(token or saved)
    elif locked:
        print(KEPT_LOCKED)
        sys.exit(0)
    else:
        store = None
    if store is None:
        # None was ever saved: without --no-pair, or a device paired already, a pairing would open now, which
        # needs a token: 3.
        if sys.argv[2] != "1" and config.pairing_problem(config.load_json(config.PAIRING_FILE) or {}) is not None:
            sys.exit(3)
        print("No SDK token yet: get one at gadgets.muse.ai, then run this installer again to pair.")
        sys.exit(0)
except (OSError, ValueError) as exc:   # ValueError: MUSEGADGET_SDK_TOKEN isn't valid
    sys.exit(f"\033[31merror:\033[0m {exc}.")
print({"keychain": "Your SDK token is in your login Keychain.",
       "secret-service": "Your SDK token is in your login keyring.",
       "systemd-creds": "Your SDK token is kept encrypted for you by systemd-creds."}.get(store)
      or f"Note: {config.NO_STORE}.")
if store == "secret-service" and (config.LINGER_DIR / pwd.getpwuid(os.getuid()).pw_name).exists():
    print("After a reboot, musegadget waits until you log in, which unlocks the keyring.")
EOF
    case "$status" in
        0) ;;
        3) return 1 ;;
        *) exit 1 ;;
    esac
}

# The systemd user service, which runs musegadget as you while you're logged
# in, or from boot (start_at_boot). Without systemd there's none: summary says
# how to start musegadget instead.
install_service() {
    local text machine_id program="$VENV/bin/musegadget"
    systemd_running || return 0
    say "Installing the musegadget service (systemd --user)"
    case "$program" in
        *'"'*|*\\*|*$'\n'*) die "a systemd unit can't name $program: move your home directory to a path without quotes, backslashes or new lines." ;;
    esac
    text="$(cat -- "$DATA_DIR/musegadget.service")" || die "couldn't read the service template."
    [ "${text#*@PROGRAM@}" != "$text" ] || die "the service template names no program."
    # This machine only (its machine ID): another machine sharing the home doesn't start this gadget there.
    machine_id="$(head -c 64 -- "$MACHINE_ID_FILE" 2>/dev/null | tr -d '[:space:]')" || true
    [[ "$machine_id" =~ ^[0-9a-f]{32}$ ]] ||
        die "couldn't read this machine's ID ($MACHINE_ID_FILE), which the service is tied to."
    text="${text//@MACHINE_ID@/$machine_id}"
    program="${program//%/%%}" program="${program//\$/\$\$}"
    printf '%s%s%s\n' "${text%%@PROGRAM@*}" "$program" "${text#*@PROGRAM@}" | write_file 0644 "$UNIT"
    systemctl --user daemon-reload ||
        die "couldn't reach your systemd user manager. Log in as $(id -un) (over SSH or at the console, not with su or sudo) and run this installer again."
    systemctl --user enable --now musegadget.service >/dev/null 2>&1
    systemctl --user restart musegadget.service
}

# The unit goes where your systemd user manager looks for your own units (its
# UnitPath, which follows its XDG_CONFIG_HOME), its proxy beside it.
locate_unit() {
    local dir
    local paths
    paths="$(systemctl --user show -p UnitPath --value 2>/dev/null)" || true
    # The first in the home (whose directories are checked), else ~/.config's, which it must then look in.
    dir="$(printf '%s\n' "$paths" | tr ' ' '\n' |
        awk -v home="$HOME/" 'index($0, home) == 1 && /\/systemd\/user$/ { print; exit }')" || true
    if [ -z "$dir" ] && [ -n "$paths" ] && ! printf '%s\n' "$paths" | tr ' ' '\n' | grep -qxF "$HOME/.config/systemd/user"; then
        die "your systemd user manager looks for your units outside your home only ($paths): install musegadget's in one of them yourself, or set XDG_CONFIG_HOME back to ~/.config."
    fi
    UNIT="${dir:-$HOME/.config/systemd/user}/musegadget.service"
    PROXY_DIR="$UNIT.d" PROXY_DROPIN="$UNIT.d/proxy.conf" PROXY_ENV="$UNIT.d/proxy.env"
    case "$UNIT" in   # systemd reads a wildcard in EnvironmentFile=
        *[*?[]*) die "systemd would read $UNIT as a pattern: move your home directory to a path without * ? or [." ;;
    esac
}

# Lingering starts your systemd user manager, and with it musegadget, at boot
# rather than at your first login, and keeps it after your last logout. polkit
# lets you turn it on for yourself; where polkit isn't there (or says no),
# logind refuses, and it takes sudo.
start_at_boot() {
    systemd_running || return 0
    if [ -e "$LINGER_DIR/$(id -un)" ]; then
        say "musegadget starts at boot (lingering is on for $(id -un))."
        return
    fi
    if [ "$START_AT_BOOT" != 1 ] && [ "${MIGRATE:-0}" = 1 ]; then   # the root service it replaces started at boot
        say "The earlier install started at boot; to keep that, musegadget starts at boot too (lingering)."
        ask "Start automatically at boot?" || return 0
    elif [ "$START_AT_BOOT" != 1 ]; then
        say "Without starting at boot, musegadget runs only while you're logged in: ending your last session, an SSH one too, stops it."
        ask_no "Start automatically at boot?" || return 0
    fi
    if ! loginctl --no-ask-password enable-linger "$(id -un)" 2>/dev/null; then
        pick_elevate
        say "logind won't let you start at boot by yourself here (no polkit, or it says no), so turning it on needs $ELEVATE."
        as_root loginctl enable-linger "$(id -un)"
    fi
    say "musegadget will start at boot."
}

# Whether an earlier install ran musegadget as root: its service or its venv is
# there, or the note a plain --uninstall of it left with the state it kept, or
# the note of an unfinished move (a state directory alone, with files of
# someone else's after a move, is not one).
root_install() {
    local path
    for path in "${ROOT_UNITS[@]}" "$ROOT_PREFIX/venv" "$STATE_DIR/$MOVING" "$ROOT_RUN_AS_NOTE"; do
        if [ -e "$path" ]; then return 0; fi
    done
    return 1
}
MOVING=.moving-root-install   # in your state directory while a move is unfinished

# The account the root install ran Muse's commands as (MUSEGADGET_RUN_AS in its
# service, which anyone can read), if it says.
# The settings of the root install's service that a per-user musegadget run
# wouldn't keep: a command other than musegadget run (the command guard example,
# say), or drop-ins beside the installer's proxy files.
root_customised() {
    local command="" dropins
    if systemd_running && [ -e "${ROOT_UNITS[0]}" ]; then   # what systemd runs, drop-ins included
        command="$(systemctl show -p ExecStart --value musegadget.service 2>/dev/null)" || true
        case "$command" in
            ""|*"argv[]=$ROOT_PREFIX/venv/bin/musegadget run ;"*) ;;
            *) echo "it runs a command of its own"; return ;;
        esac
        case " $(systemctl show -p Environment --value musegadget.service 2>/dev/null) " in
            *" MUSEGADGET_STATE_DIR="*|*" MUSEGADGET_SOCKET="*) echo "it keeps its state somewhere of its own"; return ;;
        esac
        # Settings in a file of its own (not the proxy's): where it keeps its state can't be told.
        if systemctl show -p EnvironmentFiles --value musegadget.service 2>/dev/null | cut -d' ' -f1 |
            grep -v -xF -e "$ROOT_PROXY_DIR/proxy.env" -e '' >/dev/null; then
            echo "it reads settings of its own from a file"; return
        fi
    fi
    if [ -e "${ROOT_UNITS[1]}" ] || [ -e "${ROOT_UNITS[2]}" ]; then echo "it's an OpenRC or dinit service"; return; fi
    if grep -qsE 'command_guard|--run-as|MUSEGADGET_STATE_DIR' "${ROOT_UNITS[0]}"; then
        echo "it runs a command of its own"; return
    fi
    dropins="$(find "$ROOT_PROXY_DIR" -mindepth 1 -maxdepth 1 ! -name proxy.conf ! -name proxy.env 2>/dev/null |
        tr '\n' ' ')" || true
    if [ -n "$dropins" ]; then echo "its service has settings of yours ($dropins)"; fi
}

root_account() {
    local account=""
    if [ -s "$ROOT_RUN_AS_NOTE" ]; then head -n 1 -- "$ROOT_RUN_AS_NOTE"; return; fi
    if systemd_running && [ -e "${ROOT_UNITS[0]}" ]; then   # what systemd uses, drop-ins included
        account="$(systemctl show -p Environment --value musegadget.service 2>/dev/null | tr ' ' '\n' |
            sed -n 's/^MUSEGADGET_RUN_AS=//p' | tail -n 1)" || true
    fi
    if [ -z "$account" ]; then
        account="$({ grep -ho 'MUSEGADGET_RUN_AS="\{0,1\}[^" ]*' "${ROOT_UNITS[@]}" 2>/dev/null || true; } | head -n 1 |
            sed 's/.*=//; s/"//g')"
    fi
    printf '%s\n' "$account"
}

# Asks before moving a root install into your account (MIGRATE).
confirm_migration() {
    MIGRATE=0
    root_install || return 0
    local account custom moved_to
    pick_elevate
    say "An earlier install runs musegadget as root. This one moves it into your account, still paired: it stops the root service, copies the device's identity and pairing into $STATE_DIR and its SDK token into your credential store, then removes the service, $ROOT_PREFIX and $ROOT_STATE_DIR. That needs $ELEVATE."
    moved_to="$(head -n 1 -- "$ROOT_MOVED_TO_NOTE" 2>/dev/null || true)"
    if [ -n "$moved_to" ] && [ "$moved_to" != "$(id -un)" ]; then
        die "the earlier install's device is being moved to '$moved_to': run this installer as $moved_to to finish that."
    fi
    custom="$(root_customised)"
    case "$custom" in
        *"command of its own"*|*"of its own"*) die "the earlier install's service: $custom (the command guard, say), which a per-user musegadget wouldn't keep: move it yourself, or remove it, then run this installer again." ;;
        *OpenRC*) die "the earlier install's service is an OpenRC or dinit one: run bash install.sh --uninstall first (it keeps the device), then run this installer again to move the device into your account." ;;
        ?*) [ "$ASSUME_YES" != 1 ] ||
                die "the earlier install's $custom, which the per-user service won't have: run this installer without --yes to move it anyway."
            say "The earlier install's $custom, which the per-user service won't have." ;;
    esac
    account="$(root_account)"
    if [ -n "$account" ] && [ "$account" != "$(id -un)" ]; then
        [ "$ASSUME_YES" != 1 ] ||
            die "the earlier install ran Muse's commands as '$account': run this installer as $account to keep that (the move needs $ELEVATE once there), or without --yes to move them to you."
        say "It ran Muse's commands as '$account'; from now on they run as you ('$(id -un)')."
    fi
    ask "Move it?" || die "cancelled; the earlier install is as it was."
    # What the move needs, before anything changes.
    command -v pgrep >/dev/null || die "moving the earlier install needs pgrep (procps) to see whether it still runs: install it, then run this installer again."
    as_root true || die "couldn't use $ELEVATE; the earlier install is as it was."
    MIGRATE=1
}

# Moves the root install into your account (MIGRATE): stops its service first,
# so two services never rotate the same device token; copies its identity and
# pairing, which only root can read, into new files in your state directory,
# each checked against the original before it takes its name (one of yours that
# differs stops the move), and its SDK token into your credential store.
# retire_root_install removes it later.
migrate_root_install() {
    local name new listing
    [ "$MIGRATE" = 1 ] || return 0
    command -v pgrep >/dev/null || die "moving the earlier install needs pgrep (procps) to see whether it still runs: install it, then run this installer again."
    say "Moving the root install into your account"
    as_root true || die "couldn't use $ELEVATE; the earlier install is as it was."
    stop_root_service
    if running_from root; then
        die "the earlier musegadget service is still running; stop it, then run this installer again."
    fi
    # What's there, read once: a sudo that fails stops the move, rather than passing for files that aren't.
    listing=""
    if [ -e "$ROOT_STATE_DIR" ]; then
        listing="$(as_root ls -A -- "$ROOT_STATE_DIR")" ||
            die "couldn't read $ROOT_STATE_DIR; the root install is stopped, and this installer can move it when run again."
    fi
    if [ "$(cat -- "$STATE_DIR/$MOVING" 2>/dev/null)" = copied ]; then
        # Copied by an earlier run, whose service may have rotated the tokens since: not copied again, once the
        # move is this one (the claim beside the old install names you, and your identity is its own). Its token
        # still moves while your store has none (one given then that wasn't saved).
        if [ "$(head -n 1 -- "$ROOT_MOVED_TO_NOTE" 2>/dev/null)" = "$(id -un)" ] &&
            grep -qxF identity.json <<<"$listing" && [ -e "$STATE_DIR/identity.json" ] &&
            as_root cat -- "$ROOT_STATE_DIR/identity.json" | cmp -s - "$STATE_DIR/identity.json"; then
            MOVED=(identity.json pairing.json)
            move_root_token "$listing"
            return
        fi
        rm -f -- "$STATE_DIR/$MOVING"   # another move's note (a home restored from elsewhere): this one starts afresh
    fi
    # Claimed for this account at its source, at once (no other account moves it meanwhile), and kept till retired.
    # shellcheck disable=SC2016  # $1 and $2 are the inner sh's
    if ! as_root sh -c 'set -C; printf "%s\n" "$1" >"$2"' sh "$(id -un)" "$ROOT_MOVED_TO_NOTE" 2>/dev/null &&
        [ "$(head -n 1 -- "$ROOT_MOVED_TO_NOTE" 2>/dev/null)" != "$(id -un)" ]; then
        die "the earlier install's device is being moved to another account ($ROOT_MOVED_TO_NOTE): finish that there."
    fi
    as_root chmod 0644 -- "$ROOT_MOVED_TO_NOTE"
    MOVED=()
    mkdir -p -- "$STATE_DIR" && chmod 0700 -- "$STATE_DIR" && : >"$STATE_DIR/$MOVING"
    for name in identity.json pairing.json; do
        grep -qxF -- "$name" <<<"$listing" || continue
        new="$(mktemp "$STATE_DIR/.$name.XXXXXX")" || die "couldn't write in $STATE_DIR."
        if ! as_root cat -- "$ROOT_STATE_DIR/$name" >"$new" || ! as_root cat -- "$ROOT_STATE_DIR/$name" | cmp -s - "$new"; then
            rm -f -- "$new"
            die "couldn't copy $name; the root install is stopped, and this installer can move it when run again."
        fi
        if [ -e "$STATE_DIR/$name" ] && ! cmp -s -- "$new" "$STATE_DIR/$name"; then
            rm -f -- "$new"
            die "$STATE_DIR/$name isn't the root install's $name: move one of them away, then run this installer again (the earlier install is stopped meanwhile: sudo systemctl enable --now musegadget brings it back)."
        fi
        mv -f -- "$new" "$STATE_DIR/$name"
        MOVED+=("$name")
    done
    move_root_token "$listing"
    echo copied >"$STATE_DIR/$MOVING"
}

# Moves the root install's SDK token (in the listing $1) into your store, unless
# one is given in its place or your store has one already.
move_root_token() {
    grep -qxF sdk_token <<<"$1" || return 0
    if [ -n "${SDK_TOKEN_GIVEN:-}" ] || user_token_saved; then return 0; fi
    local status=0
    as_root cat -- "$ROOT_STATE_DIR/sdk_token" | "$VENV/bin/python" -I -c 'import os, sys
from musegadget import config
os.environ.pop(config.SDK_TOKEN_ENV, None)
token = sys.stdin.read().strip()
try:
    config.save_sdk_token(token)
except ValueError:
    sys.exit(4)
sys.exit(config.sdk_token() != token)' || status=$?
    case "$status" in
        0) ;;
        4) die "the earlier install's SDK token is not valid: give a new one from gadgets.muse.ai in MUSEGADGET_SDK_TOKEN, then run this installer again." ;;
        *) die "couldn't move the SDK token; the root install is stopped, and this installer can move it when run again." ;;
    esac
}

# Whether your store holds an SDK token (in a locked keyring too).
user_token_saved() {
    "$VENV/bin/python" -I -c 'import sys
from musegadget import config
try:
    sys.exit(0 if config.sdk_token() else 1)
except config.SdkTokenLocked:
    sys.exit(0)
except ValueError:
    sys.exit(1)' 2>/dev/null
}

# Removes the moved root install, once the new service is in place: until
# then it's there, stopped, for this installer to move when run again.
retire_root_install() {
    [ "$MIGRATE" = 1 ] || return 0
    local name retiring=()
    # Its token goes once your store has one (moved, or one given in its place), else it stays.
    for name in ${MOVED[@]+"${MOVED[@]}"}; do [ "$name" = sdk_token ] || retiring+=("$name"); done
    if user_token_saved; then retiring+=(sdk_token); fi
    MOVED=(${retiring[@]+"${retiring[@]}"})
    remove_root_install moved
    rm -f -- "$STATE_DIR/$MOVING"
    say "Moved: musegadget runs as you now, still paired."
}

# Whether the service $1 (systemd, OpenRC or dinit) is the one the root
# installer wrote (its command lines), not an administrator's of the same name.
installer_unit() {
    case "$1" in
        "${ROOT_UNITS[1]}") grep -qxF "command=\"$ROOT_PREFIX/venv/bin/musegadget\"" "$1" && grep -qxF 'command_args="run"' "$1" ;;
        "${ROOT_UNITS[2]}") grep -qE "^command = /usr/bin/env PYTHONUNBUFFERED=1 MUSEGADGET_RUN_AS=[^ ]+ $ROOT_PREFIX/venv/bin/musegadget run\$" "$1" ;;
        *) local command=""
           if systemd_running; then   # what systemd runs, drop-ins included
               command="$(systemctl show -p ExecStart --value musegadget.service 2>/dev/null)" || true
               case "$command" in ""|*"argv[]=$ROOT_PREFIX/venv/bin/musegadget run ;"*) ;; *) return 1 ;; esac
           fi
           grep -qxF "ExecStart=$ROOT_PREFIX/venv/bin/musegadget run" "$1" ;;
    esac
}

stop_root_service() {
    if systemd_running && [ -e "${ROOT_UNITS[0]}" ] && installer_unit "${ROOT_UNITS[0]}"; then
        as_root systemctl disable --now musegadget.service >/dev/null 2>&1 || true
    fi
    if [ -e "${ROOT_UNITS[1]}" ] && ! installer_unit "${ROOT_UNITS[1]}"; then
        :   # an administrator's: left alone
    elif openrc_running && [ -e "${ROOT_UNITS[1]}" ]; then
        as_root rc-service musegadget stop >/dev/null 2>&1 || true
        as_root rc-update delete musegadget default >/dev/null 2>&1 || true
    fi
    if dinit_running && [ -e "${ROOT_UNITS[2]}" ] && installer_unit "${ROOT_UNITS[2]}"; then
        as_root dinitctl stop musegadget >/dev/null 2>&1 || true
        as_root dinitctl disable musegadget >/dev/null 2>&1 || true
    fi
}

# Removes the root install, stopped: its services, program, command and
# service proxy, and the files of musegadget's in its state, so a file the
# installer never wrote (an old command guard ledger) stays.
remove_root_install() {
    local name unit account keep_prefix="" foreign="" remove=("$ROOT_RUN_DIR")
    if [ "${1:-}" = keep-state ]; then   # the account its commands ran as, for the install that moves its state
        account="$(root_account)"   # anyone may read it, as the service it comes from
        printf '%s\n' "$account" | as_root tee -- "$ROOT_RUN_AS_NOTE" >/dev/null
        as_root chmod 0644 -- "$ROOT_RUN_AS_NOTE"
    else
        remove+=("$ROOT_RUN_AS_NOTE" "$ROOT_MOVED_TO_NOTE")
    fi
    for unit in "${ROOT_UNITS[@]}"; do
        if [ ! -e "$unit" ]; then continue; fi
        if installer_unit "$unit"; then remove+=("$unit"); continue; fi
        say "Left $unit: it isn't the installer's service."
        foreign=1
        if grep -qF -- "$ROOT_PREFIX/" "$unit" ||
            { systemd_running && systemctl show -p ExecStart --value musegadget.service 2>/dev/null | grep -qF -- "$ROOT_PREFIX/"; }; then
            keep_prefix=1   # it runs from there: kept for it
            say "Left $ROOT_PREFIX: $unit runs from it."
        fi
    done
    if [ -z "$keep_prefix" ]; then remove+=("$ROOT_PREFIX"); fi
    stop_root_service
    if running_from root; then
        die "the earlier musegadget service is still running; stop it, then run this installer again."
    fi
    # Its saved proxy stays with the state it keeps, for the install that moves it.
    # An administrator's service kept here keeps the drop-ins beside it too.
    if [ "${1:-}" != keep-state ] && [ -z "$foreign" ]; then
        remove+=("$ROOT_PROXY_DIR"/{proxy.conf,proxy.env} "$ROOT_PROXY_DINIT_ENV")
    fi
    # Of its state, only files of musegadget's: with "moved", what moved (MOVED);
    # with "keep-state", none.
    case "${1:-}" in
        keep-state) ;;
        moved) for name in ${MOVED[@]+"${MOVED[@]}"} .pairing.next error_report.json; do
                   remove+=("$ROOT_STATE_DIR/$name" "$ROOT_STATE_DIR/$name.tmp")
               done
               remove+=("$ROOT_STATE_DIR/.owner.lock" "$ROOT_STATE_DIR/.musegadget-state") ;;
        *) for name in identity.json pairing.json .pairing.next sdk_token error_report.json; do
               remove+=("$ROOT_STATE_DIR/$name" "$ROOT_STATE_DIR/$name.tmp")
           done
           remove+=("$ROOT_STATE_DIR/.owner.lock" "$ROOT_STATE_DIR/.musegadget-state") ;;
    esac
    # Only the installer's own command link and OpenRC conf.d file.
    if [ "$(readlink "$ROOT_BIN" 2>/dev/null)" = "$ROOT_PREFIX/venv/bin/musegadget" ]; then remove+=("$ROOT_BIN"); fi
    if [ "${1:-}" != keep-state ] && [ -e "$ROOT_PROXY_CONFD" ] &&
        [ "$(as_root head -n 1 -- "$ROOT_PROXY_CONFD" 2>/dev/null)" = "$PROXY_CONFD_HEADER" ]; then
        remove+=("$ROOT_PROXY_CONFD")
    fi
    as_root rm -rf -- "${remove[@]}"
    as_root rmdir -- "$ROOT_PROXY_DIR" 2>/dev/null || true
    if [ "${1:-}" != keep-state ] && [ -e "$ROOT_STATE_DIR" ] && ! as_root rmdir -- "$ROOT_STATE_DIR" 2>/dev/null; then
        say "Left $ROOT_STATE_DIR: it holds files this installer didn't write."
    fi
    if systemd_running; then as_root systemctl daemon-reload; fi
}

pair() {
    local force='' checked=0
    if [ -s "$STATE_DIR/pairing.json" ]; then
        # One the service won't use (config.pairing_problem(), such as one
        # from before pairings named their node id) is paired again: 3. Any
        # other failure (a check that can't run or that fails) leaves it to
        # the service.
        "$VENV/bin/python" -I -c 'import json, sys
try:
    from musegadget import config
    with open(sys.argv[1], encoding="utf-8") as f:
        text = f.read()
except Exception:
    sys.exit(2)
try:
    saved = json.loads(text)
except ValueError:
    sys.exit(3)
sys.exit(3 if config.pairing_problem(saved) is not None else 0)' "$STATE_DIR/pairing.json" 2>/dev/null || checked=$?
        if [ "$checked" = 0 ]; then
            say "Already paired; musegadget reconnects to your Muse whenever it runs."
            return
        fi
        if [ "$checked" != 3 ]; then
            warn "couldn't check the saved pairing; 'musegadget info' shows whether it's used."
            return
        fi
        say "The saved pairing can't be used; pair again."
        force=1
    fi
    if [ "$NO_PAIR" = 1 ]; then
        say "Skipping pairing. Run 'musegadget pair${force:+ --force}' when you're ready."
        return
    fi
    cat <<EOF

Pair with your Muse:
  1. In the Muse app, turn on Allow community devices (Settings > Devices > Developer mode).
  2. Add a device and choose the device named below.
  3. When asked for Wi-Fi, pick the network shown; no password is needed.

EOF
    if [ "${DISTRO_FAMILY:-}" = macos ]; then echo "If macOS asks, allow Muse Gadget to use Bluetooth."; fi
    "$VENV/bin/musegadget" pair ${force:+--force} || warn "not paired. Run 'musegadget pair${force:+ --force}' to try again."
}

summary() {
    echo
    "$VENV/bin/musegadget" info
    if systemd_running; then
        cat <<EOF

Service:   systemctl --user status musegadget
Logs:      journalctl --user -u musegadget -f
Command:   $BIN (add ~/.local/bin to your PATH to type just musegadget)
Remove:    bash install.sh --uninstall
EOF
        return
    fi
    cat <<EOF

Start:     $BIN run${PROXY:+ (with https_proxy and no_proxy set, as in $PROXY_ENV)}
At boot:   add this line with crontab -e: @reboot $BIN run${PROXY:+ (after https_proxy= and no_proxy= lines, as in $PROXY_ENV)}
Remove:    bash install.sh --uninstall
EOF
}

# Whether $BIN is the SDK's own link.
sdk_link() { [ "$(readlink "$BIN" 2>/dev/null)" = "$VENV/bin/musegadget" ]; }

# $BIN may be another program's: then it stays, and so does the installer.
check_bin() {
    if [ -e "$BIN" ] || [ -L "$BIN" ]; then
        sdk_link || die "$BIN is another program's; move it away, then run this installer again."
    fi
}

# --- Uninstall ---------------------------------------------------------------

# Your install goes with no sudo. The system settings stay (it says how to undo
# them), and so does lingering, which other services of yours may use. An
# earlier root install still here goes too, with sudo.
# Whether the user unit, if there, is the one this installer writes (its
# template's Description and command), not a service of the user's own.
# The machine the installer's unit in this home is for (its ConditionHost=), if
# it says; another machine sharing the home installed it.
unit_machine() { { sed -n 's/^ConditionHost=//p' "$UNIT" 2>/dev/null || true; } | head -n 1; }

# Stops when the unit in this home is another machine's: that machine runs it.
refuse_other_machines_unit() {
    local here there
    here="$(this_machine)"
    there="$(unit_machine)"
    if [ -z "$there" ]; then there="$(head -n 1 -- "$PREFIX/machine-id" 2>/dev/null || true)"; fi
    [ -n "$there" ] || return 0
    [ -n "$here" ] ||   # it can't tell: the home's install may be another machine's
        die "musegadget in this home is installed for machine ID $there, and this machine's ID can't be read ($MACHINE_ID_FILE, $DBUS_MACHINE_ID_FILE): run this on that machine."
    [ "$there" = "$here" ] ||
        die "musegadget in this home is installed for another machine (machine ID $there), which shares it: run the installer there (or --uninstall there first)."
}

# This machine's ID (systemd's, else D-Bus's), or nothing.
this_machine() {
    local file id
    for file in "$MACHINE_ID_FILE" "$DBUS_MACHINE_ID_FILE"; do
        id="$(head -c 64 -- "$file" 2>/dev/null | tr -d '[:space:]')" || true
        if [[ "$id" =~ ^[0-9a-f]{32}$ ]]; then printf '%s\n' "$id"; return; fi
    done
}

# Notes beside the home's install the machine it's for, which another machine
# sharing the home then leaves alone, however it finds (or doesn't) the unit.
note_machine() {
    local id
    id="$(this_machine)"
    if [ -n "$id" ]; then printf '%s\n' "$id" | write_file 0644 "$PREFIX/machine-id"; fi
}

our_unit() {
    local program="$VENV/bin/musegadget"
    program="${program//%/%%}" program="${program//\$/\$\$}"   # as install_service writes it
    [ ! -e "$UNIT" ] || { grep -qxF "Description=Muse Home Link (Linux Device SDK)" "$UNIT" &&
        grep -qxF "ExecStart=\"$program\" run" "$UNIT"; }
}

uninstall() {
    local legacy="" fragment="" claimed
    command -v pgrep >/dev/null || die "--uninstall needs pgrep (procps) to see whether musegadget still runs: install it, then run this again."
    if root_install; then legacy=1; fi   # judged now, with your state still there
    say "Removing musegadget"
    refuse_other_machines_unit   # whatever runs here: the home's install is that machine's
    if systemd_running; then
        fragment="$(systemctl --user show -p FragmentPath --value musegadget.service 2>/dev/null)" || true
        if [ "$fragment" = "$UNIT" ]; then fragment=""; fi
    fi
    if ! our_unit || [ -n "$fragment" ]; then   # yours, or the one systemd uses is from elsewhere: left
        say "Left ${fragment:-$UNIT}: it isn't the installer's service."
        UNIT="$PREFIX/.no-unit"
    fi
    if systemd_running && [ -e "$UNIT" ]; then
        systemctl --user disable --now musegadget.service >/dev/null 2>&1 || true
    fi
    if running_from you; then
        die "musegadget is still running; stop it (systemctl --user stop musegadget, or the process you started), then run this again."
    fi
    rm -f -- "$UNIT"
    if [ "$UNIT" != "$PREFIX/.no-unit" ]; then remove_proxy; fi   # a service of yours keeps its drop-ins
    if systemd_running; then systemctl --user daemon-reload >/dev/null 2>&1 || true; fi
    if sdk_link; then rm -f -- "$BIN"; fi
    if [ "$PURGE" = 1 ]; then
        local kept=""
        if { [ -e "$STATE_DIR/sdk_token.keyring" ] || [ -e "$STATE_DIR/sdk_token.keyring-old" ]; } && ! forget_keyring_token; then
            kept=1
        fi
        if [ -n "$kept" ]; then   # all but the keyrings' notes, which stay where they are, so the next --purge tries again
            find "$PREFIX" -mindepth 1 -maxdepth 1 ! -name state -exec rm -rf -- {} +
            find "$STATE_DIR" -mindepth 1 -maxdepth 1 ! -name 'sdk_token.keyring*' -exec rm -rf -- {} +
        else
            rm -rf -- "$PREFIX"
        fi
        if [ -n "$kept" ]; then
            warn "couldn't remove the SDK token from your login keyring (is it locked?): run this again once it's unlocked, or remove its \"Muse gadget SDK token\" item yourself."
            say "Removed the device identity and pairing. Remove the device in the Muse app as well."
        else
            say "Removed the device identity and pairing, and the SDK token kept for it. Remove the device in the Muse app as well."
        fi
    else
        if [ -d "$PREFIX" ]; then find "$PREFIX" -mindepth 1 -maxdepth 1 ! -name state -exec rm -rf -- {} +; fi
        say "Kept the device identity and pairing in $STATE_DIR, and the SDK token (use --purge to remove them)."
    fi
    if [ -e "$LINGER_DIR/$(id -un)" ]; then
        say "Starting at boot stays on for your other user services; 'loginctl disable-linger' turns it off."
    fi
    if ! systemd_running; then say "Remove the @reboot line for musegadget from your crontab (crontab -e) if you added one."; fi
    if [ -e "$BLUEZ_DROPIN" ] || [ -e "$BLUEZ_CONF.pre-musegadget" ] || [ -e "$BLUEZ_CONFD.pre-musegadget" ] ||
        grep -qs '^# Written by the musegadget installer' "$BLUEZ_DINIT"; then
        say "BlueZ keeps the settings the installer made for the Muse app: its battery plugin off ($BLUEZ_DROPIN, $BLUEZ_CONFD or $BLUEZ_DINIT) and ExchangeMTU = 256 (the original is $BLUEZ_CONF.pre-musegadget). Undo them with sudo if nothing else needs them."
    fi
    claimed="$(head -n 1 -- "$ROOT_MOVED_TO_NOTE" 2>/dev/null || true)"
    if [ -n "$legacy" ] && [ -n "$claimed" ] && [ "$claimed" != "$(id -un)" ]; then
        say "Left the earlier install that ran musegadget as root: '$claimed' is moving its device (finish that there)."
        legacy=""
    fi
    if [ -n "$legacy" ]; then
        pick_elevate
        say "An earlier install that ran musegadget as root is still here; removing it needs $ELEVATE."
        remove_root_install "$([ "$PURGE" = 1 ] || echo keep-state)"
        if [ "$PURGE" != 1 ] && [ -e "$ROOT_STATE_DIR" ]; then
            say "Kept its identity and pairing in $ROOT_STATE_DIR (use --purge to remove them)."
        fi
    fi
}

# Whether a musegadget run of the venv $1 runs, however it was started (its
# command, python with it, options before run).
# Whether a musegadget run runs: with "you", any of your own, however it was
# started (its command, python -m, options before run); with "root", any of
# root's, or anything of the old venv's (the command guard example), as root
# sees it. A pgrep that can't look stops the installer.
running_from() {
    local status=0
    command -v pgrep >/dev/null || die "this needs pgrep (procps) to see whether musegadget still runs: install it, then run this again."
    if [ "$1" = root ]; then
        # The status pgrep printed: none means sudo itself didn't run it.
        # shellcheck disable=SC2016  # $1 is the inner sh's
        status="$(as_root sh -c 'pgrep -u 0 -f "musegadget( -[^ ]+)* run( |\$)|$1/venv/bin/" >/dev/null 2>&1; echo "$?"' \
            sh "$ROOT_PREFIX" 2>/dev/null)" || status=""
        [ -n "$status" ] || status=elevation
    else
        pgrep -u "$(id -u)" -f "musegadget( -[^ ]+)* run( |\$)" >/dev/null 2>&1 || status=$?
    fi
    case "$status" in
        0) return 0 ;;
        1) return 1 ;;
        *) die "couldn't check whether musegadget still runs (pgrep: $status)." ;;
    esac
}

# The SDK token's Secret Service item (config.delete_sdk_token()), with this
# venv's musegadget, or, once a plain uninstall took that, the system Python's
# python3-dbus.
forget_keyring_token() {
    local name marks=()
    for name in sdk_token.keyring sdk_token.keyring-old; do
        if [ -s "$STATE_DIR/$name" ]; then   # a collection a line; one it can't read: not removed, so kept
            mapfile -t -O "${#marks[@]}" marks <"$STATE_DIR/$name" 2>/dev/null || return 1
        elif [ -e "$STATE_DIR/$name" ]; then marks+=(""); fi   # the default
    done
    if [ -d "$VENV" ]; then
        "$VENV/bin/python" -I -c 'from musegadget import config; config.delete_sdk_token()'
        return
    fi
    "$SYSTEM_PYTHON" -I -c 'import dbus, dbus.bus, os, sys
bus = dbus.bus.BusConnection("unix:path=%s/bus" % (os.environ.get("XDG_RUNTIME_DIR") or "/run/user/%d" % os.getuid()))   # config.USER_BUS
secrets = "org.freedesktop.secrets"
service = dbus.Interface(bus.get_object(secrets, "/org/freedesktop/secrets"), "org.freedesktop.Secret.Service")
failed = False
for marked in sys.argv[1:] or [""]:   # each marked collection, or the default
    collection = (marked or service.ReadAlias("default")) + "/"
    unlocked, locked = ([i for i in found if i.startswith(collection)]
                        for found in service.SearchItems({"service": "musegadget", "account": "sdk_token"}))   # config.SECRET_ATTRIBUTES
    for item in unlocked:
        failed |= dbus.Interface(bus.get_object(secrets, item), "org.freedesktop.Secret.Item").Delete() != "/"
    failed |= bool(locked)
sys.exit(1 if failed else 0)' "${marks[@]}" 2>/dev/null
}

# --- macOS -------------------------------------------------------------------

# A Mac runs musegadget in your own account, with no sudo: a LaunchAgent runs
# it from $PREFIX while you're logged in, its state is in $STATE_DIR, its SDK
# token in your login Keychain (config.save_sdk_token()), and Muse's commands
# run as you. The Xcode Command Line Tools bring SYSTEM_PYTHON, git and the
# compiler for the Bluetooth helper; pip, under the same trust store check and
# CA bundle as uv, takes uv's place.

macos_main() {
    local new old attempt agent run_dir
    agent="gui/$(id -u)/musegadget"
    [ "$(id -u)" -ne 0 ] || die "on a Mac, run this installer as yourself, without sudo."
    if [ -n "$PROXY" ] || [ "$REMOVE_PROXY" = 1 ]; then die "--proxy isn't supported on macOS."; fi
    if [ "$UNINSTALL" = 1 ]; then
        say "Removing musegadget"
        launchctl bootout "$agent" 2>/dev/null || true
        rm -f -- "$MACOS_AGENT" "$MACOS_LOG"
        run_dir="$(getconf DARWIN_USER_TEMP_DIR 2>/dev/null || true)"   # config.DEFAULT_SOCKET's
        if [ -n "$run_dir" ]; then rm -rf -- "${run_dir%/}/musegadget"; fi
        if sdk_link; then rm -f -- "$BIN"; fi
        tccutil reset BluetoothAlways musegadget.ble >/dev/null 2>&1 || true
        if [ "$PURGE" = 1 ]; then
            # 44: there was none.
            security delete-generic-password -s musegadget -a sdk_token login.keychain >/dev/null 2>&1 || [ $? = 44 ] ||
                warn "couldn't remove the SDK token from your login Keychain: delete its musegadget item in Keychain Access."
            rm -rf -- "$PREFIX"
            say "Removed the device identity, pairing and SDK token too. Remove the device in the Muse app as well."
        else
            if [ -d "$PREFIX" ]; then find "$PREFIX" -mindepth 1 -maxdepth 1 ! -name state -exec rm -rf -- {} +; fi
            say "Kept the device identity and pairing in $STATE_DIR, and the SDK token in your Keychain (use --purge to remove them)."
        fi
        return
    fi
    xcode-select -p >/dev/null 2>&1 || die "install the Xcode Command Line Tools first: xcode-select --install"
    DISTRO_FAMILY=macos CA_BUNDLES=("$MACOS_CA_BUNDLE")
    resolve_source
    confirm_access
    check_bin
    prepare_prefix
    check_trust_store_before_downloads

    # Each install builds its own venv where it will run (pip writes that
    # path into the musegadget command); $VENV links to it once it works, so
    # a failed or interrupted install leaves the earlier one running.
    say "Installing musegadget from ${LOCAL_SOURCE:-$SOURCE}"
    new="$(mktemp -d "$PREFIX/venv-XXXXXX")"
    UV_TMP="$(mktemp -d "$PREFIX/.uv.XXXXXX")"
    trap remove_uv_tmp EXIT
    if [ -n "$LOCAL_SOURCE" ]; then
        # As for uv: pip gets a link, with a name it can't misread.
        mkdir -m 0700 "$UV_TMP/source"
        ln -s -- "$LOCAL_SOURCE" "$UV_TMP/source/$LOCAL_NAME"
    fi
    if ! { "$SYSTEM_PYTHON" -I -m venv "$new" &&
        macos_pip "$new" --no-deps -- "${LOCAL_SOURCE:+$UV_TMP/source/$LOCAL_NAME}$SOURCE_URL" &&
        macos_pip "$new" --require-hashes --only-binary :all: \
            -r "$(data_dir "$new")/requirements.lock" -r "$(data_dir "$new")/requirements-macos.lock"; }; then
        rm -rf -- "$new"
        die "couldn't install musegadget from $SOURCE."
    fi
    remove_uv_tmp
    VENV="$new" check_trust_store
    # Through a link named for this venv: one an interrupted install leaves goes with the old venvs.
    "$SYSTEM_PYTHON" -I -c 'import os, sys
os.symlink(sys.argv[1], sys.argv[3])
os.replace(sys.argv[3], sys.argv[2])' "${new##*/}" "$VENV" "$new.link"
    mkdir -p -- "${BIN%/*}"
    ln -sfn "$VENV/bin/musegadget" "$BIN"
    store_sdk_token || HAVE_TOKEN=""

    say "Starting the musegadget LaunchAgent"
    mkdir -p -- "${MACOS_AGENT%/*}" "${MACOS_LOG%/*}"
    "$SYSTEM_PYTHON" -I - "$VENV/bin/musegadget" "$MACOS_LOG" "$MACOS_AGENT" <<'PLIST'
import os, plistlib, sys
program, log, agent = sys.argv[1:]
with open(agent + ".new", "wb") as f:
    plistlib.dump({"Label": "musegadget", "ProgramArguments": [program, "run"], "RunAtLoad": True,
                   "KeepAlive": True, "StandardOutPath": log, "StandardErrorPath": log}, f)
os.replace(agent + ".new", agent)
PLIST
    # The identity, made now: the agent and pairing would otherwise both make it at once.
    "$VENV/bin/musegadget" info >/dev/null
    launchctl bootout "$agent" 2>/dev/null || true
    # launchd can still be letting go of the old one for a moment.
    for attempt in 1 2 3 4 5; do
        if launchctl bootstrap "gui/$(id -u)" "$MACOS_AGENT" 2>/dev/null; then break; fi
        [ "$attempt" -lt 5 ] || die "couldn't start the musegadget LaunchAgent."
        sleep 1
    done
    # Only now, with nothing running from them.
    for old in "$PREFIX"/venv-*; do
        if [ "$old" != "$new" ]; then rm -rf -- "$old"; fi
    done
    [ -n "$HAVE_TOKEN" ] || die "$NO_TOKEN"
    pair
    echo
    "$VENV/bin/musegadget" info
    cat <<EOF

Service:   launchctl print $agent
Logs:      tail -f ~/Library/Logs/musegadget.log
Command:   $BIN (add ~/.local/bin to your PATH to type just musegadget)
Remove:    bash install.sh --uninstall
EOF
}

# pip as the Linux installer runs uv (run_uv): from /, in the installer's work
# directory, with none of the caller's environment, PyPI as its index, and only
# the CA bundle check_trust_store_before_downloads checked, for pip and for git.
# $1 is the venv.
macos_pip() (
    cd /
    env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME="${UV_TMP:?pip has no work directory}" TMPDIR="$UV_TMP" \
        PIP_CONFIG_FILE=/dev/null PIP_INDEX_URL=https://pypi.org/simple PIP_NO_CACHE_DIR=1 \
        PIP_CERT="${CA_FILE:?the trust store is not checked}" SSL_CERT_FILE="$CA_FILE" GIT_SSL_CAINFO="$CA_FILE" \
        GIT_SSL_CAPATH="$NO_CA_DIR" GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=http.sslVerify GIT_CONFIG_VALUE_0=true \
        "$1/bin/python" -I -m pip install --quiet --disable-pip-version-check "${@:2}"
)

main() {
    local name fragment
    SOURCE="$DEFAULT_SOURCE" ASSUME_YES=0 NO_PAIR=0 START_AT_BOOT=0 UNINSTALL=0 PURGE=0 UV_TMP=""
    PROXY="" NO_PROXY_HOSTS="" REMOVE_PROXY=0
    # Nothing the installer creates should be writable by group or others.
    umask 022
    while [ $# -gt 0 ]; do
        case "$1" in
            --from) SOURCE="${2:?--from needs a value}"; shift 2 ;;
            --yes|-y) ASSUME_YES=1; shift ;;
            --no-pair) NO_PAIR=1; shift ;;
            --start-at-boot) START_AT_BOOT=1; shift ;;
            --uninstall) UNINSTALL=1; shift ;;
            --purge) PURGE=1; shift ;;
            --proxy) PROXY="${2:?--proxy needs a value}"; shift 2 ;;
            --no-proxy) NO_PROXY_HOSTS="${2:?--no-proxy needs a value}"; shift 2 ;;
            --run-as) die "musegadget runs as the account that installs it: run this installer as that account, without --run-as." ;;
            --sdk-token|--sdk-token=*) die "--sdk-token would put the token on a command line: run the installer in a terminal, which asks for it, or set MUSEGADGET_SDK_TOKEN." ;;
            -h|--help) usage; exit 0 ;;
            *) usage >&2; die "unknown option: ${1%%=*}" ;;   # never a value, which can be a secret
        esac
    done
    if [ "$PROXY" = none ]; then
        PROXY="" REMOVE_PROXY=1
        [ -z "$NO_PROXY_HOSTS" ] || die "--no-proxy goes with a proxy, not --proxy none."
    elif [ -n "$PROXY" ]; then
        valid_proxy "$PROXY" ||
            die "--proxy needs an http:// URL with a port and without spaces or quotes, such as http://proxy.example:3128."
    elif [ -n "$NO_PROXY_HOSTS" ]; then
        die "--no-proxy goes with --proxy."
    fi
    if [ -n "$NO_PROXY_HOSTS" ] && ! plain_value "$NO_PROXY_HOSTS"; then
        die "--no-proxy needs a comma-separated host list without spaces or quotes."
    fi
    # The token goes only to the step that stores it; every other MUSEGADGET_*
    # setting (state, socket, servers) is the service's, which doesn't have
    # this shell's.
    SDK_TOKEN_GIVEN="${MUSEGADGET_SDK_TOKEN:-}" HAVE_TOKEN=1
    for name in $(compgen -e); do
        if [[ $name == MUSEGADGET_* ]]; then unset "$name"; fi
    done
    [ -n "${HOME:-}" ] || die "HOME isn't set: run this installer in your own login."
    umask 077   # what it makes in your home is yours alone, but for what it opens up itself (the unit)
    # config._SDK_TOKEN's form, checked before anything changes.
    if [ -n "$SDK_TOKEN_GIVEN" ] && ! [[ "$SDK_TOKEN_GIVEN" =~ ^mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]$ ]]; then
        die "the SDK token in MUSEGADGET_SDK_TOKEN is not valid; copy it again from gadgets.muse.ai."
    fi
    if [ "$(uname -s)" = Darwin ]; then macos_main; return; fi
    [ "$(id -u)" -ne 0 ] ||
        die "run this installer as the account musegadget will run as, without sudo: it asks for sudo itself for the system settings it needs."
    if systemd_running; then locate_unit; fi
    if [ "$UNINSTALL" = 1 ]; then uninstall; return; fi
    if systemd_running && ! systemctl --user show-environment >/dev/null 2>&1; then
        die "couldn't reach your systemd user manager. Log in as $(id -un) (over SSH or at the console, not with su or sudo) and run this installer again."
    fi
    if systemd_running && ! our_unit; then
        die "$UNIT is a service of your own, not musegadget's: move it away, then run this installer again."
    fi
    refuse_other_machines_unit   # whatever runs here: the home's install is that machine's
    fragment="$(systemctl --user show -p FragmentPath --value musegadget.service 2>/dev/null)" || true
    if systemd_running && [ -n "$fragment" ] && [ "$fragment" != "$UNIT" ]; then
        die "a musegadget service of yours runs from $fragment: move it away, then run this installer again."
    fi
    if [ -e "$ROOT_STATE_DIR" ] && ! root_install && [ ! -e "$STATE_DIR/identity.json" ]; then
        # Kept by an older installer's plain --uninstall, or files of someone else's after a move: asked, not taken.
        say "$ROOT_STATE_DIR is there: if it holds the device of an earlier install that ran as root, run sudo touch $ROOT_RUN_AS_NOTE, then this installer again, and it moves that device into your account."
    fi
    resolve_source
    check_system
    check_bin
    confirm_access
    confirm_migration
    load_saved_proxy
    use_proxy
    start_at_boot
    install_packages
    enable_bluez
    prepare_prefix
    note_machine
    check_trust_store_before_downloads
    install_distutils
    install_uv
    install_musegadget
    check_trust_store
    configure_bluez
    save_proxy
    migrate_root_install
    store_sdk_token || HAVE_TOKEN=""
    # The identity, made now: the service and pairing would otherwise both make it at once.
    "$VENV/bin/musegadget" info >/dev/null
    install_service
    retire_root_install
    [ -n "$HAVE_TOKEN" ] || die "$NO_TOKEN"
    pair
    summary
}

# Everything runs from main, so a truncated download never runs a partial script.
# Sourcing this file (as the tests do) only defines the functions.
if ! (return 0 2>/dev/null); then main "$@"; fi
