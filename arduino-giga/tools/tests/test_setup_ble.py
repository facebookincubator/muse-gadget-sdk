#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""tools/setup_ble.py: the ArduinoBLE patches, pinning, reproducibility and an untouched original.

Synthetic archives are made from the patches' own preimages (no network). With GIGA_BLE_ARCHIVE set
to the official ArduinoBLE-2.1.1.zip, the real archive is also checked against the pinned results.
"""
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import setup_ble


def preimages(patch_paths):
    """The files each patch expects (context and removed lines at their line numbers, blank lines
    between), keyed by path; a file the patch creates is absent."""
    files = {}
    for patch in patch_paths:
        lines = patch.read_text().splitlines()
        i, path = 0, None
        while i < len(lines):
            line = lines[i]
            if line.startswith("--- "):
                old = line[4:].split("\t")[0]
                path = None if old == "/dev/null" else old[2:]
                i += 2
                continue
            if line.startswith("@@") and path is not None:
                start = int(line.split()[1].split(",")[0][1:])
                body = files.setdefault(path, [])
                while len(body) < start - 1:
                    body.append("")
                i += 1
                while i < len(lines) and not lines[i].startswith(("@@", "--- ")):
                    if lines[i].startswith((" ", "-")):
                        body.append(lines[i][1:])
                    elif lines[i] == "":
                        body.append("")
                    i += 1
                continue
            i += 1
    return {p: "\n".join(b) + "\n" for p, b in files.items()}


def make_archive(path, files):
    with zipfile.ZipFile(path, "w") as z:
        for rel, text in files.items():
            z.writestr(f"{setup_ble.TOP}/{rel}", text)


class Tests(unittest.TestCase):
    def run_setup(self, archive, dest, original=None):
        argv = ["setup_ble.py", "--archive", str(archive), "--destination", str(dest)]
        if original:
            argv += ["--original", str(original)]
        out = io.StringIO()
        with mock.patch.object(sys, "argv", argv), contextlib.redirect_stdout(out):
            setup_ble.main()
        return json.loads(out.getvalue())

    def synthetic(self, root):
        stock = preimages(setup_ble.PATCHES)
        self.assertEqual(sorted(stock), ["src/local/BLELocalCharacteristic.cpp", "src/utility/HCI.cpp", "src/utility/HCI.h",
                                         "src/utility/HCICordioTransport.cpp", "src/utility/HCICordioTransport.h"])
        archive = root / "lib.zip"
        make_archive(archive, stock)
        return archive, stock

    def expected_for(self, archive, root):
        """The synthetic result's hashes, from a plain patch run (what the pins mean for real files)."""
        lib = root / "probe" / "ArduinoBLE"
        setup_ble.safe_extract_zip(archive, lib)
        import subprocess
        for p in setup_ble.PATCHES:
            subprocess.run(["patch", "-p1", "--batch", "--forward", "-i", str(p)], cwd=lib, check=True,
                           stdout=subprocess.DEVNULL)
        return {rel: hashlib.sha256((lib / rel).read_bytes()).hexdigest() for rel in setup_ble.PATCHED_SHA256}

    def test_both_patches_reproducible_and_original_untouched(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            archive, stock = self.synthetic(root)
            installed = root / "installed"
            for rel, text in stock.items():
                (installed / rel).parent.mkdir(parents=True, exist_ok=True)
                (installed / rel).write_text(text)
            tree_before = setup_ble.tree_sha256(installed)
            expected = self.expected_for(archive, root)
            sha = hashlib.sha256(archive.read_bytes()).hexdigest()
            with mock.patch.object(setup_ble, "PINNED_SHA256", sha), mock.patch.object(setup_ble, "PATCHED_SHA256", expected):
                a = self.run_setup(archive, root / "a", installed)
                b = self.run_setup(archive, root / "b")
            self.assertEqual(a["patched_files_sha256"], expected)
            self.assertEqual(b["patched_files_sha256"], expected)
            self.assertTrue(a["original_unchanged"] and a["original_header_still_256"])
            self.assertTrue(a["original_without_disconnect_diagnostics"])
            self.assertEqual(setup_ble.tree_sha256(installed), tree_before)
            self.assertEqual(set(a["patches"]), {p.name for p in setup_ble.PATCHES})
            lib = Path(a["library"])
            cpp = (lib / "src/utility/HCI.cpp").read_text()
            self.assertLess(cpp.index("hciParseDisconnComplete(pdata, _lastDisconnect)"),
                            cpp.index("ATT.removeConnection(disconnComplete->handle"))
            self.assertTrue((lib / "src/utility/HCIDisconnectDiag.h").is_file())

    def test_wrong_archive_refused(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            archive, _ = self.synthetic(root)
            with self.assertRaisesRegex(RuntimeError, "checksum mismatch"):
                self.run_setup(archive, root / "out")
            self.assertFalse((root / "out").exists())

    def test_pins_and_order_enforced(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            archive, _ = self.synthetic(root)
            expected = self.expected_for(archive, root)
            lib = root / "probe" / "ArduinoBLE"
            self.assertEqual(setup_ble.check_patched(lib, expected), expected)
            with self.assertRaisesRegex(RuntimeError, "pinned result"):
                setup_ble.check_patched(lib)  # synthetic files are not the real ones
            cpp = lib / "src/utility/HCI.cpp"
            text = cpp.read_text()
            record = "    if (hciParseDisconnComplete(pdata, _lastDisconnect)) {"
            handlers = "    ATT.removeConnection(disconnComplete->handle, disconnComplete->reason);"
            cpp.write_text(text.replace(record, "@@").replace(handlers, record).replace("@@", handlers))
            with self.assertRaisesRegex(RuntimeError, "recorded before the handlers"):
                setup_ble.check_patched(lib, expected)
            cpp.write_text(text)
            hdr = lib / "src/utility/HCICordioTransport.h"
            hdr.write_text(hdr.read_text().replace("RingBufferN<MG_GIGA_BLE_RX_RING>", "RingBufferN<256>"))
            with self.assertRaisesRegex(RuntimeError, "Receive ring"):
                setup_ble.check_patched(lib, expected)

    @unittest.skipUnless(os.environ.get("GIGA_BLE_ARCHIVE"), "set GIGA_BLE_ARCHIVE to the official ArduinoBLE-2.1.1.zip")
    def test_official_archive(self):
        archive = Path(os.environ["GIGA_BLE_ARCHIVE"])
        with tempfile.TemporaryDirectory() as t:
            r = self.run_setup(archive, Path(t) / "out")
            self.assertEqual(r["archive_sha256"], setup_ble.PINNED_SHA256)
            self.assertEqual(r["patched_files_sha256"], setup_ble.PATCHED_SHA256)


if __name__ == "__main__":
    unittest.main()
