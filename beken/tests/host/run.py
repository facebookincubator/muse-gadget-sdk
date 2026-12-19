#!/usr/bin/env python3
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

"""Host tests for the Beken firmware's portable parts (Linux).

Runs each component's host suite with the host C compiler: no board, no
Beken toolchain. A few suites take files from Beken's SDK (its cJSON and
Mbed TLS, its venv's pycryptodome and cryptography): fetch it first
(tools/fetch_sdk.sh) and point BEKEN_SDK_ROOT at it (default ~/beken-sdk).

    python3 tests/host/run.py            every suite
    python3 tests/host/run.py ota cmd    the suites whose names contain these
    python3 tests/host/run.py --strict   a skipped check fails its suite (CI)

Each suite's PASS lines are shown, and so is every check it skipped, with
the reason it gives.
"""
import os
import re
import subprocess
import sys
import time
from pathlib import Path

BEKEN = Path(__file__).resolve().parents[2]

# name, script (relative to beken/)
SUITES = [
    ("token proof, setup records + ota over ble", "components/muse_gadget/host/run.sh"),
    ("command path", "components/mg_cmd/host/run.sh"),
    ("eyes and keys", "components/aitoy_ui/host/run.sh"),
    ("audio", "components/aitoy_audio/test/run_host.sh"),
    ("camera", "components/aitoy_camera/host/run.sh"),
    ("motion", "components/aitoy_motion/host/run.sh"),
    ("storage", "components/aitoy_storage/host/run.sh"),
    ("wifi", "components/mg_wifi/host/run.sh"),
    ("ota over wifi", "components/mg_ota_wifi/host/run.sh"),
    ("chat", "components/mg_chat/host/run.sh"),
    ("home link commands", "components/mg_linkcmds/host/run.sh"),
    ("build time", "tests/host/build_time.sh"),
]


# a check a suite left out, and why: "SKIP <what>: <why>", "<what> skipped (<why>)", "(<why>: <what> is skipped)",
# unittest's "OK (skipped=N)"
SKIPPED = re.compile(r"^\s*SKIP\b|\bskipped( \(|\)|=\d)")


def main(argv):
    strict = "--strict" in argv
    want = [a.lower() for a in argv if a != "--strict"]
    unknown = [w for w in want if not any(w in name or w in script for name, script in SUITES)]
    if unknown:
        print(f"no suite matches {', '.join(unknown)}: the suites are {', '.join(n for n, _ in SUITES)}")
        return 2
    env = dict(os.environ)
    env.setdefault("BEKEN_SDK_ROOT", str(Path.home() / "beken-sdk"))
    failed = []
    for name, script in SUITES:
        if want and not any(w in name or w in script for w in want):
            continue
        path = BEKEN / script
        if not path.exists():
            print(f"FAIL {name}: {script} is missing")
            failed.append(name)
            continue
        t = time.monotonic()
        r = subprocess.run(["bash", str(path)], cwd=path.parent, env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        took = time.monotonic() - t
        lines = r.stdout.splitlines()
        skips = [line.strip() for line in lines if SKIPPED.search(line)]
        if r.returncode:
            print(r.stdout)
            print(f"FAIL {name} ({script}, exit {r.returncode}, {took:.0f} s)")
            failed.append(name)
        elif strict and skips:
            print(f"FAIL {name} ({took:.0f} s): checks skipped" + "".join(f"\n  {line}" for line in skips))
            failed.append(name)
        else:
            tail = [line.strip() for line in lines if line.startswith("PASS") or SKIPPED.search(line)]
            print(f"PASS {name} ({took:.0f} s)" + "".join(f"\n  {line}" for line in tail))
    if failed:
        print(f"{len(failed)} suite(s) failed: {', '.join(failed)}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
