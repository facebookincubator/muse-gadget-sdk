# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Run the real indexed-pack parser and strip renderer against hostile assets."""
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from PIL import Image
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from host_sanitizers import sanitizer_flags  # noqa: E402
from avatar_pixel import compile_actions  # noqa: E402
from avatar_pixel.tests.fixtures import encode  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'


def pack_bytes(edge=64):
    palette = struct.pack('<HHH', 0, 0xF800, 0x07E0)
    indices = bytes((x // 8 + y // 8) % 3 for y in range(edge) for x in range(edge))
    alpha = bytes(0 if x < 4 or y < 4 else 128 if x < 8 else 255
                  for y in range(edge) for x in range(edge))
    payload = palette + indices + alpha
    header = struct.pack('<8sIHHHHI32sII', b'MSPIX01\0', 64 + len(payload), edge, edge,
                         3, 0, 15, bytes(range(32)), zlib.crc32(payload), 0)
    return header[:60] + struct.pack('<I', zlib.crc32(header[:60])) + payload


HARNESS = r'''
#include "muse_pixel_art.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void put32(uint8_t *p,uint32_t v) {for(int i=0;i<4;i++)p[i]=(uint8_t)(v>>(i*8));}
static void repair(uint8_t *p,size_t n) {
    put32(p+56,muse_pixel_pack_crc(p+64,n-64));put32(p+60,muse_pixel_pack_crc(p,60));
}
int main(int argc,char **argv) {
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);fseek(f,0,SEEK_END);size_t n=(size_t)ftell(f);rewind(f);
    uint8_t *data=malloc(n),*copy=malloc(n+1);assert(data && copy && fread(data,1,n,f)==n);fclose(f);
    muse_pixel_pack_t pack;assert(muse_pixel_pack_parse(data,n,&pack));assert(pack.width==64 && pack.height==64 && pack.colors==3);
    for(size_t size=0;size<n;size++)assert(!muse_pixel_pack_parse(data,size,&pack));
    for(size_t i=0;i<n;i++) {memcpy(copy,data,n);copy[i]^=128;assert(!muse_pixel_pack_parse(copy,n,&pack));}
    memcpy(copy,data,n);copy[n]=0;assert(!muse_pixel_pack_parse(copy,n+1,&pack));
    memcpy(copy,data,n);copy[18]=1;repair(copy,n);assert(!muse_pixel_pack_parse(copy,n,&pack));
    memcpy(copy,data,n);put32(copy+20,31);repair(copy,n);assert(!muse_pixel_pack_parse(copy,n,&pack));
    memcpy(copy,data,n);copy[12]=129;repair(copy,n);assert(!muse_pixel_pack_parse(copy,n,&pack));
    memcpy(copy,data,n);copy[64+6]=3;repair(copy,n);assert(!muse_pixel_pack_parse(copy,n,&pack));
    memcpy(copy,data,n);memset(copy+64+6+4096,0,4096);repair(copy,n);assert(!muse_pixel_pack_parse(copy,n,&pack));
    assert(muse_pixel_pack_parse(data,n,&pack));
    const int edge=320;uint16_t *whole=malloc((edge*edge+2)*sizeof(*whole));
    uint16_t *pieces=malloc((edge*edge+2)*sizeof(*pieces));assert(whole && pieces);
    for(unsigned mode=0;mode<7;mode++) for(unsigned time=0;time<4000;time+=127) {
        muse_pixel_pose_t pose={.time_ms=time,.happy=500,.level=200,.mode=(uint8_t)mode,.working=true};muse_pixel_geometry_t g;
        assert(muse_pixel_geometry(&pack,edge,&pose,&g));assert(g.left>=0 && g.top>=0 && g.left+g.width<=edge && g.top+g.height<=edge);
        whole[0]=whole[edge*edge+1]=0xAAAA;pieces[0]=pieces[edge*edge+1]=0xBBBB;
        assert(muse_pixel_art_blit(&pack,edge,&pose,0xFFFF,whole+1,edge,0,edge-1,0,edge-1));
        for(int y=0;y<edge;y+=16)assert(muse_pixel_art_blit(&pack,edge,&pose,0xFFFF,pieces+1+y*edge,edge,0,edge-1,y,y+15));
        assert(!memcmp(whole+1,pieces+1,edge*edge*sizeof(*whole)));
        assert(whole[0]==0xAAAA && whole[edge*edge+1]==0xAAAA && pieces[0]==0xBBBB && pieces[edge*edge+1]==0xBBBB);
    }
    muse_pixel_pose_t pose={.mode=1};muse_pixel_geometry_t g;assert(muse_pixel_geometry(&pack,edge,&pose,&g));
    assert(muse_pixel_art_blit(&pack,edge,&pose,0xFFFF,whole,edge,0,edge-1,0,edge-1));
    assert(whole[g.top*edge+g.left]==0xFFFF); /* real zero alpha, not keyed black */
    int sx=32,sy=32,x=g.left+sx*g.width/64,y=g.top+sy*g.height/64;
    unsigned source_x=(unsigned)(x-g.left)*64/(unsigned)g.width,source_y=(unsigned)(y-g.top)*64/(unsigned)g.height;
    if(pack.indices[source_y*64+source_x]==0)assert(whole[y*edge+x]==0); /* opaque black details survive */
    assert(!muse_pixel_art_blit(&pack,edge,&pose,0,whole,edge,-1,319,0,319));
    assert(!muse_pixel_art_blit(&pack,edge,&pose,0,whole,319,0,319,0,319));
    pose.mode=7;assert(!muse_pixel_geometry(&pack,edge,&pose,&g));pose.mode=1;pose.level=1001;assert(!muse_pixel_geometry(&pack,edge,&pose,&g));
    free(whole);free(pieces);free(data);free(copy);
    puts("PASS pixel pack integrity, semantic bounds, alpha/black handling, all local states, and strip equivalence");
}
'''


ANIMATION_HARNESS = r'''
#include "muse_pixel_art.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv) {
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);fseek(f,0,SEEK_END);size_t n=(size_t)ftell(f);rewind(f);
    uint8_t *data=malloc(n);assert(data && fread(data,1,n,f)==n);fclose(f);
    muse_pixel_pack_t pack;assert(muse_pixel_pack_parse(data,n,&pack));
    assert(pack.format==2 && pack.width==32 && pack.action_count==MUSE_PIXEL_ACTION_COUNT);
    assert(pack.coverage==(1u<<MUSE_PIXEL_ACTION_COUNT)-1u && pack.action[MUSE_PIXEL_ACTION_IDLE].loop);
    for(unsigned action=0;action<MUSE_PIXEL_ACTION_COUNT;action++) {
        assert(pack.action[action].frame_count>=1);
        for(unsigned frame=0;frame<pack.action[action].frame_count;frame++) {
            muse_pixel_frame_view_t view;assert(muse_pixel_pack_frame(&pack,action,frame,&view));
            assert(view.colors && view.duration_ms>=MUSE_PIXEL_FRAME_MIN_MS);
            assert(view.palette>=data && view.alpha+pack.width*pack.height<=data+n);
        }
    }
    muse_pixel_playback_t playback={0};muse_pixel_pose_t pose={.mode=0};
    assert(muse_pixel_playback_update(&pack,1,&pose,0,&playback));
    assert(playback.action==MUSE_PIXEL_ACTION_BOOT && playback.frame==0);
    muse_pixel_playback_update(&pack,1,&pose,100,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_BOOT && playback.frame==1);
    muse_pixel_playback_update(&pack,1,&pose,400,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_BOOT && playback.frame==1); /* one-shot holds its final frame */
    pose=(muse_pixel_pose_t){.mode=1};
    muse_pixel_playback_update(&pack,1,&pose,1000,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_IDLE && playback.frame==0);
    muse_pixel_playback_update(&pack,1,&pose,1100,&playback);
    assert(playback.frame==1);
    muse_pixel_playback_update(&pack,1,&pose,1200,&playback);
    assert(playback.frame==0); /* idle loops at the sum of its frame durations */

    pose=(muse_pixel_pose_t){.mode=4,.tap=true,.happy=800};
    muse_pixel_playback_update(&pack,1,&pose,2000,&playback);assert(playback.action==MUSE_PIXEL_ACTION_SPEAKING);
    pose=(muse_pixel_pose_t){.mode=2};muse_pixel_playback_update(&pack,1,&pose,2100,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_LISTENING);
    pose=(muse_pixel_pose_t){.mode=3};muse_pixel_playback_update(&pack,1,&pose,2200,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_THINKING);
    pose.working=true;muse_pixel_playback_update(&pack,1,&pose,2300,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_WORKING);
    pose=(muse_pixel_pose_t){.mode=1,.happy=500,.reaction_seq=7};
    muse_pixel_playback_update(&pack,1,&pose,2400,&playback);assert(playback.action==MUSE_PIXEL_ACTION_HAPPY);
    pose.tap=true;pose.reaction_seq=8;pose.reaction_ms=0;
    muse_pixel_playback_update(&pack,1,&pose,2500,&playback);assert(playback.action==MUSE_PIXEL_ACTION_TAP);

    pose=(muse_pixel_pose_t){.mode=5,.tap=true,.happy=800};
    muse_pixel_playback_update(&pack,1,&pose,2600,&playback);assert(playback.action==MUSE_PIXEL_ACTION_ERROR);
    pose.mode=6;muse_pixel_playback_update(&pack,1,&pose,2700,&playback);assert(playback.action==MUSE_PIXEL_ACTION_OFF);
    pose.mode=0;muse_pixel_playback_update(&pack,1,&pose,2800,&playback);assert(playback.action==MUSE_PIXEL_ACTION_BOOT);

    uint16_t coverage=pack.coverage;
    pack.coverage&=(uint16_t)~(1u<<MUSE_PIXEL_ACTION_LISTENING);
    pose=(muse_pixel_pose_t){.mode=2};muse_pixel_playback_update(&pack,1,&pose,3000,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_IDLE); /* missing modes use idle */
    pack.coverage&=(uint16_t)~(1u<<MUSE_PIXEL_ACTION_THINKING);
    pose=(muse_pixel_pose_t){.mode=3};muse_pixel_playback_update(&pack,1,&pose,3100,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_WORKING); /* thinking falls back to working */
    pack.coverage&=(uint16_t)~(1u<<MUSE_PIXEL_ACTION_HAPPY);
    pose=(muse_pixel_pose_t){.mode=1,.happy=500};muse_pixel_playback_update(&pack,1,&pose,3200,&playback);
    assert(playback.action==MUSE_PIXEL_ACTION_TAP); /* happy falls back to tap */
    pack.coverage=coverage;

    muse_pixel_frame_view_t static_frame;
    assert(!muse_pixel_pack_frame(&pack,MUSE_PIXEL_ACTION_IDLE,255,&static_frame));

    /* A frame chosen against a pack before its replacement (one this pack lacks) draws the idle image. */
    static uint16_t idle_px[32*32],stale_px[32*32];
    muse_pixel_pose_t still={.mode=1,.action=MUSE_PIXEL_ACTION_IDLE,.frame=0};
    muse_pixel_pose_t stale={.mode=1,.action=MUSE_PIXEL_ACTION_IDLE,.frame=200};
    assert(muse_pixel_art_blit(&pack,32,&still,0,idle_px,32,0,31,0,31));
    assert(muse_pixel_art_blit(&pack,32,&stale,0,stale_px,32,0,31,0,31));
    assert(!memcmp(idle_px,stale_px,sizeof(idle_px)));
    free(data);puts("PASS animation bounds, action priority, loop timing, one-shot hold, and missing-action fallback");
}
'''


class PixelArt(unittest.TestCase):
    def test_parser_and_local_strip_renderer(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'asset.msp').write_bytes(pack_bytes())
            (root / 'test.c').write_text(HARNESS)
            executable = root / 'pixel-test'
            subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O1', '-g',
                            '-Wall', '-Wextra', '-Werror', *sanitizer_flags(), '-I', str(MUSE), str(root / 'test.c'),
                            str(MUSE / 'muse_pixel_art.c'), '-o', str(executable)], check=True)
            subprocess.run([str(executable), str(root / 'asset.msp')], check=True, timeout=60,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1'})

    def test_packs_are_parsed_in_place(self):
        # A parsed pack is about 1.1 KB: never a local on the console's 5 KB stack or the pack worker's.
        backend = (ROOT / 'main/pixel_avatar.c').read_text()
        art = (MUSE / 'muse_pixel_art.c').read_text()
        parse = art[art.index('bool muse_pixel_pack_parse('):art.index('bool muse_pixel_pack_frame(')]
        for source in (backend, parse):
            self.assertNotRegex(source, r'\bmuse_pixel_pack_t\s+\w+\s*[;=]')
        self.assertIn('muse_pixel_pack_parse(bytes,size,&model->view.pack)', backend)

    def test_a_pose_mode_clock_restarts_with_the_pose_mode(self):
        # A reply waiting shows idle under speaking: when speech resumes, its clip starts again rather than at the
        # turn's elapsed time (the end of a one-shot).
        ui = (MUSE / 'muse_ui.c').read_text()
        self.assertIn('if(mode_ms>pixel_now-s_pixel_mode_since_ms)mode_ms=pixel_now-s_pixel_mode_since_ms;', ui)
        self.assertIn('.mode_ms=mode_ms,', ui)

    def test_animation_parser_timing_priorities_and_fallback(self):
        colors = (
            (255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255),
            (255, 255, 0, 255), (255, 0, 255, 255), (0, 255, 255, 255),
            (128, 64, 32, 255), (32, 64, 128, 255), (160, 80, 40, 255),
            (40, 80, 160, 255),
        )
        names = ('idle', 'listening', 'thinking', 'working', 'speaking', 'happy', 'tap', 'boot', 'error', 'off')
        actions = {}
        for index, name in enumerate(names):
            frames = (colors[index], colors[(index + 1) % len(colors)]) if name in ('idle', 'boot', 'happy', 'tap') else (colors[index],)
            actions[name] = []
            for color in frames:
                with Image.new('RGBA', (16, 16), color) as image:
                    actions[name].append(encode(image))
        pack = compile_actions(actions, profile=32, colors=2, source_key='00' * 32).pack
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'asset.mspix').write_bytes(pack)
            (root / 'test.c').write_text(ANIMATION_HARNESS)
            executable = root / 'pixel-animation-test'
            subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O1', '-g',
                            '-Wall', '-Wextra', '-Werror', *sanitizer_flags(), '-I', str(MUSE), str(root / 'test.c'),
                            str(MUSE / 'muse_pixel_art.c'), '-o', str(executable)], check=True)
            subprocess.run([str(executable), str(root / 'asset.mspix')], check=True, timeout=60,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
