#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Synthetic packaging tests; never read private material or publish artifacts."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import zipfile

TOOLS=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location("package_source",TOOLS/"package_source.py")
pack=importlib.util.module_from_spec(spec)
spec.loader.exec_module(pack)
BASE="ae7869d53db45a860c6761396badafea0423f388"

class PackageTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory()
        self.home=Path(self.temp.name)
        self.root=self.home/"repository"
        self.root.mkdir()
        self.names=[]
        self.add("arduino-giga/README.md",b"Synthetic public source\n")
        self.add("arduino-giga/src/example.cpp",b"int example() { return 1; }\n")
        self.output=self.home/"source.zip"

    def tearDown(self):
        self.temp.cleanup()

    def add(self,name,data):
        p=self.root/name;p.parent.mkdir(parents=True,exist_ok=True);p.write_bytes(data)
        self.names.append(name);return p

    def invoke(self,*extra):
        def git(args,**kwargs):
            if args[:2]==["git","ls-files"]:
                return b"\0".join(n.encode() for n in self.names)+b"\0"
            if args==["git","rev-parse","HEAD"]:return BASE+"\n"
            raise AssertionError("Unexpected command")
        argv=["package_source.py","--out",str(self.output),*map(str,extra)]
        with mock.patch.object(pack,"__file__",str(self.root/"arduino-giga/tools/package_source.py")), \
             mock.patch.object(pack.subprocess,"check_output",side_effect=git), \
             mock.patch("sys.argv",argv),contextlib.redirect_stdout(io.StringIO()):
            pack.main()

    def firmware(self,bench=False,valid=True):
        p=self.home/"firmware/app.bin";p.parent.mkdir()
        vector=(0x24080000).to_bytes(4,"little")+(0x08040009).to_bytes(4,"little")
        p.write_bytes((vector if valid else b"\xff"*8)+b"\0"*24)
        (p.parent/"build-configuration.txt").write_text("variant=bench\nbench_console=1\n" if bench else "variant=release\nbench_console=0\n")
        return p

    def test_manifest_and_readback(self):
        self.invoke()
        with zipfile.ZipFile(self.output) as z:
            self.assertIsNone(z.testzip())
            m=json.loads(z.read("manifest.json"))
            self.assertEqual(m["base_commit"],BASE)
            self.assertEqual(set(m["files"]),set(self.names))
            self.assertFalse(m["private_assets_included"])

    def test_private_and_editor_entries(self):
        for name in ("arduino-giga/.private/secret.cpp","arduino-giga/.claude/settings.local.json"):
            self.names.append(name)
            with self.assertRaises(RuntimeError):self.invoke()
            self.names.pop()
        self.assertFalse(self.output.exists())

    def test_noncanonical_paths(self):
        for name in ("arduino-giga/../private.cpp","arduino-giga/src//bad.cpp","arduino-giga/src\\bad.cpp","arduino-giga/src/bad\n.cpp"):
            self.names.append(name)
            with self.assertRaises(RuntimeError):self.invoke()
            self.names.pop()

    def test_non_source_binary(self):
        self.add("arduino-giga/private-backup.bin",b"synthetic")
        with self.assertRaises(RuntimeError):self.invoke()

    def test_source_symlink(self):
        p=self.root/"arduino-giga/src/linked.cpp";p.symlink_to(self.root/"arduino-giga/README.md")
        self.names.append("arduino-giga/src/linked.cpp")
        with self.assertRaises(RuntimeError):self.invoke()

    def test_parent_symlink_escape(self):
        outside=self.home/"outside";outside.mkdir();(outside/"example.cpp").write_text("synthetic")
        p=self.root/"arduino-giga/external";p.symlink_to(outside,target_is_directory=True)
        self.names.append("arduino-giga/external/example.cpp")
        with self.assertRaises(RuntimeError):self.invoke()

    def test_public_asset_pin(self):
        self.add("arduino-giga/third_party/tls/cacert.pem",b"synthetic wrong public certificate")
        with self.assertRaisesRegex(RuntimeError,"checksum"):self.invoke()

    def test_fixture_pin(self):
        self.add("arduino-giga/tests/avatar/fixtures/white_bg_96.webp",b"synthetic wrong fixture")
        with self.assertRaisesRegex(RuntimeError,"checksum"):self.invoke()

    def test_secret_exclusion(self):
        settings=self.home/"synthetic-connectivity.json"
        settings.write_text(json.dumps({"ssid":"synthetic-private-ap","password":"synthetic-private-password"}))
        (self.root/"arduino-giga/src/example.cpp").write_text("const char *bad = \"synthetic-private-password\";")
        with self.assertRaisesRegex(RuntimeError,"private value"):self.invoke("--private-connectivity",settings)
        self.assertFalse(self.output.exists())

    def test_release_application(self):
        self.invoke("--firmware",self.firmware())
        with zipfile.ZipFile(self.output) as z:
            self.assertIn("firmware/GigaMuse.ino.bin",z.namelist())
            self.assertEqual(json.loads(z.read("manifest.json"))["application_flash_address"],"0x08040000")

    def test_bench_refused(self):
        with self.assertRaisesRegex(RuntimeError,"bench-disabled"):self.invoke("--firmware",self.firmware(bench=True))

    def test_backup_not_application(self):
        with self.assertRaisesRegex(RuntimeError,"vectors"):self.invoke("--firmware",self.firmware(valid=False))

    def test_sensitive_evidence_case(self):
        p=self.home/"evidence.json";p.write_text(json.dumps({"nested":{"refreshToken":"synthetic"}}))
        with self.assertRaisesRegex(RuntimeError,"Sensitive evidence"):self.invoke("--evidence",p)

if __name__=="__main__":unittest.main()
