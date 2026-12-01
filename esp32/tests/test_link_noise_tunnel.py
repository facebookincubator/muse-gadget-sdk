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

"""Exercise production tunnel/control TX with deterministic DMA pressure and failures."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class LinkNoiseTunnelTest(unittest.TestCase):
    def run_harness(self, case):
        cache = ROOT / ".cache" / "tunnel-throughput"
        cache.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=cache) as tmpdir:
            out = Path(tmpdir)
            # Replace only SDK headers, retaining every production function.
            source = (ROOT / "main/noise_tunnel.cpp").read_text()
            source = "\n".join(
                line for line in source.splitlines()
                if not line.startswith(('#include "esp_', '#include "freertos/'))
            )
            (out / "noise_tunnel.inc").write_text(source + "\n")
            control = (ROOT / "main/noise_control.cpp").read_text()
            start = control.index("static char s_register_req_id[")
            end = control.index("static TaskHandle_t", start)
            registration_state = control[start:end]
            start = control.index("// A control-stream message cut across BodyChunks")
            end = control.index("// The session loop's pause", start)
            (out / "control_inbound.inc").write_text(
                registration_state + control[start:end])
            start = control.index("        s_register_acked = false;")
            end = control.index("        char *reg_json", start)
            (out / "control_registration_reset.inc").write_text(control[start:end])
            start = control.index("struct pending_result {")
            end = control.index("};", start) + 2
            (out / "pending_result.inc").write_text(control[start:end] + "\n")
            # Execute the actual queue drain, tunnel reopen/pump/tick and health
            # check together. Only unrelated RX and WebSocket I/O are omitted.
            start = control.index("        // Once registration is acked")
            end = control.index("        // RX:", start)
            initial_open = control[start:end]
            start = control.index("        // TX: keep exactly one control message")
            end = control.index("    s_connected = false;", start)
            end = control.rindex("    }", start, end)
            (out / "control_tx_turn.inc").write_text(
                initial_open + control[start:end])
            start = control.index("static bool flush_outbound(")
            end = control.index("// ---- Tunnel stream multiplexing", start)
            # The tunnel keeps the full-size control session buffers.
            constants = "#define SMALL_CONTROL_SESSION 0\n#define CARDPUTER_CONTROL_SESSION 0\n" + "\n".join(line for line in control.splitlines()
                                  if line.startswith(("#define CTRL_STREAM_ID",
                                                      "#define CTRL_BODY_CHUNK_MAX",
                                                      "#define RX_IDLE_TIMEOUT_MS",
                                                      "#define OUT_SVC_SCRATCH",
                                                      "#define OUT_ENV_SCRATCH",
                                                      "#define WS_HEADROOM")))
            ws_start = control.index("#if CONFIG_SPIRAM\n#define WS_BUF_SIZE")
            ws_end = control.index("#endif", ws_start) + len("#endif")
            constants += "\n" + control[ws_start:ws_end]
            (out / "control_sender.inc").write_text(constants + "\n" + control[start:end])
            # The control-state cleanup at the top of the label, up to where
            # the session's buffers are released (a free, or a board's #if).
            start = control.index("cleanup:\n") + len("cleanup:\n")
            end = re.compile(r"^(?:#|    free\()", re.M).search(control, start).start()
            (out / "control_cleanup.inc").write_text(control[start:end])
            start = control.index("    // Drain any stale results from previous sessions")
            end = control.index("    // 5. Queue link.register", start)
            (out / "control_start_drain.inc").write_text(control[start:end])
            env = {**os.environ, "TMPDIR": tmpdir,
                   "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                   "UBSAN_OPTIONS": "halt_on_error=1"}
            binary = out / "noise_tunnel"
            json_object = out / "cJSON.o"
            compiled_json = subprocess.run(
                [*shlex.split(os.environ.get("CC", "cc")), "-std=c11",
                 "-Wall", "-Wextra", "-Werror", "-g",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 "-c", str(ROOT / "tests/link_fakes/cJSON.c"),
                 "-o", str(json_object)],
                capture_output=True, text=True, env=env,
            )
            self.assertEqual(compiled_json.returncode, 0,
                             compiled_json.stdout + compiled_json.stderr)
            core = ROOT / "components/noise_core"
            core_sources = [core / "src" / (name + ".cpp") for name in (
                "ClientSession", "InitiatorHandshake", "ServiceCodec", "Status",
                "Transport", "TransportFrameCodec")]
            compiled = subprocess.run(
                [*shlex.split(os.environ.get("CXX", "c++")), "-std=c++17",
                 "-Wall", "-Wextra", "-Werror", "-g",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 "-DCONFIG_SPIRAM=1", "-DCONFIG_HOMEHUB_TUNNEL=1",
                 "-I", str(ROOT / "main"), "-I", tmpdir,
                 "-I", str(core / "include"),
                 str(ROOT / "tests/link_noise_tunnel_harness.cpp"),
                 str(json_object),
                 *(str(src) for src in core_sources),
                 "-o", str(binary)],
                capture_output=True, text=True, env=env,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary), case], capture_output=True, text=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_backpressure_ownership_fairness_and_failure(self):
        self.run_harness("tunnel")

    def test_in_place_batches_keep_their_room_and_order(self) -> None:
        self.run_harness("inplace")

    def test_control_prefix_stream_and_no_whole_payload_copy(self):
        self.run_harness("stream")

    def test_control_contiguous_pressure_pause_resume_and_keepalives(self):
        for case in ("pressure", "heartbeat"):
            with self.subTest(case=case):
                self.run_harness(case)

    def test_sustained_fragmentation_makes_bounded_progress(self):
        self.run_harness("fragmentation")

    def test_each_control_chunk_requires_total_free_burst_margin(self):
        self.run_harness("burst")

    def test_tunnel_ping_defers_under_fragmentation_and_retries(self):
        self.run_harness("ping_fragmentation")

    def test_control_partial_teardown_and_stale_generation(self):
        self.run_harness("lifecycle")

    def test_control_attempted_send_failure_is_fatal(self):
        self.run_harness("failures")

    def test_silent_session_pings_then_reconnects(self):
        self.run_harness("rx_idle")

    def test_dead_connection_reconnects_at_tunnel_timeout(self):
        self.run_harness("dead_connection")

    def test_config_guard_rejects_either_stale_tcp_limit(self):
        source = (ROOT / "cmake" / "validate_config.cmake").read_text()
        start = source.index("# TCP limits:")
        guard = source[start:source.index("endif()", start) + len("endif()")]
        cache = ROOT / ".cache" / "tunnel-throughput"
        cache.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=cache) as tmpdir:
            script = Path(tmpdir) / "guard.cmake"
            base = dict(snd=16384, wnd=16384, cardputer=False, tunnel=True, psram=True,
                        c5=False, lwip_psram=False, dyn_rx=32, ooseq=4, mbox=64,
                        scale=False, ignore_notfound=True)
            c5 = dict(base, snd=65535, wnd=65535, c5=True, lwip_psram=True, dyn_rx=64, ooseq=12)
            c5_scaled = dict(c5, snd=98304, wnd=98304, scale=True, ignore_notfound=False,
                             dyn_rx=96, mbox=96)
            cases = [
                (base, True),
                (dict(base, snd=65535), False),
                (dict(base, wnd=65535), False),
                (dict(base, snd=5760, wnd=5760, cardputer=True, tunnel=False, psram=False), True),
                (dict(base, snd=5760, wnd=5760, cardputer=True, psram=False), False),
                (dict(base, snd=5760, wnd=5760, cardputer=True, tunnel=False), False),
                (dict(base, snd=5760, wnd=5760, tunnel=False, psram=False), False),
                # Other boards get no larger windows, PSRAM or not.
                (dict(base, snd=32768, wnd=32768, lwip_psram=True), False),
                (dict(base, snd=65535, wnd=65535, lwip_psram=True, dyn_rx=64, ooseq=12), False),
                (dict(c5_scaled, c5=False), False),
                # The C5 with the measured setup, and with each part missing.
                (c5, True),
                (dict(c5, snd=32768, wnd=32768), True),
                (dict(c5, ooseq=0), False),          # unbounded out-of-order queue
                (dict(c5, ooseq=13), False),
                (dict(c5, dyn_rx=32), False),        # receive path too shallow
                (dict(c5, lwip_psram=False), False),
                (dict(c5, psram=False), False),
                (dict(c5, snd=131072), False),
                # ESP-IDF drops a mailbox over 64 back to 6 without window scaling.
                (dict(c5, mbox=6), False),
                # Over 64 KiB: window scaling, PSRAM required at boot and a
                # receive path for 96 KiB, each one needed.
                (c5_scaled, True),
                (dict(c5_scaled, scale=False), False),
                (dict(c5_scaled, ignore_notfound=True), False),
                (dict(c5_scaled, dyn_rx=64), False),
                (dict(c5_scaled, mbox=64), False),
                (dict(c5_scaled, wnd=98305), False),
                (dict(c5_scaled, snd=98305), False),
                # The data-path bench (never shipped) may try anything.
                (dict(base, snd=131072, wnd=131072, bench=True), True),
            ]
            on = lambda v: "ON" if v else "OFF"
            for cfg, accepted in cases:
                with self.subTest(**cfg):
                    script.write_text(
                        f"set(CONFIG_LWIP_TCP_SND_BUF_DEFAULT {cfg['snd']})\n"
                        f"set(CONFIG_LWIP_TCP_WND_DEFAULT {cfg['wnd']})\n"
                        f"set(CONFIG_MUSE_BOARD_M5STACK_CARDPUTER_ADV {on(cfg['cardputer'])})\n"
                        f"set(CONFIG_HOMEHUB_TUNNEL {on(cfg['tunnel'])})\n"
                        f"set(CONFIG_SPIRAM {on(cfg['psram'])})\n"
                        f"set(CONFIG_IDF_TARGET_ESP32C5 {on(cfg['c5'])})\n"
                        f"set(CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP {on(cfg['lwip_psram'])})\n"
                        f"set(CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM {cfg['dyn_rx']})\n"
                        f"set(CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS {cfg['ooseq']})\n"
                        f"set(CONFIG_LWIP_TCP_RECVMBOX_SIZE {cfg['mbox']})\n"
                        f"set(CONFIG_LWIP_WND_SCALE {on(cfg['scale'])})\n"
                        f"set(CONFIG_SPIRAM_IGNORE_NOTFOUND {on(cfg['ignore_notfound'])})\n"
                        f"set(CONFIG_HOMEHUB_PIPELINE_BENCH {on(cfg.get('bench'))})\n" + guard
                    )
                    ran = subprocess.run(
                        ["cmake", "-P", str(script)],
                        capture_output=True, text=True,
                        env={**os.environ, "TMPDIR": tmpdir},
                    )
                    self.assertEqual(ran.returncode == 0, accepted,
                                     ran.stdout + ran.stderr)
                    if not accepted:
                        self.assertIn("DMA headroom", " ".join(ran.stderr.split()))

    def test_c5_defaults_pass_the_config_guard(self):
        def values(path):
            out = {}
            for line in path.read_text().splitlines():
                if line.startswith("CONFIG_") and "=" in line:
                    key, _, value = line.partition("=")
                    out[key] = value
            return out
        cfg = values(ROOT / "sdkconfig.defaults")
        cfg.update(values(ROOT / "sdkconfig.defaults.esp32c5"))
        cfg["CONFIG_IDF_TARGET_ESP32C5"] = "y"
        self.assertEqual(cfg["CONFIG_LWIP_TCP_WND_DEFAULT"], "98304")
        # Over 64 KiB needs window scaling, which needs PSRAM required at boot.
        self.assertEqual(cfg["CONFIG_LWIP_WND_SCALE"], "y")
        self.assertEqual(cfg["CONFIG_SPIRAM_IGNORE_NOTFOUND"], "n")
        # The scaled window field (16 bits) has to reach the whole window.
        self.assertLessEqual(int(cfg["CONFIG_LWIP_TCP_WND_DEFAULT"]),
                             0xFFFF << int(cfg["CONFIG_LWIP_TCP_RCV_SCALE"]))
        # Required PSRAM makes Wi-Fi's TX buffers static, in internal RAM.
        self.assertEqual(cfg["CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM"], "4")
        self.assertIn(int(cfg["CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS"]), range(1, 13))
        # The block-ack window may be at most twice the static RX buffers.
        self.assertLessEqual(int(cfg["CONFIG_ESP_WIFI_RX_BA_WIN"]),
                             2 * int(cfg.get("CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM", "16")))
        source = (ROOT / "cmake" / "validate_config.cmake").read_text()
        start = source.index("# TCP limits:")
        guard = source[start:source.index("endif()", start) + len("endif()")]
        names = sorted(set(re.findall(r"CONFIG_[A-Z0-9_]+", guard)))
        lines = []
        for name in names:
            value = cfg.get(name, "")
            if value in ("y", ""):
                value = "ON" if value == "y" else "OFF"
            lines.append(f"set({name} {value})")
        cache = ROOT / ".cache" / "tunnel-throughput"
        cache.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=cache) as tmpdir:
            script = Path(tmpdir) / "guard.cmake"
            script.write_text("\n".join(lines) + "\nset(GADGET_CONFIG_REGEN_HINT x)\n" + guard)
            ran = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True,
                                 env={**os.environ, "TMPDIR": tmpdir})
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_internal_ram_bench_baseline_keeps_the_shared_receive_path(self):
        # tools/coexist/sdkconfig.net-internal16 turns lwIP's PSRAM off, which
        # also turns window scaling off; ESP-IDF then caps the TCP receive
        # mailbox at 64 and would drop the C5's 96 back to its default of 6.
        def values(path):
            return dict(line.split("=", 1) for line in path.read_text().splitlines()
                        if line.startswith("CONFIG_") and "=" in line)
        shared = values(ROOT / "sdkconfig.defaults")
        cfg = dict(shared)
        cfg.update(values(ROOT / "sdkconfig.defaults.esp32c5"))
        cfg.update(values(ROOT / "tools" / "coexist" / "sdkconfig.net-internal16"))
        self.assertEqual(cfg["CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP"], "n")
        self.assertEqual(cfg["CONFIG_LWIP_TCP_WND_DEFAULT"], "16384")
        for key in ("CONFIG_LWIP_TCP_RECVMBOX_SIZE", "CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM"):
            self.assertEqual(cfg[key], shared[key], key)
        self.assertLessEqual(int(cfg["CONFIG_LWIP_TCP_RECVMBOX_SIZE"]), 64)


if __name__ == "__main__":
    unittest.main()
