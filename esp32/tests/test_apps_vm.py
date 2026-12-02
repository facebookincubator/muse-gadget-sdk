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
"""The apps API 1.0's VM side (chat, file reads, state): the chat's parser
and message store run on the host against synthetic lines, the gadget's file
writes are multipart bodies a form parser reads back whole, and the request
code keeps the gadget's headers, its bounds and its permissions."""

import email.parser
import email.policy
import os
import re
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
APPS = ROOT / "components/muse_apps"
CHAT = APPS / "muse_apps_chat.c"
FILES = APPS / "muse_apps_files.c"
VM = APPS / "muse_apps_vm.c"

SECTION_START = "/* ---- The chat's formats and messages"
SECTION_END = "/* ---- The chat for apps ---- */"
UPLOAD_START = "/* ---- POST /fs/upload: a file written whole (plain C, tested on the host) ---- */"
UPLOAD_END = "/* ---- end of the host-tested part ---- */"


def function(source, signature):
    start = source.index(signature)
    body = source.index("{", start)
    depth = 0
    for i in range(body, len(source)):
        depth += {"{": 1, "}": -1}.get(source[i], 0)
        if depth == 0:
            return source[start:i + 1]
    raise AssertionError("unterminated " + signature)


class ChatParserAndStore(unittest.TestCase):
    def test_on_the_host(self):
        source = CHAT.read_text()
        section = source[source.index(SECTION_START):source.index(SECTION_END)]
        self.assertNotIn("#include", section)
        for idf in ("muse_apps_", "esp_", "xSemaphore", "heap_caps", "ESP_LOG"):
            self.assertNotIn(idf, section, "the host-tested part is plain C")
        cc = shlex.split(os.environ.get("CC", "cc"))
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "chat_section.inc").write_text(section)
            binary = Path(tmp) / "chat"
            base = [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-I", tmp, "-I", str(APPS),
                    str(ROOT / "tests/apps_vm_chat_harness.c"), "-o", str(binary)]
            sanitize = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            built = subprocess.run(base[:1] + sanitize + base[1:], capture_output=True, text=True)
            if built.returncode:  # a compiler without the sanitizers
                built = subprocess.run(base, capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                   "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
            ran = subprocess.run([str(binary)], capture_output=True, text=True, env=env, timeout=120)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


def build_and_run(source, args=(), stdin=None):
    """Compiles one C file (with the sanitizers when the compiler has them) and runs it; its stdout as bytes."""
    cc = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / "t.c").write_text(source)
        binary = Path(tmp) / "t"
        base = [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-I", str(APPS), str(Path(tmp) / "t.c"),
                "-o", str(binary)]
        built = subprocess.run(base[:1] + ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] + base[1:],
                               capture_output=True, text=True)
        if built.returncode:  # a compiler without the sanitizers
            built = subprocess.run(base, capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stdout + built.stderr)
        env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1", "UBSAN_OPTIONS": "halt_on_error=1"}
        ran = subprocess.run([str(binary), *args], input=stdin, capture_output=True, env=env, timeout=60)
        if ran.returncode:
            raise AssertionError(ran.stdout.decode(errors="replace") + ran.stderr.decode(errors="replace"))
        return ran.stdout


UPLOAD_HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
%s
/* argv: boundary, path; stdin: the file. stdout: the body; the head's room checked. */
int main(int argc, char **argv)
{
    (void)argc;
    static uint8_t data[1 << 16];
    size_t len = fread(data, 1, sizeof(data), stdin);
    size_t cap = strlen(argv[2]) + MUSE_APPS_VM_UPLOAD_HEAD_EXTRA;
    char *head = malloc(cap), tail[MUSE_APPS_VM_BOUNDARY_CAP + 8];
    size_t h = muse_apps_vm_upload_head(head, cap, argv[1], argv[2]);
    size_t t = muse_apps_vm_upload_tail(tail, sizeof(tail), argv[1]);
    if (!h || !t || muse_apps_vm_upload_head(head, h, argv[1], argv[2]) != 0) {   /* fits; one byte less doesn't */
        return 1;
    }
    muse_apps_vm_upload_head(head, cap, argv[1], argv[2]);
    fwrite(head, 1, h, stdout);
    fwrite(data, 1, len, stdout);
    fwrite(tail, 1, t, stdout);
    free(head);
    return 0;
}
"""


class FileWrites(unittest.TestCase):
    """A gadget writes a VM file with POST /fs/upload (its write route; /fs/write is the owner's): state saves and
    app.put send one multipart body each, which a form parser reads back as the path, overwrite, create_parent
    and the file's exact bytes."""

    def fields(self, boundary, path, data):
        vm = VM.read_text()
        header = (APPS / "muse_apps_vm.h").read_text()   # its buffer sizes, as the firmware has them
        caps = "".join(m.group(0) + "\n" for m in re.finditer(r"^#define MUSE_APPS_VM_(?:BOUNDARY_CAP|UPLOAD_\w+) .*$",
                                                                header, re.M))
        section = caps + vm[vm.index(UPLOAD_START):vm.index(UPLOAD_END)]
        body = build_and_run(UPLOAD_HARNESS % section, [boundary, path], data)
        msg = email.parser.BytesParser(policy=email.policy.HTTP).parsebytes(
            b"Content-Type: multipart/form-data; boundary=" + boundary.encode() + b"\r\n\r\n" + body)
        self.assertTrue(msg.is_multipart())
        return [(p.get_param("name", header="content-disposition"), p.get_payload(decode=True))
                for p in msg.iter_parts()]

    def test_the_body_reads_back_whole(self):
        boundary = "muse-app-0123456789abcdef012345"   # longer than the firmware's: the longest its buffers take
        path = "workspace/gadgets/devices/MuseGadget-A1B2C3/state/clock/best." + "x" * 180
        for data in (b"", bytes(range(256)) * 4 + b"\r\n--" + boundary.encode()[:12] + b"\r\n\r\n"):
            with self.subTest(size=len(data)):
                self.assertEqual(self.fields(boundary, path, data),
                                 [("path", path.encode()), ("overwrite", b"true"), ("create_parent", b"true"),
                                  ("file", data)])

    def test_state_and_put_use_the_gadgets_route(self):
        files, vm = FILES.read_text(), VM.read_text()
        self.assertIn('.path = "/fs/upload"', function(files, "static void save_run("))
        self.assertIn('post_parts("/fs/upload"', function(vm, "bool muse_apps_vm_file_write("))
        for source in (files, vm):
            self.assertNotIn("/fs/write", source)
        # The worker sends a body's own type; a multipart one carries its boundary.
        self.assertIn("f->content_type", function(vm, "int muse_apps_vm_fetch("))
        self.assertIn("multipart/form-data; boundary=%s", function(vm, "void muse_apps_vm_upload_type("))


PUT_PATH_HARNESS = r"""
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
%s
int main(void)
{
    char line[512];
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = 0;
        printf("%%d\n", app_folder_path(line));
    }
    return 0;
}
"""


class PutPath(unittest.TestCase):
    """app.put writes only into an app's own folder on the VM."""

    def test_only_an_apps_folder(self):
        check = function((APPS / "muse_apps.c").read_text(), "static bool app_folder_path(")
        cases = {
            "workspace/gadgets/apps/clock/app.wasm": 1,
            "workspace/gadgets/apps/clock/img/cat.jpg": 1,
            "workspace/gadgets/apps/my_app-2/v1.2.wasm": 1,
            "workspace/gadgets/apps/clock.wasm": 0,              # not in an app's folder
            "workspace/gadgets/apps/clock/": 0,
            "workspace/gadgets/apps//app.wasm": 0,
            "workspace/gadgets/apps/../x/app.wasm": 0,
            "workspace/gadgets/apps/clock/../../devices/x": 0,
            "workspace/gadgets/apps/./app.wasm": 0,
            "workspace/gadgets/devices/x/state/a": 0,
            "notes/today.md": 0,
            "/workspace/gadgets/apps/clock/app.wasm": 0,
            "workspace/gadgets/apps/clock/a b.wasm": 0,
            'workspace/gadgets/apps/clock/a"b': 0,
            "workspace/gadgets/apps/clock/a\rb": 0,
        }
        out = build_and_run(PUT_PATH_HARNESS % check, stdin="".join(p + "\n" for p in cases).encode())
        self.assertEqual(dict(zip(cases, map(int, out.split()))), cases)
        console = function((APPS / "muse_apps.c").read_text(), "bool muse_apps_console(")
        put = console[console.index('if (!strncmp(line, "app.put=", 8)) {'):]
        self.assertLess(put.index("app_folder_path(line + 8)"), put.index("snprintf(r.path"))


class Requests(unittest.TestCase):
    def test_every_request_carries_the_gadgets_headers(self):
        """Muse's own chat requests on Link's session send x-request-id and
        x-app-id; the apps' requests (/fs/upload among them) send the same."""
        vm = VM.read_text()
        headers = function(vm, "static const char *const *gadget_headers(")
        for name in ('"x-request-id"', '"x-app-id"'):
            self.assertIn(name, headers)
        self.assertIn('#define APP_ID "hatch-web"', vm)
        self.assertIn('"x-app-id", "hatch-web"', (ROOT / "components/muse/muse_chat_link.c").read_text())
        self.assertNotIn("const char *headers[] =", vm)
        opens = re.findall(r"= muse_link_req_open\(([^;]*)\);", vm)
        self.assertEqual(len(opens), 4)
        for call in opens:
            self.assertRegex(call, r"headers|gadget_headers\(")
        for module in (CHAT, FILES):
            self.assertNotIn("muse_link_req_open(", module.read_text(), "through muse_apps_vm_* only")

    def test_refusals_are_logged_with_their_body(self):
        vm = VM.read_text()
        self.assertIn("s_r.err_len", function(vm, "static void on_frame("))
        self.assertIn("s_w.err_len", function(vm, "static void w_frame("))
        self.assertIn("ESP_LOGW", function(vm, "static int post_parts("))
        self.assertIn("ESP_LOGW", function(vm, "int muse_apps_vm_fetch("))
        self.assertIn("ESP_LOGI", function(FILES.read_text(), "static void save_run("))

    def test_bounds(self):
        vm = VM.read_text()
        # A body piece and its framing fit the smallest message any session takes (a device session over BLE).
        piece = int(re.search(r"#define BODY_PIECE (\d+)", vm).group(1))
        framing = int(re.search(r"#define BLE_CHUNK_OVERHEAD (\d+)",
                                (ROOT / "main/noise_control.cpp").read_text()).group(1))
        smallest = int(re.search(r"#define MG_SESSION_MIN_MESSAGE +(\d+)u",
                                 (ROOT.parent / "protocols/mgcommands.h").read_text()).group(1))
        self.assertLessEqual(piece + framing, smallest)
        files = FILES.read_text()
        self.assertIn("muse_link_req_max_body()", function(files, "static void read_run("))
        self.assertIn('"Range"', vm)
        chat = CHAT.read_text()
        self.assertIn('"/chat/history?limit=1"', chat)          # one message fits a frame
        self.assertIn('"[%s on the gadget] %s"', chat)
        self.assertIn('"output_modality\\":\\"text\\"', chat)

    def test_permissions(self):
        chat = CHAT.read_text()
        for name in ("gadget_chat_open(", "gadget_chat_close(", "gadget_chat_latest(", "gadget_chat_info(",
                     "gadget_chat_text("):
            self.assertIn('muse_apps_permitted("chat.read")', function(chat, name), name)
        self.assertIn('muse_apps_permitted("chat.send")', function(chat, "int32_t gadget_chat_send("))
        self.assertIn("muse_apps_vm_path(", function(FILES.read_text(), "int32_t gadget_file_read("))

    def test_stopping_lets_go(self):
        self.assertIn("atomic_fetch_add(&s_epoch, 1);", function(VM.read_text(), "void muse_apps_vm_close_all("))
        chat = CHAT.read_text()
        end = function(chat, "static void chat_end(")
        for step in ("muse_link_req_cancel(id);", "muse_apps_free(mem);", "esp_timer_stop("):
            self.assertIn(step, end)
        self.assertIn("chat_end();", function(chat, "void muse_apps_chat_stop("))
        self.assertIn("muse_apps_free(t);", function(FILES.read_text(), "void muse_apps_files_stop("))

    def test_no_large_static_buffers(self):
        for path in (CHAT, FILES, VM):
            source = path.read_text()
            defines = {k: int(v) for k, v in re.findall(r"#define\s+(\w+)\s+\(?(\d+)\)?\s", source)}
            for kind, name, size in re.findall(
                    r"^static\s+(?!const)([\w ]+?)\s+\**(\w+)\[(\w+)\]\s*[;=]", source, re.M):
                count = int(size) if size.isdigit() else defines.get(size, 0)
                width = 1 if "char" in kind else 4
                self.assertLess(count * width, 512, "%s: static %s[%s]" % (path.name, name, size))
            self.assertNotIn("xQueueCreate(", source)


if __name__ == "__main__":
    unittest.main()
