# shellcheck shell=bash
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

# ESP-IDF's environment for the build helpers (tools/board.sh, tools/muse/board.sh), sourced, never run.
#
# idf_env_activate [EXPORT_SH]: puts idf.py and its tools on PATH, without `. export.sh`. ESP-IDF v6's export.sh evals
# the script tools/activate.py writes, and that script ends with bash completion set-up, which runs idf.py itself
# (`_IDF.PY_COMPLETE=bash_source idf.py`); in a non-interactive shell that idf.py can start another, and another (a
# chain of thousands on a shared build host). Here only the script's `export NAME="value"` lines are taken: the same
# variables, and no completion, no deactivation, no other command. activate.py writes the script under
# $TMPDIR/esp_idf_activate_<user>, a name any account on the host can create first and then swap the script in: here it
# writes it in a new private directory instead, and activation stops unless every `export` line is one plain
# assignment (a double-quoted value with no quote, backslash or backquote, expanding nothing but $NAME or ${NAME}), so
# no line can run a command. EXPORT_SH (IDF_EXPORT) picks the tree; else idf.py
# already on PATH is kept; else the first of IDF_PATH, ~/.espressif/esp-idf-v6.0.3, ~/esp/esp-idf-v6.0.3,
# ~/esp/esp-idf-v6, ~/esp/esp-idf and PlatformIO's ~/.platformio/packages/framework-espidf with an export.sh.
#
# idf_env_guard DIR: before starting idf.py for the project in DIR, stops (exit 3) when this user already runs more
# than IDF_ENV_MAX_IDF (4) idf.py processes there (a pile-up, or a build of the same tree still running), and when a
# helper started this shell from inside another helper's idf.py (IDF_ENV_HELPER set: a nested build).
#
# Locale: idf.py needs a UTF-8 locale and, when it finds none, sets LC_CTYPE=C.utf8 and starts itself again; where
# that locale isn't usable by ESP-IDF's Python (some virtual environments), it does so forever: one build can become
# thousands of idf.py processes. idf_env_activate sets LC_ALL=en_US.UTF-8 (IDF_ENV_LOCALE: another) for everything
# after it.

idf_env_activate() {
  local want="${1:-}" d="" c="" script="" out="" tmp="" exports=""
  export LC_ALL="${IDF_ENV_LOCALE:-en_US.UTF-8}"   # (idf.py's locale re-spawn: see above)
  if [ -z "$want" ] && command -v idf.py >/dev/null 2>&1; then
    return 0
  fi
  if [ -n "$want" ]; then
    d="$(dirname "$want")"
  else
    for c in "${IDF_PATH:-}" "$HOME/.espressif/esp-idf-v6.0.3" "$HOME/esp/esp-idf-v6.0.3" "$HOME/esp/esp-idf-v6" \
             "$HOME/esp/esp-idf" "$HOME/.platformio/packages/framework-espidf"; do
      if [ -n "$c" ] && [ -f "$c/export.sh" ]; then d="$c"; break; fi
    done
  fi
  if [ -z "$d" ] || [ ! -f "$d/tools/activate.py" ] || [ ! -f "$d/tools/detect_python.sh" ]; then
    return 1
  fi
  # detect_python.sh sets ESP_PYTHON (the interpreter export.sh runs activate.py with)
  # shellcheck disable=SC1091
  . "$d/tools/detect_python.sh" >/dev/null 2>&1 || return 1
  # the script goes in a directory only this user can enter (mktemp -d: 0700, a new name), not the shared one
  tmp="$(mktemp -d "${TMPDIR:-/tmp}/idf_env.XXXXXX")" || return 1
  tmp="$(cd "$tmp" && pwd -P)" || return 1
  out="$(TMPDIR="$tmp" IDF_PATH="$d" "${ESP_PYTHON:-python3}" "$d/tools/activate.py" --export --shell bash 2>/dev/null)" ||
    { rm -rf "$tmp"; return 1; }
  # its output is one line, ". <script>", a file in that directory
  script="${out##*. }"
  script="${script%%[[:space:]]*}"
  case "$script" in "$tmp"/*) [ -f "$script" ] && exports="$(grep -E '^export ' "$script")" ;; esac
  rm -rf "$tmp"
  # only the exports, each one plain assignment `export NAME="value"` (activate.py quotes every value; $PATH is
  # expanded as export.sh would), else none of them
  [ -n "$exports" ] || return 1
  # (no pipe: under pipefail an early grep exit would fail the writer, and the check would pass)
  if grep -qvE '^export [A-Za-z_][A-Za-z0-9_]*="([^"\\`$]|\$[A-Za-z_][A-Za-z0-9_]*|\$\{[A-Za-z_][A-Za-z0-9_]*\})*"$' \
       <<<"$exports"; then
    return 1
  fi
  eval "$exports"
  command -v idf.py >/dev/null 2>&1
}

idf_env_guard() {
  local dir max="${IDF_ENV_MAX_IDF:-4}" n=0 p c
  dir="$(cd "$1" 2>/dev/null && pwd -P)" || dir="$1"   # /proc/PID/cwd names the directory without links
  if [ -n "${IDF_ENV_HELPER:-}" ]; then
    echo "error: a build helper started inside another build (IDF_ENV_HELPER=$IDF_ENV_HELPER): stopped" >&2
    exit 3
  fi
  if [ -d /proc/self ]; then
    for p in $(pgrep -u "$(id -u)" -f '[t]ools/idf\.py' 2>/dev/null); do
      c="$(readlink "/proc/$p/cwd" 2>/dev/null)" || continue
      [ "$c" = "$dir" ] && n=$((n + 1))
    done
  else
    n="$(pgrep -u "$(id -u)" -f '[t]ools/idf\.py' 2>/dev/null | wc -l | tr -d ' ')"
  fi
  if [ "$n" -gt "$max" ]; then
    echo "error: $n idf.py processes of yours already run for $dir (more than $max): a pile-up or a build" \
         "still running; stopped (stop those first)" >&2
    exit 3
  fi
  export IDF_ENV_HELPER="$$"
}
