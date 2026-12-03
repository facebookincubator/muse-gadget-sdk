# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""TF-PSA-Crypto archive discovery uses the supported IDF build's filenames."""
from pathlib import Path
import tempfile
import unittest
from unittest import mock

import host_crypto


class HostCryptoArchives(unittest.TestCase):
    @staticmethod
    def archives(build):
        return [build / "tf-psa-crypto" / path for path in (
            "core/libtfpsacrypto.a",
            "drivers/builtin/libbuiltin.a",
            "drivers/everest/libeverest.a",
            "drivers/p256-m/libp256-m.a",
        )]

    def create_archives(self, build):
        for archive in self.archives(build):
            archive.parent.mkdir(parents=True, exist_ok=True)
            archive.write_bytes(b"archive discovery fixture")

    def test_cached_idf_archives_need_no_legacy_filename_alias(self):
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(
                host_crypto, "CACHE", Path(tmp) / "cache"):
            source = Path(tmp) / "mbedtls"
            build = host_crypto._build_dir(source, "tfpsacrypto")
            self.create_archives(build)
            with mock.patch.object(host_crypto, "_cmake_build") as cmake:
                flags = host_crypto._tf_psa_crypto(source)
            cmake.assert_not_called()
            self.assertEqual([flag for flag in flags if flag.endswith(".a")],
                             list(map(str, self.archives(build))))
            self.assertFalse((build / "tf-psa-crypto/drivers/p256-m/libp256m.a").exists())

    def test_fresh_idf_build_returns_the_archives_it_created(self):
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(
                host_crypto, "CACHE", Path(tmp) / "cache"):
            source = Path(tmp) / "mbedtls"
            build = host_crypto._build_dir(source, "tfpsacrypto")
            def compile_archives(actual_source, actual_build, target, extra):
                self.assertEqual((actual_source, actual_build, target),
                                 (source, build, "tfpsacrypto"))
                self.create_archives(actual_build)
            with mock.patch.object(host_crypto, "_cmake_build", side_effect=compile_archives) as cmake:
                flags = host_crypto._tf_psa_crypto(source)
            cmake.assert_called_once()
            archives = [Path(flag) for flag in flags if flag.endswith(".a")]
            self.assertEqual(archives, self.archives(build))
            self.assertTrue(all(archive.is_file() for archive in archives))
            self.assertFalse((build / "tf-psa-crypto/drivers/p256-m/libp256m.a").exists())


if __name__ == "__main__":
    unittest.main()
