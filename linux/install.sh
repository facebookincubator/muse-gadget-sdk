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

# Install the Linux Device SDK (on Linux, or in your own account on macOS).
#
#   curl -fsSL <url>/install.sh | bash
#   bash install.sh [--from SOURCE] [--run-as USER] [--sdk-token TOKEN] [--yes] [--no-pair]
#                   [--proxy URL [--no-proxy HOSTS]]
#   bash install.sh --uninstall [--purge]
#
# Installs system packages (bringing ca-certificates up to date), a pinned and
# checksum-verified uv, and musegadget into /opt/musegadget;
# sets BlueZ's GATT MTU for the Android app; installs and starts the
# musegadget service; then opens Bluetooth pairing for the Muse app.
# On macOS it installs in your own account, with no sudo: see macos_main.

set -euo pipefail

UV_VERSION="0.9.9"
PREFIX="/opt/musegadget"
STATE_DIR="/var/lib/musegadget"
MUSEGADGET_CMD="sudo musegadget"
# A Mac runs it in your own account (config.MACOS_HOME), the SDK token in your login Keychain.
if [ "$(uname -s 2>/dev/null)" = Darwin ]; then
    PREFIX="$HOME/Library/Application Support/musegadget" STATE_DIR="$HOME/Library/Application Support/musegadget/state"
    MUSEGADGET_CMD=musegadget
    MACOS_AGENT="$HOME/Library/LaunchAgents/musegadget.plist"
    MACOS_LOG="$HOME/Library/Logs/musegadget.log"
    MACOS_BIN="$HOME/.local/bin/musegadget"
fi
VENV="$PREFIX/venv"
UNIT="/etc/systemd/system/musegadget.service"
MACOS_CA_BUNDLE="/etc/ssl/cert.pem"
BLUEZ_CONF="/etc/bluetooth/main.conf"
BLUEZ_DROPIN="/etc/systemd/system/bluetooth.service.d/zz-musegadget.conf"
BLUEZ_CONFD="/etc/conf.d/bluetooth"
BLUEZ_DINIT="/etc/dinit.d/bluetoothd"
BLUEZ_DINIT_SYSTEM="/usr/lib/dinit.d/bluetoothd"
RFKILL_DIR="/sys/class/rfkill"
DOAS_CONF="/etc/doas.conf"
OPENRC_UNIT="/etc/init.d/musegadget"
DINIT_UNIT="/etc/dinit.d/musegadget"
# On dinit there are no drop-ins either: the service description reads this
# env file, which the installer keeps (empty while there is no proxy).
PROXY_DINIT_ENV="/etc/musegadget/proxy.env"
PROXY_DIR="/etc/systemd/system/musegadget.service.d"
PROXY_DROPIN="$PROXY_DIR/proxy.conf"
PROXY_ENV="$PROXY_DIR/proxy.env"
# On OpenRC there are no drop-ins: the service's own conf.d file, which
# openrc-run sources before starting it, holds the proxy instead.
PROXY_CONFD="/etc/conf.d/musegadget"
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
        as_root systemctl stop musegadget.service >/dev/null 2>&1 || true
    fi
    if openrc_running && [ -e "$OPENRC_UNIT" ]; then
        as_root rc-service musegadget stop >/dev/null 2>&1 || true
    fi
    if dinit_running && [ -e "$DINIT_UNIT" ]; then
        as_root dinitctl stop musegadget >/dev/null 2>&1 || true
    fi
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
                    alone or as NAME @ URL. Nothing else: uv runs as root, so
                    it never parses a caller's path. Default: $DEFAULT_SOURCE
  --run-as USER     Account whose permissions your Muse's commands run with.
                    Default: the account running this installer.
  --sdk-token TOKEN Your mgst_ SDK token from gadgets.muse.ai. If omitted, an
                    interactive install prompts securely. Saved, readable
                    only by root, in $STATE_DIR/sdk_token.
  --yes             Don't ask for confirmation.
  --no-pair         Install without opening Bluetooth pairing.
  --proxy URL       Reach the internet through this HTTP proxy, given as
                    http://[user:password@]host:port. This installer uses it,
                    and the service keeps using it; later runs reuse it.
                    --proxy none removes it.
  --no-proxy HOSTS  With --proxy: hosts to reach directly, comma-separated,
                    as in no_proxy.
  --uninstall       Remove musegadget. Keeps the device identity and pairing
                    in $STATE_DIR unless --purge is also given.
  -h, --help        Show this help.

On macOS it installs in your own account, with no sudo, as a LaunchAgent: the
SDK token goes into your login Keychain (it asks for it), and Muse's commands
run as you. --run-as, --sdk-token and --proxy are Linux only.
Your Muse lists the device under this computer's hostname.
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

# How root commands are run when the installer is not root: sudo, or doas
# on Chimera, which does not ship sudo. Preset ELEVATE to choose; the tests
# do, and so does a caller who has both.
ELEVATE=""
pick_elevate() {
    if [ -n "$ELEVATE" ]; then return; fi
    if command -v sudo >/dev/null 2>&1; then ELEVATE=sudo;
    elif command -v doas >/dev/null 2>&1; then ELEVATE=doas;
    else ELEVATE=sudo; fi
}

# sudo drops the caller's environment, so with a proxy every root command
# gets it explicitly: the package manager, curl, uv, git and musegadget pair.
# It goes through the environment, not the command line, which other accounts
# can read (ps, sudo's log) and the URL can hold a password. doas has no
# --preserve-env, and the command line is the only other way through, so a
# proxied install under doas is refused rather than leaked.
# Run as root already, root commands still don't get the caller's temporary
# directory, which another account may own: sudo and doas drop it too, and
# apt's maintainer scripts and update-ca-certificates make files there.
as_root() {
    if [ "$(id -u)" -ne 0 ]; then
        pick_elevate
        if [ -n "${PROXY:-}" ] && [ "$ELEVATE" = doas ]; then
            die "a proxy cannot be handed to root commands through doas. Run this installer as root, or install sudo, to use --proxy here."
        fi
    fi
    if [ -z "${PROXY:-}" ]; then
        if [ "$(id -u)" -eq 0 ]; then env -u TMPDIR -u TMP -u TEMP "$@"; else "$ELEVATE" "$@"; fi
        return
    fi
    # Run as root, the installer still hands the proxy to what it runs.
    (
        keep=http_proxy,https_proxy
        export http_proxy="$PROXY" https_proxy="$PROXY"
        if [ -n "${NO_PROXY_HOSTS:-}" ]; then export no_proxy="$NO_PROXY_HOSTS"; keep+=,no_proxy; fi
        if [ "$(id -u)" -eq 0 ]; then env -u TMPDIR -u TMP -u TEMP "$@"; else sudo --preserve-env="$keep" "$@"; fi
    )
}

# Writes its input to the root-owned file $2 with mode $1, replacing any file
# there (uutils' install, Ubuntu 26.04's coreutils, can't copy /dev/stdin over
# an existing file): first into a new file beside it that only root can read,
# then renamed over it. The input may be a secret: it never reaches a command
# line or a file another account can read, and only tee reads it. A directory
# or a symbolic link there (a masked systemd unit links to /dev/null) is left
# alone and stops the installer. A subshell, so its cleanup trap never replaces
# the caller's.
write_root_file() (
    mode="$1" dest="$2" tmp=""
    trap 'if [ -n "$tmp" ]; then as_root rm -f -- "$tmp" </dev/null; fi' EXIT
    if as_root test -d "$dest" </dev/null || as_root test -L "$dest" </dev/null; then
        die "couldn't write $dest: it is a directory or a symbolic link. Move it away and rerun."
    fi
    tmp="$(as_root mktemp "${dest%/*}/.${dest##*/}.XXXXXX" </dev/null)" || die "couldn't write $dest."
    { as_root tee -- "$tmp" >/dev/null && as_root chown 0:0 "$tmp" </dev/null &&
        as_root chmod "$mode" "$tmp" </dev/null && as_root mv -f -- "$tmp" "$dest" </dev/null; } ||
        die "couldn't write $dest."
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
# and single-quoted into OpenRC's conf.d file, so refuse anything that would
# need quoting there.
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

# A later run without --proxy keeps using the saved proxy.
load_saved_proxy() {
    local saved line env_file="$PROXY_ENV"
    if openrc_running; then env_file="$PROXY_CONFD"; fi
    if dinit_running; then env_file="$PROXY_DINIT_ENV"; fi
    if [ -n "$PROXY" ] || [ "$REMOVE_PROXY" = 1 ] || ! as_root test -f "$env_file"; then
        return 0
    fi
    # The dinit env file stays, empty, while there is no proxy.
    if [ "$env_file" = "$PROXY_DINIT_ENV" ] && ! as_root test -s "$env_file"; then
        return 0
    fi
    # On OpenRC, only the installer's own conf.d file holds a saved proxy.
    if [ "$env_file" = "$PROXY_CONFD" ] && ! proxy_confd_ours; then
        return 0
    fi
    saved="$(as_root cat -- "$env_file")" || die "couldn't read the saved proxy in $env_file."
    while IFS= read -r line; do
        case "$line" in
            https_proxy=*) PROXY="${line#https_proxy=}" ;;
            no_proxy=*) NO_PROXY_HOSTS="${line#no_proxy=}" ;;
        esac
    done <<<"$saved"
    if [ "$env_file" = "$PROXY_CONFD" ]; then
        # The OpenRC file single-quotes its values for the shell that sources it.
        PROXY="${PROXY#\'}"; PROXY="${PROXY%\'}"
        NO_PROXY_HOSTS="${NO_PROXY_HOSTS#\'}"; NO_PROXY_HOSTS="${NO_PROXY_HOSTS%\'}"
        if [ -n "$NO_PROXY_HOSTS" ] && ! plain_value "$NO_PROXY_HOSTS"; then
            die "the saved no_proxy in $env_file is not valid. Rerun with --proxy URL, or --proxy none."
        fi
    fi
    valid_proxy "$PROXY" ||
        die "the saved proxy in $env_file is not valid. Rerun with --proxy URL, or --proxy none."
    say "Using the saved proxy $(proxy_shown "$PROXY")"
}

# The OpenRC proxy file is the service's conf.d file; it is the installer's
# own only while it is a plain file whose first line is the installer's header.
PROXY_CONFD_HEADER="# Written by the musegadget installer (--proxy)."
proxy_confd_ours() {
    as_root test -f "$PROXY_CONFD" && ! as_root test -L "$PROXY_CONFD" &&
        [ "$(as_root head -n 1 -- "$PROXY_CONFD" 2>/dev/null)" = "$PROXY_CONFD_HEADER" ]
}

# --proxy on OpenRC never replaces a conf.d file of the admin's own.
check_proxy_confd() {
    if [ -n "$PROXY" ] && openrc_running &&
        { as_root test -e "$PROXY_CONFD" || as_root test -L "$PROXY_CONFD"; } && ! proxy_confd_ours; then
        die "$PROXY_CONFD wasn't written by this installer, so --proxy won't replace it. Move it away and rerun."
    fi
}

remove_proxy() {
    as_root rm -f -- "$PROXY_DROPIN" "$PROXY_ENV"
    as_root rmdir -- "$PROXY_DIR" 2>/dev/null || true
    if proxy_confd_ours; then
        as_root rm -f -- "$PROXY_CONFD"
    fi
    # The dinit service description names its env file, so empty it rather
    # than remove it; a missing env file would stop the service loading.
    if dinit_running; then
        write_root_file 0600 "$PROXY_DINIT_ENV" </dev/null 2>/dev/null || true
    fi
}

# The service reads the proxy from a drop-in, so reinstalling the unit keeps
# it. The URL can hold a password, and Environment= values are readable by
# every account (systemctl show), so the drop-in points at a root-only
# EnvironmentFile instead.
save_proxy() {
    if [ "$REMOVE_PROXY" = 1 ]; then
        if as_root test -e "$PROXY_ENV" || as_root test -e "$PROXY_DROPIN" || proxy_confd_ours ||
            as_root test -s "$PROXY_DINIT_ENV"; then
            remove_proxy
            say "Removed the saved proxy; musegadget connects directly."
        fi
        return 0
    fi
    [ -n "$PROXY" ] || return 0
    if openrc_running; then
        check_proxy_confd
        # openrc-run sources the service's conf.d file before starting it,
        # and the service script exports what it finds there. The file is
        # root-only: the URL can hold a password. It is shell, so the values
        # are single-quoted: a password with & or ; must stay data.
        { printf '%s\n' "$PROXY_CONFD_HEADER"
          printf "https_proxy='%s'\n" "$PROXY"
          if [ -n "$NO_PROXY_HOSTS" ]; then printf "no_proxy='%s'\n" "$NO_PROXY_HOSTS"; fi
        } | write_root_file 0600 "$PROXY_CONFD"
        say "The service will use the proxy $(proxy_shown "$PROXY") ($PROXY_CONFD)"
        return 0
    fi
    if dinit_running; then
        # The service description reads this env file. Root-only, as the
        # systemd env file is: the URL can hold a password. The values are
        # unquoted there, which plain_value has already made safe.
        as_root install -d -o 0 -g 0 -m 0755 "$(dirname "$PROXY_DINIT_ENV")"
        { printf 'https_proxy=%s\n' "$PROXY"
          if [ -n "$NO_PROXY_HOSTS" ]; then printf 'no_proxy=%s\n' "$NO_PROXY_HOSTS"; fi
        } | write_root_file 0600 "$PROXY_DINIT_ENV"
        say "The service will use the proxy $(proxy_shown "$PROXY") ($PROXY_DINIT_ENV)"
        return 0
    fi
    as_root install -d -o 0 -g 0 -m 0755 "$PROXY_DIR"
    { printf 'https_proxy=%s\n' "$PROXY"
      if [ -n "$NO_PROXY_HOSTS" ]; then printf 'no_proxy=%s\n' "$NO_PROXY_HOSTS"; fi
    } | write_root_file 0600 "$PROXY_ENV"
    printf '# Written by the musegadget installer (--proxy).\n[Service]\nEnvironmentFile=%s\n' "$PROXY_ENV" |
        write_root_file 0644 "$PROXY_DROPIN"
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
    if ! systemd_running && ! openrc_running && ! dinit_running; then
        warn "no supported init is running; the service will be installed but not started."
    fi
    if [ -z "$(ls /sys/class/bluetooth 2>/dev/null)" ]; then
        warn "no Bluetooth adapter found. You can install, but pairing with the Muse app needs Bluetooth LE."
    fi
}

choose_account() {
    if [ -z "$RUN_AS" ]; then
        if [ "$(id -u)" -ne 0 ]; then RUN_AS="$(id -un)"; else RUN_AS="${SUDO_USER:-}"; fi
    fi
    if [ -z "$RUN_AS" ] || [ "$RUN_AS" = root ]; then
        die "choose the account your Muse's commands run as with --run-as USER (running them as root is not supported)."
    fi
    id "$RUN_AS" >/dev/null 2>&1 || die "account '$RUN_AS' does not exist."

    local admin="" doas_conf
    pick_elevate
    if [ "$ELEVATE" = doas ]; then
        # doas has no list mode; its config names who may elevate, by
        # account or by :wheel, and Chimera's stock config permits wheel.
        # The config may be readable only by root.
        doas_conf="$(as_root cat -- "$DOAS_CONF" </dev/null 2>/dev/null || true)"
        if grep -qE '^[[:space:]]*permit[[:space:]]' <<<"$doas_conf" &&
            { grep -qE '^[[:space:]]*permit[[:space:]][^#]*\b'"$RUN_AS"'\b' <<<"$doas_conf" ||
              { id -nG "$RUN_AS" | tr ' ' '\n' | grep -qx wheel &&
                grep -qE '^[[:space:]]*permit[[:space:]][^#]*:wheel\b' <<<"$doas_conf"; }; }; then
            admin=" This account has administrator (doas) rights, so your Muse will be able to do anything on this machine, including reading the device's own credentials."
        fi
    elif as_root sudo -n -l -U "$RUN_AS" 2>/dev/null | grep -qE '\(ALL( : ALL)?\) (NOPASSWD: )?ALL'; then
        admin=" This account has administrator (sudo) rights, so your Muse will be able to do anything on this machine, including reading the device's own credentials."
    fi
    say "Your Muse will be able to run any command on this machine as '$RUN_AS', with that account's permissions.$admin"
    ask "Continue?" || die "cancelled. Rerun with --run-as to choose a different account."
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
    say "Installing system packages: ${missing[*]}"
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
# apt-get install, after an apt-get update the first time in a run
# (update_ca_certificates runs its own before it, for the ca-certificates
# upgrade alone).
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
    as_root "$SYSTEM_PYTHON" -I - >/dev/null 2>&1 <<'EOF'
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
        say "Installing system packages: python3-distutils"
        apt_install python3-distutils
    fi
}

# musegadget uses the system trust store, and ca-certificates updates are how
# distros stop trusting root CAs, so bring that one package up to date.
update_ca_certificates() {
    local updated=0
    if [ "$DISTRO_FAMILY" = fedora ]; then
        as_root dnf upgrade -y -q ca-certificates >/dev/null 2>&1 && updated=1
    elif [ "$DISTRO_FAMILY" = debian ]; then
        as_root env DEBIAN_FRONTEND=noninteractive apt-get update -qq >/dev/null 2>&1 &&
            as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --only-upgrade \
                ca-certificates >/dev/null 2>&1 && updated=1
    elif [ "$DISTRO_FAMILY" = suse ]; then
        # The root CAs themselves are in ca-certificates-mozilla on SUSE.
        as_root zypper --non-interactive update ca-certificates ca-certificates-mozilla \
            >/dev/null 2>&1 && updated=1
    elif [ "$DISTRO_FAMILY" = gentoo ]; then
        as_root emerge --update --oneshot app-misc/ca-certificates >/dev/null 2>&1 && updated=1
    elif [ "$DISTRO_FAMILY" = chimera ]; then
        as_root apk update >/dev/null 2>&1 &&
            as_root apk upgrade --no-cache ca-certificates >/dev/null 2>&1 && updated=1
    else
        # Upgrading one package without the rest is a partial upgrade on Arch.
        say "ca-certificates: left to pacman -Syu, which keeps it current on Arch."
        return
    fi
    if [ "$updated" = 1 ]; then
        say "ca-certificates is up to date."
    else
        warn "couldn't update ca-certificates; continuing with the installed version."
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
    local elevate=""
    if [ "$DISTRO_FAMILY" != debian ] || ! as_root test -f "$CA_CERTIFICATES_CONF" </dev/null ||
        as_root test -L "$CA_CERTIFICATES_CONF" </dev/null; then
        return 1    # sed -i would replace a symbolic link with a file
    fi
    if [ "$(id -u)" -ne 0 ]; then pick_elevate; elevate="$ELEVATE "; fi
    compromised_conf_lines "$elevate" 2>/dev/null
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
    as_root env -u SSL_CERT_FILE -u SSL_CERT_DIR -u SSL_CERT_URI "$SYSTEM_PYTHON" -I - "$1" \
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
    out="$(as_root env -u SSL_CERT_FILE -u SSL_CERT_DIR -u SSL_CERT_URI "$SYSTEM_PYTHON" -I - \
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
# The CA bundle for downloads, copied where only root can change it.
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

# Root runs what is under $PREFIX, so no other account may be able to change
# any of it.

# True if $1 is a real directory (not a symlink), owned by root and not
# writable by group or others. Asked of Python, which the installer requires
# anyway: stat's options differ between GNU, BSD (Chimera) and macOS.
root_only_dir() {
    as_root "$SYSTEM_PYTHON" -I -c 'import os, stat, sys
st = os.lstat(sys.argv[1])
sys.exit(not (stat.S_ISDIR(st.st_mode) and st.st_uid == 0 and not st.st_mode & 0o022))' "$1" </dev/null 2>/dev/null
}

# Prints the first path under $1 that an account other than root could change.
# uv makes the venv's .lock writable by everyone on purpose; it only holds a
# lock, and nothing runs or reads it.
first_unsafe_path() {
    as_root find "$1" ! -type l ! -path "$VENV/.lock" \( ! -uid 0 -o -perm /022 \) -print -quit
}

prepare_prefix() {
    local dir
    for dir in "$(dirname "$PREFIX")" "$PREFIX" "$PREFIX/bin"; do
        if as_root test -e "$dir" || as_root test -L "$dir"; then
            root_only_dir "$dir" ||
                die "$dir must be a directory that only root can change. Fix its owner and mode, or remove $PREFIX with 'bash install.sh --uninstall', then run this installer again."
        else
            as_root install -d -o 0 -g 0 -m 0755 "$dir"
        fi
    done
    # Left by an earlier run that was stopped part way.
    as_root rm -rf -- "$PREFIX"/.uv.* "$PREFIX"/.venv.* "$PREFIX"/.ca-bundle.* "$NO_CA_DIR"
    as_root install -d -o 0 -g 0 -m 0755 "$NO_CA_DIR"
}

# Fails if anything under $PREFIX is writable by another account.
check_prefix() {
    local unsafe
    unsafe="$(first_unsafe_path "$PREFIX")"
    [ -z "$unsafe" ] || die "$unsafe can be changed by an account other than root. Run 'bash install.sh --uninstall', then this installer again."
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

sha256_of() { as_root sha256sum -- "$1" | awk '{print $1}'; }

remove_uv_tmp() { if [ -n "${UV_TMP:-}" ]; then as_root rm -rf -- "$UV_TMP"; UV_TMP=""; fi; }

# Installs the pinned uv as a new root-owned file. An existing uv is never
# run: it is copied into a directory only root can read, and the copy is kept
# only if it is exactly the pinned binary. Otherwise uv comes from its GitHub
# release, checked before it is unpacked.
install_uv() {
    local target bin="$PREFIX/bin/uv"
    target="$(uv_target)"
    uv_release "$target"
    # Not under $TMPDIR, which another account may own.
    UV_TMP="$(as_root mktemp -d "$PREFIX/.uv.XXXXXX")"
    trap remove_uv_tmp EXIT
    if as_root test -f "$bin" && ! as_root test -L "$bin"; then
        as_root cp -- "$bin" "$UV_TMP/uv" || true
    fi
    # uvx came with the old installer; nothing here uses it.
    as_root rm -rf -- "$bin" "$PREFIX/bin/uvx"
    if ! as_root test -f "$UV_TMP/uv" || [ "$(sha256_of "$UV_TMP/uv")" != "$UV_BINARY_SHA256" ]; then
        say "Installing uv $UV_VERSION"
        as_root rm -f -- "$UV_TMP/uv"
        as_root curl -q -fsSL --proto '=https' --tlsv1.2 --cacert "${CA_FILE:?the trust store is not checked}" \
            --capath "$NO_CA_DIR" -o "$UV_TMP/uv.tar.gz" \
            "https://github.com/astral-sh/uv/releases/download/$UV_VERSION/uv-$target.tar.gz" ||
            die "couldn't download uv $UV_VERSION."
        [ "$(sha256_of "$UV_TMP/uv.tar.gz")" = "$UV_ARCHIVE_SHA256" ] ||
            die "the uv $UV_VERSION download doesn't match its checksum."
        as_root tar -xzf "$UV_TMP/uv.tar.gz" -C "$UV_TMP" --no-same-owner --no-same-permissions \
            --strip-components 1 "uv-$target/uv"
        [ "$(sha256_of "$UV_TMP/uv")" = "$UV_BINARY_SHA256" ] ||
            die "uv $UV_VERSION doesn't match its checksum."
    fi
    as_root install -o 0 -g 0 -m 0755 "$UV_TMP/uv" "$bin"
    remove_uv_tmp
}

enable_bluez() {
    if dinit_running; then
        say "Enabling the BlueZ service"
        as_root dinitctl enable bluetoothd || true
        as_root dinitctl start bluetoothd || true
    elif [ "$DISTRO_FAMILY" = gentoo ] && openrc_running; then
        say "Enabling the BlueZ service"
        as_root rc-update add bluetooth default || true
        if ! rc-service bluetooth status >/dev/null 2>&1; then
            as_root rc-service bluetooth start
        fi
    elif { [ "$DISTRO_FAMILY" = arch ] || [ "$DISTRO_FAMILY" = fedora ] || [ "$DISTRO_FAMILY" = suse ] ||
           [ "$DISTRO_FAMILY" = gentoo ]; } && systemd_running; then
        say "Enabling the BlueZ service"
        as_root systemctl enable --now bluetooth.service
    fi
}

# Root's uv ignores uv.toml and pyproject.toml settings, which another account
# could have written in or above the current directory, and copies files
# rather than linking them to its cache. It, and the git it runs, use only
# CA_FILE for CA certificates, rather than uv's own root CAs or git's CA
# settings. Root's own settings that turn off verification are overridden
# where they can be (git 2.31 and later reads GIT_CONFIG_COUNT).
# Runs in /, which only root can change, with a new cache, temporary and home
# directory in UV_TMP: before Python 3.10, uv reads the interpreter's install
# paths through distutils, which also reads a setup.cfg in the current
# directory and ~/.pydistutils.cfg (git reads ~/.gitconfig), and a cache would
# keep what it read. uv imports the code it runs that interpreter with from
# there, so not under $TMPDIR either.
run_uv() (
    cd /
    as_root env -u SSL_CERT_DIR -u GIT_SSL_NO_VERIFY -u UV_INSECURE_HOST UV_NO_CONFIG=1 UV_LINK_MODE=copy \
        SSL_CERT_FILE="${CA_FILE:?the trust store is not checked}" GIT_SSL_CAINFO="$CA_FILE" \
        GIT_SSL_CAPATH="$NO_CA_DIR" GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=http.sslVerify GIT_CONFIG_VALUE_0=true \
        TMPDIR="${UV_TMP:?uv has no work directory}" UV_CACHE_DIR="$UV_TMP/cache" HOME="$UV_TMP" \
        "$PREFIX/bin/uv" "$@"
)

data_dir() {
    "$1/bin/python" -I -c 'import musegadget, os; print(os.path.join(os.path.dirname(musegadget.__file__), "data"))'
}

# uv reads --from through its requirement grammar, which trims spaces,
# expands ${VARIABLES} and normalizes paths, and root's uv runs in / with its
# own HOME (run_uv). So uv is given only what it can't misread: a URL as it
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
    if as_root test -d "$SOURCE" </dev/null; then
        text="$SOURCE" LOCAL_NAME=src
    elif as_root test -d "$text" </dev/null; then
        LOCAL_NAME=src
    elif as_root test -f "$text" </dev/null; then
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
    die "--from takes a local linux/ checkout, a wheel file, or a URL (git+https://, https://, file:///), alone or as NAME @ URL; not $(printf '%q' "$SOURCE"). uv runs as root here, so it never parses a caller's path."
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
    # A new venv each time, so nothing left in an earlier one runs as root.
    # It's built beside the old one, which keeps working if this fails.
    # The system interpreter is required: dbus and gi come from apt and are
    # built for it.
    local new
    say "Creating $VENV"
    new="$(as_root mktemp -d "$PREFIX/.venv.XXXXXX")"
    as_root chmod 0755 "$new"
    UV_TMP="$(as_root mktemp -d "$PREFIX/.uv.XXXXXX")"
    trap remove_uv_tmp EXIT
    run_uv venv --quiet --relocatable --allow-existing --python "$SYSTEM_PYTHON" \
        --system-site-packages "$new"
    say "Installing musegadget from ${LOCAL_SOURCE:-$SOURCE}"
    if [ -n "$LOCAL_SOURCE" ]; then
        # The kernel, not uv, reads the caller's path: uv gets the link.
        as_root mkdir -m 0700 "$UV_TMP/source" </dev/null
        as_root ln -s -- "$LOCAL_SOURCE" "$UV_TMP/source/$LOCAL_NAME" </dev/null
        run_uv pip install --quiet --python "$new/bin/python" --no-deps --reinstall "$UV_TMP/source/$LOCAL_NAME"
    else
        run_uv pip install --quiet --python "$new/bin/python" --no-deps --reinstall "$SOURCE"
    fi
    run_uv pip install --quiet --python "$new/bin/python" --require-hashes \
        -r "$(data_dir "$new")/requirements.lock"
    remove_uv_tmp
    as_root rm -rf -- "$VENV"
    as_root mv -T -- "$new" "$VENV"
    as_root ln -sf "$VENV/bin/musegadget" /usr/local/bin/musegadget
    DATA_DIR="$(data_dir "$VENV")"
}

# musegadget won't connect while the trust store can't be read or still has a
# compromised root CA, so stop before installing a service that can't start.
# A retired root CA only gets a warning.
check_trust_store() {
    local out problem
    # As the service runs it: as root, without this shell's SSL_CERT_* settings
    # (and, with -I, without importing from the current directory).
    # Prints the problem, then the warning, one line each (empty for none).
    out="$(as_root env -u SSL_CERT_FILE -u SSL_CERT_DIR -u SSL_CERT_URI "$VENV/bin/python" -I \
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

configure_bluez() {
    # The Muse Android app writes (MTU - 3)-byte packets and fails above 512,
    # so keep the negotiated MTU at 256, as the ESP32 firmware does.
    local result
    result="$(as_root python3 -I - "$BLUEZ_CONF" <<'EOF'
import re, shutil, sys
path = sys.argv[1]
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
if text != "":
    try:
        shutil.copy2(path, path + ".pre-musegadget")
    except FileNotFoundError:
        pass
open(path, "w").write(text)
print("changed")
EOF
)"
    if [ "$result" = changed ]; then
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
    local unit_text result
    unit_text="$(systemctl cat bluetooth.service 2>/dev/null || true)"
    result="$(as_root python3 -I - "$BLUEZ_DROPIN" "$unit_text" <<'EOF'
import os, re, sys
path, unit_text = sys.argv[1], sys.argv[2]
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
os.makedirs(os.path.dirname(path), exist_ok=True)
with open(path, "w") as f:
    f.write("# Written by the musegadget installer: never ask phones to bond.\n"
            "[Service]\nExecStart=\nExecStart=" + " ".join(args) + "\n")
print("changed")
EOF
)"
    case "$result" in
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
    local result
    result="$(as_root python3 -I - "$BLUEZ_CONFD" <<'EOF'
import re, shutil, sys
path = sys.argv[1]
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
try:
    shutil.copy2(path, path + ".pre-musegadget")
except FileNotFoundError:
    pass
open(path, "w").write("\n".join(lines) + "\n")
print("changed")
EOF
)"
    case "$result" in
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
    local result
    result="$(as_root python3 -I - "$BLUEZ_DINIT" "$BLUEZ_DINIT_SYSTEM" <<'EOF'
import os, re, shutil, sys
path, system_path = sys.argv[1], sys.argv[2]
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
)"
    case "$result" in
        changed)
            say "Turned off BlueZ's battery plugin so phones are never asked to bond ($BLUEZ_DINIT)"
            dinit_reload bluetoothd || die "couldn't reload the bluetoothd service in dinit."
            as_root dinitctl restart bluetoothd
            ;;
        skipped) say "Left BlueZ plugins as they are: could not rewrite bluetoothd's command line safely." ;;
    esac
}

save_sdk_token() {
    if [ -z "$SDK_TOKEN" ]; then
        if ! as_root test -s "$STATE_DIR/sdk_token"; then
            say "No SDK token yet. Get one at gadgets.muse.ai and rerun with --sdk-token; gadgets without one will stop pairing."
        fi
        return 0
    fi
    say "Saving your SDK token"
    as_root install -d -m 0700 "$STATE_DIR"
    printf '%s\n' "$SDK_TOKEN" | write_root_file 0600 "$STATE_DIR/sdk_token"
}

# Three tries, as on a Mac (macos_sdk_token): the Muse app pairs no gadget without a token.
prompt_sdk_token() {
    local keep=""
    if [ -n "$SDK_TOKEN" ] || [ "$NO_PAIR" = 1 ] || [ "$ASSUME_YES" = 1 ]; then
        return 0
    fi
    [ -r /dev/tty ] || return 0
    if as_root test -s "$STATE_DIR/sdk_token"; then keep=1; fi
    for _ in 1 2 3; do
        printf 'Muse SDK token (mgst_...; input hidden%s): ' "${keep:+, Enter to keep}" >/dev/tty
        IFS= read -r -s SDK_TOKEN </dev/tty || SDK_TOKEN=""
        printf '\n' >/dev/tty
        if [[ "$SDK_TOKEN" =~ ^mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]$ ]] || { [ -z "$SDK_TOKEN" ] && [ -n "$keep" ]; }; then
            return 0
        fi
        warn "the SDK token is not valid; copy it again from gadgets.muse.ai."
    done
    die "no SDK token, so no pairing: get one at gadgets.muse.ai, then run this installer again."
}

install_service() {
    local text
    say "Installing the musegadget service"
    if dinit_running; then
        # Rendered first: a template that can't be read never replaces the installed description.
        text="$(sed "s/@RUN_AS@/$RUN_AS/" "$DATA_DIR/musegadget.dinit")" || die "couldn't read the dinit service template."
        printf '%s\n' "$text" | write_root_file 0644 "$DINIT_UNIT"
        # The description names this env file; it must exist (possibly
        # empty) before the service can load, with the proxy save_proxy
        # wrote, if any.
        if ! as_root test -e "$PROXY_DINIT_ENV"; then
            as_root install -d -o 0 -g 0 -m 0755 "$(dirname "$PROXY_DINIT_ENV")"
            write_root_file 0600 "$PROXY_DINIT_ENV" </dev/null
        fi
        dinit_reload musegadget || die "couldn't reload the musegadget service in dinit."
        as_root dinitctl enable musegadget || true
        as_root dinitctl restart musegadget || as_root dinitctl start musegadget
        return
    fi
    if openrc_running; then
        # Rendered first: a template that can't be read never replaces the installed script.
        text="$(sed "s/@RUN_AS@/$RUN_AS/" "$DATA_DIR/musegadget.openrc")" || die "couldn't read the OpenRC script template."
        printf '%s\n' "$text" | write_root_file 0755 "$OPENRC_UNIT"
        as_root rc-update add musegadget default || true
        as_root rc-service musegadget restart || as_root rc-service musegadget start
        return
    fi
    text="$(sed "s/@RUN_AS@/$RUN_AS/" "$DATA_DIR/musegadget.service")" || die "couldn't read the service template."
    printf '%s\n' "$text" | write_root_file 0644 "$UNIT"
    if systemd_running; then
        as_root systemctl daemon-reload
        as_root systemctl enable --now musegadget.service >/dev/null 2>&1
        as_root systemctl restart musegadget.service
    fi
}

# A desktop image can start with Bluetooth soft-blocked (rfkill), and BlueZ
# can't turn it on through that. Just before pairing, when no Bluetooth
# controller (an hciN switch) is on, the installer lifts that soft block,
# saying so. A hard block is a switch: it leaves that alone, and musegadget
# pair reports it.
unblock_bluetooth() {
    local entry blocked=()
    for entry in "$RFKILL_DIR"/*; do
        [ "$(cat "$entry/type" 2>/dev/null)" = bluetooth ] || continue
        case "$(cat "$entry/soft" 2>/dev/null)$(cat "$entry/hard" 2>/dev/null)" in
            00) case "$(cat "$entry/name" 2>/dev/null)" in hci[0-9]*) return ;; esac ;;   # a controller is on
            10) blocked+=("$entry") ;;
        esac
    done
    if [ "${#blocked[@]}" -eq 0 ]; then return; fi
    for entry in "${blocked[@]}"; do
        say "Turning Bluetooth on to pair: ${entry##*/} was soft-blocked (rfkill)"
        printf '0\n' | as_root tee -- "$entry/soft" >/dev/null || warn "couldn't unblock Bluetooth."
    done
}

pair() {
    local force='' checked=0
    if as_root test -s "$STATE_DIR/pairing.json"; then
        # One the service won't use (config.pairing_problem(), such as one
        # from before pairings named their node id) is paired again: 3. Any
        # other failure (a check that can't run or that fails) leaves it to
        # the service.
        as_root "$VENV/bin/python" -I -c 'import json, sys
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
            say "Already paired; the service will reconnect to your Muse."
            return
        fi
        if [ "$checked" != 3 ]; then
            warn "couldn't check the saved pairing; '$MUSEGADGET_CMD info' shows whether it's used."
            return
        fi
        say "The saved pairing can't be used; pair again."
        force=1
    fi
    if [ "$NO_PAIR" = 1 ]; then
        say "Skipping pairing. Run '$MUSEGADGET_CMD pair${force:+ --force}' when you're ready."
        return
    fi
    unblock_bluetooth
    cat <<EOF

Pair with your Muse:
  1. In the Muse app, turn on Allow community devices (Settings > Devices > Developer mode).
  2. Add a device and choose the device named below.
  3. When asked for Wi-Fi, pick the network shown; no password is needed.

EOF
    if [ "${DISTRO_FAMILY:-}" = macos ]; then echo "If macOS asks, allow Muse Gadget to use Bluetooth."; fi
    as_root "$VENV/bin/musegadget" pair ${force:+--force} \
        || warn "not paired. Run '$MUSEGADGET_CMD pair${force:+ --force}' to try again."
}

summary() {
    echo
    as_root "$VENV/bin/musegadget" info
    if dinit_running; then
        cat <<EOF

Service:   doas dinitctl status musegadget
Logs:      doas tail -f /var/log/musegadget.log
Remove:    bash install.sh --uninstall
EOF
        return
    fi
    if openrc_running; then
        cat <<EOF

Service:   sudo rc-service musegadget status
Logs:      sudo tail -f /var/log/musegadget.log
Remove:    bash install.sh --uninstall
EOF
        return
    fi
    cat <<EOF

Service:   sudo systemctl status musegadget
Logs:      sudo journalctl -u musegadget -f
Remove:    bash install.sh --uninstall
EOF
}

# --- Uninstall ---------------------------------------------------------------

uninstall() {
    say "Removing musegadget"
    if systemd_running && [ -f "$UNIT" ]; then
        as_root systemctl disable --now musegadget.service >/dev/null 2>&1 || true
    fi
    if openrc_running && [ -f "$OPENRC_UNIT" ]; then
        as_root rc-service musegadget stop >/dev/null 2>&1 || true
        as_root rc-update delete musegadget default >/dev/null 2>&1 || true
    fi
    if dinit_running && [ -f "$DINIT_UNIT" ]; then
        as_root dinitctl stop musegadget >/dev/null 2>&1 || true
        as_root dinitctl disable musegadget >/dev/null 2>&1 || true
    fi
    as_root rm -f "$UNIT" "$OPENRC_UNIT" "$DINIT_UNIT" /usr/local/bin/musegadget
    remove_proxy
    as_root rm -f "$PROXY_DINIT_ENV"
    if systemd_running; then as_root systemctl daemon-reload; fi
    as_root rm -rf "$PREFIX"
    if [ "$PURGE" = 1 ]; then
        as_root rm -rf "$STATE_DIR"
        say "Removed the device identity and pairing too. Remove the device in the Muse app as well."
    else
        say "Kept the device identity and pairing in $STATE_DIR (use --purge to remove them)."
    fi
    if [ -f "$BLUEZ_DROPIN" ]; then
        as_root rm -f "$BLUEZ_DROPIN"
        if systemd_running; then
            as_root systemctl daemon-reload
            as_root systemctl restart bluetooth
        fi
        say "Turned BlueZ's battery plugin back on."
    fi
    if [ -f "$BLUEZ_CONF.pre-musegadget" ]; then
        say "BlueZ settings were left as they are; the original is at $BLUEZ_CONF.pre-musegadget."
    fi
    if [ -f "$BLUEZ_CONFD.pre-musegadget" ]; then
        say "BLUETOOTH_OPTS in $BLUEZ_CONFD was left as it is; the original is at $BLUEZ_CONFD.pre-musegadget."
    fi
    if [ -f "$BLUEZ_DINIT" ] && grep -q '^# Written by the musegadget installer' "$BLUEZ_DINIT"; then
        as_root rm -f "$BLUEZ_DINIT"
        if [ -f "$BLUEZ_DINIT.pre-musegadget" ]; then
            as_root mv "$BLUEZ_DINIT.pre-musegadget" "$BLUEZ_DINIT"
        fi
        if dinit_running; then
            { dinit_reload bluetoothd && as_root dinitctl restart bluetoothd; } >/dev/null 2>&1 || true
        fi
        say "Turned BlueZ's battery plugin back on."
    fi
}

# --- macOS -------------------------------------------------------------------

# A Mac runs musegadget in your own account, with no sudo: a LaunchAgent runs
# it from $PREFIX while you're logged in, its state is in $STATE_DIR, its SDK
# token in your login Keychain (config.save_sdk_token()), and Muse's commands
# run as you. The Xcode Command Line Tools bring SYSTEM_PYTHON, git and the
# compiler for the Bluetooth helper; pip, under the same trust store check and
# CA bundle as uv, takes uv's place.
# Whether $MACOS_BIN is the SDK's own link.
sdk_link() { [ "$(readlink "$MACOS_BIN" 2>/dev/null)" = "$VENV/bin/musegadget" ]; }

macos_main() {
    local new old attempt agent run_dir token
    agent="gui/$(id -u)/musegadget"
    [ "$(id -u)" -ne 0 ] || die "on a Mac, run this installer as yourself, without sudo."
    if [ -n "$PROXY" ] || [ "$REMOVE_PROXY" = 1 ]; then die "--proxy isn't supported on macOS."; fi
    [ -z "$RUN_AS" ] || die "on a Mac, Muse's commands run as you: --run-as isn't supported."
    [ -z "$SDK_TOKEN" ] || die "on a Mac, the installer asks for the SDK token and keeps it in your login Keychain: don't pass --sdk-token."
    # Everything here runs as you, without this shell's MUSEGADGET_* settings (as sudo drops them on Linux): the
    # agent doesn't have them.
    as_root() {
        local name unset=()
        for name in $(compgen -e); do
            if [[ $name == MUSEGADGET_* ]]; then unset+=(-u "$name"); fi
        done
        env ${unset[@]+"${unset[@]}"} "$@"
    }
    if [ "$UNINSTALL" = 1 ]; then
        say "Removing musegadget"
        launchctl bootout "$agent" 2>/dev/null || true
        rm -f -- "$MACOS_AGENT" "$MACOS_LOG"
        run_dir="$(getconf DARWIN_USER_TEMP_DIR 2>/dev/null || true)"   # config.DEFAULT_SOCKET's
        if [ -n "$run_dir" ]; then rm -rf -- "${run_dir%/}/musegadget"; fi
        if sdk_link; then rm -f -- "$MACOS_BIN"; fi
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
    say "Your Muse will be able to run any command on this Mac as you, with your permissions, including reading the device's own credentials."
    ask "Continue?" || die "cancelled."
    if [ -e "$MACOS_BIN" ] || [ -L "$MACOS_BIN" ]; then
        sdk_link || die "$MACOS_BIN is another program's; move it away, then run this installer again."
    fi
    mkdir -p -- "$PREFIX"
    rm -rf -- "$PREFIX"/.uv.* "$NO_CA_DIR"
    mkdir -- "$NO_CA_DIR"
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
    mkdir -p -- "${MACOS_BIN%/*}"
    ln -sfn "$VENV/bin/musegadget" "$MACOS_BIN"
    token=1
    macos_sdk_token || token=""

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
    as_root "$VENV/bin/musegadget" info >/dev/null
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
    # The Muse app pairs no gadget without one.
    [ -n "$token" ] || [ "$NO_PAIR" = 1 ] ||
        die "no SDK token, so no pairing: get one at gadgets.muse.ai, then run this installer again."
    pair
    echo
    as_root "$VENV/bin/musegadget" info
    cat <<EOF

Service:   launchctl print $agent
Logs:      tail -f ~/Library/Logs/musegadget.log
Command:   $MACOS_BIN (add ~/.local/bin to your PATH to type just musegadget)
Remove:    bash install.sh --uninstall
EOF
}

# The SDK token, into your login Keychain: typed at a hidden prompt, it goes
# there through config.save_sdk_token(), never on a command line or in a file.
# Fails when there is still none there.
macos_sdk_token() {
    local keep="" hint=""
    if as_root "$VENV/bin/python" -I -c 'from musegadget import config; exit(not config.sdk_token())' 2>/dev/null; then
        keep=1 hint=", Enter to keep"
    fi
    if [ "$ASSUME_YES" = 1 ] || ! { : </dev/tty; } 2>/dev/null; then
        [ -n "$keep" ]
        return
    fi
    as_root "$VENV/bin/python" -I -c 'import getpass, sys
from musegadget import config
for _ in range(3):
    token = getpass.getpass("Muse SDK token (mgst_...; input hidden%s): " % sys.argv[1]).strip()
    try:
        if token or not sys.argv[2]:
            config.save_sdk_token(token)
        sys.exit(0)
    except (OSError, ValueError) as exc:
        print(f"warning: {exc}.", file=sys.stderr)
sys.exit(1)' "$hint" "$keep"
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
    SOURCE="$DEFAULT_SOURCE" RUN_AS="" SDK_TOKEN="" ASSUME_YES=0 NO_PAIR=0 UNINSTALL=0 PURGE=0 UV_TMP=""
    PROXY="" NO_PROXY_HOSTS="" REMOVE_PROXY=0
    # Nothing the installer creates should be writable by group or others.
    umask 022
    while [ $# -gt 0 ]; do
        case "$1" in
            --from) SOURCE="${2:?--from needs a value}"; shift 2 ;;
            --run-as) RUN_AS="${2:?--run-as needs a value}"; shift 2 ;;
            --sdk-token) SDK_TOKEN="${2:?--sdk-token needs a value}"; shift 2 ;;
            --yes|-y) ASSUME_YES=1; shift ;;
            --no-pair) NO_PAIR=1; shift ;;
            --uninstall) UNINSTALL=1; shift ;;
            --purge) PURGE=1; shift ;;
            --proxy) PROXY="${2:?--proxy needs a value}"; shift 2 ;;
            --no-proxy) NO_PROXY_HOSTS="${2:?--no-proxy needs a value}"; shift 2 ;;
            -h|--help) usage; exit 0 ;;
            *) usage >&2; die "unknown option: $1" ;;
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
    if [ "$(uname -s)" = Darwin ]; then macos_main; return; fi
    if [ "$(id -u)" -ne 0 ]; then
        pick_elevate
        if ! command -v sudo >/dev/null && ! command -v doas >/dev/null; then
            die "run this as root, or install sudo or doas."
        fi
        as_root true || die "this installer needs $ELEVATE."
    fi
    if [ "$UNINSTALL" = 1 ]; then uninstall; return; fi
    resolve_source
    load_saved_proxy
    check_proxy_confd

    check_system
    prompt_sdk_token
    if [ -n "$SDK_TOKEN" ] && ! [[ "$SDK_TOKEN" =~ ^mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]$ ]]; then
        die "that SDK token is not valid; copy it again from gadgets.muse.ai."
    fi
    choose_account
    install_packages
    update_ca_certificates
    enable_bluez
    prepare_prefix
    check_trust_store_before_downloads
    install_distutils
    install_uv
    install_musegadget
    check_prefix
    check_trust_store
    configure_bluez
    save_sdk_token
    save_proxy
    install_service
    pair
    summary
}

# Everything runs from main, so a truncated download never runs a partial script.
# Sourcing this file (as the tests do) only defines the functions.
if ! (return 0 2>/dev/null); then main "$@"; fi
