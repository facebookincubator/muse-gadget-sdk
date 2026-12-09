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

"""What a peer on the same Wi-Fi can do to the gadget's TCP, on ESP-IDF's own
lwIP with the firmware's hooks (main/lwip_hooks/gadget_hooks.h) compiled in.

The gadget's video port (muse_video_wifi.c, TCP 7766) writes its hello to any
LAN peer that connects, so a peer always has output of ours queued. lwIP sizes
each new segment from the peer's maximum-segment-size option and the largest
window it has advertised, and never rebuilds what is queued: a peer that
lowers either leaves the queued output longer than lwIP will now build, and
the next write fails one of lwIP's assertions ("mss_local is too small", or
"inconsistent oversize vs. space" over the room preallocated with it), which
reboots the device. The guard refuses the option outside a handshake and
keeps lwIP's segment sizing where the queued output already put it, so the
connection survives both and still answers the peer. It holds back nothing
the peer's window governs: a window update alone still releases queued
output, and a size offered in a SYN is still honoured.

It runs with the gadget's TCP sizes from sdkconfig.defaults (MSS, send buffer
and window). Needs ESP-IDF's lwIP source: IDF_PATH (activating ESP-IDF sets
it), or LWIP_SOURCE_DIR naming the lwIP project root.
"""
from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TESTS = ROOT / "tests"
LWIP_CORE = [
    "core/init.c",
    "core/def.c",
    "core/inet_chksum.c",
    "core/ip.c",
    "core/mem.c",
    "core/memp.c",
    "core/netif.c",
    "core/pbuf.c",
    "core/stats.c",
    "core/sys.c",
    "core/tcp.c",
    "core/tcp_in.c",
    "core/tcp_out.c",
    "core/timeouts.c",
    "core/ipv4/icmp.c",
    "core/ipv4/ip4.c",
    "core/ipv4/ip4_addr.c",
    "core/ipv4/ip4_frag.c",
]


def shipped_tcp() -> dict[str, int]:
    """The base profile's MSS, send buffer and window (sdkconfig.defaults; the MSS is every gadget's, and some
    boards size the buffers differently)."""
    text = (ROOT / "sdkconfig.defaults").read_text()
    sizes = {}
    for name, key in (("MSS", "CONFIG_LWIP_TCP_MSS"), ("SND_BUF", "CONFIG_LWIP_TCP_SND_BUF_DEFAULT"),
                      ("WND", "CONFIG_LWIP_TCP_WND_DEFAULT")):
        m = re.search(rf"^{key}=(\d+)$", text, re.M)
        if not m:
            raise AssertionError(f"sdkconfig.defaults sets no {key}")
        sizes[name] = int(m.group(1))
    return sizes


def lwip_source() -> Path | None:
    """ESP-IDF's lwIP: LWIP_SOURCE_DIR, else IDF_PATH's components/lwip/lwip."""
    for candidate in (os.environ.get("LWIP_SOURCE_DIR"),
                      os.environ.get("IDF_PATH") and
                      str(Path(os.environ["IDF_PATH"]) / "components/lwip/lwip")):
        if candidate and (Path(candidate) / "src/core/tcp_in.c").is_file():
            return Path(candidate).resolve()
    return None


class LwipTcpOptionsTest(unittest.TestCase):
    _temp: tempfile.TemporaryDirectory | None = None
    _binary: Path | None = None

    @classmethod
    def tearDownClass(cls) -> None:
        if cls._temp:
            cls._temp.cleanup()
            cls._temp = None

    def harness(self) -> Path:
        cls = type(self)
        if cls._binary:
            return cls._binary
        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no C compiler")
        lwip = lwip_source()
        if not lwip:
            self.skipTest("set IDF_PATH or LWIP_SOURCE_DIR for the lwIP host tests")
        cls._temp = tempfile.TemporaryDirectory()
        out = Path(cls._temp.name) / "lwip_tcp_options"
        command = [
            cc, "-g", "-O1", "-Wall", "-Wextra", "-Werror",
            *(f"-DGADGET_TCP_{name}={value}" for name, value in shipped_tcp().items()),
            f"-I{TESTS / 'lwip_host'}",
            f"-I{ROOT / 'main/lwip_hooks'}",
            f"-I{lwip / 'src/include'}",
            "-o", str(out),
            str(TESTS / "lwip_tcp_options_harness.c"),
        ] + [str(lwip / "src" / name) for name in LWIP_CORE]
        built = subprocess.run(command, text=True, capture_output=True)
        self.assertEqual(built.returncode, 0, built.stdout[-8000:] + built.stderr[-8000:])
        cls._binary = out
        return out

    def run_case(self, case: str) -> str:
        done = subprocess.run([str(self.harness()), case], text=True, capture_output=True,
                              timeout=120)
        self.assertEqual(done.returncode, 0,
                         f"{case} exited {done.returncode}\n{done.stdout[-8000:]}{done.stderr[-8000:]}")
        return done.stdout

    def test_peer_cannot_resize_an_established_connection(self):
        """The crash: a LAN peer shrinks the connection under the queued hello."""
        out = self.run_case("attack")
        self.assertIn(f"still up, mss {shipped_tcp()['MSS']}", out)

    def test_options_split_across_pbufs(self):
        """The same segment, with its options arriving in two pbufs."""
        out = self.run_case("attack-split")
        self.assertIn(f"still up, mss {shipped_tcp()['MSS']}", out)

    def test_peer_cannot_resize_with_a_small_window(self):
        """The same crash without any option: a window below the queued tail."""
        out = self.run_case("attack-window")
        self.assertIn("hello and status reply out", out)

    def test_peer_cannot_resize_under_the_preallocated_tail(self):
        """A window with room for the queued bytes but not for lwIP's own tail."""
        out = self.run_case("attack-oversize")
        self.assertIn("hello and status reply out", out)

    def test_a_window_update_still_releases_queued_output(self):
        """The guard holds back lwIP's sizing, never the peer's window."""
        out = self.run_case("drain")
        self.assertIn("hello out: 400 bytes", out)

    def test_a_well_behaved_peer_is_served(self):
        out = self.run_case("normal")
        self.assertIn("status answered", out)

    def test_a_syn_still_sets_the_segment_size(self):
        out = self.run_case("synmss")
        largest = int(re.search(r"segments, largest (\d+)", out).group(1))
        self.assertGreater(largest, 0)
        self.assertLessEqual(largest, 536)


if __name__ == "__main__":
    unittest.main()
