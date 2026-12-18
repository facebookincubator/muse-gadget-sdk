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

"""Host PSA Crypto for harnesses that run the noise_core code and an attestation verifier.

In order of preference:
- the device's own TF-PSA-Crypto (Mbed TLS 4), built once with CMake into
  .cache/host-psa/ from MBEDTLS_SOURCE_DIR (an Mbed TLS project root
  containing tf-psa-crypto/, as test_link_pairing_handshake.py takes it) or
  from $IDF_PATH/components/mbedtls/mbedtls;
- an installed mbedcrypto found with pkg-config;
- an Mbed TLS 3.6 source tree in MBEDTLS36_SOURCE_DIR, built the same way.
Raises unittest.SkipTest when none works.
"""

from __future__ import annotations

import hashlib
import os
import shlex
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_child import run_child  # noqa: E402 (input through a file, never a pipe)
from host_sanitizers import sanitizer_flags as host_sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / ".cache" / "host-psa"
_PROBE = (
    "#include <psa/crypto.h>\n"
    "int main() { return psa_crypto_init() == PSA_SUCCESS ? 0 : 1; }\n"
)


def cxx_command() -> list[str]:
    cmd = shlex.split(os.environ.get("CXX", "c++"))
    if not cmd or shutil.which(cmd[0]) is None:
        raise unittest.SkipTest("C++ compiler not available")
    return cmd


def cc_command() -> list[str]:
    cmd = shlex.split(os.environ.get("CC", "cc"))
    if not cmd or shutil.which(cmd[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cmd


def _run(command: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(command, text=True, capture_output=True)


def _probe(cxx: list[str], flags: list[str], tmp: Path) -> str | None:
    proc = run_child(
        [*cxx, "-std=c++17", "-o", str(tmp / "psa_probe"), "-x", "c++", "-",
         "-x", "none", *flags],
        input=_PROBE, text=True, capture_output=True,
    )
    if proc.returncode != 0:
        return proc.stderr.strip()
    ran = subprocess.run([str(tmp / "psa_probe")], capture_output=True)
    return None if ran.returncode == 0 else "psa_crypto_init failed"


def _build_dir(source: Path, kind: str) -> Path:
    key = hashlib.sha256(f"{kind}:{source.resolve()}".encode()).hexdigest()[:12]
    return CACHE / f"{kind}-{key}"


def _cmake_build(source: Path, build: Path, target: str, extra: list[str]) -> None:
    cmake = shutil.which("cmake")
    if cmake is None:
        raise unittest.SkipTest("CMake is needed to build host PSA Crypto")
    generator = ["-G", "Ninja"] if shutil.which("ninja") else []
    for step in (
        [cmake, *generator, "-S", str(source), "-B", str(build),
         "-DCMAKE_BUILD_TYPE=Release", "-DENABLE_TESTING=OFF", "-DENABLE_PROGRAMS=OFF",
         "-DGEN_FILES=OFF", "-DMBEDTLS_FATAL_WARNINGS=OFF",
         "-DDISABLE_PACKAGE_CONFIG_AND_INSTALL=ON", *extra],
        [cmake, "--build", str(build), "--target", target],
    ):
        proc = _run(step)
        if proc.returncode != 0:
            raise unittest.SkipTest(
                f"building {target} from {source} failed: "
                + (proc.stdout + proc.stderr)[-2000:])


def _tf_psa_crypto(mbedtls: Path) -> list[str]:
    """ESP-IDF's Mbed TLS 4, as test_link_pairing_handshake.py builds it."""
    crypto = mbedtls / "tf-psa-crypto"
    build = _build_dir(mbedtls, "tfpsacrypto")
    compat = build / "compat"
    libs = [
        build / "tf-psa-crypto/core/libtfpsacrypto.a",
        build / "tf-psa-crypto/drivers/builtin/libbuiltin.a",
        build / "tf-psa-crypto/drivers/everest/libeverest.a",
        build / "tf-psa-crypto/drivers/p256-m/libp256-m.a",
    ]
    if not all(lib.is_file() for lib in libs):
        # IDF relocated these public wrappers while retaining upstream APIs.
        # Map directly to the software headers; do not enable ESP hardware.
        (compat / "mbedtls").mkdir(parents=True, exist_ok=True)
        for name in ("bignum", "ecp"):
            (compat / "mbedtls" / f"{name}.h").write_text(
                "#pragma once\n#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS\n"
                f'#include "mbedtls/private/{name}.h"\n')
        (compat / "sdkconfig.h").write_text("")
        _cmake_build(mbedtls, build, "tfpsacrypto",
                     ["-DCMAKE_C_FLAGS=-I" + shlex.quote(str(compat))])
    return ["-I", str(compat), "-I", str(crypto / "include"),
            "-I", str(crypto / "drivers/builtin/include"), *map(str, libs)]


def _mbedtls36(source: Path) -> list[str]:
    build = _build_dir(source, "mbedcrypto")
    library = build / "library" / "libmbedcrypto.a"
    if not library.is_file():
        _cmake_build(source, build, "mbedcrypto", [])
    return ["-I", str(source / "include"), str(library)]


def _from_pkg_config() -> list[str] | None:
    if shutil.which("pkg-config") is None:
        return None
    proc = _run(["pkg-config", "--cflags", "--libs", "mbedcrypto"])
    return shlex.split(proc.stdout) if proc.returncode == 0 else None


def psa_crypto_flags(cxx: list[str], tmp: Path) -> list[str]:
    """Compiler and linker flags for PSA Crypto, or SkipTest."""
    candidates = []
    mbedtls = os.environ.get("MBEDTLS_SOURCE_DIR")
    idf = os.environ.get("IDF_PATH")
    if not mbedtls and idf:
        mbedtls = str(Path(idf) / "components/mbedtls/mbedtls")
    if mbedtls and (Path(mbedtls) / "tf-psa-crypto/CMakeLists.txt").is_file():
        candidates.append(lambda: _tf_psa_crypto(Path(mbedtls)))
    candidates.append(_from_pkg_config)
    if os.environ.get("MBEDTLS36_SOURCE_DIR"):
        candidates.append(lambda: _mbedtls36(Path(os.environ["MBEDTLS36_SOURCE_DIR"])))
    errors = []
    for candidate in candidates:
        try:
            flags = candidate()
        except unittest.SkipTest as skip:
            errors.append(str(skip))
            continue
        if flags is None:
            continue
        error = _probe(cxx, flags, tmp)
        if error is None:
            return flags
        errors.append(error)
    raise unittest.SkipTest(
        "PSA Crypto not available: set IDF_PATH (or MBEDTLS_SOURCE_DIR to ESP-IDF's "
        "components/mbedtls/mbedtls), install mbedcrypto, or set MBEDTLS36_SOURCE_DIR. "
        + " | ".join(errors)[-1500:])


def split_flags(flags: list[str]) -> tuple[list[str], list[str]]:
    """Splits psa_crypto_flags() into compile flags and link flags."""
    compile_flags: list[str] = []
    link_flags: list[str] = []
    i = 0
    while i < len(flags):
        flag = flags[i]
        if flag in ("-I", "-D", "-isystem") and i + 1 < len(flags):
            compile_flags += [flag, flags[i + 1]]
            i += 2
            continue
        if flag.startswith(("-I", "-D", "-isystem")):
            compile_flags.append(flag)
        else:
            link_flags.append(flag)
        i += 1
    return compile_flags, link_flags


def sanitizer_flags(cxx: list[str], tmp: Path) -> list[str]:
    """ASan+UBSan flags when the toolchain can build and run them, else []."""
    flags = host_sanitizer_flags()
    probe = tmp / "asan_probe"
    built = run_child(
        [*cxx, "-std=c++17", *flags, "-o", str(probe), "-x", "c++", "-"],
        input="int main() { return 0; }\n", text=True, capture_output=True,
    )
    if built.returncode != 0:
        return []
    # GCC's ASan runtime can hang on macOS; treat that as unavailable.
    try:
        ran = subprocess.run([str(probe)], capture_output=True, timeout=30)
    except subprocess.TimeoutExpired:
        return []
    return flags if ran.returncode == 0 else []


_X509_CONFIG = (
    "/* Host build of ESP-IDF's Mbed TLS for the server-certificate tests:\n"
    " * the trusted-CA callback the firmware's pinned check uses\n"
    " * (CONFIG_MBEDTLS_X509_TRUSTED_CERT_CALLBACK). */\n"
    "#define MBEDTLS_X509_TRUSTED_CERTIFICATE_CALLBACK\n"
)


def mbedtls_tls_flags() -> tuple[list[str], list[str]]:
    """(compile flags, link flags) for ESP-IDF's Mbed TLS 4 (TLS, X.509 and
    crypto) with the trusted-CA callback on, built once into .cache/host-psa/,
    or SkipTest.

    From MBEDTLS_SOURCE_DIR or $IDF_PATH/components/mbedtls/mbedtls, as
    psa_crypto_flags() takes them."""
    source = os.environ.get("MBEDTLS_SOURCE_DIR")
    if not source and os.environ.get("IDF_PATH"):
        source = str(Path(os.environ["IDF_PATH"]) / "components/mbedtls/mbedtls")
    if not source or not (Path(source) / "tf-psa-crypto/CMakeLists.txt").is_file():
        raise unittest.SkipTest(
            "Mbed TLS 4 not available: set IDF_PATH (or MBEDTLS_SOURCE_DIR to ESP-IDF's "
            "components/mbedtls/mbedtls)")
    mbedtls = Path(source).resolve()
    crypto = mbedtls / "tf-psa-crypto"
    build = _build_dir(mbedtls, "x509cacb")
    compat = build / "compat"
    config = build / "x509_user_config.h"
    tls = build / "library/libmbedtls.a"
    x509 = build / "library/libmbedx509.a"
    core = build / "tf-psa-crypto/core/libtfpsacrypto.a"
    if not (tls.is_file() and x509.is_file() and core.is_file()):
        (compat / "mbedtls").mkdir(parents=True, exist_ok=True)
        for name in ("bignum", "ecp"):
            (compat / "mbedtls" / f"{name}.h").write_text(
                "#pragma once\n#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS\n"
                f'#include "mbedtls/private/{name}.h"\n')
        (compat / "sdkconfig.h").write_text("")
        config.write_text(_X509_CONFIG)
        _cmake_build(mbedtls, build, "mbedtls",
                     ["-DCMAKE_C_FLAGS=-I" + shlex.quote(str(compat)),
                      f"-DMBEDTLS_USER_CONFIG_FILE={config}"])
    crypto_libs = [core, *sorted(set((build / "tf-psa-crypto").rglob("*.a")) - {core})]
    compile_flags = ["-I", str(compat), "-I", str(mbedtls / "include"),
                     "-I", str(crypto / "include"), "-I", str(crypto / "drivers/builtin/include"),
                     f'-DMBEDTLS_USER_CONFIG_FILE="{config}"']
    return compile_flags, [str(tls), str(x509), *map(str, crypto_libs)]
