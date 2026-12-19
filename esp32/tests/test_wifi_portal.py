# SPDX-License-Identifier: Apache-2.0
"""Run the firmware's HTTP and DNS handlers offline with a host C compiler."""
import http.client
import json
import os
from pathlib import Path
import shlex
import shutil
import sys
import socket
import subprocess
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
SRC = HERE.parent / "main"
HOST = "192.168.4.1"
sys.path.insert(0, str(HERE))
from host_sanitizers import sanitizer_flags
from test_link_ota import function_source

CC = shlex.split(os.environ.get("CC", "cc"))


@unittest.skipUnless(CC and shutil.which(CC[0]) and os.name == "posix", "requires a POSIX host with a C compiler")
class PortalTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.exe = Path(temp.name) / "portal"
        (cls.exe.parent / "sdkconfig.h").write_text(
            "#define CONFIG_MUSE_WIFI_PORTAL 1\n")
        subprocess.run([*CC, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        *sanitizer_flags("-fno-sanitize-recover=all"),
                        "-I", SRC, SRC / "portal_wire.c", SRC / "portal_server.c",
                        HERE / "portal_fixture.c", "-o", cls.exe], check=True)

    def start(self, name="", password=""):
        self.proc = subprocess.Popen([self.exe], stdout=subprocess.PIPE,
                                     env=dict(os.environ, TEST_SSID=name, TEST_KEY=password))
        self.addCleanup(self.proc.stdout.close)
        self.addCleanup(self.proc.wait, 3)
        self.addCleanup(self.proc.terminate)
        self.http_port, self.dns_port = map(int, self.proc.stdout.readline().split())

    def http(self, path, status, body=None, **extra):
        headers = {"Host": HOST, "X-Muse-Setup": "test", **extra}
        conn = http.client.HTTPConnection("127.0.0.1", self.http_port, timeout=2)
        try:
            conn.request("GET" if body is None else "POST", path, body, headers)
            response = conn.getresponse()
            self.assertEqual(response.status, status)
            self.assertEqual(response.getheader("Cache-Control"), "no-store")
            if status == 302:
                self.assertEqual(response.getheader("Location"), "http://" + HOST + "/")
            return response.read()
        finally:
            conn.close()

    @unittest.skipUnless(shutil.which("node"), "requires Node.js")
    def test_phone_page(self):
        subprocess.run(["node", "--test", HERE / "wifi_portal_page.test.mjs"], check=True, timeout=20)

    def test_dns_and_page(self):
        self.start()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            udp.settimeout(2)
            for kind in (1, 28):
                question = bytes.fromhex("12340100000100000000000001780000") + bytes([kind, 0, 1])
                udp.sendto(question, ("127.0.0.1", self.dns_port))
                response = udp.recv(512)
                self.assertEqual(response[:2], b"\x12\x34")
                self.assertEqual(response[7], int(kind == 1))
                if kind == 1:
                    self.assertEqual(response[-4:], socket.inet_aton(HOST))
        for path in ("/generate_204", "/hotspot-detect.html", "/connecttest.txt"):
            self.http(path, 302, Host="probe.invalid")
        self.assertEqual(self.http("/", 200), b"phone page")
        self.assertEqual(json.loads(self.http("/networks", 200))["ticket"], "test")

    def test_fragmented_request(self):
        self.start()
        with socket.create_connection(("127.0.0.1", self.http_port), timeout=2) as sock:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            request = f"GET / HTTP/1.1\r\nHost: {HOST}\r\n\r\n".encode()
            for i in range(0, len(request), 2):
                sock.sendall(request[i:i+2])
                time.sleep(0.01)
            with http.client.HTTPResponse(sock) as response:
                response.begin()
                self.assertEqual(response.status, 200)
                self.assertEqual(response.read(), b"phone page")

    def test_join_before_save(self):
        folder = self.exe.parent
        app = (SRC / "app.c").read_text()
        (folder / "join_under_test.c").write_text(
            function_source((SRC / "wifi_portal.c").read_text(), "bool muse_portal_cancelled(") + "\n" +
            function_source(app, "muse_portal_state_t app_portal_try_wifi("))
        subprocess.run([*CC, "-std=gnu11", "-Wall", "-Werror",
                        *sanitizer_flags("-fno-sanitize-recover=all"),
                        "-I", folder, "-I", SRC, "-I", SRC.parent / "components/muse",
                        HERE / "portal_join_fixture.c", "-o", folder / "join"], check=True)
        subprocess.run([folder / "join"], check=True, timeout=5)

    def test_phone_join_stays_after_a_keyboard_join_that_failed(self):
        folder = self.exe.parent
        glue = (SRC / "muse_glue.c").read_text()
        (folder / "keeper_under_test.c").write_text("\n".join([
            glue[glue.index("#define CONNECT_TIMEOUT_MS"):glue.index("_Static_assert")],
            function_source(glue, "static bool load_creds("),
            function_source(glue, "static bool seen_in_scan_locked("),
            function_source(glue, "static void op_wifi_set("),
            function_source(glue, "static void set_fail("),
            function_source(glue, "static void reload_creds("),
            function_source(glue, "static bool save_saved("),
            function_source(glue, "static void keeper_task("),
        ]))
        subprocess.run([*CC, "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function",
                        *sanitizer_flags("-fno-sanitize-recover=all"),
                        "-I", folder, "-I", SRC.parent / "components/muse",
                        HERE / "portal_keeper_fixture.c", "-o", folder / "keeper"], check=True)
        for case, what in ((0, "joined and saved"), (1, "not joined")):
            with self.subTest(what):
                run = subprocess.run([folder / "keeper", str(case)], capture_output=True, text=True, timeout=5)
                self.assertEqual(run.returncode, 0, run.stderr)

    def test_join_arms_once_on_the_panel_for_a_finger_only(self):
        folder = self.exe.parent
        muse = SRC.parent / "components/muse"
        ui = (muse / "muse_ui.c").read_text()
        frame_type = ui[ui.index("typedef enum {\n    PROMPT_FRAME_NONE"):ui.index("} prompt_frame_t;") + 17]
        (folder / "settings_prompt_under_test.c").write_text("\n".join([
            frame_type,
            function_source(ui, "static bool touch_real("),
            function_source(ui, "static bool touch_confirms("),
            function_source(ui, "bool muse_ui_touch_confirms("),
            function_source(ui, "bool muse_ui_settings_prompt_covered("),
            ui[ui.index("static prompt_frame_t s_settings_frame;"):ui.index("void muse_ui_settings_prompt_ask(")],
            function_source(ui, "void muse_ui_settings_prompt_ask("),
            function_source(ui, "static void on_settings_prompt_frame(lv_event_t *e)\n{"),
        ]))
        subprocess.run([*CC, "-std=gnu11", "-Wall", "-Werror",
                        *sanitizer_flags("-fno-sanitize-recover=all"),
                        "-I", folder, HERE / "portal_frame_fixture.c", "-o", folder / "frame"], check=True)
        subprocess.run([folder / "frame"], check=True, timeout=5)

    def test_phone_timer_outlives_idle_menu(self):
        folder = self.exe.parent
        muse = SRC.parent / "components/muse"
        ui = (muse / "muse_ui.c").read_text()
        settings = (muse / "muse_settings_ui.c").read_text()
        radio = (SRC / "wifi_portal.c").read_text()

        (folder / "timers_under_test.c").write_text("\n".join([
            next(line for line in ui.splitlines() if line.startswith("#define MENU_IDLE_CLOSE_MS ")),
            next(line for line in settings.splitlines() if line.startswith("static const int SLEEP_CHOICES[] ")),
            function_source(radio, "static bool active_locked("),
            function_source(radio, "bool muse_portal_active("),
            function_source(radio, "void muse_portal_view("),
            function_source(radio, "static void request_confirmation("),
            function_source(radio, "void muse_portal_shown("),
            function_source(radio, "bool muse_portal_confirm("),
            function_source(radio, "static muse_portal_state_t await_confirmation("),
            function_source(settings, "static void on_phone_confirm("),
            function_source(settings, "static void on_phone_join_shown("),
            function_source(settings, "static void sync_phone_join("),
            function_source(settings, "static const char *phone_message("),
            function_source(settings, "static void tick_phone("),
            function_source(radio, "static muse_portal_state_t serve("),
        ]))
        subprocess.run([*CC, "-std=gnu11", "-Wall", "-Werror",
                        *sanitizer_flags("-fno-sanitize-recover=all"),
                        "-I", folder, "-I", SRC, "-I", muse,
                        HERE / "portal_timer_fixture.c", "-o", folder / "timer"], check=True)
        subprocess.run([folder / "timer"], check=True, timeout=5)

    def test_bad_submissions(self):
        self.start()
        for body in (b"", b"\x00a", b"\x02a", b"\x01\xff", b"\x02a\x00", b"\x01bshort",
                     b"\x01\xc3\xa9"+b"a"*7,  # A character split across SSID and password.
                     b"\x21"+b"a"*33, b"\x01a"+b"g"*64, b"\x01a"+b"a"*65):
            self.http("/join", 400, body)
        for headers in ({"Host": "example.org"}, {"Origin": "https://example.org"},
                        {"X-Muse-Setup": "stale"}, {"Transfer-Encoding": "chunked"}):
            self.http("/join", 400, b"\x01a", **headers)
        self.http("/", 200)

    def test_valid(self):
        for name, password in [("Coffee", ""), (" Café & <test> ", "p+ass & #123 "), ("x"*32, "a"*64)]:
            with self.subTest(name=name):
                self.start(name, password)
                data = bytes([len(name.encode())]) + name.encode() + password.encode()
                self.http("/join", 202, data, Origin="http://" + HOST)
                self.assertEqual(self.proc.wait(timeout=3), 0)


if __name__ == "__main__":
    unittest.main()
