# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Real matte, alpha blitter, pinned-image lifetimes and cache retry logic."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402
from test_avatar_context import function

ROOT=Path(__file__).resolve().parents[1]
MUSE=ROOT/'components/muse'

KERNEL=r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_avatar_matte.h"
#include "muse_avatar_render.h"
#include "muse_pixel_art.h"
static uint16_t pixels[256],original[256];static uint8_t alpha[256];static uint32_t queue[256];
static void outlined(void) {
 for(unsigned i=0;i<256;i++)pixels[i]=0xffff;
 for(int y=4;y<12;y++)for(int x=4;x<12;x++)if(x==4 || x==11 || y==4 || y==11)pixels[y*16+x]=0;
 memcpy(original,pixels,sizeof(pixels));
}
int main(void) {
 muse_avatar_matte_stats_t stats;outlined();
 assert(muse_avatar_white_candidate(pixels,16,16));
 assert(muse_avatar_white_mask(pixels,16,16,alpha,queue,256,&stats));assert(stats.applied && stats.removed==192);
 assert(alpha[0]==0 && alpha[6*16+6]==255 && alpha[4*16+4]==255);
 muse_avatar_matte_decontaminate(pixels,alpha,256);
 for(unsigned i=0;i<256;i++)assert(alpha[i]==255?pixels[i]==original[i]:pixels[i]==0);
 for(unsigned i=0;i<256;i++)pixels[i]=0xffff;
 assert(muse_avatar_white_mask(pixels,16,16,alpha,queue,256,&stats) && !stats.applied);
 for(unsigned i=0;i<256;i++)assert(alpha[i]==255);
 outlined();pixels[0]=0x001f;
 assert(!muse_avatar_white_candidate(pixels,16,16));
 assert(muse_avatar_white_mask(pixels,16,16,alpha,queue,256,&stats) && !stats.applied);
 for(unsigned i=0;i<256;i++)assert(alpha[i]==255);
 memset(alpha,0xaa,sizeof(alpha));assert(!muse_avatar_white_mask(pixels,16,16,alpha,queue,255,&stats));
 for(unsigned i=0;i<256;i++)assert(alpha[i]==0xaa);
 assert(!muse_avatar_white_mask(pixels,0,16,alpha,queue,256,&stats));
 assert(!muse_avatar_white_candidate(pixels,467,16));assert(!muse_avatar_white_candidate(NULL,16,16));
 for(unsigned i=0;i<256;i++)pixels[i]=0xffff;
 pixels[6*16+6]=0;pixels[6*16+5]=(28u<<11)|(57u<<5)|28u;
 assert(muse_avatar_white_mask(pixels,16,16,alpha,queue,256,&stats) && stats.applied);
 assert(alpha[6*16+5]==24 && alpha[6*16+6]==255 && stats.softened==1);
 muse_avatar_matte_decontaminate(pixels,alpha,256);assert(pixels[6*16+5]==0);
 uint16_t *one=calloc(128*128,2),*two=calloc(128*128,2),*strip=calloc(128*7,2);assert(one && two && strip);
 for(unsigned i=0;i<256;i++) {pixels[i]=(uint16_t)(i*251u);alpha[i]=(uint8_t)(i*17u);}
 muse_avatar_pixels_t image={pixels,16,16};
 for(int filter=0;filter<3;filter++)for(int canvas=32;canvas<=128;canvas*=2) {
  muse_avatar_transform_t t={950,970,3,(muse_avatar_filter_t)filter};
  assert(muse_avatar_blit_alpha_transform(&image,alpha,canvas,&t,0x1234,one,canvas,0,canvas-1,0,canvas-1));
  for(int y=0;y<canvas;y+=7) {int last=y+6<canvas?y+6:canvas-1;
   assert(muse_avatar_blit_alpha_transform(&image,alpha,canvas,&t,0x1234,strip,canvas,0,canvas-1,y,last));
   for(int r=0;r<=last-y;r++)assert(!memcmp(strip+r*canvas,one+(y+r)*canvas,(size_t)canvas*2));
  }
  assert(muse_avatar_blit_transform(&image,canvas,&t,0x1234,one,canvas,0,canvas-1,0,canvas-1));
  assert(muse_avatar_blit_alpha_transform(&image,NULL,canvas,&t,0x1234,two,canvas,0,canvas-1,0,canvas-1));
  assert(!memcmp(one,two,(size_t)canvas*canvas*2));
 }
 uint16_t values[4]={0xffff,0xf800,0,0xffff},out[4];uint8_t a[4]={0,128,255,255};
 muse_avatar_pixels_t tiny={values,2,2};muse_avatar_transform_t t={1000,1000,0,MUSE_AVATAR_NEAREST};
 assert(muse_avatar_blit_alpha_transform(&tiny,a,2,&t,0x001f,out,2,0,1,0,1));
 assert(out[0]==0x001f && out[1]==0x800f && out[2]==0 && out[3]==0xffff);
 assert(!muse_avatar_blit_alpha_transform(&tiny,a,2,&t,0,out,1,0,1,0,1));
 assert(muse_pixel_pack_crc("123456789",9)==0xcbf43926u);
 assert(muse_pixel_crc_append(muse_pixel_pack_crc("ab",2),"cdef",4)==muse_pixel_pack_crc("abcdef",6));
 assert(muse_pixel_crc_append(42,NULL,0)==42);free(one);free(two);free(strip);
 puts("matte: enclosed whites, skip gates, soft edge, alpha/opaque strips and CRC passed");
}
'''

LIFETIME=r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_avatar.h"
#include "muse_avatar_matte.h"
#include "muse_pixel_art.h"
#define portENTER_CRITICAL(p) ((void)0)
#define portEXIT_CRITICAL(p) ((void)0)
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define CACHE_A "synthetic-a"
#define CACHE_B "synthetic-b"
#define CACHE_META "synthetic-metadata"
#define mkdir(path,mode) ((void)0)
static atomic_uint s_source=MUSE_AVATAR_PERSONAL,s_generation=1,s_content_epoch=1,s_metadata_epoch,s_cache_writes;
static atomic_bool s_binding_blocked;
static bool s_image_saved;static unsigned s_revision,s_cache_sequence;static int s_cache_slot=0;static uint32_t s_cache_newest;
static uint8_t s_binding[32];
static unsigned calls,fail_at,invalidate_at,live,objects,frame_releases;
static bool fail_object;
static void motion_binding(const void *p) {(void)p;}
muse_avatar_source_t muse_avatar_source(void) {return (muse_avatar_source_t)atomic_load(&s_source);}
static void *heap_caps_calloc(size_t n,size_t size,unsigned caps) {(void)caps;if(fail_object){fail_object=false;return NULL;}objects++;return calloc(n,size);}
static void heap_caps_free(void *p) {if(p){assert(objects);objects--;free(p);}}
static void *request_alloc(size_t n) {return heap_caps_calloc(1,n,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
#define AVATAR_WORKSPACE (16u*1024u)
static size_t allocation_budget(size_t pending) {(void)pending;return 4u*1024u*1024u;}
static void *muse_webp_malloc(size_t n) {
 calls++;if(calls==fail_at)return NULL;
 if(calls==invalidate_at){atomic_fetch_add(&s_generation,1);atomic_fetch_add(&s_content_epoch,1);atomic_store(&s_binding_blocked,true);}
 size_t *p=malloc(sizeof(size_t)+n);assert(p);*p=0xabcdef;live++;return p+1;
}
static void muse_webp_free(void *data) {if(data){size_t *p=(size_t *)data-1;assert(*p==0xabcdef && live);live--;free(p);}}
static uint32_t avatar_cache_crc(const void *p,size_t n) {return muse_pixel_pack_crc(p,n);}
static bool busy(void) {return false;}
bool muse_avatar_files_mount(void) {return true;}
typedef struct {unsigned sequence;} avatar_cache_header_t;
typedef struct {char path[16];} avatar_identity_t;
static const uint16_t *expected_raw;static unsigned writes;
static void avatar_cache_header_init(avatar_cache_header_t *h,unsigned sequence,int w,int height,const uint8_t *binding,const avatar_identity_t *id,const void *p) {
 (void)binding;(void)id;assert(w==16 && height==16 && p==expected_raw && expected_raw[0]==0xffff);h->sequence=sequence;
}
static bool avatar_cache_write_while(const char *path,const avatar_cache_header_t *h,const void *p,bool (*proceed)(void *),void *ctx) {
 assert(!strcmp(path,CACHE_A) || !strcmp(path,CACHE_B));assert(h->sequence && p==expected_raw && proceed(ctx));writes++;return true;
}
static void cached_identity(const avatar_identity_t *id) {(void)id;}
/* The slots this boot read: cache_write writes the other one, never probing them. */
static int cache_loadable(avatar_cache_header_t *h,uint16_t **p,uint32_t *newest) {(void)h;(void)p;(void)newest;assert(!"slots unread");return -1;}
static bool cache_there(const char *path) {(void)path;assert(!"slots unread");return false;}
static bool cache_opens(const char *path) {(void)path;assert(!"slots unread");return false;}
'''
LIFE_MAIN=r'''
static image_t *fresh(void) {
 uint16_t *p=muse_webp_malloc(512);assert(p);
 for(unsigned i=0;i<256;i++)p[i]=0xffff;
 for(int y=4;y<12;y++)for(int x=4;x<12;x++)if(x==4 || x==11 || y==4 || y==11)p[y*16+x]=0;
 image_t *image=new_image(p,16,16,atomic_load(&s_content_epoch));
 if(image)matte_image(image);
 return image;
}
static void frame_release(const muse_avatar_image_t *p) {(void)p;frame_releases++;}
int main(void) {
 image_t *image=fresh();assert(image && image->alpha && !image->matte_pending);
 assert(image->raw_pixels[0]==0xffff && image->view.data.pixels[0]==0 && image->alpha[6*16+6]==255);
 expected_raw=image->raw_pixels;avatar_identity_t id={{0}};
 assert(cache_write(image,&id,atomic_load(&s_generation)) && writes==1 && atomic_load(&s_cache_writes)==1);
 publish(image);const muse_avatar_image_t *held=muse_avatar_acquire();assert(held && muse_avatar_image_alpha(held)[0]==0);
 publish(fresh());assert(muse_avatar_image_alpha(held)[6*16+6]==255);muse_avatar_release(held);publish(NULL);assert(!live && !objects);
 fail_object=true;assert(!fresh() && !live && !objects);
 for(unsigned failure=1;failure<=3;failure++) {
  fail_at=calls+1+failure;image=fresh();assert(image && image->matte_pending && !image->alpha && image->view.data.pixels==image->raw_pixels);
  image->pixel_key_valid=true;memset(image->pixel_key,0x23,32);publish(image);fail_at=0;
  assert(retry_matte(atomic_load(&s_generation)) && s_image->alpha && !s_image->matte_pending);
  assert(s_image->pixel_key_valid && s_image->pixel_key[0]==0x23 && s_image->raw_pixels[0]==0xffff);
  publish(NULL);assert(!live && !objects);
 }
 for(unsigned failure=1;failure<=3;failure++) {
  fail_at=calls+2;image=fresh();assert(image && image->matte_pending);publish(image);
  fail_at=calls+failure;assert(!retry_matte(atomic_load(&s_generation)) && s_image==image && image->matte_pending);
  fail_at=0;assert(retry_matte(atomic_load(&s_generation)));publish(NULL);assert(!live && !objects);
 }
 fail_at=calls+2;image=fresh();assert(image && image->matte_pending);publish(image);fail_at=0;
 held=muse_avatar_acquire();assert(held);unsigned generation=atomic_load(&s_generation);invalidate_at=calls+1;
 assert(!retry_matte(generation) && s_image==image && !muse_avatar_acquire());invalidate_at=0;
 assert(held->data.pixels[0]==0xffff);muse_avatar_release(held);publish(NULL);assert(!live && !objects);
 atomic_store(&s_binding_blocked,false);
 uint16_t frame_pixels[4]={0};muse_avatar_image_t frame={.data={frame_pixels,2,2},.release=frame_release};
 assert(!muse_avatar_image_alpha(&frame));muse_avatar_release(&frame);assert(frame_releases==1);
 puts("matte lifecycle: raw cache, refcounts, allocation recovery, revocation and opaque clips passed");
}
'''


class AvatarMatte(unittest.TestCase):
    def compile_run(self,code,sources=(),defines=''):
        with tempfile.TemporaryDirectory() as tmp:
            stage=Path(tmp);(stage/'sdkconfig.h').write_text(defines);(stage/'test.c').write_text(code)
            exe=stage/'test'
            subprocess.run([*shlex.split(os.environ.get('CC','cc')),'-std=c11','-O1','-g','-Wall','-Wextra','-Werror',
                            *sanitizer_flags(),'-I',str(stage),'-I',str(MUSE),
                            str(stage/'test.c'),*[str(p) for p in sources],'-o',str(exe)],check=True)
            subprocess.run([str(exe)],check=True,timeout=30)

    def test_kernel_alpha_renderer_and_incremental_crc(self):
        self.compile_run(KERNEL,[MUSE/'muse_avatar_matte.c',MUSE/'muse_avatar_render.c',MUSE/'muse_pixel_art.c'])

    def test_actual_image_lifetime_cache_and_retries(self):
        source=(ROOT/'main/avatar_sync.c').read_text()
        image_type=re.search(r'typedef struct \{ muse_avatar_image_t view;[^\n]+\} image_t;',source).group()
        names=('const muse_avatar_image_t *muse_avatar_acquire(', 'void muse_avatar_release(',
               'static void publish(', 'const uint8_t *muse_avatar_image_alpha(', 'static image_t *new_image(',
               'static bool matte_image(', 'static bool cancelled(', 'static bool cache_proceed(', 'static bool cache_write(',
               'static bool retry_matte(')
        body='\n'.join(function(source,name) for name in names)
        self.compile_run(LIFETIME+image_type+'\nstatic image_t *s_image;\n'+body+LIFE_MAIN,
                         [MUSE/'muse_avatar_matte.c',MUSE/'muse_pixel_art.c'],
                         '#define CONFIG_MUSE_AVATAR_WHITE_MATTE 1\n#define CONFIG_MUSE_PIXEL_AVATAR 1\n#define CONFIG_MUSE_AVATAR_ANIMATIONS 1\n')

    def test_s3_18_refresh_rechecks_internal_ram_after_parking_a_clip(self):
        source=(ROOT/'main/avatar_sync.c').read_text()
        body='\n'.join(function(source, name) for name in
                       ('static bool busy_with_reserve(', 'static bool busy(', 'static bool begin_refresh('))
        code=r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define CONFIG_MUSE_BOARD_WAVESHARE_S3_18 1
#define CONFIG_MUSE_AVATAR_ANIMATIONS 1
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
typedef enum { MUSE_MODE_IDLE, MUSE_MODE_LISTENING, MUSE_MODE_SPEAKING, MUSE_MODE_THINKING } muse_mode_t;
static size_t ram, released;
static bool call, dma=true, asleep, held;
static unsigned pauses;
static muse_mode_t muse_state_mode(void *p) {(void)p;return MUSE_MODE_IDLE;}
static bool muse_voice_in_call(void) {return call;}
static bool image_fetch_busy(void) {return false;}
static bool muse_state_asleep(void) {return asleep;}
static bool noise_tx_has_dma_headroom(void *p) {(void)p;return dma;}
static bool noise_tx_has_contiguous_dma_headroom(void) {return true;}
static size_t heap_caps_get_free_size(unsigned caps) {assert(caps==3);return ram;}
static int64_t esp_timer_get_time(void) {return 1000;}
static bool playing=true;   /* the clip worker running: its stack, task and decoder blocks, given back by a yield */
static __attribute__((unused)) bool muse_avatar_motion_playing(void) {return playing;}
static void motion_yield_begin(void) {assert(!held);held=true;pauses++;ram+=released;}
static void motion_yield_end(void) {assert(held);held=false;ram-=released;}
""" + body + r"""
int main(void) {
    int64_t next=0;
    /* A playing clip holds internal RAM under the reserve: parked, the reserve holds. */
    ram=47*1024;released=7*1024;
    assert(busy() && begin_refresh(&next) && held && !busy() && pauses==1);
    motion_yield_end();
    /* Its decoder's small blocks as well as its stack: far under, parking still gives enough back. */
    ram=39*1024;released=10*1024;
    assert(begin_refresh(&next) && held && !busy() && pauses==2);
    motion_yield_end();
    /* A call or no DMA headroom: the clip isn't even asked to stop. */
    call=true;assert(!begin_refresh(&next) && pauses==2);call=false;
    dma=false;assert(!begin_refresh(&next) && pauses==2);dma=true;
    /* No clip playing: nothing to give back, so no pause and no 30 s wait; retried as usual. */
    playing=false;released=0;ram=45*1024;next=0;
    assert(!begin_refresh(&next) && !held && pauses==2 && next==0);
    ram=60*1024;assert(begin_refresh(&next) && held && pauses==3);
    motion_yield_end();
    /* Parked and still short: playback resumes and the next try waits 30 s. */
    playing=true;ram=40*1024;released=7*1024;
    assert(!begin_refresh(&next) && !held && next==30001000 && pauses==4);
    released=8*1024;assert(begin_refresh(&next) && held && !busy());
    motion_yield_end();
    asleep=true;assert(!begin_refresh(&next) && !held);
}
"""
        self.compile_run(code)

    def test_actual_cache_load_backoff_is_not_marked_done_after_failure(self):
        source=(ROOT/'main/avatar_sync.c').read_text()
        start='if (s_have_binding && !loaded && !busy() && esp_timer_get_time()>=next_cache)'
        block=function(source,start)
        code=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
static bool s_have_binding=true,loaded,working;static unsigned attempts,cache_wait=1,failures=2;
static int64_t clock_us,next_cache;
static bool busy(void) {return working;}
static int64_t esp_timer_get_time(void) {return clock_us;}
static unsigned yields,yields_ended,loads;
static void motion_yield_begin(void) {assert(yields==yields_ended);yields++;}   /* the clip worker steps aside */
static void motion_yield_end(void) {yields_ended++;assert(yields_ended==yields);}
static bool cache_load(void) {assert(yields==yields_ended+1);loads++;attempts++;return attempts>failures;}
static void step(void) {
'''+block+r'''
}
int main(void) {
 step();assert(attempts==1 && !loaded && next_cache==1000000);
 clock_us=500000;step();assert(attempts==1);
 clock_us=1000000;step();assert(attempts==2 && !loaded && next_cache==3000000);
 clock_us=3000000;step();assert(attempts==3 && loaded);
 step();assert(attempts==3);
 loaded=false;attempts=0;failures=1000;next_cache=clock_us=0;cache_wait=1;
 for(int i=0;i<20;i++){step();assert(!loaded && cache_wait<=60 && next_cache-clock_us<=60000000);clock_us=next_cache;}
 unsigned before=attempts;working=true;step();assert(attempts==before);working=false;s_have_binding=false;step();assert(attempts==before);
 assert(yields==loads && yields_ended==loads);   /* each load, and only a load, with the worker stepped aside */
}
'''
        self.compile_run(code)

    def test_a_matte_retry_stops_a_playing_clip_only_when_that_makes_its_room(self):
        """A still waiting for its matte retries every minute: a clip playing steps aside only when its memory
        makes the difference, never for a retry that can't fit either way."""
        source=(ROOT/'main/avatar_sync.c').read_text()
        helper=function(source,'static bool matte_yield(')
        block=function(source,'if(s_have_binding && s_image && s_image->matte_pending')
        code=r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define CONFIG_MUSE_AVATAR_ANIMATIONS 1
#define AVATAR_RESERVE (1024u*1024u)
#define AVATAR_WORKSPACE (16u*1024u)
typedef struct {struct {struct {int width,height;} data;} view;bool matte_pending;} image_t;
static image_t still={{{466,466}},true},*s_image=&still;
static bool s_have_binding=true,frees,yielded;static unsigned yields,retries,generation;
static size_t asked;static int64_t clock_us,next_matte;static unsigned matte_retry=1;
static bool muse_avatar_motion_frees(size_t need) {asked=need;return frees;}
static void motion_yield_begin(void) {assert(!yielded);yielded=true;yields++;}
static void motion_yield_end(void) {assert(yielded);yielded=false;}
static bool muse_state_asleep(void) {return false;}
static bool busy(void) {return false;}
static int64_t esp_timer_get_time(void) {return clock_us;}
static bool retry_matte(unsigned g) {(void)g;assert(yielded==frees);retries++;return false;}
""" + helper + r"""
static void step(void) {
""" + block + r"""
}
int main(void) {
 step();assert(retries==1 && !yields && asked==(size_t)466*466*5+sizeof(image_t)+AVATAR_RESERVE+AVATAR_WORKSPACE);
 clock_us=next_matte;frees=true;step();assert(retries==2 && yields==1 && !yielded);
}
"""
        self.compile_run(code)

    def test_a_yielding_clips_kept_frame_goes_only_when_an_attempt_needs_its_room(self):
        """Sync's allocations keep a 1 MiB reserve. A clip that stepped aside for them keeps its last frame on
        screen: it goes before a decode or matte budget (whose peak isn't known up front), and before a request
        only when it is what the request lacks."""
        source=(ROOT/'main/avatar_sync.c').read_text()
        budget=source[source.index('#if CONFIG_MUSE_AVATAR_WHITE_MATTE\n#define AVATAR_PEAK'):
                      source.index('#if CONFIG_SPIRAM_FETCH_INSTRUCTIONS')]
        alloc=function(source,'static void *request_alloc(size_t n) {')
        code=r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#define CONFIG_MUSE_AVATAR_ANIMATIONS 1
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define AVATAR_WEBP_RESERVE_BYTES (1024u*1024u)
#define KIB 1024u
static size_t free_bytes,frame_bytes;static unsigned drops;static bool yielded;
static size_t heap_caps_get_free_size(unsigned caps) {(void)caps;return free_bytes;}
static void *heap_caps_malloc(size_t n,unsigned caps) {
    (void)caps;if(n>free_bytes)return NULL;size_t *h=malloc(n+sizeof(size_t));assert(h);*h=n;free_bytes-=n;return h+1;
}
static void heap_caps_free(void *p) {if(p) {size_t *h=(size_t *)p-1;free_bytes+=*h;free(h);}}
static size_t avatar_webp_live_bytes(void) {return 0;}
static void avatar_webp_set_budget(size_t bytes) {(void)bytes;}
/* The clip worker's side: only while it has stepped aside does it let its frame go. */
static bool muse_avatar_motion_drop_frame(void) {
    if(!yielded || !frame_bytes) return false;
    free_bytes+=frame_bytes;frame_bytes=0;drops++;return true;
}
""" + budget + alloc + r"""
int main(void) {
    /* Yielded, 40 KiB short of a 96 KiB still's room: the 72 KiB frame goes, the attempt fits. */
    yielded=true;frame_bytes=72*KIB;free_bytes=1024*KIB+(96+16-40)*KIB;
    assert(allocation_budget((96+16)*KIB) && drops==1 && !frame_bytes);
    /* Nothing left to drop: refused, as before. */
    free_bytes=1024*KIB;assert(!allocation_budget(16*KIB) && drops==1);
    /* Playing (no yield): the frame stays and the request is refused. */
    yielded=false;frame_bytes=72*KIB;free_bytes=1024*KIB+4*KIB;
    assert(!request_alloc(8*KIB) && drops==1 && frame_bytes);
    /* Yielded: it goes, and the 8 KiB identity request fits above the reserve. */
    yielded=true;void *p=request_alloc(8*KIB);assert(p && drops==2 && free_bytes>=1024*KIB);heap_caps_free(p);
    /* Room enough already for a request: the frame stays... */
    frame_bytes=72*KIB;free_bytes=2048*KIB;p=request_alloc(8*KIB);assert(p && drops==2 && frame_bytes);heap_caps_free(p);
    /* ...but not for a decode, whose peak the budget only bounds: 72 KiB more for it. */
    assert(allocation_budget(16*KIB) && drops==3 && !frame_bytes);
    yielded=false;frame_bytes=72*KIB;assert(allocation_budget(16*KIB) && drops==3 && frame_bytes);   /* playing: it stays */
}
"""
        self.compile_run(code)


if __name__=='__main__':
    unittest.main()
