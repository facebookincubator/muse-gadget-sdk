#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Check the exact, target-local SDK avatar subset used by current-main builds."""
from pathlib import Path
import hashlib
import unittest

ROOT = Path(__file__).resolve().parents[2] / 'third_party' / 'sdk_avatar'
PINNED = {
    'muse_avatar_render.c': '2c251c0c643853fa346bc0bf27bbf9e171d9c553979a09eafbd7b878aeaeaa10',
    'muse_avatar_matte.c': 'e15922cf42cf72756f5ea2f3d3ff135dbb966828a06e4e2bc42bd42894787d90',
    'avatar_webp.c': '84ecff0e3a38b0efe4412cae9688a97cd225d99dc57fbc412341146e232408df',
    'avatar_cache.c': '8f9bd72f3bcbc3da5fb36b811333a34cbef547fbfaf22abd4a30223114bb6594',
    'muse_avatar_render.h': 'dcc2f0fd1970cef650e27f30a4e50fcef890e991e222484a2939c95846a38519',
    'avatar_identity.h': '4b03fbeb3239ec4c3ab5a0d2e978812d6a6d25693e69a590bfe6e1bf1010fe30',
    'muse_avatar_matte.h': 'f6856693ad8352dd268335bcb2fe7e4420a807f0ea316a8b40f0cd220721505f',
    'avatar_webp.h': '9795cb22f2f2aa9bd6d598a02c4cda4c14437d579af685daf20d63f538155416',
    'muse_avatar.h': '249768d0e08057c83ea81f251bf871eba09afb310a55a26e16aff744b3d39472',
    'avatar_cache.h': 'e4ae82616599ff0165f4b0845bba7dffe498f948ecc0efe806e27cd71e4659ad',
}


class SdkAvatarSnapshot(unittest.TestCase):
    def test_exact_pinned_files(self):
        for name, digest in PINNED.items():
            with self.subTest(file=name):
                file = ROOT / name
                self.assertTrue(file.is_file())
                self.assertFalse(file.is_symlink())
                self.assertEqual(hashlib.sha256(file.read_bytes()).hexdigest(), digest)

    def test_pinned_alpha_and_cache_contract(self):
        self.assertIn('muse_avatar_blit_alpha_transform', (ROOT / 'muse_avatar_render.h').read_text())
        self.assertIn('muse_avatar_image_alpha', (ROOT / 'muse_avatar.h').read_text())
        self.assertIn('muse_avatar_white_mask', (ROOT / 'muse_avatar_matte.h').read_text())
        self.assertNotIn('etag', (ROOT / 'avatar_identity.h').read_text())
        self.assertIn('== 704', (ROOT / 'avatar_cache.c').read_text())


if __name__ == '__main__':
    unittest.main()
