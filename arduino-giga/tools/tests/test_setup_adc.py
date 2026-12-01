#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Synthetic archives only: secure-stop patch, pinning and confined extraction."""
import contextlib
import hashlib
import io
from pathlib import Path
import stat
import sys
import tempfile
import unittest
from unittest import mock
import zipfile
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
import setup_adc
from setup_ble import safe_extract_zip, UnsafeArchive

STOCK="\n"*75+"""    return NULL;
}

static void dac_descr_deinit(adc_descr_t *descr, bool dealloc_pool) {
    if (descr) {
        HAL_TIM_Base_Stop(&descr->tim);
        HAL_ADC_Stop_DMA(&descr->adc);

        for (size_t i=0; i<AN_ARRAY_SIZE(descr->dmabuf); i++) {
            if (descr->dmabuf[i]) {
                descr->dmabuf[i]->release();
                descr->dmabuf[i] = nullptr;
            }
        }

        if (dealloc_pool) {
            if (descr->pool) {
                delete descr->pool;
            }
            descr->pool = nullptr;
        }
    }
}
"""
STOCK += "\n"*109+"""    // Allocate the two DMA buffers used for double buffering.
    descr->dmabuf[0] = descr->pool->alloc(DMA_BUFFER_WRITE);
    descr->dmabuf[1] = descr->pool->alloc(DMA_BUFFER_WRITE);

    // Init and config DMA.
    if (hal_dma_config(&descr->dma, descr->dma_irqn, DMA_PERIPH_TO_MEMORY) < 0) {
        return 0;
    }
"""
class Tests(unittest.TestCase):
    def make(self,p,entries):
        with zipfile.ZipFile(p,"w") as z:
            for name,data in entries:z.writestr(name,data)
    def test_patch_and_original_untouched(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);archive=root/"lib.zip";old=root/"installed/src";old.mkdir(parents=True)
            (old/"AdvancedADC.cpp").write_text(STOCK)
            self.make(archive,[(setup_adc.TOP+"/src/AdvancedADC.cpp",STOCK)])
            sha=hashlib.sha256(archive.read_bytes()).hexdigest()
            argv=["setup_adc.py","--archive",str(archive),"--destination",str(root/"isolated"),"--original",str(old.parent)]
            with mock.patch.object(setup_adc,"PINNED_SHA256",sha),mock.patch.object(sys,"argv",argv),contextlib.redirect_stdout(io.StringIO()):
                setup_adc.main()
            new=(root/"isolated/Arduino_AdvancedAnalog/src/AdvancedADC.cpp").read_text()
            self.assertEqual((old/"AdvancedADC.cpp").read_text(),STOCK)
            self.assertIn("static void secure_wipe",new)
            self.assertLess(new.index("HAL_ADC_Stop_DMA"),new.index("HAL_NVIC_DisableIRQ"))
            self.assertIn("HAL_NVIC_ClearPendingIRQ",new)
            self.assertIn("secure_wipe(descr->dmabuf[i])",new)
            self.assertIn("alloc(DMA_BUFFER_READ)",new);self.assertIn("alloc(DMA_BUFFER_WRITE)",new)
    def test_pin_mismatch(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);archive=root/"bad.zip";archive.write_bytes(b"not pinned")
            argv=["setup_adc.py","--archive",str(archive),"--destination",str(root/"new")]
            with mock.patch.object(sys,"argv",argv),self.assertRaisesRegex(RuntimeError,"checksum mismatch"):
                setup_adc.main()
            self.assertFalse((root/"new").exists())
    def test_bad_paths_and_duplicate(self):
        bad=["/abs",setup_adc.TOP+"/../escape",setup_adc.TOP+"/a\\b","Wrong/file"]
        for name in bad:
            with self.subTest(name=name),tempfile.TemporaryDirectory() as t:
                root=Path(t);archive=root/"a.zip";self.make(archive,[(name,"x")])
                with self.assertRaises(UnsafeArchive):safe_extract_zip(archive,root/"out",top=setup_adc.TOP)
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);archive=root/"a.zip"
            with contextlib.redirect_stderr(io.StringIO()):self.make(archive,[(setup_adc.TOP+"/same","a"),(setup_adc.TOP+"/same","b")])
            with self.assertRaises(UnsafeArchive):safe_extract_zip(archive,root/"out",top=setup_adc.TOP)
    def test_symlink_and_existing_destination(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);archive=root/"a.zip"
            with zipfile.ZipFile(archive,"w") as z:
                info=zipfile.ZipInfo(setup_adc.TOP+"/link");info.external_attr=(stat.S_IFLNK|0o777)<<16;z.writestr(info,"/outside")
            with self.assertRaises(UnsafeArchive):safe_extract_zip(archive,root/"out",top=setup_adc.TOP)
            out=root/"occupied";out.mkdir();(out/"keep").write_text("keep")
            with self.assertRaisesRegex(RuntimeError,"not empty"):safe_extract_zip(archive,out,top=setup_adc.TOP)
            self.assertEqual((out/"keep").read_text(),"keep")
    def test_ble_default_stays_compatible(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);archive=root/"a.zip";self.make(archive,[("ArduinoBLE-2.1.1/test.txt","ble")])
            safe_extract_zip(archive,root/"out")
            self.assertEqual((root/"out/test.txt").read_text(),"ble")
if __name__=="__main__":unittest.main()
