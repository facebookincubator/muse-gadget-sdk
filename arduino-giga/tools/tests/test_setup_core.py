#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Synthetic archive tests for tools/setup_core.py's strict extractor.

Every archive here is built in a temporary directory; nothing touches an
Arduino install, the network or a device.
    python3 arduino-giga/tools/tests/test_setup_core.py
"""
import io
import os
from pathlib import Path
import stat
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import setup_core  # noqa: E402


def entry(name, kind="file", data=b"", link="", mode=0o644):
    info = tarfile.TarInfo(name)
    info.mode = mode
    if kind == "file":
        info.type = tarfile.REGTYPE
        info.size = len(data)
    elif kind == "dir":
        info.type = tarfile.DIRTYPE
        info.mode = 0o755
    elif kind == "sym":
        info.type = tarfile.SYMTYPE
        info.linkname = link
    elif kind == "hard":
        info.type = tarfile.LNKTYPE
        info.linkname = link
    elif kind == "fifo":
        info.type = tarfile.FIFOTYPE
    elif kind == "chr":
        info.type = tarfile.CHRTYPE
        info.devmajor, info.devminor = 1, 3
    elif kind == "blk":
        info.type = tarfile.BLKTYPE
    return info, (data if kind == "file" else None)


class ExtractorTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.base = Path(self.tmp.name)
        self.outside = self.base / "outside.txt"
        self.outside.write_text("must never change")

    def tearDown(self):
        self.tmp.cleanup()

    def archive(self, entries, name="core.tar.bz2"):
        path = self.base / name
        with tarfile.open(path, "w:bz2") as tar:
            for info, data in entries:
                tar.addfile(info, io.BytesIO(data) if data is not None else None)
        return path

    def extract(self, entries):
        root = self.base / "root"
        if root.exists():
            import shutil
            shutil.rmtree(root)
        return setup_core.safe_extract(self.archive(entries), root), root

    def refuse(self, entries, needle=""):
        with self.assertRaises(setup_core.UnsafeArchive) as ctx:
            self.extract(entries)
        if needle:
            self.assertIn(needle, str(ctx.exception))
        self.assertEqual(self.outside.read_text(), "must never change")
        return ctx.exception

    def test_official_shape_with_inner_hardlink(self):
        # The pinned ArduinoCore-mbed 4.6.0 archive holds exactly this kind of
        # entry: certificates.h hard-linked to an earlier copy in the tree.
        counts, root = self.extract([
            entry("ArduinoCore-mbed", "dir"),
            entry("ArduinoCore-mbed/libraries", "dir"),
            entry("ArduinoCore-mbed/libraries/a/certificates.h", data=b"CERTS"),
            entry("ArduinoCore-mbed/libraries/b/certificates.h", "hard",
                  link="ArduinoCore-mbed/libraries/a/certificates.h"),
            entry("ArduinoCore-mbed/tool.sh", data=b"#!/bin/sh\n", mode=0o4755),
        ])
        self.assertEqual(counts, {"dir": 1, "file": 2, "hard": 1, "sym": 0})
        self.assertEqual((root / "libraries/b/certificates.h").read_bytes(), b"CERTS")
        self.assertFalse((root / "libraries/b/certificates.h").is_symlink())
        mode = os.stat(root / "tool.sh").st_mode
        self.assertFalse(mode & (stat.S_ISUID | stat.S_ISGID | stat.S_ISVTX))  # setuid dropped
        self.assertTrue(mode & stat.S_IXUSR)

    def test_inner_relative_symlinks_allowed(self):
        counts, root = self.extract([
            entry("top", "dir"),
            entry("top/x/file.txt", data=b"hi"),
            entry("top/y", "dir"),
            entry("top/y/to_file", "sym", link="../x/file.txt"),
            entry("top/to_dir", "sym", link="x"),
            entry("top/chain", "sym", link="y/to_file"),
        ])
        self.assertEqual(counts["sym"], 3)
        self.assertEqual((root / "chain").read_bytes(), b"hi")
        self.assertEqual(os.readlink(root / "to_dir"), "x")

    def test_symlink_escapes_refused(self):
        self.refuse([entry("top/a", "sym", link="../../outside.txt")], "escapes")
        self.refuse([entry("top/a", "sym", link="../x")], "escapes")
        self.refuse([entry("top/a", "sym", link="/etc/passwd")], "Unsafe symlink target")
        self.refuse([entry("top/x/f", data=b"1"), entry("top/a", "sym", link="x/../../..")], "escapes")

    def test_symlink_cycles_and_dangling_refused(self):
        self.refuse([entry("top/a", "sym", link="b"), entry("top/b", "sym", link="a")], "cycle")
        self.refuse([entry("top/a", "sym", link="a")], "cycle")
        self.refuse([entry("top/a", "sym", link="missing")], "Dangling")

    def test_symlink_through_symlink_refused(self):
        self.refuse([
            entry("top/x/f", data=b"1"),
            entry("top/s", "sym", link="x"),
            entry("top/t", "sym", link="s/../x/f"),
        ], "through a non-directory")

    def test_entries_below_symlinks_refused(self):
        self.refuse([
            entry("top/x", "dir"),
            entry("top/d", "sym", link="x"),
            entry("top/d/f", data=b"written through the link"),
        ], "below a non-directory")

    def test_hardlink_escapes_refused(self):
        self.refuse([entry("top/a", "hard", link="../outside.txt")], "Unsafe hardlink target")
        self.refuse([entry("top/a", "hard", link="/etc/passwd")], "Absolute hardlink target")
        self.refuse([entry("top/a", "hard", link="other/file")], "outside the core")
        self.refuse([entry("top/a", "hard", link="top/later"), entry("top/later", data=b"1")], "later entry")
        self.refuse([entry("top/x", "dir"), entry("top/a", "hard", link="top/x")], "non-file")
        self.refuse([entry("top/f", data=b"1"), entry("top/s", "sym", link="f"),
                     entry("top/a", "hard", link="top/s")], "non-file")

    def test_bad_names_and_types_refused(self):
        self.refuse([entry("/abs/file", data=b"1")], "Absolute")
        self.refuse([entry("top/../escape", data=b"1")], "Unsafe archive entry")
        self.refuse([entry("top/a\\b", data=b"1")], "Unsafe archive entry")
        self.refuse([entry("top/f", data=b"1"), entry("top/f", data=b"2")], "Duplicate")
        self.refuse([entry("top/f", data=b"1"), entry("other/g", data=b"2")], "More than one top-level")
        self.refuse([entry("top", data=b"x")], "not a directory")
        for kind in ("fifo", "chr", "blk"):
            self.refuse([entry("top/dev", kind)], "Unsupported entry type")

    def test_nothing_written_for_a_refused_archive(self):
        root = self.base / "root"
        with self.assertRaises(setup_core.UnsafeArchive):
            setup_core.safe_extract(self.archive([entry("top/ok", data=b"1"),
                                                  entry("top/bad", "sym", link="../../x")]), root)
        self.assertEqual(list(root.iterdir()), [])  # validation happens before any write

    def test_non_empty_root_refused(self):
        root = self.base / "root"
        root.mkdir()
        (root / "partial").write_text("an earlier attempt")
        with self.assertRaises(RuntimeError):
            setup_core.safe_extract(self.archive([entry("top/f", data=b"1")]), root)
        self.assertEqual((root / "partial").read_text(), "an earlier attempt")

    def test_fingerprint_and_differences(self):
        a = self.base / "a"
        b = self.base / "b"
        for d in (a, b):
            (d / "x").mkdir(parents=True)
            (d / "x/f").write_bytes(b"same")
            os.symlink("x/f", d / "l")
        self.assertEqual(setup_core.tree_fingerprint(a)[0], setup_core.tree_fingerprint(b)[0])
        self.assertEqual(setup_core.tree_differences(a, b), ([], 0))
        (b / "x/f").write_bytes(b"other")
        (b / "extra").write_text("1")
        self.assertNotEqual(setup_core.tree_fingerprint(a)[0], setup_core.tree_fingerprint(b)[0])
        self.assertEqual(setup_core.tree_differences(a, b), (["extra", "x/f"], 2))


if __name__ == "__main__":
    unittest.main(verbosity=2)
