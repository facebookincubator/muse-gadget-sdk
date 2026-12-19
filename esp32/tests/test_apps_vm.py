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
code keeps its bounds and its permissions."""

import email.parser
import email.policy
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
APPS = ROOT / "components/muse_apps"
CHAT = APPS / "muse_apps_chat.c"
FILES = APPS / "muse_apps_files.c"
VM = APPS / "muse_apps_vm.c"

SECTION_START = "/* ---- The chat's formats and messages"
SECTION_END = "/* ---- The chat for apps ---- */"
UPLOAD_START = "/* ---- A VM file's requests (plain C, tested on the host) ---- */"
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


def build_and_run(source, args=(), stdin=None, files=None):
    """Compiles one C file, beside `files` (name -> text) it may include, with the sanitizers when the compiler
    has them, and runs it; its stdout as bytes."""
    cc = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory() as tmp:
        for name, text in {"t.c": source, **(files or {})}.items():
            (Path(tmp) / name).write_text(text)
        binary = Path(tmp) / "t"
        base = [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-I", tmp, "-I", str(APPS),
                str(Path(tmp) / "t.c"), "-o", str(binary)]
        built = subprocess.run(base[:1] + sanitizer_flags() + base[1:],
                               capture_output=True, text=True)
        if built.returncode:  # a compiler without the sanitizers
            built = subprocess.run(base, capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stdout + built.stderr)
        env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
               "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
        ran = subprocess.run([str(binary), *args], input=stdin, capture_output=True, env=env, timeout=120)
        if ran.returncode:
            raise AssertionError(ran.stdout.decode(errors="replace") + ran.stderr.decode(errors="replace"))
        return ran.stdout


class ChatParserAndStore(unittest.TestCase):
    def test_on_the_host(self):
        source = CHAT.read_text()
        section = source[source.index(SECTION_START):source.index(SECTION_END)]
        build_and_run((ROOT / "tests/apps_vm_chat_harness.c").read_text(), files={"chat_section.inc": section})


REPLAY_HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_apps_api.h"
#pragma GCC diagnostic ignored "-Wunused-function"   /* the store's parts this replay doesn't call */
#include "chat_section.inc"
static bool record(void *ctx, int what, int value) { (void)ctx; (void)what; (void)value; return true; }
static void apply_line(void *ctx, const chat_row_t *row) { chat_apply(ctx, row, false); }
/* argv[1]: the piece size the lines are fed in (0: whole). stdin: one case's event lines after another, a blank line
 * ending each. stdout: a line per case, each Muse message's text and whether it's done, in the order first seen. */
int main(int argc, char **argv)
{
    (void)argc;
    size_t piece = (size_t)atoi(argv[1]);
    static char line[1 << 16];
    chat_store_t *s = NULL;
    chat_row_t *row = NULL;
    chat_parser_t p;
    for (;;) {
        bool eof = !fgets(line, sizeof(line), stdin);
        if (eof || line[0] == '\n') {
            if (s) {
                for (int i = 0; i < s->count; i++) {
                    chat_msg_t *m = &s->msgs[s->order[i]];
                    size_t n;
                    const char *text = chat_text_of(m, &n);
                    if (m->role != GADGET_ROLE_MUSE) continue;
                    printf("%s%d:", i ? " " : "", m->done);
                    for (size_t k = 0; k < n; k++) printf("%02x", (unsigned char)text[k]);   /* a line break too */
                }
                printf("\n");
                free(s);
                free(row);
                s = NULL;
            }
            if (eof) break;
            continue;
        }
        if (!s) {
            s = calloc(1, sizeof(*s));
            row = calloc(1, sizeof(*row));
            chat_store_init(s, 1, record, NULL);
            chat_parser_init(&p, true, row, apply_line, s);
        }
        size_t len = strlen(line);
        for (size_t off = 0; off < len; off += piece ? piece : len) {
            chat_parse(&p, line + off, piece && len - off > piece ? piece : len - off);
        }
    }
    return 0;
}
"""


class ReplyTextVectors(unittest.TestCase):
    # protocols/test-vectors/reply-text-v1.json: the Linux client, the full chat and the Home Link chat replay the
    # same cases.
    def test_the_apps_chat_shows_the_shared_reply_text_vectors(self):
        cases = json.loads((ROOT.parent / "protocols/test-vectors/reply-text-v1.json").read_text())["cases"]
        source = CHAT.read_text()
        section = source[source.index(SECTION_START):source.index(SECTION_END)]
        stdin = "".join("".join(json.dumps({"type": "event", **e}) + "\n" for e in case["events"]) + "\n"
                        for case in cases).encode()
        for piece in (0, 1, 7):   # whole lines, and lines split in pieces, as frames split them
            out = build_and_run(REPLAY_HARNESS, [str(piece)], stdin, {"chat_section.inc": section}).decode()
            lines = out.split("\n")
            self.assertEqual(len(lines), len(cases) + 1)   # a line a case, and the last line's end
            for case, got in zip(cases, lines):
                with self.subTest(case=case["name"], piece=piece):
                    shown = [m.split(":", 1) for m in got.split()]
                    self.assertEqual([bytes.fromhex(text).decode() for _, text in shown], case["replies"])
                    self.assertTrue(all(done == "1" for done, _ in shown), "every reply is done")


UPLOAD_HARNESS = r"""
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MUSE_APPS_VM_FILE_PREFIX "/api/gadget/files?path="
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


PATHS_HARNESS = r"""
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MUSE_APPS_VM_FILE_PREFIX "/api/gadget/files?path="
%s
/* stdin: a path a line. stdout: its GET path, a tab, its PUT path. */
int main(void)
{
    char line[512];
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = 0;
        char *get = muse_apps_vm_file_path(line), *put = muse_apps_vm_write_path(line);
        if (!get || !put) return 1;
        printf("%%s\t%%s\n", get, put);
        free(get);
        free(put);
    }
    return 0;
}
"""


class FilePaths(unittest.TestCase):
    """Over the gadget's own network a VM file is read with GET /api/gadget/files?path= and written with PUT on the
    same path, replacing the file and making its folders; the device session over BLE keeps the daemon's
    /fs/raw/ and /fs/upload. Paths are home-relative and percent-encoded but for their slashes."""

    def test_gadget_api_paths(self):
        vm = VM.read_text()
        section = vm[vm.index(UPLOAD_START):vm.index(UPLOAD_END)]
        cases = {
            "workspace/gadgets/apps/clock/app.wasm":
                "/api/gadget/files?path=workspace/gadgets/apps/clock/app.wasm",
            "/workspace/a b&c=d+e#f%.json":
                "/api/gadget/files?path=workspace/a%20b%26c%3Dd%2Be%23f%25.json",
        }
        out = build_and_run(PATHS_HARNESS % section, stdin="".join(p + "\n" for p in cases).encode()).decode()
        for (path, get), line in zip(cases.items(), out.splitlines()):
            self.assertEqual(line.split("\t"), [get, get + "&overwrite=true&create_parent=true"], path)

    def test_the_ble_device_session_keeps_the_daemon_routes(self):
        header = (APPS / "muse_apps_vm.h").read_text()
        self.assertRegex(header, r'#if MUSE_LINK_GADGET_API\n#define MUSE_APPS_VM_FILE_PREFIX "/api/gadget/files\?path="'
                                 r'\n#else\n#define MUSE_APPS_VM_FILE_PREFIX "/fs/raw/"\n#endif')
        link = (ROOT / "components/muse/muse_link.h").read_text()
        self.assertRegex(link, r"#if CONFIG_MUSE_GADGET_BLE_SESSION\n#define MUSE_LINK_GADGET_API false\n#else\n"
                               r"#define MUSE_LINK_GADGET_API true\n#endif")
        files = FILES.read_text()
        self.assertIn('.verb = "PUT", .path = j->route', files)
        self.assertIn('.verb = "POST", .path = "/fs/upload"', files)


class FileWrites(unittest.TestCase):
    """On the device session over BLE a gadget writes a VM file with POST /fs/upload (its write route there;
    /fs/write is the owner's): state saves and app.put send one multipart body each, which a form parser reads back
    as the path, overwrite, create_parent and the file's exact bytes."""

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
    def test_bounds(self):
        vm = VM.read_text()
        # A body piece and its framing fit the smallest message any session takes (a device session over BLE).
        piece = int(re.search(r"#define BODY_PIECE (\d+)", vm).group(1))
        framing = int(re.search(r"#define BLE_CHUNK_OVERHEAD (\d+)",
                                (ROOT / "main/noise_control.cpp").read_text()).group(1))
        smallest = int(re.search(r"#define MG_SESSION_MIN_MESSAGE +(\d+)u",
                                 (ROOT.parent / "protocols/mgcommands.h").read_text()).group(1))
        self.assertLessEqual(piece + framing, smallest)

    def test_permissions(self):
        chat = CHAT.read_text()
        for name in ("gadget_chat_open(", "gadget_chat_close(", "gadget_chat_latest(", "gadget_chat_info(",
                     "gadget_chat_text("):
            self.assertIn('muse_apps_permitted("chat.read")', function(chat, name), name)
        self.assertIn('muse_apps_permitted("chat.send")', function(chat, "int32_t gadget_chat_send("))
        self.assertIn("muse_apps_vm_path(", function(FILES.read_text(), "int32_t gadget_file_read("))

    def test_a_sent_turn_names_the_node(self):
        # chat_send's body names the gadget's node; with none (no id the credentials are for) no turn goes.
        chat = CHAT.read_text()
        priv = (ROOT / "components/muse/muse_chat_priv.h").read_text()
        job = re.search(r"typedef struct \{\s*int32_t op;\s*size_t len;\s*char body\[\];\s*\} send_job_t;", chat).group(0)
        defines = "\n".join(re.findall(r"^#define (?:SEND_TEXT_MAX|MUSE_CHAT_NODE_MAX) .*$", chat + priv, re.M))
        source = r"""
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define GADGET_ERR_ARG (-1)
#define GADGET_ERR_NO_MEMORY (-3)
#define GADGET_ERR_OFFLINE (-6)
#define GADGET_ERR_DENIED (-7)
#define GADGET_ERR_FAILED (-12)
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
typedef void *wasm_exec_env_t;
static void *heap_caps_malloc(size_t n, int caps) { (void)caps; return malloc(n); }
static void heap_caps_free(void *p) { free(p); }
static bool muse_apps_permitted(const char *p) { (void)p; return true; }
static bool muse_link_req_ready(void) { return true; }
static const char *muse_apps_name(void) { return "clock"; }
static size_t muse_apps_vm_json_escape(char *o, const char *s, size_t n) { memcpy(o, s, n); return n; }
static int32_t muse_apps_op_begin(wasm_exec_env_t e, void *b, uint32_t c) { (void)e; (void)b; (void)c; return 5; }
static void muse_apps_op_finish(int32_t op, int32_t r, void *d, size_t n) { (void)op; (void)r; (void)d; (void)n; }
static const char *node = "gadget-0a1b2c";
static const char *muse_chat_node_id(void) { return node; }
@DEFINES@
@JOB@
static char posted[1024];
static int jobs;
static void send_run(void *a) { (void)a; }
static void send_drop(void *a) { (void)a; }
static bool muse_apps_vm_job(void (*run)(void *), void (*drop)(void *), void *arg) {
    (void)run; (void)drop;
    send_job_t *j = arg;
    memcpy(posted, j->body, j->len);
    posted[j->len] = 0;
    jobs++;
    free(j);
    return true;
}
@FIELD@
@SEND@
int main(void) {
    if (gadget_chat_send(NULL, "hi") != 5 || jobs != 1) return 1;
#if MUSE_LINK_GADGET_API
    if (strcmp(posted, "{\"text\":\"[clock on the gadget] hi\",\"output_modality\":\"text\"}")) return 1;
#else
    if (!strstr(posted, "\"node_id\":\"gadget-0a1b2c\"")) return 1;
#endif
    node = "";
    if (gadget_chat_send(NULL, "hi") != GADGET_ERR_OFFLINE || jobs != 1) return 2;
    puts("PASS");
    return 0;
}
"""
        source = (source.replace("@DEFINES@", defines).replace("@JOB@", job)
                  .replace("@FIELD@", function(priv, "static inline size_t muse_chat_node_field("))
                  .replace("@SEND@", function(chat, "int32_t gadget_chat_send(")))
        # The Gadget API's turn is the text alone (the connection names the device); the daemon's (the device
        # session over BLE) names the node.
        for gadget in (1, 0):
            with self.subTest(gadget_api=gadget):
                self.assertIn(b"PASS", build_and_run("#define MUSE_LINK_GADGET_API %d\n" % gadget + source))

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
