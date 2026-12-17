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

"""Host tests for the portable Link setup, token proof and device session
code (any OS).

Compiles src/mg_json.c, mg_psa.c, mg_setup_crypto.c, mg_setup_store.c,
mg_setup.c, mg_token_proof.c, mg_identity.c, mg_envelope.c,
mg_vm_session.c, mg_vm_link.c and mg_vm_commands.c with the host C compiler
against small Zephyr shims (tests/host/shim) and the host's PSA Crypto
library (mbedTLS 3.6 or 4.x / TF-PSA-Crypto, found with pkg-config
mbedcrypto; or set PSA_CFLAGS and PSA_LIBS), with AddressSanitizer and
UBSan (HOST_SANITIZERS, as in esp32/tests; empty for none), and runs them:

  test_setup_crypto  vectors: esp32/tests/vectors/link_pairing_v5.json
  test_json          the JSON reader and writer
  test_seal          the shared seal (xplat/mg_device_session) on this app's
                     PSA glue, against protocols/test-vectors/mg-session-seal-v1.json
  test_setup         Link setup as the app drives it, storage, rollback,
                     boot recovery, timeouts, the device key and its VM
                     binding, a new setup ending the device session, and the
                     token proof against
                     protocols/test-vectors/mg-token-proof-v1.json
  test_setup_slot    provisioning with the SDK token from the image's slot
                     (CONFIG_MG_SDK_TOKEN_SLOT) and the slot's rules
  test_setup_board   ... and with the token from the board
                     (CONFIG_MG_SDK_TOKEN_BOARD), the board's setup-state hook
  test_button        the button's events (src/mg_button.c) with the LED tick
                     (src/mg_led.c): an edge before the core is up is
                     dropped, then each reaches it in order; at a prompt a
                     real press (and the update key's) counts only if its key
                     was seen up while the LED showed the prompt's cue (the
                     first press after it lit included), however late the
                     input stream delivers it: the key's debounced state
                     as the cue lit, a full input queue, another prompt put
                     up, a buzz, a dark LED, a failed write, and another
                     source's vendor event or ENTER; in the app's input
                     mode (prj.conf)
  test_button_threaded  ... in Zephyr's threaded input mode (for a board
                     that picks it): with a full queue the cue's showing
                     begins once its marker is in, and a release it drops
                     costs one press
  test_button_no_led  ... on a board without a status LED (no led0): no
                     prompt shows and no press confirms one, and no capture
                     starts (no light for the mic)
  test_button_led0_off  ... and on one whose led0 is disabled: its pin is
                     never configured or set
  test_button_led0_pwm  test_button's rows on a board whose led0 is a PWM
                     channel (a pwm-leds node, no gpio led0): it builds,
                     lights the cue at full duty, and confirms as on a GPIO
  test_button_board_cue  ... on a board with no led0 whose own cue output
                     (mg_board_cue_set: an RGB LED, say) shows the cue: it
                     arms, and one press confirms
  test_button_no_keys  ... on a board whose sw0's gpio-keys parent is
                     disabled: it links, and its own key (and any other
                     device's ENTER) is the talk button, confirming no
                     prompt (nothing reads its level, and its device may
                     deliver its events late)
  test_button_sw0_off  ... and on one whose sw0 itself is disabled (its
                     gpio-keys parent enabled): the same
  test_button_siblings  ... on a board whose sw0's gpio-keys node has a
                     second key coded ENTER: each key is judged by its own
                     pin, and one key's release is never evidence for the
                     other's press
  test_button_update_unnamed  ... on a board whose update key's hook names
                     no pin: its debounced state alone is no up evidence,
                     so a press begun before the cue confirms nothing
  test_poweroff      System OFF (src/mg_poweroff.c) with the LED tick: the
                     boot's power gate goes off only once the LED's dark frame
                     went out, a failed dark write written again first
  test_bench         the bench console (src/mg_bench.c) on a release build:
                     its d and u reach the button in order, none lost with
                     the app work queue busy, and a d at a waiting setup is
                     refused
  test_gadget        the gadget basics: clock,
                     low battery, boot record, output hold
  test_smp_gate      CONFIG_MG_SMP_GATE_BOARD's gate (src/mg_smp_gate.c) on
                     every group, set up or not, SAFE, and the board's gate
  test_smp_req_gen   that build's own SMP reassembly wraps
                     (src/mg_smp_req_gen.c): a partial request from a
                     connection that's gone dropped, each request stamped with
                     its first fragment's connection
  test_resample      the 32 -> 24 kHz capture resampler: gain,
                     passband, alias rejection, blocks
  test_envelope      the session messages' decoder on bad input, by hand
  test_envelope_xcheck
                     the same against esp32/components/noise_core's
                     ServiceCodec.cpp (built with the host C++ compiler, CXX)
  test_vm_session    the device session against
                     protocols/test-vectors/mg-session-v1.json byte for byte,
                     the token update, retries, the window, link.invoke,
                     /link-control failures, the board's commands
  test_sealed_clear  Forget's clear only sealed (CONFIG_MG_SESSION_SEALED_CLEAR)
  signing_key        tools/check_signing_key.py on keys made with openssl

  python3 tests/host/run.py [-v]
"""

import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ZEPHYR = HERE.parents[1]
ROOT = ZEPHYR.parent
SRC = ZEPHYR / "src"
sys.path.insert(0, str(ROOT / "esp32/tests"))
from host_sanitizers import sanitizer_flags  # noqa: E402 (HOST_SANITIZERS, as the ESP32 host tests)


def psa_flags():
    if "PSA_CFLAGS" in os.environ or "PSA_LIBS" in os.environ:
        return shlex.split(os.environ.get("PSA_CFLAGS", "")), shlex.split(os.environ.get("PSA_LIBS", ""))
    try:
        cflags = subprocess.check_output(["pkg-config", "--cflags", "mbedcrypto"], text=True)
        libs = subprocess.check_output(["pkg-config", "--libs", "mbedcrypto"], text=True)
    except (OSError, subprocess.CalledProcessError):
        sys.exit("PSA Crypto not found: install mbedtls (brew install mbedtls / apt install "
                 "libmbedtls-dev) or set PSA_CFLAGS and PSA_LIBS")
    return shlex.split(cflags), shlex.split(libs)


def main():
    verbose = "-v" in sys.argv
    cc = shlex.split(os.environ.get("CC", "cc"))
    cxx = shlex.split(os.environ.get("CXX", "c++"))
    pc, pl = psa_flags()
    session_json = ROOT / "protocols/test-vectors/mg-session-v1.json"
    device_hello = json.loads(session_json.read_text())["device_hello"]
    # _GNU_SOURCE: memmem() on glibc.
    common = ["-std=gnu11", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-O1", "-g",
              *sanitizer_flags("-fno-sanitize-recover=undefined")]
    with tempfile.TemporaryDirectory(prefix="mg-host-") as tmp:
        tmp = Path(tmp)
        subprocess.check_call([sys.executable, str(HERE / "gen_vectors.py"),
                               str(ROOT / "esp32/tests/vectors/link_pairing_v5.json"),
                               str(ROOT / "protocols/test-vectors/mg-token-proof-v1.json"),
                               str(tmp / "vectors.h")])
        subprocess.check_call([sys.executable, str(HERE / "gen_update_vectors.py"),
                               str(ROOT / "protocols/test-vectors/mg-update-v2.json"),
                               str(tmp / "update_vectors.h")])
        subprocess.check_call([sys.executable, str(HERE / "gen_session_vectors.py"),
                               str(session_json), str(tmp / "session_vectors.h")])
        subprocess.check_call([sys.executable, str(ZEPHYR / "tools" / "check_nus_words.py"),
                               str(SRC / "mg_nus.c"), str(SRC / "mg_nus_policy.h")])
        subprocess.check_call([sys.executable, str(ZEPHYR / "tools" / "check_owner_reads.py"), str(SRC)])
        subprocess.check_call([sys.executable, str(ZEPHYR / "tools" / "check_log_secrets.py"), str(SRC)])
        subprocess.check_call([sys.executable, str(ZEPHYR / "tools" / "check_button_pin.py"), str(SRC)])
        subprocess.check_call([sys.executable, str(HERE / "gen_sealed_data.py"),
                               str(ROOT / "protocols/test-vectors/mg-session-seal-v1.json"),
                               str(tmp / "sealed_data_vectors.h")])
        seal_dir = ROOT / "xplat/mg_device_session"
        subprocess.check_call([sys.executable, str(seal_dir / "tests/gen_seal_vectors.py"),
                               str(ROOT / "protocols/test-vectors/mg-session-seal-v1.json"),
                               str(tmp / "seal_vectors.h")])
        inc = ["-I" + str(HERE / "shim"), "-I" + str(tmp), "-I" + str(SRC),
               "-I" + str(ROOT / "protocols"), "-I" + str(ROOT / "esp32/main"),
               # After src: this app's own mg_token_proof.h comes first.
               "-I" + str(seal_dir / "include"),
               "-I" + str(ROOT / "xplat/mg_link_setup/include"),
               # mgls_crypto.h's PSA types, as the board builds it.
               "-DMGLS_CRYPTO_PSA",
               # The test hooks (fixed keys and nonces), never in firmware.
               "-DMG_HOST_TEST",
               "-DCONFIG_MG_LOG_LEVEL=3", '-DCONFIG_MG_SDK_TOKEN="mgst_host_test"',
               # The device session as the vectors' device: its hello's limits.
               "-DCONFIG_MG_VM_SESSION_MAX_MESSAGE=%d" % device_hello["max_message"],
               "-DCONFIG_MG_VM_SESSION_WINDOW=%d" % device_hello["window"],
               "-DCONFIG_MG_VM_SESSION_TX_QUEUE=4096",
               "-DCONFIG_MG_VM_LINK_CONTROL_MAX=2048", "-DCONFIG_MG_VM_LINK_COMMANDS_MAX=8",
               "-DCONFIG_MG_VM_LINK_HEARTBEAT_S=86400", "-DCONFIG_MG_VM_KEEPALIVE_MS=15000", "-DCONFIG_MG_VM_IDLE_CLOSE_MS=20000", "-DCONFIG_MG_VM_COMMAND_LED=1"]
        transcript = str(ROOT / "esp32/main/pairing_transcript.c")
        crypto = [str(SRC / "mg_setup_crypto.c"), str(SRC / "mg_psa.c")]
        # The vendored seal on this app's PSA Crypto (src/mg_seal_crypto.c).
        seal = [str(seal_dir / "src/mg_session_seal.c"), str(SRC / "mg_seal_crypto.c")]
        setup = [str(HERE / "host_zephyr.c"), str(SRC / "mg_setup.c"),
                 str(SRC / "mg_setup_store.c"), str(SRC / "mg_token_proof.c"),
                 str(SRC / "mg_json.c"), str(SRC / "mg_identity.c"), transcript] + crypto + seal
        tests = {
            "test_setup_crypto": [str(HERE / "test_setup_crypto.c"), transcript] + crypto,
            "test_json": [str(HERE / "test_json.c"), str(SRC / "mg_json.c")],
            # The shared seal's own vectors, on this app's crypto glue.
            "test_seal": [str(seal_dir / "tests/test_seal.c"), str(SRC / "mg_psa.c")] + seal,
            # With the device session, which a new setup's commit ends.
            "test_setup": [str(HERE / "test_setup.c"), str(SRC / "mg_vm_session.c"),
                           str(SRC / "mg_vm_link.c"), str(SRC / "mg_envelope.c")] + setup,
            "test_gadget": [str(HERE / "test_gadget.c"), str(HERE / "host_zephyr.c"),
                            str(SRC / "mg_clock.c"), str(SRC / "mg_power.c"),
                            str(SRC / "mg_led_pattern.c"), str(SRC / "mg_boot.c"), "-lm"],
            # CONFIG_MG_SMP_GATE_BOARD's gate through its MCUmgr callback.
            # The button's events from boot (none before the core is up), and
            # a press counting at a prompt only if its key was seen up while it
            # showed, with the LED tick that lights the prompt's cue.
            "test_button": [str(HERE / "test_button.c"), str(HERE / "host_zephyr.c"),
                            str(SRC / "mg_button.c"), str(SRC / "mg_led.c"),
                            str(SRC / "mg_led_pattern.c")],
            # System OFF, the boot's power gate included, only once the LED's
            # dark frame went out.
            "test_poweroff": [str(HERE / "test_poweroff.c"), str(HERE / "host_zephyr.c"),
                              str(SRC / "mg_poweroff.c"), str(SRC / "mg_led.c"),
                              str(SRC / "mg_led_pattern.c"), str(SRC / "mg_power.c")],
            # The bench console's d and u on a release build: in order, none lost.
            "test_bench": [str(HERE / "test_bench.c"), str(HERE / "host_zephyr.c"),
                           str(SRC / "mg_bench.c")],
            "test_smp_gate": [str(HERE / "test_smp_gate.c"), str(HERE / "host_zephyr.c"),
                              str(SRC / "mg_smp_gate.c")],
            # ... and that build's reassembly wraps, in smp_bt's order.
            "test_smp_req_gen": [str(HERE / "test_smp_req_gen.c"), str(HERE / "host_zephyr.c"),
                                 str(SRC / "mg_smp_req_gen.c")],
            "test_resample": [str(HERE / "test_resample.c"), str(SRC / "mg_resample.c"), "-lm"],
            "test_envelope": [str(HERE / "test_envelope.c"), str(SRC / "mg_envelope.c")],
            "test_vm_session": [str(HERE / "test_vm_session.c"), str(SRC / "mg_vm_session.c"),
                                str(SRC / "mg_vm_link.c"), str(SRC / "mg_vm_commands.c"),
                                str(SRC / "mg_envelope.c")] + setup,
        }
        noise_core = ROOT / "esp32/components/noise_core"
        # ServiceCodec.cpp itself, beside mg_envelope.c (C compiled as C).
        xcheck_obj = tmp / "mg_envelope.o"
        cxx_ok = subprocess.run(cc + common + inc + ["-c", str(SRC / "mg_envelope.c"), "-o",
                                                     str(xcheck_obj)],
                                capture_output=True, text=True).returncode == 0
        failed = 0
        # The session's own build: mg_setup.c and mg_token_proof.c end it.
        # Provisioning with the SDK token from the image's slot
        # (CONFIG_MG_SDK_TOKEN_SLOT): empty, filled, longest, malformed.
        tests["test_setup_slot"] = tests["test_setup"]
        # ... and with the token from the board (CONFIG_MG_SDK_TOKEN_BOARD).
        tests["test_setup_board"] = tests["test_setup"]
        # Forget's clear only sealed (CONFIG_MG_SESSION_SEALED_CLEAR, off by default).
        tests["test_sealed_clear"] = tests["test_vm_session"]
        # The button in the app's input mode (prj.conf), and in Zephyr's
        # default threaded mode, the input thread and its queue.
        tests["test_button_threaded"] = tests["test_button"]
        # A board without a status LED (no led0).
        tests["test_button_no_led"] = tests["test_button"]
        # ... and one whose led0 is disabled.
        tests["test_button_led0_off"] = tests["test_button"]
        # ... and one whose led0 is a PWM channel.
        tests["test_button_led0_pwm"] = tests["test_button"]
        # ... and one whose cue is the board's own output (no led0).
        tests["test_button_board_cue"] = tests["test_button"]
        # ... and one whose sw0's gpio-keys parent is disabled.
        tests["test_button_no_keys"] = tests["test_button"]
        # ... and one whose sw0 itself is disabled.
        tests["test_button_sw0_off"] = tests["test_button"]
        # ... and one whose sw0's gpio-keys node has a second ENTER key.
        tests["test_button_siblings"] = tests["test_button"]
        # ... and one whose update key's hook names no pin.
        tests["test_button_update_unnamed"] = tests["test_button"]
        prj = (ZEPHYR / "prj.conf").read_text().splitlines()
        input_mode = ["-DCONFIG_INPUT_MODE_SYNCHRONOUS=1"] if "CONFIG_INPUT_MODE_SYNCHRONOUS=y" in prj else []
        extra = {"test_button": ["-DCONFIG_MG_UPDATE_KEY=1",  # the update key's path too
                                 "-DCONFIG_INPUT_GPIO_KEYS=1"] + input_mode,  # sw0 a gpio-keys key
                 "test_button_threaded": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                          "-DMG_TEST_INPUT_THREAD=1"],
                 "test_button_no_led": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                        "-DHOST_NO_LED0=1", "-Wno-unused-function"] + input_mode,
                 "test_button_led0_pwm": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                          "-DHOST_LED0_PWM=1"] + input_mode,
                 "test_button_led0_off": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                          "-DHOST_LED0_DISABLED=1", "-Wno-unused-function"] + input_mode,
                 "test_button_board_cue": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                           "-DHOST_NO_LED0=1", "-DHOST_BOARD_CUE=1",
                                           "-Wno-unused-function"] + input_mode,
                 "test_button_no_keys": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                         "-DHOST_SW0_PARENT_DISABLED=1", "-Wno-unused-function"] + input_mode,
                 "test_button_sw0_off": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                         "-DHOST_SW0_DISABLED=1", "-Wno-unused-function"] + input_mode,
                 "test_button_siblings": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                          "-DHOST_SW0_SIBLING=1", "-Wno-unused-function"] + input_mode,
                 "test_button_update_unnamed": ["-DCONFIG_MG_UPDATE_KEY=1", "-DCONFIG_INPUT_GPIO_KEYS=1",
                                                "-DHOST_UPDATE_UNNAMED=1",
                                                "-Wno-unused-function"] + input_mode,
                 "test_poweroff": ["-DCONFIG_HWINFO=1", "-DCONFIG_MG_BATTERY_RESUME_MV=3500"],
                 "test_smp_req_gen": ["-DCONFIG_MCUMGR_TRANSPORT_REASSEMBLY=1",
                                      "-DCONFIG_MCUMGR_TRANSPORT_NETBUF_USER_DATA_SIZE=24",
                                      "-DCONFIG_MCUMGR_TRANSPORT_NETBUF_MIN_USER_DATA_SIZE=8"],
                 "test_vm_session": ["-DCONFIG_MG_VM_SESSION=1",
                                     '-DCONFIG_MG_DEVICE_PRODUCT_CODE="XN54"',
                                     '-DCONFIG_BOARD="xiao_nrf54l15"'],
                 "test_sealed_clear": ["-DCONFIG_MG_VM_SESSION=1", "-DCONFIG_MG_SESSION_SEALED_CLEAR=1",
                                       '-DCONFIG_MG_DEVICE_PRODUCT_CODE="XN54"',
                                       '-DCONFIG_BOARD="xiao_nrf54l15"',
                                       "-Wno-unused-function"],  # runs only its own test
                 "test_setup": ["-DCONFIG_MG_VM_SESSION=1"],
                 "test_setup_slot": ["-DCONFIG_MG_VM_SESSION=1", "-DCONFIG_MG_SDK_TOKEN_SLOT=1",
                                     "-Wno-unused-function"],  # runs only provisioning and the slot's tests
                 "test_setup_board": ["-DCONFIG_MG_VM_SESSION=1", "-DCONFIG_MG_SDK_TOKEN_BOARD=1",
                                      "-Wno-unused-function"]}
        builds = {name: cc + common + inc + extra.get(name, []) + pc + srcs + pl
                  for name, srcs in tests.items()}
        builds["test_envelope_xcheck"] = cxx + [
            "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            *sanitizer_flags("-fno-sanitize-recover=undefined"),
            "-I" + str(SRC), "-I" + str(noise_core / "include"),
            str(HERE / "test_envelope_xcheck.cpp"), str(noise_core / "src/ServiceCodec.cpp"),
            str(noise_core / "src/Status.cpp"), str(xcheck_obj)]
        for name, cmd in builds.items():
            exe = tmp / name
            if name == "test_envelope_xcheck" and not cxx_ok:
                print(f"{name}: BUILD FAILED (mg_envelope.c)")
                failed += 1
                continue
            build = subprocess.run(cmd + ["-o", str(exe)], capture_output=True, text=True)
            if build.returncode:
                print(f"{name}: BUILD FAILED\n{build.stdout}{build.stderr}")
                failed += 1
                continue
            env = dict(os.environ, HOST_VERBOSE="1") if verbose else os.environ
            run = subprocess.run([str(exe)], capture_output=True, text=True, env=env)
            out = (run.stdout + run.stderr).strip()
            last = out.splitlines()[-1] if out else ""
            print(f"{name}: {'ok' if run.returncode == 0 else 'FAILED'} ({last})")
            if run.returncode or verbose:
                print(out)
            failed += run.returncode != 0
        failed += window_check(cc + common + pc, inc, tmp, device_hello["window"])
        failed += flash_hex_check()
        failed += signing_key_check()
        failed += image_id_check()
        failed += owner_keys_check()
        failed += owner_resume_check()
        failed += owner_forget_check()
        failed += crash_hold_check()
        sys.exit(1 if failed else 0)


def window_check(cc, inc, tmp, vectors_window):
    """CONFIG_MG_VM_SESSION_WINDOW: the device's hello is always sealed, and a
    sealed hello's window is at least 4 (mgcommands.h, Opening), so a window
    of 1 to 3 doesn't build (mg_vm_session.c's #error); 4 and the vectors' do."""
    flags = [f for f in inc if not f.startswith("-DCONFIG_MG_VM_SESSION_WINDOW=")]
    bad = []
    for w, want in ((1, False), (3, False), (4, True), (vectors_window, True)):
        r = subprocess.run(cc + flags + ["-DCONFIG_MG_VM_SESSION=1",
                                         "-DCONFIG_MG_VM_SESSION_WINDOW=%d" % w, "-c",
                                         str(SRC / "mg_vm_session.c"), "-o",
                                         str(tmp / "window.o")],
                           capture_output=True, text=True)
        built = r.returncode == 0
        if built != want or (not want and "CONFIG_MG_VM_SESSION_WINDOW must be 4" not in r.stderr):
            bad.append(f"window {w}: {'built' if built else 'refused'}")
    print(f"window: {'ok' if not bad else 'FAILED'} (4 windows{': ' + '; '.join(bad) if bad else ''})")
    return 1 if bad else 0


def flash_hex_check():
    """tools/flash_hex.py's flash plan: every flash blanks MCUboot's swap
    state in both slots, slot0's last 16 KB and slot1's trailer (so a test
    image staged in slot1 earlier can't swap over the app just flashed),
    slot1's trailer being only what the clip queue never writes when the
    clips live in slot1; the rest of slot1 and the settings stay unless
    --fresh. The hex itself too when intelhex is there (the Zephyr venv)."""
    import importlib.util
    import shutil
    import tempfile
    spec = importlib.util.spec_from_file_location("flash_hex", HERE.parents[1] / "tools" / "flash_hex.py")
    fh = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fh)
    K = 16 * 1024
    s0, s1, st = (0x10000, 0xb2000), (0xc2000, 0xb2000), (0x174000, 0x8000)
    dts = "".join("%s_partition: partition@%x {\n\tlabel = \"%s\";\n\treg = < %#x %#x >;\n};\n"
                  % (n, o, n, o, z) for n, (o, z) in (("slot0", s0), ("slot1", s1), ("storage", st)))
    q = "CONFIG_MG_QUEUE_IN_SLOT1=y\nCONFIG_MG_QUEUE_SLOT1_TRAILER=0x3000\n"
    noq = "# CONFIG_MG_QUEUE_IN_SLOT1 is not set\n"
    bad = []
    cases = 0

    def check(what, ok):
        nonlocal cases
        cases += 1
        if not ok:
            bad.append(what)

    s1_end = s1[0] + s1[1]
    try:
        from intelhex import IntelHex
    except ImportError:
        IntelHex = None
    if IntelHex is not None:
        d = Path(tempfile.mkdtemp(prefix="mg-flash-hex-"))
        try:
            (d / "mcuboot/zephyr").mkdir(parents=True)
            (d / "zephyr/zephyr").mkdir(parents=True)
            for f, at in (("mcuboot/zephyr/zephyr.hex", 0), ("zephyr/zephyr/zephyr.signed.hex", s0[0])):
                ih = IntelHex()
                ih.frombytes(bytes(range(1, 40)), offset=at)
                ih.write_hex_file(str(d / f))
            (d / "zephyr/zephyr/zephyr.dts").write_text(dts)
            for config, keep in ((q, 0x3000), (noq, K)):
                (d / "zephyr/zephyr/.config").write_text(config)
                ih = fh.build_hex(d, False)
                have = ih.todict()
                check("the hex blanks slot1's trailer (%#x)" % keep,
                      all(have.get(a) == 0xFF for a in range(s1_end - keep, s1_end)))
                check("the hex leaves slot1 below its trailer", (s1_end - keep - 1) not in have)
                check("the hex leaves slot1's header", s1[0] not in have)
                check("the hex leaves the settings", st[0] not in have)
                check("the hex blanks slot0's trailer",
                      all(have.get(a) == 0xFF for a in range(s0[0] + s0[1] - K, s0[0] + s0[1])))
        except Exception as e:  # noqa: BLE001 - any failure is a failed row
            bad.append("the hex: %r" % e)
        finally:
            shutil.rmtree(d)
    try:
        parts = fh.partitions(dts)
        check("slot1's trailer with the clips in slot1", fh.slot1_trailer(q) == 0x3000)
        check("slot1's trailer without", fh.slot1_trailer(noq) == K)
        try:
            fh.slot1_trailer("CONFIG_MG_QUEUE_IN_SLOT1=y\n")
            check("a .config without the queue's trailer is refused", False)
        except SystemExit:
            check("a .config without the queue's trailer is refused", True)
        plan = fh.blank_plan(parts, False, 0x3000)
        check("plan: slot0's and slot1's trailers only",
              [(a, z) for a, z, _ in plan] == [(s0[0] + s0[1] - K, K), (s1_end - 0x3000, 0x3000)])
        fresh = [(a, z) for a, z, _ in fh.blank_plan(parts, True, 0x3000)]
        check("plan --fresh: slot1's ends and the settings too",
              (s1[0], K) in fresh and (s1_end - K, K) in fresh and st in fresh)
    except Exception as e:  # noqa: BLE001
        bad.append("the plan: %r" % e)
    note = "" if IntelHex is not None else ", plan only: no intelhex"
    print(f"flash_hex: {'ok' if not bad else 'FAILED'} ({cases} cases{note}"
          f"{': ' + '; '.join(bad) if bad else ''})")
    return 1 if bad else 0


def signing_key_check():
    """tools/check_signing_key.py: a build signed with one
    of MCUboot's public development keys (in its tree, or a copy elsewhere,
    re-encoded too) fails unless it's a development build; a private key, or
    the dev key with --dev-ok, passes; no key, a missing one, one that doesn't
    parse or an MCUboot directory that can't be read fails. Keys made with
    openssl."""
    import shutil
    import subprocess
    import tempfile
    tool = HERE.parent.parent / "tools" / "check_signing_key.py"
    d = Path(tempfile.mkdtemp())
    try:
        mcuboot = d / "mcuboot"
        mcuboot.mkdir()
        dev = mcuboot / "root-ec-p256.pem"
        mine = d / "mine.pem"
        copy = d / "copied.pem"
        for k in (dev, mine):
            subprocess.run(["openssl", "genpkey", "-algorithm", "EC", "-pkeyopt",
                            "ec_paramgen_curve:P-256", "-out", str(k)],
                           check=True, capture_output=True)
        # The same key in another encoding (PKCS#8 or SEC1, whichever it isn't).
        subprocess.run(["openssl", "pkey", "-in", str(dev), "-out", str(copy)],
                       check=True, capture_output=True)
        if copy.read_bytes() == dev.read_bytes():
            subprocess.run(["openssl", "ec", "-in", str(dev), "-out", str(copy)],
                           check=True, capture_output=True)
        junk = d / "junk.pem"
        junk.write_text("-----BEGIN EC PRIVATE KEY-----\nnot-a-key\n-----END EC PRIVATE KEY-----\n")
        secret = [k.read_text().splitlines()[1] for k in (dev, mine)]
        cases = [((dev,), 1), ((dev, "--dev-ok"), 0), ((copy,), 1), ((mine,), 0),
                 (("",), 1), ((d / "missing.pem",), 1), ((mine, "--dev-ok"), 0),
                 ((junk,), 1), ((mine, "--mcuboot", str(d / "none")), 1)]
        # A blocklist file (--blocklist: public-key sha256 per line): a real
        # key listed there by its public half counts as public. The list is
        # this test's own, made here.
        listed = d / "listed.pem"
        try:
            made = subprocess.run(["openssl", "ecparam", "-name", "prime256v1", "-genkey",
                                   "-noout", "-out", str(listed)],
                                  capture_output=True).returncode == 0
        except OSError:
            made = False
        if made:
            der = subprocess.run(["openssl", "pkey", "-in", str(listed), "-pubout", "-outform",
                                  "DER"], capture_output=True).stdout
            import hashlib
            bl = d / "blocklist.sha256"
            bl.write_text("# test\n%s  test-key  test\n" % hashlib.sha256(der).hexdigest())
            cases += [((listed,), 0), ((listed, "--blocklist", bl), 1),
                      ((listed, "--blocklist", bl, "--dev-ok"), 0), ((mine, "--blocklist", bl), 0)]
        # No openssl, no blocklist rows: a failure, never a silent skip.
        bad = [] if made else ["blocklist rows: openssl couldn't make a key"]
        for args, want in cases:
            rest = [str(x) for x in args[1:]]
            cmd = [sys.executable, str(tool), "--key", str(args[0])]
            cmd += [] if "--mcuboot" in rest else ["--mcuboot", str(mcuboot)]
            cmd += rest
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != want or any(x in r.stdout + r.stderr for x in secret):
                bad.append(f"{args}: rc {r.returncode}, want {want}")
    finally:
        shutil.rmtree(d)
    print(f"signing_key: {'ok' if not bad else 'FAILED'} ({len(cases)} cases"
          f"{': ' + '; '.join(bad) if bad else ''})")
    return 1 if bad else 0


def owner_keys_check():
    """mg_setup.c's forget_owner_settings(): a settings listing can end early, so every key the firmware writes
    under mg/ is looked up by name after the erase (its known[] list) unless the erase keeps it (the setup's own
    store, mg/setup..., and the unit's power-off state, mg/off). A key added later and left out of known[] fails
    here, never left to a listing alone."""
    setup = (SRC / "mg_setup.c").read_text()
    known = set(re.findall(r'"(mg/[A-Za-z0-9_]+)"', re.search(r"known\[\] = \{([^}]*)\}", setup).group(1)))
    written = set()
    for path in sorted(ZEPHYR.rglob("*.[ch]")):
        if HERE.parent in path.parents:
            continue   # the tests' own keys
        written |= set(re.findall(r'"(mg/[A-Za-z0-9_]+)', path.read_text(errors="replace")))
    missing = sorted(k for k in written - known if k not in ("mg/setup", "mg/off"))
    print("owner_keys: ok" if not missing and known
          else f"owner_keys: FAILED (written but not in forget_owner_settings()'s known[]: {', '.join(missing)})")
    return 0 if not missing and known else 1


def owner_resume_check():
    """main.c finishes a re-setup's owed erase of the last owner's settings right after the setup store's load, before
    anything else at boot reads or saves them (test_setup's boot() does the same)."""
    main_c = (SRC / "main.c").read_text()
    call = "(void)mg_setup_store_load();"
    load = main_c.find(call)
    resume = main_c.find("mg_setup_owner_resume()", load)
    between = main_c[load + len(call):resume] if load >= 0 and resume >= 0 else None
    # Only a comment, or the if that takes its result, between them.
    ok = between is not None and re.sub(r"/\*.*?\*/", "", between, flags=re.S).strip() in ("", "if (")
    print("owner_resume: ok" if ok else "owner_resume: FAILED (main.c must call mg_setup_owner_resume() right after "
          "mg_setup_store_load())")
    return 0 if ok else 1


def crash_hold_check():
    """mg_health.c's boot save of a crash breadcrumb (mg/crash, which the owed erase takes) is held while a re-setup's
    erase of the last owner's settings is owed, as settings and clock saves are; it runs before the store's load, so it
    asks the record itself (test_setup checks mg_setup_store_owner_due_before_load())."""
    health = (SRC / "mg_health.c").read_text()
    start = health.find("void mg_health_persist(void)")
    body = health[start:health.find("\n}\n", start)] if start >= 0 else ""
    ask = body.find("mg_setup_store_owner_due_before_load()")
    save = body.find("settings_save_one(CRASH_KEY")
    ok = 0 <= ask < save and "have_new_crash && held" in body and "} else if (!held) {" in body
    print("crash_hold: ok" if ok else "crash_hold: FAILED (mg_health_persist() must hold mg/crash while the owner "
          "erase is owed)")
    return 0 if ok else 1


def owner_forget_check():
    """main.c's owner forget drops the clock's offset and flags from RAM without reading back a stored copy whose erase
    failed (test_gadget checks mg_clock_forget() itself)."""
    main_c = (SRC / "main.c").read_text()
    start = main_c.find("void mg_app_owner_forget(void)")
    body = main_c[start:main_c.find("\n}\n", start)] if start >= 0 else ""
    ok = "mg_clock_forget();" in body and "mg_clock_load();" not in body
    print("owner_forget: ok" if ok else "owner_forget: FAILED (mg_app_owner_forget() must use mg_clock_forget())")
    return 0 if ok else 1


def image_id_check():
    """cmake/mg_image_id.cmake: the plain, token, bench and dirty builds of a
    commit get different MCUboot image ids, each variant rises with N, the
    variant is read from every way an option reaches the image and held to
    the configuration after Kconfig (tests/host/image_id_check.cmake)."""
    import shutil
    import subprocess
    import tempfile
    cmake = shutil.which("cmake")
    if not cmake:
        print("image_id: FAILED (no cmake)")
        return 1
    d = tempfile.mkdtemp(prefix="mg-image-id-")
    try:
        r = subprocess.run([cmake, "-DTMP=" + d, "-P", str(HERE / "image_id_check.cmake")],
                           capture_output=True, text=True)
    finally:
        shutil.rmtree(d)
    ok = r.returncode == 0 and "image_id: ok" in (r.stdout + r.stderr)
    print("image_id: ok" if ok else f"image_id: FAILED {r.stdout}{r.stderr}")
    return 0 if ok else 1


if __name__ == "__main__":
    main()
