#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Negative controls for shell runner failure propagation; synthetic compilers."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

GIGA = Path(__file__).resolve().parents[2]

FAKE_COMPILER = r'''#!/usr/bin/env python3
import os
from pathlib import Path
import sys
args = sys.argv[1:]
if '-o' not in args:
    raise SystemExit(3)
out = Path(args[args.index('-o') + 1])
mode = os.environ.get('FAKE_MODE', 'runtime_failure')
if 'probe_m32' in out.name and mode == 'missing_m32':
    raise SystemExit(6)
if '-m32' in args and 'probe_m32' not in out.name and mode == 'm32_source_failure':
    raise SystemExit(8)
if mode == 'runtime_failure' and not 'probe_m32' in out.name and '-c' not in args:
    out.write_text('#!/bin/sh\necho synthetic-failure\nexit 9\n')
else:
    out.write_text('#!/bin/sh\necho synthetic-pass\nexit 0\n')
out.chmod(0o755)
'''


class RunnerGates(unittest.TestCase):
    def run_gate(self, runner, mode, required=False):
        with tempfile.TemporaryDirectory(prefix='giga-runner-gate-') as root:
            root = Path(root)
            compiler = root / 'compiler.py'
            compiler.write_text(FAKE_COMPILER)
            compiler.chmod(0o755)
            archive = root / 'ArduinoBLE-2.1.1.zip'
            archive.write_bytes(b'synthetic-not-read-by-failing-parser')
            env = dict(os.environ, CXX=str(compiler), CXX32=str(compiler), CC=str(compiler),
                       CC32=str(compiler), GIGA_TEST_OUT=str(root / 'out'),
                       GIGA_BLE_ARCHIVE=str(archive), FAKE_MODE=mode,
                       GIGA_REQUIRE_M32='1' if required else '0')
            return subprocess.run(['bash', str(GIGA / runner)], env=env, text=True,
                                  capture_output=True, timeout=20)

    def test_ble_parser_failure_is_not_hidden_by_echo(self):
        result = self.run_gate('tests/ble_diag/run_tests.sh', 'runtime_failure')
        self.assertEqual(result.returncode, 9, result.stdout + result.stderr)
        self.assertNotIn('Ran ', result.stderr)

    def test_decoder_failure_is_not_hidden_by_echo(self):
        result = self.run_gate('tests/voice/run_event_tests.sh', 'runtime_failure')
        self.assertEqual(result.returncode, 9, result.stdout + result.stderr)

    def test_decoder_m32_compile_regression_is_not_a_skip(self):
        result = self.run_gate('tests/voice/run_event_tests.sh', 'm32_source_failure', True)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertNotIn('NOT RUN', result.stderr)

    def test_wifi_m32_compile_regression_is_not_a_skip(self):
        result = self.run_gate('tests/wifi_setup/run_tests.sh', 'm32_source_failure', True)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertNotIn('NOT RUN', result.stderr)

    def test_required_decoder_m32_probe_failure_fails_gate(self):
        result = self.run_gate('tests/voice/run_event_tests.sh', 'missing_m32', True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Required 32-bit', result.stderr)

    def test_required_wifi_m32_probe_failure_fails_gate(self):
        result = self.run_gate('tests/wifi_setup/run_tests.sh', 'missing_m32', True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Required 32-bit', result.stderr)

    def test_ble_archive_is_required(self):
        env = dict(os.environ)
        env.pop('GIGA_BLE_ARCHIVE', None)
        with tempfile.TemporaryDirectory(prefix='giga-runner-gate-') as root:
            env['GIGA_TEST_OUT'] = root
            result = subprocess.run(['bash', str(GIGA / 'tests/ble_diag/run_tests.sh')],
                                    env=env, text=True, capture_output=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('GIGA_BLE_ARCHIVE', result.stderr)


if __name__ == '__main__':
    unittest.main()
