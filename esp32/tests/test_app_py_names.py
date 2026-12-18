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

"""tools/muse/app.py: a name with a line break is refused before anything goes to the board.

--put PATH (with the local file's own name when PATH is an app's folder), --install-file's id and name and
--file-upload's name each end up in one console line; a CR or LF in one would end that line and leave the rest as
a command of its own.
"""

import base64
import json
import sys
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent.parent / "tools" / "muse"


def load_app():
    sys.path.insert(0, str(TOOLS))
    try:
        import app
    finally:
        sys.path.remove(str(TOOLS))
    return app


class FakeBoard:
    """Answers every console line as a board with MUSE_APPS=1 would, and keeps what was written."""

    def __init__(self):
        self.lines, self.log, self.got = [], [], 0

    def write(self, data):
        pass

    def write_line(self, cmd):
        if "\r" in cmd or "\n" in cmd:   # (chat.Board's own guard)
            raise ValueError("a console command can't contain a line break")
        self.lines.append(cmd)
        if cmd.startswith("app+="):
            self.got += len(base64.b64decode(cmd[5:]))

    def frame(self, deadline, kind):
        return json.loads(json.dumps({"ok": True, "bytes": self.got}))


class LineBreaks(unittest.TestCase):
    def test_a_name_with_a_line_break_is_refused_before_anything_is_sent(self):
        app = load_app()
        cases = {"--put PATH": dict(put=app.put_path("workspace/x\napp.remove=y", "a.wasm")),
                 "--put's local name": dict(put=app.put_path("workspace/gadgets/apps/demo", "notes\r\napp.stop.txt")),
                 "--file-upload name": dict(file="photo.jpg\nfiles.remove=a"),
                 "--install-file name": dict(install="- My\nApp")}
        for what, kwargs in cases.items():
            with self.subTest(what):
                board = FakeBoard()
                with self.assertRaises(app.BoardError):
                    app.send(board, b"\0asm", **kwargs)
                self.assertEqual(board.lines, [])


if __name__ == "__main__":
    unittest.main()
