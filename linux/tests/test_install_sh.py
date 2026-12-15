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

"""install.sh never runs a uv, or anything else under /opt/musegadget, that
another account could have changed.

Each test runs install.sh's functions as root in a private mount namespace,
with tmpfs over /opt and /mnt (where any uid may leave a mark) and uid 1001
as the other account: as real root when
the tests run as root, otherwise in a `podman unshare` user namespace. The
uv archive is a fake served by a fake curl, so no network is needed.
"""

from __future__ import annotations

import base64
import datetime
import hashlib
import io
import os
import plistlib
import pty
import pwd
import re
import select
import shlex
import shutil
import signal
import subprocess
import sys
import tarfile
import zipfile
import time
from pathlib import Path

import pytest
from cryptography import x509
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.serialization import Encoding
from cryptography.x509.oid import NameOID

from musegadget import tls

INSTALL_SH = Path(__file__).resolve().parents[1] / "install.sh"
TARGET = "x86_64-unknown-linux-gnu"
OTHER_UID = 1001


def _namespace_command():
    if not sys.platform.startswith("linux") or not all(map(os.path.isdir, ("/opt", "/mnt"))):
        return None
    if shutil.which("unshare") is None or shutil.which("setpriv") is None:
        return None
    if os.geteuid() == 0:
        command = ["unshare", "-m", "--propagation", "private"]
    elif shutil.which("podman"):
        command = ["podman", "unshare", "unshare", "-m", "--propagation", "private"]
    else:
        return None
    probe = (
        "mount -t tmpfs -o mode=0755 tmpfs /opt && "
        f"setpriv --reuid={OTHER_UID} --regid={OTHER_UID} --clear-groups true"
    )
    try:
        result = subprocess.run(command + ["bash", "-c", probe], capture_output=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None
    return command if result.returncode == 0 else None


NAMESPACE = _namespace_command()
needs_namespace = pytest.mark.skipif(
    NAMESPACE is None,
    reason="needs Linux, and root or podman for a mount namespace with another uid",
)


def _uv_archive(binary: bytes) -> bytes:
    """A uv release archive as the real ones are packed: owned by uid 1001."""
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w:gz") as tar:
        for name, data in (("uv", binary), ("uvx", b"#!/bin/sh\nexit 0\n")):
            info = tarfile.TarInfo(f"uv-{TARGET}/{name}")
            info.size, info.mode, info.uid, info.gid = len(data), 0o755, OTHER_UID, OTHER_UID
            tar.addfile(info, io.BytesIO(data))
    return out.getvalue()


@pytest.fixture
def env(tmp_path):
    work = tmp_path
    (work / "bin").mkdir()
    (work / "tmp").mkdir()
    marks = Path("/mnt/marks")   # inside the namespace; any uid may write

    good_uv = (
        "#!/bin/sh\n"
        f'echo "$(id -u) $*" >> {marks}/good-uv\n'
        'echo "uv 0.9.9"\n'
    ).encode()
    good = work / "good.tar.gz"
    good.write_bytes(_uv_archive(good_uv))
    (work / "good-uv").write_bytes(good_uv)
    bad = work / "bad.tar.gz"
    bad.write_bytes(_uv_archive(good_uv + b"# changed\n"))

    curl = work / "bin" / "curl"
    curl.write_text(
        "#!/bin/sh\n"
        'out=""; url=""; cacert=""; capath=""\n'
        'while [ $# -gt 0 ]; do\n'
        '    case "$1" in\n'
        '        -o|--proto|--cacert|--capath)\n'
        '            [ "$1" = -o ] && out="$2"; [ "$1" = --cacert ] && cacert="$2"\n'
        '            [ "$1" = --capath ] && capath="$2"; shift 2 ;;\n'
        '        -*) shift ;;\n'
        '        *) url="$1"; shift ;;\n'
        '    esac\n'
        'done\n'
        f'echo "$url" >> {work}/curl-calls\n'
        f'echo "$out" >> {work}/curl-outs\n'
        f'echo "$cacert $capath" >> {work}/curl-cas\n'
        'cp "$FAKE_ARCHIVE" "$out"\n'
    )
    curl.chmod(0o755)
    return {
        "work": work,
        "marks": marks,
        "good": good,
        "bad": bad,
        "good_uv": work / "good-uv",
        "archive_sha": hashlib.sha256(good.read_bytes()).hexdigest(),
        "binary_sha": hashlib.sha256(good_uv).hexdigest(),
    }


def run(env, scenario, *, archive="good"):
    """Runs `scenario` after sourcing install.sh, as root with an empty /opt."""
    work = env["work"]
    script = f"""
set -u
mount -t tmpfs -o mode=0755 tmpfs /opt
mount -t tmpfs -o mode=1777 tmpfs /mnt
install -d -m 1777 /mnt/marks
(
export PATH="{work}/bin:$PATH" TMPDIR="{work}/tmp" FAKE_ARCHIVE="{env[archive]}"
source "{INSTALL_SH}"
ARCH=amd64 UV_TMP="" CA_FILE=/checked/ca-bundle.crt
uv_release() {{ UV_ARCHIVE_SHA256={env["archive_sha"]}; UV_BINARY_SHA256={env["binary_sha"]}; }}
as_other() {{ setpriv --reuid={OTHER_UID} --regid={OTHER_UID} --clear-groups "$@"; }}
openrc_running() {{ false; }}  # never the host's own OpenRC services
dinit_running() {{ false; }}  # nor its dinit services
show() {{ stat -c '%n uid=%u mode=%a ino=%i type=%F' "$@"; }}
# A helper planted by the other account: it answers --version like uv, and
# records any other run.
probe() {{
    printf '#!/bin/sh\\necho "$(id -u) $*" >> {env["marks"]}/probe\\n'
    printf '[ "$1" = --version ] && echo "uv 0.9.9" && exit 0\\nexit 1\\n'
}}
{scenario}
)
status=$?
for f in /mnt/marks/*; do [ -e "$f" ] && sed "s|^|ran:${{f##*/}}: |" "$f"; done
exit $status
"""
    result = subprocess.run(
        NAMESPACE + ["bash", "-c", script], capture_output=True, text=True, timeout=120
    )
    return result


def stat_of(output, path):
    for line in output.splitlines():
        if line.startswith(path + " uid="):
            head, kind = line.split(" type=", 1)
            fields = dict(field.split("=", 1) for field in head.split()[1:])
            fields["type"] = kind
            return fields
    raise AssertionError(f"no stat for {path} in:\n{output}")


def ran(result, name):
    prefix = f"ran:{name}: "
    return [line[len(prefix):] for line in result.stdout.splitlines() if line.startswith(prefix)]


def curl_calls(env):
    path = env["work"] / "curl-calls"
    return path.read_text().splitlines() if path.exists() else []


def assert_installed_uv(env, result):
    assert result.returncode == 0, result.stdout + result.stderr
    uv = stat_of(result.stdout, "/opt/musegadget/bin/uv")
    assert uv["uid"] == "0" and uv["mode"] == "755" and uv["type"] == "regular file"
    assert "sha=" + env["binary_sha"] in result.stdout
    assert "uvx gone" in result.stdout
    return uv


AFTER = """
show /opt/musegadget/bin/uv
echo "sha=$(sha256sum /opt/musegadget/bin/uv | cut -d' ' -f1)"
[ -e /opt/musegadget/bin/uvx ] || echo "uvx gone"
"""


@needs_namespace
def test_fresh_install_is_root_owned_and_never_run(env):
    result = run(env, "prepare_prefix\ninstall_uv\nshow /opt/musegadget /opt/musegadget/bin /opt/musegadget/no-ca-dir\n"
                 "echo \"no-ca-dir entries: $(ls -A /opt/musegadget/no-ca-dir | wc -l)\"\n" + AFTER)
    assert_installed_uv(env, result)
    for path in ("/opt/musegadget", "/opt/musegadget/bin", "/opt/musegadget/no-ca-dir"):
        made = stat_of(result.stdout, path)
        assert made["uid"] == "0" and made["mode"] == "755" and made["type"] == "directory"
    calls = curl_calls(env)
    assert len(calls) == 1 and calls[0].startswith("https://github.com/astral-sh/uv/releases/download/")
    assert calls[0].endswith(f"/uv-{TARGET}.tar.gz")
    # It uses only the bundle check_trust_store_before_downloads checked: no CA directory.
    assert (env["work"] / "curl-cas").read_text().split() == ["/checked/ca-bundle.crt", "/opt/musegadget/no-ca-dir"]
    assert re.search(r"no-ca-dir entries: *0\n", result.stdout)
    assert ran(result, "good-uv") == []


@needs_namespace
def test_planted_helper_is_never_run_and_is_replaced(env):
    """uid 1001 owns uv and swaps in a helper that answers --version."""
    result = run(env, f"""
prepare_prefix
install -o {OTHER_UID} -g {OTHER_UID} -m 0755 /dev/null /opt/musegadget/bin/uv
install -o {OTHER_UID} -g {OTHER_UID} -m 0755 /dev/null /opt/musegadget/bin/uvx
probe | as_other sh -c 'cat > /opt/musegadget/bin/uv'
prepare_prefix
install_uv
{AFTER}""")
    assert_installed_uv(env, result)
    assert ran(result, "probe") == []
    assert len(curl_calls(env)) == 1


@needs_namespace
@pytest.mark.parametrize("mode", ["0755", "0644"])
def test_wrong_bytes_are_never_run(env, mode):
    """A root-owned uv with other bytes, executable or not, is replaced unrun."""
    result = run(env, f"""
prepare_prefix
probe > /opt/musegadget/bin/uv
chmod {mode} /opt/musegadget/bin/uv
install_uv
{AFTER}""")
    assert_installed_uv(env, result)
    assert ran(result, "probe") == []
    assert len(curl_calls(env)) == 1


@needs_namespace
def test_pinned_uv_is_reused_as_a_new_file(env):
    """The right bytes, even owned by uid 1001, are copied to a new root-owned
    inode without a download, so the old inode stops mattering."""
    result = run(env, f"""
prepare_prefix
install -o {OTHER_UID} -g {OTHER_UID} -m 0755 {env["good_uv"]} /opt/musegadget/bin/uv
show /opt/musegadget/bin/uv | sed 's/^/before /'
install_uv
{AFTER}""")
    uv = assert_installed_uv(env, result)
    before = stat_of(result.stdout.replace("before ", ""), "/opt/musegadget/bin/uv")
    assert before["uid"] == str(OTHER_UID) and before["ino"] != uv["ino"]
    assert curl_calls(env) == []
    assert ran(result, "good-uv") == []


@needs_namespace
def test_open_descriptor_on_the_old_file_cannot_change_the_new_one(env):
    result = run(env, f"""
prepare_prefix
install -o {OTHER_UID} -g {OTHER_UID} -m 0755 {env["good_uv"]} /opt/musegadget/bin/uv
mkfifo -m 0666 /mnt/go
as_other sh -c 'exec 3>>/opt/musegadget/bin/uv; read x < /mnt/go; echo changed >&3' &
holder=$!
sleep 0.5
install_uv
echo go > /mnt/go
wait $holder
{AFTER}""")
    assert_installed_uv(env, result)


@needs_namespace
def test_symlinked_uv_is_not_followed(env):
    result = run(env, f"""
prepare_prefix
probe > {env["work"]}/tmp/target
chmod 0755 {env["work"]}/tmp/target
ln -s {env["work"]}/tmp/target /opt/musegadget/bin/uv
install_uv
{AFTER}""")
    assert_installed_uv(env, result)
    assert ran(result, "probe") == []
    assert (env["work"] / "tmp" / "target").read_text().startswith("#!/bin/sh")


@needs_namespace
def test_bad_download_stops_before_running_anything(env):
    result = run(env, f"""
prepare_prefix
install -o {OTHER_UID} -g {OTHER_UID} -m 0755 /dev/null /opt/musegadget/bin/uv
probe | as_other sh -c 'cat > /opt/musegadget/bin/uv'
install_uv
echo "not reached"
""", archive="bad")
    assert result.returncode != 0
    assert "doesn't match its checksum" in result.stderr
    assert "not reached" not in result.stdout
    assert ran(result, "probe") == []


@needs_namespace
def test_untrusted_uv_is_removed_even_when_the_download_fails(env):
    result = run(env, f"""
prepare_prefix
install -o {OTHER_UID} -g {OTHER_UID} -m 0755 /dev/null /opt/musegadget/bin/uv
( install_uv ) || true
[ -e /opt/musegadget/bin/uv ] && echo "uv still there" || echo "uv removed"
""", archive="bad")
    assert "uv removed" in result.stdout, result.stdout + result.stderr


@needs_namespace
@pytest.mark.parametrize(
    "setup",
    [
        f"install -d -o {OTHER_UID} -m 0755 /opt/musegadget",
        "install -d -m 0755 /opt/musegadget && install -d -m 0777 /opt/musegadget/bin",
        "install -d -m 0775 /opt/musegadget",
        f"install -d -o {OTHER_UID} -m 0755 /opt/elsewhere && ln -s /opt/elsewhere /opt/musegadget",
        "chmod 0777 /opt",
    ],
    ids=["prefix-owner", "bin-writable", "prefix-group-writable", "prefix-symlink", "parent-writable"],
)
def test_unsafe_directories_are_refused(env, setup):
    result = run(env, f"""
{setup}
prepare_prefix
echo "not reached"
""")
    assert result.returncode != 0
    assert "must be a directory that only root can change" in result.stderr
    assert "not reached" not in result.stdout
    assert curl_calls(env) == []


@needs_namespace
def test_temp_dir_ignores_tmpdir(env):
    """Another account owning $TMPDIR can't swap uv after it is checked."""
    result = run(env, f"""
install -d -o {OTHER_UID} -m 0755 /mnt/other-tmp
export TMPDIR=/mnt/other-tmp
prepare_prefix
install_uv
{AFTER}""")
    assert_installed_uv(env, result)
    outs = (env["work"] / "curl-outs").read_text().split()
    assert outs and all(out.startswith("/opt/musegadget/.uv.") for out in outs)


def fake_uv(marks, fail_pip=False):
    """A uv that records its calls and makes just enough of a venv."""
    return f"""cat > /opt/musegadget/bin/uv <<'UV'
#!/bin/sh
echo "UV_NO_CONFIG=$UV_NO_CONFIG UV_LINK_MODE=$UV_LINK_MODE $*" >> {marks}/uv
pwd >> {marks}/uv-cwd
echo "$TMPDIR $UV_CACHE_DIR $HOME" >> {marks}/uv-tmp
for arg; do last="$arg"; done
if [ -L "$last" ]; then echo "$last -> $(readlink "$last") ($(cat "$last"))" >> {marks}/uv-link; fi
case "$1" in
    venv)
        mkdir -p "$last/bin"
        printf '#!/bin/sh\\necho "$*" >> {marks}/python\\necho "$last/data"\\n' > "$last/bin/python"
        chmod 0755 "$last/bin/python" ;;
    pip) {"exit 1" if fail_pip else ":"} ;;
esac
UV
chmod 0755 /opt/musegadget/bin/uv
install -d -m 0755 /opt/musegadget/venv
install -o {OTHER_UID} -m 0644 /dev/null /opt/musegadget/venv/planted.pth
"""


def test_pair_asks_again_only_for_a_pairing_the_service_refuses(tmp_path):
    """A saved pairing the service won't use (no node id, unreadable) is paired again with --force; a good one is
    kept, and a check that fails leaves the pairing to the service rather than replacing it."""
    venv = tmp_path / "venv" / "bin"
    venv.mkdir(parents=True)
    python = venv / "python"
    python.write_text(f'#!/bin/sh\nexec "{sys.executable}" "$@"\n')
    python.chmod(0o755)
    state = tmp_path / "state"
    state.mkdir()
    script = (f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; STATE_DIR="{state}"; VENV="{tmp_path / "venv"}"; '
              'NO_PAIR=1; pair')

    def pair(text: str) -> str:
        (state / "pairing.json").write_text(text)
        result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, result.stderr
        return result.stdout + result.stderr

    tokens = '"access_token": "a", "refresh_token": "r", "access_token_saved_at": 1'
    assert "Already paired" in pair('{' + tokens + ', "node_id": "gadget-abcdef"}')
    assert "musegadget pair --force" in pair('{' + tokens + '}')   # made before pairings named their node id
    assert "musegadget pair --force" in pair('{')
    python.write_text('#!/bin/sh\nexit 1\n')   # the check itself fails
    output = pair('{' + tokens + '}')
    assert "couldn't check the saved pairing" in output and "--force" not in output


@pytest.mark.parametrize("entries,no_pair,at_pair", [
    ([("wlan", 1, 0, "phy0"), ("bluetooth", 1, 0, "hci0")], 0, "1 0"),        # Wi-Fi's block stays
    ([("bluetooth", 1, 1, "hci0")], 0, "1"),                                  # a switch: musegadget pair reports it
    ([("bluetooth", 0, 0, "hci0"), ("bluetooth", 1, 0, "hci1")], 0, "0 1"),   # another controller is on
    ([("bluetooth", 0, 0, "tpacpi_bluetooth_sw"), ("bluetooth", 1, 0, "hci0")], 0, "0 0"),  # not a controller
    ([("bluetooth", 1, 0, "hci0")], 1, None),                                 # not pairing now
], ids=["soft block", "hard block", "another controller on", "platform switch on", "no pairing"])
def test_the_installer_lifts_a_soft_bluetooth_block_before_pairing_when_no_controller_is_on(tmp_path, entries, no_pair,
                                                                                           at_pair):
    rfkill, marks = tmp_path / "rfkill", tmp_path / "soft-at-pair"
    for index, (kind, soft, hard, name) in enumerate(entries):
        (rfkill / f"rfkill{index}").mkdir(parents=True)
        for field, value in (("type", kind), ("soft", soft), ("hard", hard), ("name", name)):
            (rfkill / f"rfkill{index}" / field).write_text(f"{value}\n")
    musegadget = tmp_path / "venv" / "bin" / "musegadget"
    musegadget.parent.mkdir(parents=True)
    musegadget.write_text(f"#!/bin/sh\necho $(cat {rfkill}/*/soft) > {marks}\n")
    musegadget.chmod(0o755)
    script = (f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; STATE_DIR="{tmp_path / "state"}"; '
              f'VENV="{tmp_path / "venv"}"; RFKILL_DIR="{rfkill}"; NO_PAIR={no_pair}; pair')
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert (marks.read_text().strip() if marks.exists() else None) == at_pair
    assert " ".join(p.read_text().strip() for p in sorted(rfkill.glob("*/soft"))) == (at_pair or "1")
    said = "Turning Bluetooth on to pair: rfkill1 was soft-blocked (rfkill)" in result.stdout
    assert said == (at_pair in ("1 0", "0 0"))


def test_every_python_the_installer_runs_is_isolated():
    """Each Python the installer runs as root ignores the current directory
    and the environment (-I), so a module planted there never runs as root."""
    text = INSTALL_SH.read_text()
    calls = re.findall(r'(?:(?<!--python )"\$(?:VENV|1)/bin/python"|(?<!--python )"\$SYSTEM_PYTHON"|as_root python3)[ \t]+(\S+)',
                       text)
    assert len(calls) >= 7 and all(arg == "-I" for arg in calls), calls


@needs_namespace
def test_venv_is_rebuilt_and_uv_and_python_ignore_the_current_directory(env):
    """install_musegadget swaps in a new venv, and root's uv and python ignore
    settings and modules in the current directory (UV_NO_CONFIG, python -I)."""
    marks = env["marks"]
    result = run(env, f"""
mount -t tmpfs -o mode=0755 tmpfs /usr/local/bin
prepare_prefix
{fake_uv(marks)}
install -d -o {OTHER_UID} -m 0755 /mnt/cwd /mnt/other-tmp /mnt/other-home
printf '[install]\\ninstall_lib = /etc\\n' | tee /mnt/cwd/setup.cfg > /mnt/other-home/.pydistutils.cfg
export TMPDIR=/mnt/other-tmp HOME=/mnt/other-home
cd /mnt/cwd
SOURCE=/src.whl
install_musegadget
[ -e /opt/musegadget/venv/planted.pth ] && echo "planted kept" || echo "planted gone"
[ -x /opt/musegadget/venv/bin/python ] && echo "new venv in place"
echo "leftovers: $(ls -A /opt/musegadget | grep -c '^\\.')"
""")
    assert result.returncode == 0, result.stdout + result.stderr
    assert "planted gone" in result.stdout and "new venv in place" in result.stdout
    assert "leftovers: 0" in result.stdout
    calls = ran(result, "uv")
    assert calls and all(call.startswith("UV_NO_CONFIG=1 UV_LINK_MODE=copy ") for call in calls)
    assert calls[0].split()[2] == "venv" and "--relocatable" in calls[0]
    # Not even distutils, which uv uses for Python 3.9, reads a setup.cfg there or
    # the caller's ~/.pydistutils.cfg, and no cache keeps what an earlier run read;
    # uv's own files stay out of $TMPDIR.
    assert set(ran(result, "uv-cwd")) == {"/"}
    work = {line.split()[0] for line in ran(result, "uv-tmp")}
    assert len(work) == 1 and work.pop().startswith("/opt/musegadget/.uv.")
    assert all(line.split()[1:] == [line.split()[0] + "/cache", line.split()[0]] for line in ran(result, "uv-tmp"))
    assert ran(result, "python") and all(call.startswith("-I ") for call in ran(result, "python"))


def resolve(cwd, sources):
    """resolve_source for each of sources, from cwd: (SOURCE, LOCAL_SOURCE, LOCAL_NAME) or the error."""
    script = (f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; cd -- {shlex.quote(str(cwd))}; export CDPATH=.; '
              'while IFS= read -r -d "" SOURCE; do ( resolve_source; '
              'printf "%s\\0%s\\0%s\\0" "$SOURCE" "$LOCAL_SOURCE" "$LOCAL_NAME" ) 2>&1 || printf "\\0\\0\\0"; done')
    out = subprocess.run(["bash", "-c", script], input="".join(f"{source}\0" for source in sources),
                         capture_output=True, text=True, timeout=60).stdout.split("\0")
    return [tuple(out[i:i + 3]) for i in range(0, len(out) - 1, 3)]


URLS = ["https://example.invalid/m.whl", "git+https://example.invalid/x@main#subdirectory=linux",
        "file:///srv/m.whl", "file:/srv/m.whl", "file://localhost/srv/m.whl",
        "musegadget @ https://example.invalid/m.whl",
        "musegadget [voice] @ file:///srv/m.whl", "musegadget[voice]@git+https://example.invalid/x"]


def test_a_url_reaches_uv_as_given_even_where_a_path_of_that_name_exists(tmp_path):
    # Another account made look-alike paths, with and without the leading space uv trims.
    for path in ["https:/example.invalid/m.whl", " https:/example.invalid/m.whl", "file:/srv/m.whl",
                 "musegadget @ https:/example.invalid/m.whl"]:
        (tmp_path / path).parent.mkdir(parents=True, exist_ok=True)
        (tmp_path / path).write_text("planted")
    sources = [*URLS, " https://example.invalid/m.whl", "  musegadget @ https://example.invalid/m.whl"]
    assert resolve(tmp_path, sources) == [(source, "", "") for source in sources]


@pytest.mark.parametrize("cwd", ["plain", "mg%2Devil", "lab/${PROJECT_ROOT}/safe", "${HOME}", "a b",
                                 "trusted\n", "n\u00e9e"])
def test_a_local_checkout_or_wheel_reaches_uv_by_its_physical_path(tmp_path, cwd):
    # uv expands ${VARIABLES}, trims spaces and stops at a newline: it gets none of these
    # paths as text, only a link to them (install_musegadget), so the wheel is this one.
    here = tmp_path / cwd
    (here / "linux").mkdir(parents=True)
    (here / "sdk@2" / "linux").mkdir(parents=True)
    (here / "musegadget-0.1.0-py3-none-any.whl").write_text("genuine")
    physical = os.path.realpath(here)
    wheel = "musegadget-0.1.0-py3-none-any.whl"
    sources = [".", "linux", "sdk@2/linux", f"./{wheel}", wheel, f"  {wheel} "]
    assert resolve(here, sources) == [
        (".", f"{physical}/.", "src"), ("linux", f"{physical}/linux", "src"),
        ("sdk@2/linux", f"{physical}/sdk@2/linux", "src"), (f"./{wheel}", f"{physical}/./{wheel}", wheel),
        (wheel, f"{physical}/{wheel}", wheel), (f"  {wheel} ", f"{physical}/{wheel}", wheel)]
    assert open(f"{physical}/./{wheel}").read() == "genuine"
    if "\n" not in cwd and "${" not in cwd:   # else refused: a control character, or what uv would expand
        assert resolve(tmp_path, [f"{physical}/{wheel}"]) == [(f"{physical}/{wheel}", f"{physical}/{wheel}", wheel)]


def test_a_directory_named_with_spaces_is_that_directory(tmp_path):
    # As before: a directory of that very name wins over the one uv would read without them.
    (tmp_path / " linux").mkdir()
    (tmp_path / "linux").mkdir()
    here = os.path.realpath(tmp_path)
    assert resolve(tmp_path, [" linux", "linux "]) == [(" linux", f"{here}/ linux", "src"),
                                                        ("linux ", f"{here}/linux", "src")]


@pytest.mark.parametrize("source,git", [
    ("musegadget @ git+https://example.invalid/x", True),
    ("musegadget @ https://github.com/facebookincubator/muse-gadget-sdk.git#subdirectory=linux", True),
    ("https://example.invalid/sdk.GIT/?ref=main", True),
    ("https://example.invalid/m-0.1-py3-none-any.whl", False),
    ("musegadget @ https://example.invalid/git/m-0.1-py3-none-any.whl#sha256=00", False),
])
def test_a_url_uv_fetches_with_git_gets_git(tmp_path, source, git):
    # uv fetches a git+ URL, or one whose path ends in .git, with git.
    calls = run_distutils(tmp_path, PYTHON_39, steps=(
        "command() { if [ \"$2\" = git ]; then return 1; fi; builtin command \"$@\"; }; "
        f"SOURCE={shlex.quote(source)}; resolve_source; install_packages"))
    assert any(call.startswith("install ") and call.endswith(" git") for call in calls) == git, calls


def test_other_sources_are_refused(tmp_path):
    (tmp_path / "dist").mkdir()
    (tmp_path / "dist" / "m-0.1-py3-none-any.whl").write_text("")
    (tmp_path / "odd name.whl").write_text("")
    (tmp_path / "work").mkdir()
    refused = ["musegadget", "musegadget==0.1.0", "musegadget @ ./dist/m-0.1-py3-none-any.whl",
               "musegadget @ dist/m-0.1-py3-none-any.whl", "file:dist/m-0.1-py3-none-any.whl",
               "musegadget @ file:dist/m-0.1-py3-none-any.whl", "${HOME}/m.whl", "dist/missing.whl",
               # uv drops the //, and would read these from /.
               "file://dist/m-0.1-py3-none-any.whl", "file://./dist/m-0.1-py3-none-any.whl",
               "file://%74mp/m.whl", "file://localhost", "musegadget @ file://dist/m-0.1-py3-none-any.whl",
               "../../tmp/m.whl", "x\ny", "HTTPS://example.invalid/m.whl", "foo:bar.whl", "odd name.whl"]
    script = (f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; cd {shlex.quote(str(tmp_path))}; '
              'while IFS= read -r -d "" SOURCE; do ( resolve_source; echo "accepted: $SOURCE" ) 2>&1 || :; done')
    result = subprocess.run(["bash", "-c", script], input="".join(f"{source}\0" for source in refused),
                            capture_output=True, text=True, timeout=60)
    assert "accepted" not in result.stdout, result.stdout
    assert result.stdout.count("--from takes a local linux/ checkout") == len(refused) - 1
    assert "odd name.whl is not a wheel's file name" in result.stdout


@needs_namespace
def test_install_gives_uv_a_link_to_a_local_source_under_its_own_directory(env):
    # The caller's directory has ${PROJECT_ROOT} in it, which uv would expand to its own, /.
    marks = env["marks"]
    result = run(env, f"""
mount -t tmpfs -o mode=0755 tmpfs /usr/local/bin
prepare_prefix
{fake_uv(marks)}
install -d '/mnt/lab/${{PROJECT_ROOT}}/safe' /mnt/lab/safe
echo genuine > '/mnt/lab/${{PROJECT_ROOT}}/safe/m-0.1-py3-none-any.whl'
echo planted > /mnt/lab/safe/m-0.1-py3-none-any.whl
cd '/mnt/lab/${{PROJECT_ROOT}}/safe'
SOURCE=./m-0.1-py3-none-any.whl
resolve_source
install_musegadget
echo "leftovers: $(ls -A /opt/musegadget | grep -c '^\\.')"
""")
    assert result.returncode == 0, result.stdout + result.stderr
    [link] = ran(result, "uv-link")
    assert re.fullmatch(r"/opt/musegadget/\.uv\.\w+/source/m-0\.1-py3-none-any\.whl -> "
                        r"/mnt/lab/\$\{PROJECT_ROOT\}/safe/\./m-0\.1-py3-none-any\.whl \(genuine\)", link), link
    assert "leftovers: 0" in result.stdout


@needs_namespace
def test_root_commands_never_get_the_callers_temporary_directory(env):
    # Run as root, as_root hands on what sudo would: no TMPDIR, TMP or TEMP.
    result = run(env, """
export TMP=/mnt/other-tmp TEMP=/mnt/other-tmp
as_root env | grep -c -E '^(TMPDIR|TMP|TEMP)=' || true
PROXY=http://proxy.example:3128 as_root env | grep -c -E '^(TMPDIR|TMP|TEMP)=' || true
""")
    assert result.returncode == 0, result.stderr
    assert result.stdout.split()[:2] == ["0", "0"]


def test_a_prompt_without_a_terminal_asks_for_yes(tmp_path):
    # /dev/tty exists but can't be opened without a controlling terminal.
    script = f'source "{INSTALL_SH}"; ASSUME_YES=0; if ask "Continue?"; then echo YES; else echo NO; fi'
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60,
                            stdin=subprocess.DEVNULL, start_new_session=True)
    assert "no terminal to confirm on; rerun with --yes" in result.stderr
    assert "YES" not in result.stdout and "NO" not in result.stdout


def test_end_of_input_at_a_prompt_is_not_a_yes(tmp_path):
    pid, fd = pty.fork()
    if pid == 0:    # the child, with the pty as its terminal
        os.execvp("bash", ["bash", "-c", f'source "{INSTALL_SH}"; ASSUME_YES=0; '
                                         'if ask "Continue?"; then echo YES; else echo NO; fi'])
    deadline = time.monotonic() + 30

    def read():
        if not select.select([fd], [], [], max(0.0, deadline - time.monotonic()))[0]:
            raise AssertionError(f"no prompt or answer within 30 s: {output!r}")
        try:
            return os.read(fd, 1024)
        except OSError:     # the child closed the terminal
            return b""

    output = b""
    try:
        while b"[Y/n]" not in output:
            chunk = read()
            assert chunk, output
            output += chunk
        os.write(fd, b"\x04")
        while chunk := read():
            output += chunk
    finally:
        os.close(fd)
        try:
            os.kill(pid, 9)
        except ProcessLookupError:
            pass
        os.waitpid(pid, 0)
    # macOS's terminal echoes the Ctrl-D as ^D and two backspaces, right before the answer.
    answer = output.split(b"[Y/n]", 1)[1]
    assert answer.rstrip().endswith(b"NO") and b"YES" not in answer


@needs_namespace
def test_failed_install_keeps_the_old_venv(env):
    result = run(env, f"""
prepare_prefix
{fake_uv(env["marks"], fail_pip=True)}
SOURCE=/src.whl
set +e
(set -e; install_musegadget)
[ $? -ne 0 ] && echo "install failed"
set -e
[ -e /opt/musegadget/venv/planted.pth ] && echo "old venv kept"
prepare_prefix
echo "leftovers: $(ls -A /opt/musegadget | grep -c '^\\.')"
""")
    assert "install failed" in result.stdout and "old venv kept" in result.stdout
    assert "leftovers: 0" in result.stdout, result.stdout + result.stderr


@needs_namespace
def test_root_python_ignores_modules_in_the_current_directory(env):
    marks = env["marks"]
    result = run(env, f"""
install -d -o {OTHER_UID} -m 0755 /mnt/cwd
for module in re shutil sys_hook; do
    printf 'open("{marks}/cwd-import", "a").write("%s\\n")\\n' "$module" > /mnt/cwd/$module.py
done
systemd_running() {{ false; }}
BLUEZ_CONF=/mnt/main.conf
cd /mnt/cwd
configure_bluez
cat /mnt/main.conf
""")
    assert result.returncode == 0, result.stdout + result.stderr
    assert "ExchangeMTU = 256" in result.stdout
    assert ran(result, "cwd-import") == []


def test_main_never_runs_uv_first():
    """main sets up the prefix and uv before running uv."""
    text = INSTALL_SH.read_text()
    assert "--version" not in text.split("install_uv() {", 1)[1].split("\n}\n", 1)[0]
    main = text.split("\nmain() {", 1)[1]
    steps = ("check_system", "prepare_prefix", "install_uv", "install_musegadget", "check_prefix")
    order = [main.index(step) for step in steps]
    assert order == sorted(order)


@needs_namespace
def test_check_prefix_refuses_group_writable_files(env):
    result = run(env, """
prepare_prefix
install -m 0664 /dev/null /opt/musegadget/bin/extra
check_prefix
echo "not reached"
""")
    assert result.returncode != 0
    assert "/opt/musegadget/bin/extra can be changed" in result.stderr


@pytest.mark.parametrize(
    "arch, machine, target",
    [
        ("amd64", "x86_64", "x86_64-unknown-linux-gnu"),
        ("x86_64", "x86_64", "x86_64-unknown-linux-gnu"),
        ("arm64", "aarch64", "aarch64-unknown-linux-gnu"),
        ("aarch64", "aarch64", "aarch64-unknown-linux-gnu"),
        ("armhf", "armv7l", "armv7-unknown-linux-gnueabihf"),
        ("armhf", "aarch64", "armv7-unknown-linux-gnueabihf"),
        ("armhf", "armv6l", "arm-unknown-linux-musleabihf"),
    ],
)
def test_uv_target(arch, machine, target):
    script = f'source "{INSTALL_SH}"; uname() {{ echo {machine}; }}; ARCH={arch}; uv_target'
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True)
    assert result.stdout.strip() == target


@pytest.mark.parametrize(
    "arch, target",
    [
        ("x86_64", "x86_64-unknown-linux-musl"),
        ("aarch64", "aarch64-unknown-linux-musl"),
    ],
)
def test_uv_target_chimera_is_musl(arch, target):
    script = f'source "{INSTALL_SH}"; DISTRO_FAMILY=chimera; ARCH={arch}; uv_target'
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True)
    assert result.stdout.strip() == target


def test_every_target_has_both_checksums():
    targets = [
        "x86_64-unknown-linux-gnu",
        "aarch64-unknown-linux-gnu",
        "armv7-unknown-linux-gnueabihf",
        "arm-unknown-linux-musleabihf",
        "x86_64-unknown-linux-musl",
        "aarch64-unknown-linux-musl",
    ]
    for target in targets:
        script = (
            f'source "{INSTALL_SH}"; uv_release {target}; '
            'echo "$UV_ARCHIVE_SHA256 $UV_BINARY_SHA256"'
        )
        out = subprocess.run(["bash", "-c", script], capture_output=True, text=True).stdout.split()
        assert len(out) == 2 and all(re.fullmatch("[0-9a-f]{64}", h) for h in out), target


def check_trust_store_in_installer(tmp_path, problem, warning, family="debian", status=0):
    """Run install.sh's check_trust_store against a fake venv Python that reports these."""
    python = tmp_path / "venv" / "bin" / "python"
    python.parent.mkdir(parents=True)
    python.write_text(f"#!/bin/sh\nprintf '%s\\n%s\\n' {shlex.quote(problem)} {shlex.quote(warning)}\n"
                      f"exit {status}\n")
    python.chmod(0o755)
    script = (
        f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; systemd_running() {{ false; }}; '
        f'openrc_running() {{ false; }}; dinit_running() {{ false; }}; '
        f'VENV="{tmp_path / "venv"}"; DISTRO_FAMILY={family}; check_trust_store; echo "carried on"'
    )
    return subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)


RETIRED_WARNING = ("the system trust store still trusts emSign ECC Root CA - C3, "
                   "emSign Root CA - C1, which Mozilla has retired")


def test_installer_carries_on_with_a_clean_trust_store(tmp_path):
    result = check_trust_store_in_installer(tmp_path, "", "")
    assert result.returncode == 0, result.stderr
    assert "carried on" in result.stdout
    assert result.stderr == ""


@pytest.mark.parametrize("family,hint", [
    ("debian", "put '!' in front of its line in /etc/ca-certificates.conf"),
    ("fedora", '"Root CAs" in the musegadget README'),
])
def test_installer_only_warns_about_retired_roots(tmp_path, family, hint):
    result = check_trust_store_in_installer(tmp_path, "", RETIRED_WARNING, family)
    assert result.returncode == 0, result.stderr
    assert "carried on" in result.stdout
    assert "warning:" in result.stderr and RETIRED_WARNING in result.stderr
    assert "musegadget still connects" in result.stderr and hint in result.stderr


def test_installer_points_suse_at_the_blocklist(tmp_path):
    problem = "the system trust store still trusts Comodo AAA Services root"
    result = check_trust_store_in_installer(tmp_path, problem, "", "suse")
    assert result.returncode != 0
    assert "carried on" not in result.stdout
    assert "/etc/pki/trust/blocklist/" in result.stderr and '"Root CAs"' in result.stderr


@pytest.mark.parametrize("problem,warning", [
    ("the system trust store still trusts emSign ECC Root CA - G3", RETIRED_WARNING),
    ("the system trust store still trusts emSign ECC Root CA - G3", ""),
    ("can't read the system trust store", ""),
])
def test_installer_stops_on_a_compromised_root_or_an_unreadable_store(tmp_path, problem, warning):
    result = check_trust_store_in_installer(tmp_path, problem, warning)
    assert result.returncode == 78
    assert "carried on" not in result.stdout
    assert f"musegadget won't connect: {problem}. Update your ca-certificates package" in result.stderr
    assert "still connects" not in result.stderr


def test_installer_stops_when_the_trust_store_check_fails(tmp_path):
    result = check_trust_store_in_installer(tmp_path, "", "", status=1)
    assert result.returncode != 0
    assert "carried on" not in result.stdout
    assert "couldn't check the system trust store" in result.stderr


# --- Trust store before downloading ------------------------------------------

VECTORS = Path(__file__).parent / "vectors" / "distrusted_roots.pem"


def published_roots() -> dict[str, str]:
    """Each root in tests/vectors/distrusted_roots.pem, by name, as PEM."""
    text = VECTORS.read_text()
    return dict(re.findall(r"# ([^\n]+)\n(-----BEGIN CERTIFICATE-----.+?-----END CERTIFICATE-----\n)",
                           text, re.S))


def self_signed_ca(name, public_key=None, *, ca=True):
    """A CA certificate (or not) as PEM: for its own new key, or for ``public_key`` (signed by a new key)."""
    key = ec.generate_private_key(ec.SECP256R1())
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)])
    now = datetime.datetime.now(datetime.timezone.utc)
    cert = (
        x509.CertificateBuilder()
        .subject_name(subject).issuer_name(subject)
        .public_key(public_key or key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(days=1))
        .not_valid_after(now + datetime.timedelta(days=1))
        .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True)
        .sign(key, hashes.SHA256())
    )
    return cert.public_bytes(Encoding.PEM).decode()


def check_before_downloads(tmp_path, bundles=None, *, cert_file=True, cert_dir=None, family="debian",
                           python=None, unit=False, prelude=""):
    """Run check_trust_store_before_downloads with only these stores, and no network.

    ``bundles`` stand in for CA_BUNDLES. ``cert_file`` and ``cert_dir`` stand
    in for OpenSSL's default CA file and directory, the store the service
    uses; ``cert_file`` is a clean CA file by default, and False for none.
    This test's Python is given them, since the check clears the caller's
    SSL_CERT_* settings (set to elsewhere here). With ``unit``, an earlier
    install's service exists. The installer's prefix is ``prefix``. Prints
    CA_FILE after the check; ``systemctl_calls`` returns the systemctl runs.
    ``prelude`` runs just before the check.
    """
    bundles = bundles or [tmp_path / "no-such-bundle.crt"]
    if cert_file is True:
        cert_file = bundle(tmp_path, "cert.pem", self_signed_ca("Service"))
    bin_dir = tmp_path / "bin"
    bin_dir.mkdir(exist_ok=True)
    if python is None:
        python = bin_dir / "python-with-store"
        python.write_text(
            "#!/bin/sh\n"
            f"export SSL_CERT_FILE={shlex.quote(str(cert_file or tmp_path / 'no-such-file.pem'))}\n"
            f"export SSL_CERT_DIR={shlex.quote(str(cert_dir or tmp_path / 'no-such-dir'))}\n"
            f'exec {shlex.quote(sys.executable)} "$@"\n')
        python.chmod(0o755)
    systemctl = bin_dir / "systemctl"
    systemctl.write_text(f'#!/bin/sh\necho "systemctl $*" >> {shlex.quote(str(tmp_path / "systemctl-calls"))}\n')
    systemctl.chmod(0o755)
    unit_path = tmp_path / "musegadget.service"
    if unit:
        unit_path.write_text("[Service]\n")
    (tmp_path / "prefix").mkdir(exist_ok=True)
    script = (
        f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; systemd_running() {{ true; }}; '
        f'openrc_running() {{ false; }}; dinit_running() {{ false; }}; '
        f'DISTRO_FAMILY={family}; SYSTEM_PYTHON={shlex.quote(str(python))}; '
        f'UNIT={shlex.quote(str(unit_path))}; PREFIX={shlex.quote(str(tmp_path / "prefix"))}; '
        f'CA_BUNDLES=({" ".join(shlex.quote(str(path)) for path in bundles)}); '
        f'{prelude}check_trust_store_before_downloads; echo "carried on with CA_FILE=$CA_FILE"'
    )
    env = {
        **os.environ,
        "PATH": f"{bin_dir}{os.pathsep}{os.environ['PATH']}",
        "SSL_CERT_FILE": "/elsewhere/cert.pem",
        "SSL_CERT_DIR": "/elsewhere/certs",
        "SSL_CERT_URI": "file:///elsewhere",
    }
    return subprocess.run(["bash", "-c", script], capture_output=True, text=True, env=env, timeout=60)


def systemctl_calls(tmp_path):
    path = tmp_path / "systemctl-calls"
    return path.read_text().splitlines() if path.exists() else []


def bundle(directory, name, *pems):
    path = directory / name
    path.write_text("".join(pems))
    return path


def test_the_installer_refuses_the_roots_musegadget_refuses():
    script = f'source "{INSTALL_SH}"; printf "%s\\n" "${{COMPROMISED_ROOTS[@]}}"'
    lines = subprocess.run(["bash", "-c", script], capture_output=True, text=True).stdout.splitlines()
    pinned = [tuple(line.split(" ", 2)) for line in lines]
    assert pinned == [(cert, spki, name) for name, cert, spki in tls.COMPROMISED_ROOTS]


@pytest.mark.parametrize("name", ["emSign ECC Root CA - G3", "Comodo AAA Services root"])
@pytest.mark.parametrize("where", ["default file", "default directory", "CRL name"])
def test_a_compromised_root_stops_the_installer_and_the_service(tmp_path, name, where):
    pem = published_roots()[name]
    stores = {"bundles": [bundle(tmp_path, "ca-certificates.crt", self_signed_ca("Fine"))]}
    if where == "default file":
        stores["cert_file"] = bundle(tmp_path, "cert.pem", self_signed_ca("Service"), pem)
    else:
        (tmp_path / "certs").mkdir()
        bundle(tmp_path / "certs", "0a1b2c3d.0" if where == "default directory" else "0a1b2c3d.r0", pem)
        stores["cert_dir"] = tmp_path / "certs"
    result = check_before_downloads(tmp_path, unit=True, **stores)
    assert result.returncode == 78, result.stderr
    assert "carried on" not in result.stdout
    assert (f"not installing: the system trust store still trusts {name}. "
            "Update your ca-certificates package, or put '!' in front of its line in "
            "/etc/ca-certificates.conf and run 'sudo update-ca-certificates' (see \"Root CAs\" "
            "in the musegadget README), then run this installer again.") in result.stderr
    assert systemctl_calls(tmp_path) == ["systemctl stop musegadget.service"]


def test_a_compromised_root_in_a_ca_bundle_stops_only_the_installer(tmp_path):
    # Downloads could use that bundle; the service's own store is clean, so it keeps running.
    pem = published_roots()["emSign ECC Root CA - G3"]
    result = check_before_downloads(
        tmp_path, [bundle(tmp_path, "ca-certificates.crt", self_signed_ca("Fine"), pem)], unit=True)
    assert result.returncode == 78, result.stderr
    assert "not installing: the system CA bundle still trusts emSign ECC Root CA - G3." in result.stderr
    assert systemctl_calls(tmp_path) == []


def test_the_service_store_is_judged_before_the_ca_bundle(tmp_path):
    # Its compromised root still stops the service when there's no bundle to download with.
    (tmp_path / "certs").mkdir()
    bundle(tmp_path / "certs", "0a1b2c3d.0", published_roots()["Comodo AAA Services root"])
    result = check_before_downloads(tmp_path, cert_file=False, cert_dir=tmp_path / "certs", unit=True)
    assert result.returncode == 78, result.stderr
    assert "still trusts Comodo AAA Services root." in result.stderr
    assert systemctl_calls(tmp_path) == ["systemctl stop musegadget.service"]


def test_the_installer_points_suse_at_the_blocklist_before_downloading(tmp_path):
    pem = published_roots()["Comodo AAA Services root"]
    result = check_before_downloads(tmp_path, [bundle(tmp_path, "ca-bundle.pem", pem)], family="suse")
    assert result.returncode == 78, result.stderr
    assert "still trusts Comodo AAA Services root." in result.stderr
    assert "/etc/pki/trust/blocklist/" in result.stderr and '"Root CAs"' in result.stderr


@pytest.mark.parametrize("name", ["emSign ECC Root CA - G3", "Comodo AAA Services root"])
def test_a_reissued_certificate_for_a_compromised_key_stops_the_installer(tmp_path, name):
    key = x509.load_pem_x509_certificate(published_roots()[name].encode()).public_key()
    result = check_before_downloads(tmp_path, cert_file=bundle(tmp_path, "ca.pem", self_signed_ca("Reissue", key)))
    assert result.returncode == 78, result.stderr
    assert f"still trusts {name}." in result.stderr


def test_a_compromised_key_in_a_certificate_that_is_not_a_ca_stops_the_installer(tmp_path):
    # OpenSSL leaves such a certificate out of its CAs, but uv would take it as a trust anchor.
    key = x509.load_pem_x509_certificate(published_roots()["emSign ECC Root CA - G3"].encode()).public_key()
    distro = bundle(tmp_path, "ca-certificates.crt", self_signed_ca("Fine"), self_signed_ca("Leaf", key, ca=False))
    result = check_before_downloads(tmp_path, [distro])
    assert result.returncode == 78, result.stderr
    assert "the system CA bundle still trusts emSign ECC Root CA - G3." in result.stderr


def test_a_commented_out_root_in_the_ca_bundle_is_not_a_certificate(tmp_path):
    commented = "".join("# " + line + "\n" for line in published_roots()["emSign ECC Root CA - G3"].splitlines())
    result = check_before_downloads(tmp_path, [bundle(tmp_path, "ca.pem", self_signed_ca("Fine"), commented)])
    assert result.returncode == 0, result.stderr


def test_a_rejected_ca_bundle_leaves_the_checked_copy_alone(tmp_path):
    distro = bundle(tmp_path, "ca-certificates.crt", self_signed_ca("Fine"))
    assert check_before_downloads(tmp_path, [distro]).returncode == 0
    checked = (tmp_path / "prefix" / "ca-bundle.crt").read_bytes()
    distro.write_text(self_signed_ca("Fine") + published_roots()["emSign ECC Root CA - G3"])
    assert check_before_downloads(tmp_path, [distro]).returncode == 78
    assert (tmp_path / "prefix" / "ca-bundle.crt").read_bytes() == checked
    assert [path.name for path in (tmp_path / "prefix").iterdir()] == ["ca-bundle.crt"]


def test_a_clean_store_or_retired_roots_let_the_installer_carry_on(tmp_path):
    # Retired roots are only warned about, by check_trust_store once musegadget is installed.
    roots = published_roots()
    (tmp_path / "certs").mkdir()
    bundle(tmp_path / "certs", "0a1b2c3d.0", roots["emSign Root CA - C1"])
    bundle(tmp_path / "certs", "not-a-hash.pem", roots["emSign ECC Root CA - G3"])   # never read
    distro = bundle(tmp_path, "ca.pem", self_signed_ca("Fine"), roots["emSign ECC Root CA - C3"])
    result = check_before_downloads(tmp_path, [tmp_path / "missing.crt", distro],
                                    cert_dir=tmp_path / "certs", unit=True)
    assert result.returncode == 0, result.stderr
    # Downloads use a copy of the distro's bundle, which was checked, where only root can change it.
    copy = tmp_path / "prefix" / "ca-bundle.crt"
    assert f"carried on with CA_FILE={copy}\n" in result.stdout
    assert copy.read_bytes() == distro.read_bytes() and copy.stat().st_mode & 0o777 == 0o644
    assert [path.name for path in (tmp_path / "prefix").iterdir()] == ["ca-bundle.crt"]
    assert result.stderr == ""
    assert systemctl_calls(tmp_path) == []


def test_downloads_use_openssls_default_file_without_a_distro_bundle(tmp_path):
    cert_file = bundle(tmp_path, "cert.pem", self_signed_ca("Fine"))
    result = check_before_downloads(tmp_path, cert_file=cert_file)
    assert result.returncode == 0, result.stderr
    assert (tmp_path / "prefix" / "ca-bundle.crt").read_bytes() == cert_file.read_bytes()


@pytest.mark.parametrize("case", ["no CA file or directory", "unreadable CA file", "unreadable hashed file"])
def test_an_unreadable_service_store_stops_the_installer_and_the_service(tmp_path, case):
    stores = {"bundles": [bundle(tmp_path, "ca-certificates.crt", self_signed_ca("Fine"))]}
    if case == "no CA file or directory":
        stores["cert_file"] = False
        reason = "found no CA file or CA directory"
    elif case == "unreadable CA file":
        stores["cert_file"] = bundle(tmp_path, "cert.pem", "not a certificate\n")
        reason = "can't read"
    else:
        (tmp_path / "certs").mkdir()
        bundle(tmp_path / "certs", "0a1b2c3d.0", "not a certificate\n")
        stores["cert_dir"] = tmp_path / "certs"
        reason = "can't read"
    result = check_before_downloads(tmp_path, unit=True, **stores)
    assert result.returncode == 78
    assert "carried on" not in result.stdout
    assert f"not installing: can't read the system trust store: {reason}" in result.stderr
    assert "Update your ca-certificates package" in result.stderr
    assert systemctl_calls(tmp_path) == ["systemctl stop musegadget.service"]


@pytest.mark.parametrize("case", ["no bundle", "unreadable bundle"])
def test_a_missing_or_unreadable_ca_bundle_stops_only_the_installer(tmp_path, case):
    if case == "no bundle":   # the service reads its CA directory alone
        (tmp_path / "certs").mkdir()
        bundle(tmp_path / "certs", "0a1b2c3d.0", self_signed_ca("Fine"))
        result = check_before_downloads(tmp_path, cert_file=False, cert_dir=tmp_path / "certs", unit=True)
        reason = "found no CA bundle"
    else:
        bad = bundle(tmp_path, "ca.pem", "not a certificate\n")
        result = check_before_downloads(tmp_path, [bad], unit=True)
        reason = f"can't read {bad}"
    assert result.returncode == 78
    assert f"not installing: can't read the system CA bundle: {reason}." in result.stderr
    assert systemctl_calls(tmp_path) == []


def test_a_check_that_cannot_run_blames_neither_the_store_nor_the_service(tmp_path):
    python = tmp_path / "broken-python"
    python.write_text("#!/bin/sh\necho 'Traceback (most recent call last):' >&2\nexit 1\n")
    python.chmod(0o755)
    result = check_before_downloads(tmp_path, [bundle(tmp_path, "ca.pem", self_signed_ca("Fine"))],
                                    python=python, unit=True)
    assert result.returncode == 1
    assert "couldn't check the system trust store." in result.stderr
    assert "ca-certificates" not in result.stderr
    assert systemctl_calls(tmp_path) == []


def parity_store(tmp_path, case):
    """A store for the parity test: (default CA file or None, default CA directory)."""
    roots = published_roots()
    cert_file = bundle(tmp_path, "cert.pem", self_signed_ca("Fine"))
    certs = tmp_path / "certs"
    certs.mkdir()
    if case == "compromised in the file":
        cert_file.write_text(self_signed_ca("Fine") + roots["emSign ECC Root CA - G3"])
    elif case == "compromised in a hash-named file":
        bundle(certs, "0a1b2c3d.0", roots["Comodo AAA Services root"])
    elif case == "compromised in a CRL-named file":
        bundle(certs, "0a1b2c3d.r1", roots["emSign ECC Root CA - G3"])
    elif case == "compromised in another file":
        bundle(certs, "notes.pem", roots["emSign ECC Root CA - G3"])
    elif case == "compromised key in a certificate that is not a CA":
        key = x509.load_pem_x509_certificate(roots["emSign ECC Root CA - G3"].encode()).public_key()
        bundle(certs, "0a1b2c3d.0", self_signed_ca("Leaf", key, ca=False))
    elif case == "retired only":
        bundle(certs, "0a1b2c3d.0", roots["emSign Root CA - C1"])
    elif case == "unreadable hash-named file":
        bundle(certs, "0a1b2c3d.0", "not a certificate\n")
    elif case == "directory is a file":
        certs.rmdir()
        bundle(tmp_path, "certs", self_signed_ca("Fine"))
    elif case == "directory only":
        cert_file.unlink()
        bundle(certs, "0a1b2c3d.0", self_signed_ca("Fine"))
        cert_file = None
    elif case == "nothing":
        cert_file.unlink()
        cert_file = None
    return cert_file, certs


@pytest.mark.parametrize("case", [
    "clean", "compromised in the file", "compromised in a hash-named file",
    "compromised in a CRL-named file", "compromised in another file",
    "compromised key in a certificate that is not a CA", "retired only",
    "unreadable hash-named file", "directory is a file", "directory only", "nothing",
])
def test_the_installer_refuses_the_stores_musegadget_refuses(tmp_path, monkeypatch, case):
    """With a clean distro bundle, the check before downloading refuses exactly the stores musegadget refuses."""
    cert_file, cert_dir = parity_store(tmp_path, case)
    monkeypatch.setenv("SSL_CERT_FILE", str(cert_file or tmp_path / "no-such-file.pem"))
    monkeypatch.setenv("SSL_CERT_DIR", str(cert_dir))
    monkeypatch.delenv("SSL_CERT_URI", raising=False)
    # As tls.trust_store_problem(), which conftest.py stubs out here.
    found = tls.check_trust_store()
    compromised = {name for name, _, _ in tls.COMPROMISED_ROOTS}
    musegadget_refuses = found is None or bool(compromised & set(found))
    distro = bundle(tmp_path, "ca-certificates.crt", self_signed_ca("Distro"))
    result = check_before_downloads(tmp_path, [distro], cert_file=cert_file or False, cert_dir=cert_dir)
    assert result.returncode in (0, 78), result.stderr
    assert (result.returncode == 78) == musegadget_refuses, result.stderr


def test_uv_and_git_use_only_the_checked_bundle(tmp_path):
    """uv's root CAs and insecure hosts, git's CA settings and generic sslVerify, and SSL_CERT_DIR are overridden."""
    uv = tmp_path / "bin" / "uv"
    uv.parent.mkdir()
    uv.write_text('#!/bin/sh\necho "file=$SSL_CERT_FILE git=$GIT_SSL_CAINFO gitdir=$GIT_SSL_CAPATH '
                  'dir=${SSL_CERT_DIR-unset} noverify=${GIT_SSL_NO_VERIFY-unset} '
                  'insecure=${UV_INSECURE_HOST-unset} '
                  '$GIT_CONFIG_COUNT $GIT_CONFIG_KEY_0=$GIT_CONFIG_VALUE_0"\n')
    uv.chmod(0o755)
    script = (f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; PREFIX="{tmp_path}"; NO_CA_DIR=/empty; '
              'export SSL_CERT_DIR=/elsewhere GIT_SSL_NO_VERIFY=1 UV_INSECURE_HOST=github.com; '
              'CA_FILE=/checked/ca.crt UV_TMP=/work; run_uv pip install x')
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.stdout.strip() == ("file=/checked/ca.crt git=/checked/ca.crt gitdir=/empty dir=unset "
                                     "noverify=unset insecure=unset 1 http.sslVerify=true"), result.stderr
    unchecked = subprocess.run(["bash", "-c", f'source "{INSTALL_SH}"; PREFIX="{tmp_path}"; run_uv pip'],
                               capture_output=True, text=True, timeout=60)
    assert unchecked.returncode != 0 and "the trust store is not checked" in unchecked.stderr
    assert "file=" not in unchecked.stdout


def test_main_checks_the_trust_store_before_downloading():
    """Before the check, only the package manager, which checks package signatures, downloads."""
    main = INSTALL_SH.read_text().split("\nmain() {", 1)[1]
    steps = ("install_packages", "update_ca_certificates", "prepare_prefix",
             "check_trust_store_before_downloads", "install_distutils", "install_uv", "install_musegadget",
             "check_trust_store")
    order = [main.index(f"\n    {step}\n") for step in steps]
    assert order == sorted(order)


# --- Debian 11 (Raspberry Pi OS Bullseye) ------------------------------------

# /etc/ca-certificates.conf as Debian 11 writes it, with a line per root under
# /usr/share/ca-certificates.
BULLSEYE_CONF = """\
# This file lists certificates that you wish to use or to ignore to be
# installed in /etc/ssl/certs.
# update-ca-certificates(8) will update /etc/ssl/certs by reading this file.
#
# line begins with # is comment.
# line begins with ! is certificate filename to be deselected.
#
mozilla/Comodo_AAA_Services_root.crt
mozilla/Fine.crt
!mozilla/Old.crt
mozilla/emSign_ECC_Root_CA_-_G3.crt
mozilla/emSign_Root_CA_-_C1.crt
"""


def bullseye_store(tmp_path, g3=None):
    """Debian 11's trust store, with a stand-in for its update-ca-certificates.

    The stub builds the store (``ca-certificates.crt``) as Debian's does: the
    files the conf selects, each under ``share``, then those under ``local``
    (/usr/local/share/ca-certificates). Returns the conf and the store.
    """
    roots = published_roots()
    share = tmp_path / "share"
    (share / "mozilla").mkdir(parents=True)
    for name, pem in {"Comodo_AAA_Services_root.crt": roots["Comodo AAA Services root"],
                      "Fine.crt": self_signed_ca("Fine"), "Old.crt": self_signed_ca("Old"),
                      "emSign_ECC_Root_CA_-_G3.crt": g3 or roots["emSign ECC Root CA - G3"],
                      "emSign_Root_CA_-_C1.crt": roots["emSign Root CA - C1"]}.items():
        (share / "mozilla" / name).write_text(pem)
    conf, store = tmp_path / "ca-certificates.conf", tmp_path / "ca-certificates.crt"
    conf.write_text(BULLSEYE_CONF)
    (tmp_path / "bin").mkdir(exist_ok=True)
    update = tmp_path / "bin" / "update-ca-certificates"
    certs = tmp_path / "certs"
    update.write_text(
        "#!/bin/bash\n"
        f'echo ran >> {shlex.quote(str(tmp_path / "update-calls"))}\n'
        f"sed -e '/^$/d' -e '/^#/d' -e '/^!/d' {shlex.quote(str(conf))} | while read -r crt; do\n"
        f'    if [ -f {shlex.quote(str(share))}/"$crt" ]; then cat {shlex.quote(str(share))}/"$crt"; fi\n'
        f"done > {shlex.quote(str(store))}\n"
        f"find -L {shlex.quote(str(tmp_path / 'local'))} -type f -name '*.crt' -exec cat {{}} + "
        f">> {shlex.quote(str(store))} 2>/dev/null || :\n"
        # With a CA directory (ca_directory), its links as Debian's script keeps them: NAME.pem
        # removed for a ! line and made for a selected one, then every hash link remade.
        f"certs={shlex.quote(str(certs))}\n"
        'if [ -d "$certs" ]; then\n'
        f"    sed -n -e '/^$/d' -e 's/^!//p' {shlex.quote(str(conf))} | while read -r crt; do\n"
        '        pem="$certs/$(basename "$crt" .crt).pem"; if [ -L "$pem" ]; then rm -f "$pem"; fi; done\n'
        f"    sed -e '/^$/d' -e '/^#/d' -e '/^!/d' {shlex.quote(str(conf))} | while read -r crt; do\n"
        f'        if [ -f {shlex.quote(str(share))}/"$crt" ]; then\n'
        f'            ln -sf {shlex.quote(str(share))}/"$crt" "$certs/$(basename "$crt" .crt).pem"; fi; done\n'
        '    for link in "$certs"/*; do\n'
        '        if [ -L "$link" ] && [[ "${link##*/}" =~ ^[0-9a-f]{8}\\.[0-9]+$ ]]; then rm -f "$link"; fi; done\n'
        '    n=0; for file in "$certs"/*.pem "$certs"/*.crt; do\n'
        '        if [ -f "$file" ] && [ "$(grep -c -- "^-----BEGIN " "$file")" = 1 ]; then\n'
        '            n=$((n + 1)); ln -s "${file##*/}" "$certs/$(printf %08x "$n").0"; fi; done\n'
        "fi\n")
    update.chmod(0o755)
    subprocess.run([update], check=True)
    (tmp_path / "update-calls").unlink()
    return conf, store


def guide_then_check(tmp_path, conf, store, *, bundles=None, cert_dir=None):
    """The check before downloads, with Debian 11's conf, as an account that uses sudo.

    ``bundles`` stand in for CA_BUNDLES (the store by default)."""
    prelude = (f"CA_CERTIFICATES_CONF={shlex.quote(str(conf))}; "
               f"CA_CERTIFICATES_DIR={shlex.quote(str(tmp_path / 'share'))}; "
               f"CA_CERTIFICATES_LOCAL_DIR={shlex.quote(str(tmp_path / 'local'))}; "
               f"CA_CERTIFICATES_LINK_DIR={shlex.quote(str(tmp_path / 'certs'))}; "
               "pick_elevate() { ELEVATE=sudo; }; ")
    return check_before_downloads(tmp_path, bundles or [store], cert_file=store, cert_dir=cert_dir, unit=True,
                                  prelude=prelude)


# The commands the installer prints start with sudo, unless it runs as root (as in CI's
# root run); guide_then_check gives a non-root run sudo.
SUDO = "" if os.geteuid() == 0 else "sudo "
# Without sudo, update-ca-certificates gets what sudo would give it: no TMPDIR, TMP or TEMP.
UPDATE = f"{SUDO}update-ca-certificates" if SUDO else "env -u TMPDIR -u TMP -u TEMP update-ca-certificates"


def printed_commands(result):
    """The commands the check's message gives, one per indented line."""
    return [line.strip() for line in result.stderr.splitlines() if line.startswith("    ")]


def follow(tmp_path, commands):
    """Runs them as the administrator would, with the stand-in update-ca-certificates."""
    if subprocess.run(["sed", "--version"], capture_output=True).returncode != 0:
        pytest.skip("the commands are Debian's, for GNU sed")   # BSD sed (macOS) reads -i differently
    for command in commands:
        assert command.startswith(SUDO), command
        command = command[len(SUDO):].replace(
            "update-ca-certificates", shlex.quote(str(tmp_path / "bin" / "update-ca-certificates")))
        subprocess.run(["bash", "-c", command], check=True)


def g3_and_comodo_sed(conf):
    return (f"{SUDO}sed -i -e 's|^mozilla/Comodo_AAA_Services_root\\.crt$|!&|' "
            f"-e 's|^mozilla/emSign_ECC_Root_CA_-_G3\\.crt$|!&|' {conf}")


@pytest.mark.parametrize("g3", ["published", "reissued"])
def test_bullseye_prints_the_commands_that_stop_trusting_its_compromised_roots(tmp_path, g3):
    # It writes nothing to /etc and stops as main does; after those two commands it installs.
    key = x509.load_pem_x509_certificate(published_roots()["emSign ECC Root CA - G3"].encode()).public_key()
    conf, store = bullseye_store(tmp_path, self_signed_ca("Reissue", key) if g3 == "reissued" else None)
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78
    assert printed_commands(result) == [g3_and_comodo_sed(conf), UPDATE]
    assert "then run this installer again" in result.stderr
    assert conf.read_text() == BULLSEYE_CONF and not (tmp_path / "update-calls").exists()
    assert systemctl_calls(tmp_path) == ["systemctl stop musegadget.service"]
    follow(tmp_path, printed_commands(result))
    assert conf.read_text() == BULLSEYE_CONF.replace("mozilla/Comodo", "!mozilla/Comodo").replace(
        "\nmozilla/emSign_ECC", "\n!mozilla/emSign_ECC")
    again = guide_then_check(tmp_path, conf, store)
    assert again.returncode == 0, again.stderr
    assert "carried on with CA_FILE=" in again.stdout


@pytest.mark.parametrize("label", ["CERTIFICATE", "TRUSTED CERTIFICATE"])
def test_a_file_with_another_root_beside_a_compromised_one_gets_the_general_hint(tmp_path, label):
    # Deselecting it would drop that root too, and the commands could not stop trusting G3.
    other = self_signed_ca("Private").replace("CERTIFICATE-----", f"{label}-----")
    conf, store = bullseye_store(tmp_path, published_roots()["emSign ECC Root CA - G3"] + other)
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78 and printed_commands(result) == []
    assert "put '!' in front of its line" in result.stderr


def test_an_entry_with_characters_sed_reads_specially_is_matched_exactly(tmp_path):
    conf, store = bullseye_store(tmp_path)
    (tmp_path / "share" / "mozilla" / "emSign_ECC_Root_CA_-_G3.crt").rename(
        tmp_path / "share" / "mozilla" / "G3[x].*$|^&.crt")
    # No space: Debian's update-ca-certificates mishandles one in a deselected name (a known limit).
    conf.write_text(BULLSEYE_CONF.replace("mozilla/emSign_ECC_Root_CA_-_G3.crt", "mozilla/G3[x].*$|^&.crt")
                    + "mozilla/G3x.crt\n")
    subprocess.run([tmp_path / "bin" / "update-ca-certificates"], check=True)
    (tmp_path / "update-calls").unlink()
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78
    follow(tmp_path, printed_commands(result))
    text = conf.read_text()
    assert "\n!mozilla/G3[x].*$|^&.crt\n" in text and "\nmozilla/G3x.crt\n" in text
    assert guide_then_check(tmp_path, conf, store).returncode == 0


def test_a_symlinked_conf_gets_the_general_hint(tmp_path):
    # sed -i would put a file in place of the link.
    conf, store = bullseye_store(tmp_path)
    link = tmp_path / "linked.conf"
    link.symlink_to(conf)
    result = guide_then_check(tmp_path, link, store)
    assert result.returncode == 78 and printed_commands(result) == []
    assert "put '!' in front of its line" in result.stderr


def test_a_listed_entry_that_is_not_a_file_is_skipped(tmp_path):
    # As update-ca-certificates skips it; reading a FIFO would hang.
    conf, store = bullseye_store(tmp_path)
    os.mkfifo(tmp_path / "share" / "mozilla" / "fifo.crt")
    conf.write_text(BULLSEYE_CONF + "mozilla/fifo.crt\n")
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78
    assert printed_commands(result) == [g3_and_comodo_sed(conf), UPDATE]


def test_a_store_not_rebuilt_after_deselecting_gets_only_the_rebuild(tmp_path):
    conf, store = bullseye_store(tmp_path)
    conf.write_text(BULLSEYE_CONF.replace("mozilla/Comodo", "!mozilla/Comodo").replace(
        "\nmozilla/emSign_ECC", "\n!mozilla/emSign_ECC"))
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78
    assert printed_commands(result) == [UPDATE]
    follow(tmp_path, printed_commands(result))
    assert guide_then_check(tmp_path, conf, store).returncode == 0


@pytest.mark.parametrize("text", [BULLSEYE_CONF.replace("\n", "\r\n"), "# a\x00b\n" + BULLSEYE_CONF],
                         ids=["crlf", "nul"])
def test_a_conf_debian_reads_differently_gets_the_general_hint(tmp_path, text):
    conf, store = bullseye_store(tmp_path)
    conf.write_bytes(text.encode())
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78 and printed_commands(result) == []
    assert conf.read_bytes() == text.encode()


def test_a_root_only_an_unapplied_conf_edit_selects_gets_nothing(tmp_path):
    # The store doesn't have it: the check passes as on main.
    conf, store = bullseye_store(tmp_path)
    conf.write_text(BULLSEYE_CONF.replace("mozilla/Comodo", "!mozilla/Comodo").replace(
        "\nmozilla/emSign_ECC", "\n!mozilla/emSign_ECC"))
    subprocess.run([tmp_path / "bin" / "update-ca-certificates"], check=True)
    conf.write_text(BULLSEYE_CONF)
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 0, result.stderr
    assert conf.read_text() == BULLSEYE_CONF


@pytest.mark.parametrize("pending", ["G3's own line", "a file holding G3 and another root"])
def test_a_conf_the_store_only_partly_matches_gets_the_general_hint(tmp_path, pending):
    # The store has Comodo; an edit not yet applied selects G3, which update-ca-certificates
    # would then add: no commands, as they would not do what they say.
    conf, store = bullseye_store(tmp_path)
    deselected = BULLSEYE_CONF.replace("\nmozilla/emSign_ECC", "\n!mozilla/emSign_ECC")
    conf.write_text(deselected)
    subprocess.run([tmp_path / "bin" / "update-ca-certificates"], check=True)
    if pending == "G3's own line":
        conf.write_text(BULLSEYE_CONF)
    else:
        (tmp_path / "share" / "mozilla" / "Mixed.crt").write_text(
            published_roots()["emSign ECC Root CA - G3"] + self_signed_ca("Other"))
        conf.write_text(deselected + "mozilla/Mixed.crt\n")
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78 and printed_commands(result) == []
    assert "still trusts Comodo AAA Services root." in result.stderr


def test_the_service_is_stopped_before_the_fix_is_worked_out(tmp_path):
    # An interrupted run must not leave it running: main stopped it before printing anything.
    conf, store = bullseye_store(tmp_path)
    calls = tmp_path / "systemctl-calls"
    result = check_before_downloads(tmp_path, [store], cert_file=store, unit=True, prelude=(
        f"CA_CERTIFICATES_CONF={shlex.quote(str(conf))}; "
        f"compromised_conf_lines() {{ echo working-out-the-fix >> {shlex.quote(str(calls))}; }}; "))
    assert result.returncode == 78
    assert systemctl_calls(tmp_path) == ["systemctl stop musegadget.service", "working-out-the-fix"]


def test_a_store_the_check_accepts_gets_no_guidance_work(tmp_path):
    # Debian 12's store passes: the conf is not even read for commands.
    conf, store = bullseye_store(tmp_path)
    conf.write_text(BULLSEYE_CONF.replace("mozilla/Comodo", "!mozilla/Comodo").replace(
        "\nmozilla/emSign_ECC", "\n!mozilla/emSign_ECC"))
    subprocess.run([tmp_path / "bin" / "update-ca-certificates"], check=True)
    mark = tmp_path / "guidance-ran"
    result = check_before_downloads(tmp_path, [store], cert_file=store, unit=True, prelude=(
        f"CA_CERTIFICATES_CONF={shlex.quote(str(conf))}; "
        f"compromised_conf_lines() {{ touch {shlex.quote(str(mark))}; }}; "))
    assert result.returncode == 0, result.stderr
    assert not mark.exists()


def ca_directory(tmp_path, *names):
    """OpenSSL's CA directory as update-ca-certificates makes it: NAME.pem to each file, and a
    hash link to each of those."""
    certs = tmp_path / "certs"
    certs.mkdir()
    for number, name in enumerate(names):
        pem = name.removesuffix(".crt") + ".pem"
        (certs / pem).symlink_to(tmp_path / "share" / "mozilla" / name)
        (certs / f"{number:08x}.0").symlink_to(pem)
    return certs


def test_the_ca_directory_as_update_ca_certificates_makes_it_gets_the_commands_and_they_work(tmp_path):
    conf, store = bullseye_store(tmp_path)
    certs = ca_directory(tmp_path, "Comodo_AAA_Services_root.crt", "emSign_ECC_Root_CA_-_G3.crt", "Fine.crt")
    result = guide_then_check(tmp_path, conf, store, cert_dir=certs)
    assert result.returncode == 78
    assert printed_commands(result) == [g3_and_comodo_sed(conf), UPDATE]
    follow(tmp_path, printed_commands(result))
    assert not (certs / "emSign_ECC_Root_CA_-_G3.pem").exists() and (certs / "Fine.pem").is_symlink()
    again = guide_then_check(tmp_path, conf, store, cert_dir=certs)
    assert again.returncode == 0, again.stderr


@pytest.mark.parametrize("case", ["commented-out line", "PEM put there by hand", "PEM a rehash would index",
                                  "another link to the same file", "a hash link straight to the file"])
def test_a_compromised_root_the_commands_would_leave_in_the_ca_directory_gets_the_general_hint(tmp_path, case):
    # update-ca-certificates removes a link only for a line with a '!': the next run would
    # find G3 there again, so no commands are given.
    conf, store = bullseye_store(tmp_path)
    certs = ca_directory(tmp_path, "Comodo_AAA_Services_root.crt", "emSign_ECC_Root_CA_-_G3.crt")
    if case == "commented-out line":
        conf.write_text(BULLSEYE_CONF.replace("\nmozilla/emSign_ECC", "\n#mozilla/emSign_ECC"))
        subprocess.run([tmp_path / "bin" / "update-ca-certificates"], check=True)
    elif case == "PEM put there by hand":
        (certs / "abcdef01.0").write_text(published_roots()["emSign ECC Root CA - G3"])
    elif case == "PEM a rehash would index":   # openssl rehash links any file of one certificate
        (certs / "saved.pem").write_text(published_roots()["emSign ECC Root CA - G3"])
    elif case == "another link to the same file":   # Debian removes only its own NAME.pem
        (certs / "saved.pem").symlink_to(tmp_path / "share" / "mozilla" / "emSign_ECC_Root_CA_-_G3.crt")
    else:
        (certs / "abcdef01.0").symlink_to(tmp_path / "share" / "mozilla" / "emSign_ECC_Root_CA_-_G3.crt")
    result = guide_then_check(tmp_path, conf, store, cert_dir=certs)
    assert result.returncode == 78 and printed_commands(result) == []
    assert "put '!' in front of its line" in result.stderr


@pytest.mark.parametrize("name", ["Comodo AAA Services root.crt", "Comodo,AAA.crt", "Comodo(AAA).crt"])
def test_a_compromised_root_whose_file_name_debian_links_by_another_gets_the_general_hint(tmp_path, name):
    # update-ca-certificates links Comodo AAA.crt as Comodo_AAA.pem but removes Comodo AAA.pem.
    conf, store = bullseye_store(tmp_path)
    share = tmp_path / "share" / "mozilla"
    (share / "Comodo_AAA_Services_root.crt").rename(share / name)
    conf.write_text(BULLSEYE_CONF.replace("mozilla/Comodo_AAA_Services_root.crt", f"mozilla/{name}"))
    subprocess.run([tmp_path / "bin" / "update-ca-certificates"], check=True)
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78 and printed_commands(result) == []


def test_the_ca_directory_s_own_bundle_and_files_a_rehash_skips_do_not_count(tmp_path):
    # /etc/ssl/certs holds ca-certificates.crt itself, which rehash skips (more than one certificate).
    conf, store = bullseye_store(tmp_path)
    certs = ca_directory(tmp_path, "Comodo_AAA_Services_root.crt", "emSign_ECC_Root_CA_-_G3.crt")
    (certs / "ca-certificates.crt").symlink_to(store)
    (certs / "two.pem").write_text(published_roots()["emSign ECC Root CA - G3"] + self_signed_ca("Other"))
    result = guide_then_check(tmp_path, conf, store, cert_dir=certs)
    assert printed_commands(result) == [g3_and_comodo_sed(conf), UPDATE]


def test_a_store_that_cannot_be_read_gets_no_commands(tmp_path):
    # The commands are for a store that still trusts a compromised root, not one it can't read.
    conf, store = bullseye_store(tmp_path)
    certs = tmp_path / "certs"
    certs.mkdir()
    certs.chmod(0)
    try:
        result = guide_then_check(tmp_path, conf, store, cert_dir=certs)
    finally:
        certs.chmod(0o755)
    if os.geteuid() == 0:
        pytest.skip("root reads it anyway")
    assert result.returncode == 78 and "can't read" in result.stderr and printed_commands(result) == []


def test_a_bundle_that_is_a_fifo_does_not_hang_it(tmp_path):
    conf, store = bullseye_store(tmp_path)
    fifo = tmp_path / "fifo.crt"
    os.mkfifo(fifo)
    result = guide_then_check(tmp_path, conf, store, bundles=[fifo, store])
    assert result.returncode == 78


@pytest.mark.parametrize("deselected", [False, True], ids=["selected", "deselected"])
@pytest.mark.parametrize("applied", [True, False], ids=["applied", "pending"])
def test_a_compromised_root_under_the_local_directory_gets_the_general_hint(tmp_path, deselected, applied):
    # update-ca-certificates adds every .crt under /usr/local/share/ca-certificates back, so the
    # commands could not stop trusting it, and might turn it on: they are not given.
    conf, store = bullseye_store(tmp_path)
    if deselected:
        conf.write_text(BULLSEYE_CONF.replace("\nmozilla/emSign_ECC", "\n!mozilla/emSign_ECC"))
    (tmp_path / "local" / "site").mkdir(parents=True)
    pem = published_roots()["emSign ECC Root CA - G3"]
    (tmp_path / "local" / "site" / "mine.crt").write_text(pem)
    if applied:
        subprocess.run([tmp_path / "bin" / "update-ca-certificates"], check=True)
    result = guide_then_check(tmp_path, conf, store)
    assert result.returncode == 78 and printed_commands(result) == []
    assert "put '!' in front of its line" in result.stderr


def run_distutils(tmp_path, python, *, family="debian", steps="install_distutils", missing=False):
    """Run ``steps`` (install_packages, install_distutils) with a fake apt-get and dpkg-query.

    ``python`` is the code run before the installer's own, in place of the
    system Python's: it fakes that Python's version and modules. With
    ``missing``, dpkg-query finds none of the installer's packages. Returns
    the apt-get calls.
    """
    bin_dir = tmp_path / "bin"
    bin_dir.mkdir()
    (bin_dir / "apt-get").write_text(f'#!/bin/sh\necho "$*" >> {shlex.quote(str(tmp_path / "apt-calls"))}\n')
    (bin_dir / "dpkg-query").write_text("#!/bin/sh\n" + ("" if missing else "echo 'install ok installed'\n"))
    system_python = bin_dir / "python3"
    code = python + 'exec(compile(sys.stdin.read(), "<stdin>", "exec"))\n'
    system_python.write_text(f"#!/bin/sh\nexec {shlex.quote(sys.executable)} -I -c {shlex.quote(code)}\n")
    for path in bin_dir.iterdir():
        path.chmod(0o755)
    script = (f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; DISTRO_FAMILY={family}; SOURCE=/linux; '
              f'SYSTEM_PYTHON={shlex.quote(str(system_python))}; {steps}')
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60,
                            env={**os.environ, "PATH": f"{bin_dir}{os.pathsep}{os.environ['PATH']}"})
    assert result.returncode == 0, result.stderr
    calls = tmp_path / "apt-calls"
    return calls.read_text().splitlines() if calls.exists() else []


# A Python of that version whose distro leaves the choice to pip's default (as Debian's
# does; RHEL's own Python 3.9 sets _PIP_USE_SYSCONFIG).
def python_of(version):
    return f'import sys, sysconfig; vars(sysconfig).pop("_PIP_USE_SYSCONFIG", None); sys.version_info = {version}\n'


PYTHON_39 = python_of((3, 9, 2, "final", 0))
NO_DISTUTILS = 'sys.modules["distutils"] = None\n'
DISTUTILS = ('import types; sys.modules["distutils"] = types.ModuleType("distutils"); '
             'sys.modules["distutils"].__path__ = []; '
             'sys.modules["distutils.dist"] = types.ModuleType("distutils.dist")\n')
INSTALL_DISTUTILS = ["update -qq", "install -y -qq --no-install-recommends python3-distutils"]


@pytest.mark.parametrize("python,family,calls", [
    (PYTHON_39 + NO_DISTUTILS, "debian", INSTALL_DISTUTILS),          # Raspberry Pi OS Bullseye Lite
    (PYTHON_39 + DISTUTILS, "debian", []),
    (PYTHON_39 + NO_DISTUTILS, "fedora", []),
    (python_of((3, 11, 2, "final", 0)) + NO_DISTUTILS, "debian", []),
    ("import sys, sysconfig; sysconfig._PIP_USE_SYSCONFIG = False\n" + NO_DISTUTILS, "debian", INSTALL_DISTUTILS),
], ids=["bullseye-lite", "bullseye-with-distutils", "not-debian", "bookworm", "distro-says-distutils"])
def test_uv_gets_distutils_where_it_reads_python_with_it(tmp_path, python, family, calls):
    assert run_distutils(tmp_path, python, family=family) == calls


def test_distutils_comes_after_the_other_packages_with_one_update(tmp_path):
    # python3 may come with them, so the system Python is asked only after.
    calls = run_distutils(tmp_path, PYTHON_39 + NO_DISTUTILS, steps="install_packages; install_distutils",
                          missing=True)
    assert calls[0] == "update -qq" and calls[1].startswith("install -y -qq --no-install-recommends bluez ")
    assert calls[2:] == INSTALL_DISTUTILS[1:]


# --- Proxy -------------------------------------------------------------------

PROXY = "http://user:p%40ss@proxy.example:3128"


def run_proxy(tmp_path, body, *, openrc=False, dinit=False, fail=None):
    """Run install.sh's proxy and SDK token functions with their files under tmp_path.

    as_root runs commands directly, so this needs no root: install drops -o/-g
    and chown does nothing, each noting what it was asked in ``owners``, and
    tee notes the mode of the file it writes, before writing, in ``modes``.
    install can't copy /dev/stdin over an existing file, like uutils' (Ubuntu
    26.04). With ``openrc``, the proxy goes to the OpenRC conf.d file,
    ``conf.d-musegadget`` under tmp_path; with ``dinit``, to the dinit env
    file, ``etc-musegadget/proxy.env`` under tmp_path; the SDK token goes to
    ``state``. ``fail`` names a command that fails.
    """
    folder = tmp_path / "musegadget.service.d"
    script = f"""
source "{INSTALL_SH}"
as_root() {{ "$@"; }}
openrc_running() {{ {"true" if openrc else "false"}; }}
dinit_running() {{ {"true" if dinit else "false"}; }}
PROXY_CONFD="{tmp_path}/conf.d-musegadget" STATE_DIR="{tmp_path}/state"
PROXY_DINIT_ENV="{tmp_path}/etc-musegadget/proxy.env"
install() {{
    local args=()
    while [ $# -gt 0 ]; do
        case "$1" in -o|-g) echo "install $1 $2" >>"{tmp_path}/owners"; shift 2 ;; *) args+=("$1"); shift ;; esac
    done
    if [ "${{args[${{#args[@]}}-2]}}" = /dev/stdin ] && [ -e "${{args[${{#args[@]}}-1]}}" ]; then
        echo "install: cannot stat '/dev/stdin': No such file or directory" >&2
        return 1
    fi
    command install "${{args[@]}}"
}}
chown() {{ echo "chown $1 ${{2##*/}}" >>"{tmp_path}/owners"; }}
tee() {{ ls -ln -- "$2" | cut -c1-10 >>"{tmp_path}/modes"; command tee "$@"; }}
{f'{fail}() {{ return 1; }}' if fail else ''}
PROXY_DIR="{folder}" PROXY_DROPIN="{folder}/proxy.conf" PROXY_ENV="{folder}/proxy.env"
PROXY="" NO_PROXY_HOSTS="" REMOVE_PROXY=0
{body}
"""
    return subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)


def test_proxy_is_saved_for_the_service_in_a_root_only_file(tmp_path):
    result = run_proxy(tmp_path, f'PROXY="{PROXY}" NO_PROXY_HOSTS="localhost,.lan"; save_proxy')
    assert result.returncode == 0, result.stderr
    folder = tmp_path / "musegadget.service.d"
    env_file, dropin = folder / "proxy.env", folder / "proxy.conf"
    assert env_file.read_text() == f"https_proxy={PROXY}\nno_proxy=localhost,.lan\n"
    assert dropin.read_text() == ("# Written by the musegadget installer (--proxy).\n"
                                  f"[Service]\nEnvironmentFile={env_file}\n")
    assert env_file.stat().st_mode & 0o777 == 0o600
    assert dropin.stat().st_mode & 0o777 == 0o644
    owners = (tmp_path / "owners").read_text().splitlines()
    assert owners[:2] == ["install -o 0", "install -g 0"]   # the folder
    assert [line.rsplit(".", 1)[0] for line in owners[2:]] == ["chown 0:0 .proxy.env", "chown 0:0 .proxy.conf"]
    assert "http://proxy.example:3128" in result.stdout
    assert "p%40ss" not in result.stdout + result.stderr


def prompt_for_token(tmp_path, answers, saved=False):
    state = tmp_path / "state"
    state.mkdir()
    if saved:
        (state / "sdk_token").write_text("mgst_" + "B" * 42 + "w\n")
    script = (f'source "{INSTALL_SH}"; as_root() {{ "$@"; }}; STATE_DIR="{state}"; SDK_TOKEN=""; NO_PAIR=0; '
              'ASSUME_YES=0; prompt_sdk_token; echo "kept: ${SDK_TOKEN:-the saved one}"')
    return in_a_terminal(script, [("SDK token", answer) for answer in answers]).stdout


def test_an_sdk_token_that_isnt_one_is_asked_for_again(tmp_path):
    token = "mgst_" + "A" * 42 + "w"
    output = prompt_for_token(tmp_path, ["0513bfaa8a79ab50542a5850a0e88c0a0b3c9a69", token])
    assert output.count("not valid") == 1 and f"kept: {token}" in output


def test_three_answers_without_a_valid_sdk_token_stop_the_install(tmp_path):
    output = prompt_for_token(tmp_path, ["", "nope", "0513bfaa"])
    assert output.count("not valid") == 3 and "no SDK token, so no pairing" in output and "kept:" not in output


def test_enter_keeps_the_saved_sdk_token(tmp_path):
    assert "kept: the saved one" in prompt_for_token(tmp_path, [""], saved=True)


def test_a_rerun_replaces_the_saved_proxy_and_sdk_token(tmp_path):
    # Each file is written to a new file beside it, readable only by its owner
    # until it's complete, then renamed over the old one: no /dev/stdin copy
    # (uutils' install refuses one over an existing file), nothing left behind.
    for openrc in (False, True):
        result = run_proxy(tmp_path, f"""
PROXY="{PROXY}"; save_proxy; SDK_TOKEN=mgst_first; save_sdk_token
PROXY="http://other.example:8080"; save_proxy; SDK_TOKEN=mgst_second; save_sdk_token
""", openrc=openrc)
        assert result.returncode == 0, result.stderr
        token = tmp_path / "state" / "sdk_token"
        assert token.read_text() == "mgst_second\n" and token.stat().st_mode & 0o777 == 0o600
        if openrc:
            confd = tmp_path / "conf.d-musegadget"
            assert sourced(confd, "https_proxy") == ["http://other.example:8080"]
            assert confd.stat().st_mode & 0o777 == 0o600
        else:
            env_file = tmp_path / "musegadget.service.d" / "proxy.env"
            assert env_file.read_text() == "https_proxy=http://other.example:8080\n"
        assert set((tmp_path / "modes").read_text().split()) == {"-rw-------"}
        leftovers = [p.name for p in tmp_path.rglob(".*") if p.is_file()]
        assert leftovers == []
        assert "mgst_" not in result.stdout + result.stderr


@pytest.mark.parametrize("init", ["systemd", "openrc", "dinit"])
def test_a_rerun_replaces_the_service_file(tmp_path, init):
    unit, template, mode = {
        "systemd": ("musegadget.service", "musegadget.service", 0o644),
        "openrc": ("init.d-musegadget", "musegadget.openrc", 0o755),
        "dinit": ("dinit.d-musegadget", "musegadget.dinit", 0o644),
    }[init]
    unit = tmp_path / unit
    data = INSTALL_SH.parent / "src" / "musegadget" / "data"
    result = run_proxy(tmp_path, f"""
DATA_DIR="{data}" UNIT="{tmp_path}/musegadget.service" OPENRC_UNIT="{tmp_path}/init.d-musegadget"
DINIT_UNIT="{tmp_path}/dinit.d-musegadget"
systemd_running() {{ false; }}
rc-update() {{ :; }}
rc-service() {{ :; }}
dinitctl() {{ echo "$*" >>"{tmp_path}/dinitctl"; }}
RUN_AS=alice; install_service; RUN_AS=bob; install_service
""", openrc=init == "openrc", dinit=init == "dinit")
    assert result.returncode == 0, result.stderr
    text = unit.read_text()
    assert "bob" in text and "alice" not in text and "@RUN_AS@" not in text
    assert unit.stat().st_mode & 0o777 == mode
    assert text == (data / template).read_text().replace("@RUN_AS@", "bob")
    assert [p.name for p in tmp_path.glob(".*") if p.is_file()] == []
    if init == "dinit":
        # The description names the env file, so it exists, empty and root-only.
        env_file = tmp_path / "etc-musegadget" / "proxy.env"
        assert env_file.read_text() == ""
        assert env_file.stat().st_mode & 0o777 == 0o600
        assert [p.name for p in env_file.parent.glob(".*") if p.is_file()] == []
        # The loaded description is reloaded before the restart, so a new
        # account (or proxy) takes effect now, not at the next boot.
        calls = (tmp_path / "dinitctl").read_text().splitlines()
        assert calls[-4:] == ["status musegadget", "reload musegadget", "enable musegadget",
                              "restart musegadget"]


@pytest.mark.parametrize("problem", ["template missing", "unit masked"])
def test_the_service_file_is_left_alone_when_it_cannot_be_replaced(tmp_path, problem):
    data = INSTALL_SH.parent / "src" / "musegadget" / "data"
    unit = tmp_path / "musegadget.service"
    if problem == "unit masked":
        unit.symlink_to(os.devnull)
    else:
        unit.write_text("working unit\n")
        data = tmp_path / "no-data"
    result = run_proxy(tmp_path, f"""
DATA_DIR="{data}" UNIT="{unit}"
systemd_running() {{ false; }}
RUN_AS=bob; install_service; echo "carried on"
""")
    assert result.returncode != 0 and "carried on" not in result.stdout
    if problem == "unit masked":
        assert unit.is_symlink() and os.readlink(unit) == os.devnull
    else:
        assert unit.read_text() == "working unit\n"
    assert [p.name for p in tmp_path.glob(".*") if p.is_file()] == []


def test_a_directory_in_the_files_place_is_refused(tmp_path):
    (tmp_path / "state" / "sdk_token").mkdir(parents=True)
    result = run_proxy(tmp_path, 'SDK_TOKEN=mgst_new; save_sdk_token; echo "carried on"')
    assert result.returncode != 0 and "carried on" not in result.stdout
    assert "it is a directory" in result.stderr
    assert sorted(p.name for p in (tmp_path / "state").rglob("*")) == ["sdk_token"]


@pytest.mark.parametrize("fail", ["tee", "chmod", "mv"])
def test_a_failed_write_keeps_the_old_file_and_leaves_nothing(tmp_path, fail):
    token = tmp_path / "state" / "sdk_token"
    token.parent.mkdir()
    token.write_text("mgst_old\n")
    result = run_proxy(tmp_path, 'SDK_TOKEN=mgst_new; save_sdk_token; echo "carried on"', fail=fail)
    assert result.returncode != 0
    assert "carried on" not in result.stdout
    assert f"couldn't write {token}" in result.stderr
    assert token.read_text() == "mgst_old\n"
    assert sorted(p.name for p in token.parent.iterdir()) == ["sdk_token"]


def test_no_proxy_line_is_left_out_without_hosts(tmp_path):
    result = run_proxy(tmp_path, f'PROXY="{PROXY}"; save_proxy')
    assert result.returncode == 0, result.stderr
    assert (tmp_path / "musegadget.service.d" / "proxy.env").read_text() == f"https_proxy={PROXY}\n"


def test_a_later_run_reuses_the_saved_proxy(tmp_path):
    result = run_proxy(tmp_path, f"""
PROXY="{PROXY}" NO_PROXY_HOSTS="localhost"; save_proxy
PROXY="" NO_PROXY_HOSTS=""; load_saved_proxy
echo "loaded $PROXY $NO_PROXY_HOSTS"
""")
    assert result.returncode == 0, result.stderr
    assert f"loaded {PROXY} localhost" in result.stdout


def test_a_given_proxy_wins_over_the_saved_one(tmp_path):
    result = run_proxy(tmp_path, f"""
PROXY="{PROXY}"; save_proxy
PROXY="http://other.example:8080"; load_saved_proxy
echo "loaded $PROXY"
""")
    assert result.returncode == 0, result.stderr
    assert "loaded http://other.example:8080" in result.stdout


def test_a_run_without_proxy_keeps_the_saved_one(tmp_path):
    result = run_proxy(tmp_path, f'PROXY="{PROXY}"; save_proxy; PROXY=""; save_proxy')
    assert result.returncode == 0, result.stderr
    assert (tmp_path / "musegadget.service.d" / "proxy.env").read_text() == f"https_proxy={PROXY}\n"


def test_proxy_none_removes_the_saved_proxy(tmp_path):
    result = run_proxy(tmp_path, f'PROXY="{PROXY}"; save_proxy; PROXY="" REMOVE_PROXY=1; save_proxy')
    assert result.returncode == 0, result.stderr
    assert not (tmp_path / "musegadget.service.d").exists()
    assert "connects directly" in result.stdout


def test_a_tampered_saved_proxy_stops_the_installer(tmp_path):
    folder = tmp_path / "musegadget.service.d"
    folder.mkdir()
    (folder / "proxy.env").write_text("https_proxy=socks5://proxy.example:1080\n")
    result = run_proxy(tmp_path, 'load_saved_proxy; echo "carried on"')
    assert result.returncode != 0
    assert "carried on" not in result.stdout
    assert "saved proxy" in result.stderr and "is not valid" in result.stderr


# Valid, and each of & ; ( ) would end or break an unquoted shell assignment.
OPENRC_PROXY = "http://user:p&ss;(x)@proxy.example:3128"


def sourced(path, *names):
    """The values these variables get when a shell sources ``path``, as openrc-run does."""
    printed = " ".join(f'"${name}"' for name in names)
    result = subprocess.run(["sh", "-c", f'. "$1"; printf "%s\\n" {printed}', "sh", str(path)],
                            capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    return result.stdout.splitlines()


def test_openrc_service_gets_the_proxy_exactly_as_given(tmp_path):
    ran = tmp_path / "ran"
    no_proxy = f"localhost;:>{ran}"
    result = run_proxy(tmp_path, f"PROXY='{OPENRC_PROXY}' NO_PROXY_HOSTS='{no_proxy}'; save_proxy", openrc=True)
    assert result.returncode == 0, result.stderr
    confd = tmp_path / "conf.d-musegadget"
    assert confd.stat().st_mode & 0o777 == 0o600
    assert sourced(confd, "https_proxy", "no_proxy") == [OPENRC_PROXY, no_proxy]
    assert not ran.exists()
    assert not (tmp_path / "musegadget.service.d").exists()


def test_openrc_saved_proxy_is_read_back_exactly(tmp_path):
    result = run_proxy(tmp_path, f"""
PROXY='{OPENRC_PROXY}' NO_PROXY_HOSTS="localhost,.lan"; save_proxy
PROXY="" NO_PROXY_HOSTS=""; load_saved_proxy
echo "loaded $PROXY $NO_PROXY_HOSTS"
""", openrc=True)
    assert result.returncode == 0, result.stderr
    assert f"loaded {OPENRC_PROXY} localhost,.lan" in result.stdout


def test_openrc_conf_d_file_of_your_own_is_not_a_saved_proxy(tmp_path):
    confd = tmp_path / "conf.d-musegadget"
    confd.write_text('rc_need="net.wlan0"\n')
    result = run_proxy(tmp_path, 'load_saved_proxy; PROXY="" REMOVE_PROXY=1; save_proxy; echo "carried on [$PROXY]"',
                       openrc=True)
    assert result.returncode == 0, result.stderr
    assert "carried on []" in result.stdout
    assert "connects directly" not in result.stdout
    assert confd.read_text() == 'rc_need="net.wlan0"\n'


@pytest.mark.parametrize("kind", ["file", "symlink", "copied stanza"])
def test_openrc_proxy_never_replaces_a_conf_d_file_of_your_own(tmp_path, kind):
    confd, own = tmp_path / "conf.d-musegadget", tmp_path / "admin-conf"
    text = 'rc_need="net.wlan0"\n'
    if kind == "copied stanza":     # the installer's lines, below the admin's own
        text += "# Written by the musegadget installer (--proxy).\nhttps_proxy='http://old.example:3128'\n"
    own.write_text(text)
    if kind == "symlink":
        confd.symlink_to(own)
    else:
        own.rename(confd)
    for step in ("check_proxy_confd", "save_proxy", 'PROXY="" REMOVE_PROXY=1; save_proxy'):
        result = run_proxy(tmp_path, f'PROXY="{PROXY}"; {step}; echo "carried on [$PROXY]"', openrc=True)
        if "REMOVE_PROXY" in step:      # --proxy none leaves it alone
            assert result.returncode == 0, result.stderr
            assert "connects directly" not in result.stdout
            continue
        assert result.returncode != 0
        assert "carried on" not in result.stdout
        assert f"{confd} wasn't written by this installer" in result.stderr
        assert "p%40ss" not in result.stdout + result.stderr
    assert confd.is_symlink() is (kind == "symlink")
    assert confd.read_text() == text


def test_openrc_proxy_accepts_the_installers_own_conf_d_file(tmp_path):
    result = run_proxy(tmp_path, f'PROXY="{PROXY}"; save_proxy; PROXY="http://other.example:8080"; '
                                 'check_proxy_confd; echo "carried on"', openrc=True)
    assert result.returncode == 0, result.stderr
    assert "carried on" in result.stdout


# main()'s first step that changes the system, install_packages, only notes that it was reached and stops the
# installer. Shell functions, not files on PATH, so nothing on the host can stand in for them.
def stub_steps(tmp_path, uname=None):
    logs = tmp_path / "logs"
    logs.mkdir()
    stubs = f'LOGS="{logs}"\n'
    stubs += 'install_packages() { echo "install_packages" >>"$LOGS/changes"; exit 1; }\n'
    stubs += "sudo() { return 1; }\n"   # elevation is as_root's, which runs directly
    if uname:
        stubs += f"uname() {{ echo {uname}; }}\n"
    return stubs


def run_main(tmp_path, args, *, uname=None):
    """Runs install.sh's main() as on an OpenRC system, in run_proxy's sandbox, up to install_packages."""
    tools = stub_steps(tmp_path, uname)
    account = "nobody" if os.geteuid() == 0 else pwd.getpwuid(os.geteuid()).pw_name
    command = " ".join(shlex.quote(arg) for arg in [*args, "--yes", "--run-as", account])
    result = run_proxy(tmp_path, f'{tools}main {command}; echo "carried on"', openrc=True)
    changes = tmp_path / "logs" / "changes"
    return result, changes.read_text().splitlines() if changes.exists() else []


def written(tmp_path):
    """Every file under tmp_path but the stubs' log, with its contents."""
    return {str(p.relative_to(tmp_path)): p.read_bytes() for p in tmp_path.rglob("*")
            if p.is_file() and p.relative_to(tmp_path).parts[0] != "logs"}


@pytest.fixture
def host_checks_out(tmp_path_factory):
    # main() checks the system it runs on, through its /etc/os-release.
    tmp_path = tmp_path_factory.mktemp("check-system")
    probe = run_proxy(tmp_path, f'{stub_steps(tmp_path)}check_system; echo "carried on"', openrc=True)
    if "carried on" not in probe.stdout:
        pytest.skip(f"install.sh doesn't install on this host: {probe.stderr.strip()}")


OWN_CONFD = "# Written by the musegadget installer (--proxy).\nhttps_proxy='http://old.example:3128'\n"


@pytest.mark.parametrize("confd,args,refusal", [
    ('rc_need="net.wlan0"\n', ["--proxy", PROXY], "wasn't written by this installer"),
    ("# Written by the musegadget installer (--proxy).\nhttps_proxy='socks5://proxy.example:1080'\n", [],
     "is not valid"),
    (None, ["--proxy", PROXY], "runs on Linux"),
], ids=["conf.d file of your own", "tampered saved proxy", "not Linux"])
def test_openrc_install_stops_before_changing_anything(tmp_path, host_checks_out, confd, args, refusal):
    confd_path = tmp_path / "conf.d-musegadget"
    if confd is not None:
        confd_path.write_text(confd)
    before = written(tmp_path)
    result, changes = run_main(tmp_path, args, uname="FreeBSD" if refusal == "runs on Linux" else None)
    assert result.returncode != 0 and "carried on" not in result.stdout
    assert refusal in result.stderr
    assert changes == []
    assert written(tmp_path) == before
    assert "p%40ss" not in result.stdout + result.stderr


@pytest.mark.parametrize("confd", [None, OWN_CONFD], ids=["no conf.d file", "the installer's own"])
def test_openrc_install_with_a_proxy_carries_on_to_the_packages(tmp_path, host_checks_out, confd):
    confd_path = tmp_path / "conf.d-musegadget"
    if confd is not None:
        confd_path.write_text(confd)
    result, changes = run_main(tmp_path, ["--proxy", PROXY])
    assert changes == ["install_packages"], result.stdout + result.stderr
    assert "carried on" not in result.stdout   # the stub stopped it there
    assert written(tmp_path) == ({"conf.d-musegadget": confd.encode()} if confd else {})


def test_openrc_proxy_none_removes_the_saved_proxy(tmp_path):
    result = run_proxy(tmp_path, f'PROXY="{PROXY}"; save_proxy; PROXY="" REMOVE_PROXY=1; save_proxy', openrc=True)
    assert result.returncode == 0, result.stderr
    assert not (tmp_path / "conf.d-musegadget").exists()
    assert "connects directly" in result.stdout


# --- Proxy on dinit ------------------------------------------------------------

def test_dinit_service_gets_the_proxy_exactly_as_given(tmp_path):
    result = run_proxy(tmp_path, f'PROXY="{PROXY}" NO_PROXY_HOSTS="localhost,.lan"; save_proxy', dinit=True)
    assert result.returncode == 0, result.stderr
    env_file = tmp_path / "etc-musegadget" / "proxy.env"
    assert env_file.stat().st_mode & 0o777 == 0o600
    assert env_file.read_text() == f"https_proxy={PROXY}\nno_proxy=localhost,.lan\n"
    assert not (tmp_path / "musegadget.service.d").exists()
    assert not (tmp_path / "conf.d-musegadget").exists()


def test_dinit_saved_proxy_is_read_back_exactly(tmp_path):
    result = run_proxy(tmp_path, f"""
PROXY="{PROXY}" NO_PROXY_HOSTS="localhost,.lan"; save_proxy
PROXY="" NO_PROXY_HOSTS=""; load_saved_proxy
echo "loaded $PROXY $NO_PROXY_HOSTS"
""", dinit=True)
    assert result.returncode == 0, result.stderr
    assert f"loaded {PROXY} localhost,.lan" in result.stdout


def test_dinit_proxy_none_empties_but_keeps_the_env_file(tmp_path):
    # The service description names the env file; removing it would stop
    # the service loading, so the removal leaves it empty instead.
    result = run_proxy(tmp_path, f'PROXY="{PROXY}"; save_proxy; PROXY="" REMOVE_PROXY=1; save_proxy', dinit=True)
    assert result.returncode == 0, result.stderr
    env_file = tmp_path / "etc-musegadget" / "proxy.env"
    assert env_file.exists()
    assert env_file.read_text() == ""
    assert "connects directly" in result.stdout


def test_dinit_empty_env_file_is_no_saved_proxy(tmp_path):
    # The env file stays, empty, while there is no proxy: a later run
    # without --proxy connects directly instead of stopping.
    env_dir = tmp_path / "etc-musegadget"
    env_dir.mkdir()
    (env_dir / "proxy.env").write_text("")
    result = run_proxy(tmp_path, 'load_saved_proxy; echo "carried on [$PROXY]"', dinit=True)
    assert result.returncode == 0, result.stderr
    assert "carried on []" in result.stdout


def run_as_root_with_proxy(tmp_path, uid, elevate="sudo"):
    script = f"""
source "{INSTALL_SH}"
id() {{ if [ "$1" = -u ]; then echo {uid}; else command id "$@"; fi; }}
sudo() {{ shift; "$@"; }}   # --preserve-env=...: the kept variables reach the command
ELEVATE={elevate}
PROXY="{PROXY}" NO_PROXY_HOSTS="localhost"
as_root sh -c 'echo "proxy=$https_proxy/$http_proxy no_proxy=$no_proxy"'
"""
    return subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60,
                          env={k: v for k, v in os.environ.items() if "proxy" not in k.lower()})


@pytest.mark.parametrize("uid", [0, 1000])
def test_root_commands_get_the_proxy(tmp_path, uid):
    # Run as root (sudo bash install.sh) as well as through sudo.
    result = run_as_root_with_proxy(tmp_path, uid)
    assert result.returncode == 0, result.stderr
    assert f"proxy={PROXY}/{PROXY} no_proxy=localhost" in result.stdout


def test_a_proxy_is_never_handed_to_doas(tmp_path):
    result = run_as_root_with_proxy(tmp_path, 1000, elevate="doas")
    assert result.returncode != 0
    assert "proxy=" not in result.stdout and "doas" in result.stderr


# --- BlueZ on OpenRC ---------------------------------------------------------

def turn_off_bluez_battery_openrc(tmp_path, text=None):
    """Run disable_bluez_battery_openrc on tmp_path/bluetooth, first holding ``text`` if given."""
    confd = tmp_path / "bluetooth"
    if text is not None:
        confd.write_text(text)
    script = f"""
source "{INSTALL_SH}"
as_root() {{ "$@"; }}
rc-service() {{ echo "rc-service $*"; }}
BLUEZ_CONFD="{confd}"
disable_bluez_battery_openrc
"""
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    return result.stdout, confd


@pytest.mark.parametrize("text,expected", [
    (None, "--noplugin=battery"),
    ('#BLUETOOTH_OPTS="-E"\n', "--noplugin=battery"),  # Gentoo's own file
    ('BLUETOOTH_OPTS="-E"\n', "-E --noplugin=battery"),
    ("BLUETOOTH_OPTS='-E --noplugin=sap'\n", "-E --noplugin=sap,battery"),
    ('BLUETOOTH_OPTS="-P sap"\n', "-P sap,battery"),
    ('BLUETOOTH_OPTS="-d"\nBLUETOOTH_OPTS="-E"\n', "-E --noplugin=battery"),  # the shell keeps the last
    ('export BLUETOOTH_OPTS="--noplugin=sap"\n', "--noplugin=sap,battery"),
])
def test_openrc_bluez_battery_plugin_is_turned_off_keeping_other_options(tmp_path, text, expected):
    out, confd = turn_off_bluez_battery_openrc(tmp_path, text)
    assert sourced(confd, "BLUETOOTH_OPTS") == [expected]
    assert "rc-service bluetooth restart" in out
    out, confd = turn_off_bluez_battery_openrc(tmp_path)
    assert sourced(confd, "BLUETOOTH_OPTS") == [expected]
    assert "rc-service" not in out  # nothing changed, so BlueZ isn't restarted


@pytest.mark.parametrize("text", ['BLUETOOTH_OPTS="$EXTRA -E"\n', "BLUETOOTH_OPTS=-E # experimental\n"])
def test_openrc_bluez_options_it_cannot_rewrite_are_left_alone(tmp_path, text):
    out, confd = turn_off_bluez_battery_openrc(tmp_path, text)
    assert confd.read_text() == text
    assert "rc-service" not in out


# --- BlueZ on dinit ------------------------------------------------------------

DINIT_BLUETOOTHD = """type = process
command = /usr/lib/bluetooth/bluetoothd -n
smooth-recovery = true
logfile = /var/log/bluetoothd.log
depends-on: dbus
"""


def turn_off_bluez_battery_dinit(tmp_path, system_text=None, own_text=None):
    """Run disable_bluez_battery_dinit with the system description holding
    ``system_text`` and any admin override holding ``own_text``."""
    unit = tmp_path / "bluetoothd"
    system = tmp_path / "bluetoothd.system"
    if system_text is not None:
        system.write_text(system_text)
    if own_text is not None:
        unit.write_text(own_text)
    script = f"""
source "{INSTALL_SH}"
as_root() {{ "$@"; }}
dinitctl() {{ echo "dinitctl $*"; }}
BLUEZ_DINIT="{unit}"
BLUEZ_DINIT_SYSTEM="{system}"
disable_bluez_battery_dinit
"""
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    return result.stdout, unit


def test_dinit_bluez_battery_plugin_is_turned_off_keeping_the_description(tmp_path):
    out, unit = turn_off_bluez_battery_dinit(tmp_path, DINIT_BLUETOOTHD)
    text = unit.read_text()
    assert text.startswith("# Written by the musegadget installer")
    assert "command = /usr/lib/bluetooth/bluetoothd -n --noplugin=battery" in text
    assert "depends-on: dbus" in text
    assert "logfile = /var/log/bluetoothd.log" in text
    # A restart alone would run the description dinit already loaded.
    assert "dinitctl reload bluetoothd\ndinitctl restart bluetoothd" in out
    out, unit = turn_off_bluez_battery_dinit(tmp_path)
    assert "dinitctl" not in out  # already off, so BlueZ isn't restarted


def test_dinit_bluez_battery_merges_with_other_noplugin_names(tmp_path):
    system = DINIT_BLUETOOTHD.replace("bluetoothd -n", "bluetoothd -n --noplugin=sap")
    out, unit = turn_off_bluez_battery_dinit(tmp_path, system)
    assert "command = /usr/lib/bluetooth/bluetoothd -n --noplugin=sap,battery" in unit.read_text()
    # A restart alone would run the description dinit already loaded.
    assert "dinitctl reload bluetoothd\ndinitctl restart bluetoothd" in out


def test_dinit_bluez_override_of_your_own_is_kept_for_uninstall(tmp_path):
    own = DINIT_BLUETOOTHD.replace("logfile = /var/log/bluetoothd.log", "logfile = /var/log/my-bluetooth.log")
    out, unit = turn_off_bluez_battery_dinit(tmp_path, DINIT_BLUETOOTHD, own)
    text = unit.read_text()
    assert "command = /usr/lib/bluetooth/bluetoothd -n --noplugin=battery" in text
    assert "logfile = /var/log/my-bluetooth.log" in text
    assert (tmp_path / "bluetoothd.pre-musegadget").read_text() == own


def test_dinit_bluez_command_it_cannot_rewrite_is_left_alone(tmp_path):
    quoted = DINIT_BLUETOOTHD.replace("/usr/lib/bluetooth/bluetoothd -n", '"/usr/lib/bluetooth/bluetoothd" -n')
    out, unit = turn_off_bluez_battery_dinit(tmp_path, quoted)
    assert not unit.exists()
    assert "dinitctl" not in out


@pytest.mark.parametrize("url,valid", [
    ("http://proxy.example:3128", True),
    ("http://user:p%40ss@10.0.0.1:8080", True),
    ("http://[2001:db8::1]:3128", True),
    ("https://proxy.example:3128", False),
    ("socks5://proxy.example:1080", False),
    ("proxy.example:3128", False),
    ("http://", False),
    ("http://proxy.example:3128 extra", False),
    ('http://proxy.example:3128"', False),
    ("http://user:pa$s@proxy.example", False),
    (r"http://user:pa\ss@proxy.example", False),
    ("http://proxy.example:3128\nEvil=1", False),
    ("http://proxy.example:3128/", True),
    ("http://user:pw@proxy.example:3128/path", False),
    ("http://proxy.example:3128?x=1", False),
    ("http://proxy.example:3128#x", False),
    ("http:///", False),
    ("http://proxy.example", False),
    ("http://user:pw@proxy.example", False),
    ("http://[2001:db8::1]", False),
])
def test_valid_proxy(url, valid):
    script = f'source "{INSTALL_SH}"; valid_proxy {shlex.quote(url)} && echo valid || echo invalid'
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True)
    assert result.stdout.strip() == ("valid" if valid else "invalid")


@pytest.mark.parametrize("proxy,no_proxy,expected", [
    (PROXY, "localhost", f"{PROXY}|{PROXY}|localhost"),
    (PROXY, "", f"{PROXY}|{PROXY}|unset"),
    ("", "", "unset|unset|unset"),
])
def test_root_commands_get_the_proxy_through_sudo(proxy, no_proxy, expected):
    # The sudo stand-in clears the environment, as sudo's env_reset does, keeps
    # what --preserve-env names, and shows its command line on stderr.
    script = f"""
source "{INSTALL_SH}"
id() {{ echo 1000; }}
sudo() {{
    echo "sudo $*" >&2
    local keep=() names=() name
    case "$1" in --preserve-env=*) IFS=, read -ra names <<<"${{1#--preserve-env=}}"; shift ;; esac
    for name in ${{names[@]+"${{names[@]}}"}}; do keep+=("$name=${{!name}}"); done
    env -i PATH="$PATH" ${{keep[@]+"${{keep[@]}}"}} "$@"
}}
export https_proxy=http://leaked.example:1 http_proxy=http://leaked.example:1
PROXY="{proxy}" NO_PROXY_HOSTS="{no_proxy}"
as_root sh -c 'echo "${{http_proxy-unset}}|${{https_proxy-unset}}|${{no_proxy-unset}}"'
"""
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == expected
    assert "p%40ss" not in result.stderr


def test_root_commands_elevate_through_doas_without_a_proxy():
    # The doas stand-in clears the environment, as doas does, and shows its
    # command line on stderr.
    script = f"""
source "{INSTALL_SH}"
id() {{ echo 1000; }}
ELEVATE=doas
doas() {{
    echo "doas $*" >&2
    env -i PATH="$PATH" "$@"
}}
export https_proxy=http://leaked.example:1 http_proxy=http://leaked.example:1
PROXY="" NO_PROXY_HOSTS=""
as_root sh -c 'echo "${{http_proxy-unset}}|${{https_proxy-unset}}|${{no_proxy-unset}}"'
"""
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "unset|unset|unset"


def test_a_proxy_is_refused_through_doas_rather_than_leaked():
    # doas has no --preserve-env, and the only other way through is the
    # command line, which ps and doas's own log can read; the URL can hold
    # a password. So the installer refuses, and the password never appears.
    script = f"""
source "{INSTALL_SH}"
id() {{ echo 1000; }}
ELEVATE=doas
doas() {{ echo "doas $*" >&2; "$@"; }}
PROXY="{PROXY}" NO_PROXY_HOSTS="localhost"
as_root true
echo "not reached"
"""
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.returncode != 0
    assert "not reached" not in result.stdout
    assert "through doas" in result.stderr
    assert "p%40ss" not in result.stderr


@pytest.mark.parametrize("args,message", [
    (["--proxy", "socks5://proxy.example:1080"], "--proxy needs an http:// URL"),
    (["--proxy", "http://proxy.example:3128", "--no-proxy", "a b"], "--no-proxy needs a comma-separated"),
    (["--no-proxy", "localhost"], "--no-proxy goes with --proxy."),
    (["--proxy", "none", "--no-proxy", "localhost"], "not --proxy none"),
])
def test_bad_proxy_options_stop_before_anything_runs(args, message):
    # Checked before the installer asks for sudo or reads the system.
    result = subprocess.run(["bash", str(INSTALL_SH), *args], capture_output=True, text=True, timeout=60)
    assert result.returncode != 0
    assert message in result.stderr


def test_main_saves_the_proxy_before_the_service_starts():
    text = INSTALL_SH.read_text()
    main = text.split("\nmain() {", 1)[1]
    steps = ("load_saved_proxy", "check_system", "install_packages", "install_uv",
             "save_proxy", "install_service", "pair")
    order = [main.index(f"\n    {step}\n") for step in steps]
    assert order == sorted(order)
    uninstall = text.split("\nuninstall() {", 1)[1].split("\n}\n", 1)[0]
    assert "\n    remove_proxy\n" in uninstall


# --- Chimera userland ----------------------------------------------------------

# chimerautils' stat, from FreeBSD: -f takes the format, and there is no -c.
BSD_STAT = """#!/bin/sh
for arg in "$@"; do
    case "$arg" in -c*) echo "stat: illegal option -- c" >&2
        echo "usage: stat [-FHLnq] [-f format | -l | -r | -s | -x] [-t timefmt] [file|handle ...]" >&2
        exit 1 ;;
    esac
done
exec /usr/bin/stat "$@"
"""


def root_only_dir(tmp_path, path):
    bin_dir = tmp_path / "bin"
    bin_dir.mkdir(exist_ok=True)
    (bin_dir / "stat").write_text(BSD_STAT)
    (bin_dir / "stat").chmod(0o755)
    script = f"""
source "{INSTALL_SH}"
as_root() {{ "$@"; }}
SYSTEM_PYTHON="{sys.executable}" PATH="{bin_dir}:$PATH"
root_only_dir "{path}" && echo yes || echo no
"""
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    return result.stdout.strip()


def test_prefix_directories_are_judged_alike_on_a_bsd_userland(tmp_path):
    shared = tmp_path / "shared"
    shared.mkdir()
    shared.chmod(0o775)
    (tmp_path / "link").symlink_to("/")
    assert root_only_dir(tmp_path, "/") == "yes"
    assert root_only_dir(tmp_path, shared) == "no"
    assert root_only_dir(tmp_path, tmp_path / "link") == "no"


@pytest.mark.parametrize("conf,admin", [("permit nopass nobody\n", True), ("permit :wheel\n", False)])
def test_doas_rights_in_a_root_only_config_are_named(tmp_path, conf, admin):
    doas_conf = tmp_path / "doas.conf"
    doas_conf.write_text(conf)
    doas_conf.chmod(0)
    script = f"""
source "{INSTALL_SH}"
DOAS_CONF="{doas_conf}" ELEVATE=doas ASSUME_YES=1 RUN_AS=nobody
# Only root can read the config.
as_root() {{ chmod 600 "$DOAS_CONF"; "$@"; local status=$?; chmod 000 "$DOAS_CONF"; return $status; }}
choose_account
"""
    result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert ("administrator (doas) rights" in result.stdout) == admin


def test_every_init_starts_musegadget_after_bluez():
    data = INSTALL_SH.parent / "src/musegadget/data"
    assert re.search(r"^After=.*\bbluetooth\.target\b", (data / "musegadget.service").read_text(), re.M)
    assert re.search(r"^\s*after\b.*\bbluetooth\b", (data / "musegadget.openrc").read_text(), re.M)
    assert re.search(r"^(after|waits-for|depends-on)\s*[:=]\s*bluetoothd\s*$",
                     (data / "musegadget.dinit").read_text(), re.M)


# --- macOS ---------------------------------------------------------------------

def toy_musegadget(tmp_path, log, extra=None):
    """A wheel named musegadget whose command notes how it was run, in ``log``, with the files the installer reads
    (and ``extra`` ones)."""
    files = {**(extra or {}),
        "musegadget/__init__.py": "",
        "musegadget/cli.py": f"import sys\ndef main():\n    open({str(log)!r}, 'a').write(' '.join(['musegadget'] + sys.argv[1:]) + '\\n')\n",
        "musegadget/tls.py": "def trust_store_problem():\n    return None\ndef trust_store_warning():\n    return None\n",
        "musegadget/data/requirements.lock": "# nothing to install\n",
        "musegadget/data/requirements-macos.lock": "# nothing to install\n",
        "musegadget-0.1.0.dist-info/METADATA": "Metadata-Version: 2.1\nName: musegadget\nVersion: 0.1.0\n",
        "musegadget-0.1.0.dist-info/WHEEL": "Wheel-Version: 1.0\nGenerator: test\nRoot-Is-Purelib: true\nTag: py3-none-any\n",
        "musegadget-0.1.0.dist-info/entry_points.txt": "[console_scripts]\nmusegadget = musegadget.cli:main\n",
    }

    def digest(text):
        return base64.urlsafe_b64encode(hashlib.sha256(text.encode()).digest()).rstrip(b"=").decode()

    record = "".join(f"{name},sha256={digest(text)},{len(text.encode())}\n" for name, text in files.items())
    files["musegadget-0.1.0.dist-info/RECORD"] = record + "musegadget-0.1.0.dist-info/RECORD,,\n"
    wheel = tmp_path / "musegadget-0.1.0-py3-none-any.whl"
    with zipfile.ZipFile(wheel, "w") as archive:
        for name, text in files.items():
            archive.writestr(name, text)
    return wheel


def run_mac(tmp_path, args, *, before="", after="", launchctl='echo "$*" >> "$MARKS/launchctl"', answers=()):
    """Runs install.sh's main() as a Mac's user does, with HOME in tmp_path and no network: uname says
    Darwin, launchctl and tccutil note how they ran in $MARKS, security keeps one Keychain item there, and
    sudo notes it was asked and fails. This test's Python, with a clean trust store of its own, is the
    system Python; it makes real venvs, and pip installs ``--from`` into them. ``after`` runs once main
    returns. With ``answers``, (prompt, reply) pairs, it runs in a terminal and gives each reply once its prompt
    shows."""
    home, marks, bin_dir = tmp_path / "home", tmp_path / "marks", tmp_path / "bin"
    for directory in (home, marks, bin_dir):
        directory.mkdir(exist_ok=True)
    for name, body in (("uname", "echo Darwin"), ("xcode-select", "echo /Library/Developer/CommandLineTools"),
                       ("launchctl", launchctl), ("tccutil", 'echo "$*" >> "$MARKS/tccutil"'),
                       ("sudo", 'echo "$*" >> "$MARKS/sudo"; exit 1'), ("getconf", 'echo "$HOME/T/"'),
                       ("security", 'echo "$*" >> "$MARKS/security"\ncase "$1" in\n'
                                    '  delete-generic-password) rm -f "$MARKS/item" ;;\n'
                                    '  find-generic-password) [ -f "$MARKS/item" ] ;;\nesac')):
        (bin_dir / name).write_text(f"#!/bin/sh\n{body}\n")
        (bin_dir / name).chmod(0o755)
    python = tmp_path / "python3"
    python.write_text(
        f"#!/bin/sh\nexport SSL_CERT_FILE={shlex.quote(str(bundle(tmp_path, 'cert.pem', self_signed_ca('Mac'))))}\n"
        f'exec {shlex.quote(sys.executable)} "$@"\n')
    python.chmod(0o755)
    script = f"""
set -u
export HOME={shlex.quote(str(home))} MARKS={shlex.quote(str(marks))} PATH={shlex.quote(str(bin_dir))}:"$PATH"
(
unset PYTHONPATH
source "{INSTALL_SH}"
SYSTEM_PYTHON={python} MACOS_CA_BUNDLE={tmp_path}/no-such-bundle
{before}
# As the installer runs: errexit stays on inside main (a && after it would turn it off).
set +e
(set -e; main {" ".join(shlex.quote(arg) for arg in args)})
[ $? = 0 ] && echo "installed" || echo "not installed"
set -e
{after}
)
for f in "$MARKS"/*; do [ -e "$f" ] && sed "s|^|ran:${{f##*/}}: |" "$f"; done
"""
    if not answers:
        return subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=300)
    return in_a_terminal(script, answers)


def in_a_terminal(script, answers):
    """Runs the bash script in a terminal, giving each (prompt, reply) answer's reply once its prompt shows; the
    output, stdout and stderr together, is both the result's stdout and its stderr."""
    pid, fd = pty.fork()
    if pid == 0:
        os.execvp("bash", ["bash", "-c", script])
    output, pending, deadline = "", list(answers), time.monotonic() + 300
    while time.monotonic() < deadline:
        if pending and pending[0][0] in output.rsplit("\n", 1)[-1]:
            os.write(fd, pending.pop(0)[1].encode() + b"\n")
        if not select.select([fd], [], [], 1)[0]:
            continue
        try:
            data = os.read(fd, 65536)
        except OSError:   # the terminal closed: the script is done
            break
        if not data:
            break
        output += data.decode(errors="replace").replace("\r\n", "\n")
    os.close(fd)   # hangs up on a script still waiting for a reply it won't get
    done, status = os.waitpid(pid, os.WNOHANG)
    if not done:
        os.kill(pid, signal.SIGKILL)
        status = os.waitpid(pid, 0)[1]
    return subprocess.CompletedProcess(script, os.waitstatus_to_exitcode(status), output, output)


MAC_HOME = "Library/Application Support/musegadget"   # under HOME
MAC_TOKEN = "mgst_" + "A" * 42 + "w"
# config's SDK token functions, over a file standing in for the Keychain item.
KEYCHAIN = {"musegadget/config.py": """import os, re
ITEM = os.path.join(os.environ["MARKS"], "item")
open(os.path.join(os.environ["MARKS"], "settings"), "a").write(" ".join(
    os.environ.get(name, "-") for name in ("MUSEGADGET_STATE_DIR", "MUSEGADGET_CUSTOM_SERVER_HOSTS")) + "\\n")
def sdk_token():
    return open(ITEM).read().strip() if os.path.exists(ITEM) else None
def save_sdk_token(token):
    if not re.fullmatch(r"mgst_[A-Za-z0-9_-]{43}", token):
        raise ValueError("the SDK token is not valid")
    open(ITEM, "w").write(token)
"""}
needs_a_user = pytest.mark.skipif(os.geteuid() == 0, reason="a Mac installs in a user's own account")
# Runs the LaunchAgent's program as launchd would (without "run": the toy notes it).
RUN_AGENT = """
"$(python3 -c 'import plistlib, sys; print(plistlib.load(open(sys.argv[1], "rb"))["ProgramArguments"][0])' \
    "$HOME/Library/LaunchAgents/musegadget.plist")" run && echo "agent program ran"
"""


@needs_a_user
def test_a_mac_installs_in_the_users_own_account_as_a_launch_agent_with_no_sudo(tmp_path):
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget", KEYCHAIN)
    result = run_mac(tmp_path, ["--yes", "--from", str(wheel)],
                     before=f'echo {MAC_TOKEN} > "$MARKS/item"; export MUSEGADGET_STATE_DIR="$HOME/elsewhere" '
                            'MUSEGADGET_CUSTOM_SERVER_HOSTS=1',
                     after=RUN_AGENT)
    home = tmp_path / "home"
    program, log = f"{home}/{MAC_HOME}/venv/bin/musegadget", f"{home}/Library/Logs/musegadget.log"

    assert "installed" in result.stdout.splitlines(), result.stdout + result.stderr
    with open(home / "Library/LaunchAgents/musegadget.plist", "rb") as f:
        assert plistlib.load(f) == {"Label": "musegadget", "ProgramArguments": [program, "run"], "RunAtLoad": True,
                                    "KeepAlive": True, "StandardOutPath": log, "StandardErrorPath": log}
    assert f"bootstrap gui/{os.getuid()} {home}/Library/LaunchAgents/musegadget.plist" in ran(result, "launchctl")
    assert os.readlink(home / ".local/bin/musegadget") == program
    # The identity is made once, before the agent and pairing could both make it.
    assert ran(result, "musegadget") == ["musegadget info", "musegadget pair", "musegadget info", "musegadget run"]
    assert "agent program ran" in result.stdout and ran(result, "sudo") == []
    # The agent doesn't get this shell's musegadget settings, so what the installer runs doesn't either.
    assert set(ran(result, "settings")) == {"- -"}


@needs_a_user
def test_a_mac_install_asks_again_for_a_token_that_isnt_one_and_keeps_the_one_that_is(tmp_path):
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget", KEYCHAIN)
    result = run_mac(tmp_path, ["--from", str(wheel)], answers=[
        ("Continue?", "y"), ("SDK token", "0513bfaa8a79ab50542a5850a0e88c0a0b3c9a69"), ("SDK token", MAC_TOKEN)])
    assert "installed" in result.stdout.splitlines(), result.stdout
    assert result.stdout.count("not valid") == 1 and MAC_TOKEN not in result.stdout.split("\nran:")[0]
    assert (tmp_path / "marks" / "item").read_text() == MAC_TOKEN and "musegadget pair" in ran(result, "musegadget")


@needs_a_user
def test_a_mac_install_without_a_valid_token_after_three_tries_stops_before_pairing(tmp_path):
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget", KEYCHAIN)
    result = run_mac(tmp_path, ["--from", str(wheel)], answers=[
        ("Continue?", "y"), ("SDK token", ""), ("SDK token", "nope"), ("SDK token", "0513bfaa")])
    assert "not installed" in result.stdout and "no SDK token, so no pairing" in result.stdout
    assert "musegadget pair" not in ran(result, "musegadget") and not (tmp_path / "marks" / "item").exists()


@needs_a_user
def test_a_mac_install_keeps_the_saved_token_only_on_enter(tmp_path):
    old = "mgst_" + "B" * 42 + "w"
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget", KEYCHAIN)
    result = run_mac(tmp_path, ["--from", str(wheel)], before=f'echo {old} > "$MARKS/item"', answers=[
        ("Continue?", "y"), ("Enter to keep", "nope"), ("Enter to keep", "nope"), ("Enter to keep", "0513bfaa")])
    assert "no SDK token, so no pairing" in result.stdout and "musegadget pair" not in ran(result, "musegadget")
    assert (tmp_path / "marks" / "item").read_text().strip() == old


@needs_a_user
def test_a_mac_install_asks_before_muse_gets_the_account(tmp_path):
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget", KEYCHAIN)
    result = run_mac(tmp_path, ["--from", str(wheel)], answers=[("Continue?", "n")])
    assert "run any command on this Mac as you" in result.stdout and "not installed" in result.stdout
    assert not list((tmp_path / "home" / MAC_HOME).glob("venv*"))


@needs_a_user
def test_a_mac_is_never_handed_the_sdk_token_on_a_command_line(tmp_path):
    token = "mgst_" + "A" * 42 + "w"
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget")
    result = run_mac(tmp_path, ["--yes", "--sdk-token", token, "--from", str(wheel)])
    assert "not installed" in result.stdout and "don't pass --sdk-token" in result.stderr
    assert not (tmp_path / "home" / MAC_HOME).exists()


@needs_a_user
def test_a_mac_reinstall_waits_for_launchd_to_let_go_of_the_old_agent(tmp_path):
    # The first bootstrap fails as launchd does while it still holds the job it was told to boot out.
    launchctl = ('echo "$*" >> "$MARKS/launchctl"\n'
                 'if [ "$1" = bootstrap ] && [ ! -e "$MARKS/.once" ]; then touch "$MARKS/.once"; exit 5; fi')
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget")
    result = run_mac(tmp_path, ["--yes", "--no-pair", "--from", str(wheel)], launchctl=launchctl)
    assert "installed" in result.stdout.splitlines(), result.stdout + result.stderr
    assert [call.split()[0] for call in ran(result, "launchctl")] == ["bootout", "bootstrap", "bootstrap"]


@needs_a_user
def test_pip_on_a_mac_takes_nothing_from_the_callers_environment(tmp_path):
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget")
    result = run_mac(tmp_path, ["--yes", "--no-pair", "--from", str(wheel)],
                     before='export PIP_TARGET="$HOME/pip-target" PIP_INDEX_URL=http://127.0.0.1:9/simple',
                     after='[ -e "$HOME/pip-target" ] && echo "pip took the caller environment"')
    assert "installed" in result.stdout.splitlines(), result.stdout + result.stderr
    assert "pip took the caller environment" not in result.stdout


@needs_a_user
def test_a_mac_install_that_fails_leaves_the_running_musegadget_alone(tmp_path):
    broken = tmp_path / "broken" / "musegadget-0.1.0-py3-none-any.whl"
    broken.parent.mkdir()
    broken.write_bytes(b"not a wheel")
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget")
    result = run_mac(tmp_path, ["--yes", "--no-pair", "--from", str(wheel)], after=f"""
set +e; (set -e; main --yes --no-pair --from {shlex.quote(str(broken))}); [ $? = 0 ] || echo "broken not installed"; set -e
echo "venvs: $(ls -d "$HOME/{MAC_HOME}"/venv-* | wc -l | tr -d ' ')"
{RUN_AGENT}""")

    assert "installed" in result.stdout.splitlines() and "broken not installed" in result.stdout
    assert "venvs: 1" in result.stdout and "agent program ran" in result.stdout


@needs_a_user
def test_a_mac_installs_the_very_checkout_named_though_pip_would_misread_its_path(tmp_path):
    # pip reads "lab/sdk[x]" as lab/sdk with the extra x. Its sibling lab/sdk must not be what gets built.
    backend = ("import os, shutil\n"
               "def build_wheel(directory, *args, **kwargs):\n"
               "    {}\n")
    project = '[build-system]\nrequires = []\nbuild-backend = "backend"\nbackend-path = ["."]\n'
    named, sibling = tmp_path / "lab" / "sdk[x]", tmp_path / "lab" / "sdk"
    for folder in (named, sibling):
        folder.mkdir(parents=True)
        (folder / "pyproject.toml").write_text(project)
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget")
    shutil.copy(wheel, named)
    (named / "backend.py").write_text(backend.format(
        "shutil.copy(os.path.join(os.path.dirname(os.path.abspath(__file__)), {0!r}), directory); return {0!r}"
        .format(wheel.name)))
    (sibling / "backend.py").write_text(backend.format(
        f"open({str(tmp_path / 'marks' / 'sibling')!r}, 'w').close(); raise SystemExit('built the sibling')"))

    result = run_mac(tmp_path, ["--yes", "--no-pair", "--from", str(named)])
    assert "installed" in result.stdout.splitlines(), result.stdout + result.stderr
    assert not ran(result, "sibling") and ran(result, "musegadget") == ["musegadget info"] * 2


@needs_a_user
def test_a_mac_install_refuses_what_linux_refuses_before_downloading(tmp_path):
    result = run_mac(tmp_path, ["--yes", "--from", "musegadget==0.1.0"])
    assert "not installed" in result.stdout and not (tmp_path / "home" / MAC_HOME).exists()
    assert "--from takes a local linux/ checkout" in result.stderr


@needs_a_user
def test_a_mac_install_leaves_another_programs_musegadget_command_alone(tmp_path):
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget")
    result = run_mac(tmp_path, ["--yes", "--no-pair", "--from", str(wheel)],
                     before='mkdir -p "$HOME/.local/bin"; printf "#!/bin/sh\\necho theirs\\n" > "$HOME/.local/bin/musegadget"')
    assert "not installed" in result.stdout and "another program's" in result.stderr
    assert (tmp_path / "home/.local/bin/musegadget").read_text() == "#!/bin/sh\necho theirs\n"
    assert not list((tmp_path / "home" / MAC_HOME).glob("venv*"))


@needs_a_user
def test_removing_musegadget_from_a_mac_keeps_the_device_and_purge_forgets_it_with_no_sudo(tmp_path):
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget")
    home, prefix = tmp_path / "home", tmp_path / "home" / MAC_HOME
    result = run_mac(tmp_path, ["--yes", "--no-pair", "--from", str(wheel)], after=f"""
mkdir -p "$HOME/{MAC_HOME}/state" "$HOME/T/musegadget" && echo {{}} > "$HOME/{MAC_HOME}/state/identity.json"
touch "$MARKS/item"   # the SDK token in the Keychain
set +e; (set -e; main --uninstall); [ $? = 0 ] && echo "uninstalled"
ls -A "$HOME/{MAC_HOME}" | tr '\\n' ' ' | sed 's/^/left: /'; echo
[ -e "$MARKS/item" ] && echo "token kept"
ln -s /bin/true "$HOME/.local/bin/musegadget"   # someone else's, now
(set -e; main --uninstall --purge); [ $? = 0 ] && echo "purged"; set -e""")

    assert "uninstalled" in result.stdout and "left: state " in result.stdout and "token kept" in result.stdout
    assert "purged" in result.stdout and not prefix.exists() and not (tmp_path / "marks/item").exists()
    assert not (home / "Library/LaunchAgents/musegadget.plist").exists()
    assert not (home / "Library/Logs/musegadget.log").exists() and not (home / "T/musegadget").exists()
    assert os.readlink(home / ".local/bin/musegadget") == "/bin/true"   # theirs, left alone
    assert f"bootout gui/{os.getuid()}/musegadget" in ran(result, "launchctl")
    assert "delete-generic-password -s musegadget -a sdk_token login.keychain" in ran(result, "security")
    assert "reset BluetoothAlways musegadget.ble" in ran(result, "tccutil") and ran(result, "sudo") == []


@pytest.mark.skipif(sys.platform != "darwin", reason="a Mac's Python has no cryptography until musegadget brings it")
@pytest.mark.parametrize("name", ["emSign ECC Root CA - G3", "Comodo AAA Services root"])
def test_a_mac_finds_a_compromised_key_before_it_has_cryptography(tmp_path, name):
    key = x509.load_pem_x509_certificate(published_roots()[name].encode()).public_key()
    bare = tmp_path / "bare"
    subprocess.run([sys.executable, "-m", "venv", "--without-pip", str(bare)], check=True)
    python = tmp_path / "python-without-cryptography"
    python.write_text(
        f"#!/bin/sh\nexport SSL_CERT_FILE={shlex.quote(str(bundle(tmp_path, 'ca.pem', self_signed_ca('Reissue', key))))}\n"
        f'exec {shlex.quote(str(bare / "bin" / "python"))} "$@"\n')
    python.chmod(0o755)

    result = check_before_downloads(tmp_path, python=python, family="macos", prelude="launchctl() { :; }; ")
    assert result.returncode == 78, result.stderr
    assert f"still trusts {name}. Update macOS, then run this installer again." in result.stderr


@needs_a_user
def test_a_mac_purge_says_so_when_the_keychain_keeps_the_token(tmp_path):
    wheel = toy_musegadget(tmp_path, tmp_path / "marks" / "musegadget")
    result = run_mac(tmp_path, ["--yes", "--no-pair", "--from", str(wheel)], after="""
printf '#!/bin/sh\\nexit 51\\n' > "$MARKS/../bin/security"   # a locked Keychain
set +e; (set -e; main --uninstall --purge); set -e""")
    assert "couldn't remove the SDK token from your login Keychain" in result.stderr


@pytest.mark.skipif(sys.platform == "darwin", reason="on a Mac the installer works in HOME")
def test_the_linux_installer_needs_no_home():
    result = subprocess.run(["env", "-u", "HOME", "bash", str(INSTALL_SH), "--help"], capture_output=True, text=True)
    assert result.returncode == 0 and "Usage:" in result.stdout, result.stderr
