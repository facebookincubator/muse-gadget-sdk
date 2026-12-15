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

"""The VM a device without a device key connects to, the one a session asking
for a VM by id takes (Muse's voice and chat), and the id its session names,
against the cases the Linux client checks too
(protocols/test-vectors/vm-select-v1.json): main/vm_connect.h compiled on the
host."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
VECTORS = ROOT.parent / "protocols" / "test-vectors" / "vm-select-v1.json"


def _c(s: str) -> str:
    return json.dumps(s)


class VmSelectVectorsTest(unittest.TestCase):
    def test_the_shared_cases(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        cases = json.loads(VECTORS.read_text())["cases"]
        self.assertGreaterEqual(len(cases), 5)
        body = []
        for n, case in enumerate(cases):
            vms = ", ".join(
                "{.vm_id = (char *)%s, .vm_name = (char *)%s, .vm_url = (char *)%s, "
                ".vm_auth_token = (char *)\"token\", .is_default = %d}"
                % (_c(v["vm_id"]), _c(v["vm_name"]), _c(v["vm_url"]), int(v["is_default"]))
                for v in case["vms"])
            want = case["expect"]
            sid = want["session_id"]
            body.append(f"""    {{  /* {case['name']} */
        vm_info_t v[] = {{{vms}}};
        const vm_info_t *got = vm_select_unbound(v, {len(case['vms'])}, NULL, {_c(case['preferred'])});
        /* A session asking for that VM by id (Muse's voice and chat) takes the same one. */
        const vm_info_t *asked = vm_select_asked(v, {len(case['vms'])}, {_c(case['preferred'])}, NULL, NULL);
        if (asked != got) {{
            fprintf(stderr, "case {n}: control chose %s, a session asking for it %s\\n", got->vm_name, asked->vm_name);
            return 1;
        }}
        char id[64] = "";
        const char *token = NULL;
        bool ok = vm_connect_params(got, id, sizeof(id), &token);
        if (strcmp(got->vm_name, {_c(want['vm_name'])}) != 0
            || ok != {int(sid is not None)} || ({int(sid is not None)} && strcmp(id, {_c(sid or '')}) != 0)) {{
            fprintf(stderr, "case {n}: chose %s, session id %s\\n", got->vm_name, ok ? id : "(none)");
            return 1;
        }}
    }}""")
        source = ("#include <stdbool.h>\n#include <stdio.h>\n#include <string.h>\n#include \"vm_connect.h\"\n"
                  "int main(void) {\n" + "\n".join(body) + "\n    puts(\"PASS vm select\");\n    return 0;\n}\n")
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / "select.c", str(Path(tmp) / "select")
            src.write_text(source)
            subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(), "-I", str(ROOT / "main"),
                            str(src), "-o", exe], check=True)
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
        self.assertIn("PASS vm select", out)


if __name__ == "__main__":
    unittest.main()
