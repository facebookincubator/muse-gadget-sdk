# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Executable avatar refresh/cache/matte admission under a counted PSRAM heap.

Owning sync functions are compiled from production, together with the real
bounded libwebp decoder/allocator, request ownership, Gadget API identity
parser, cache format and matte. Only transport, scheduler and the ESP heap are
synthetic. No device, network request, private asset, or production files
volume is used.

The S3 2.06 cases model that board's PSRAM as docs/avatar-validation-s3-206.md
reports it: about 3 MiB free once code placement and the connection are set
up, with the 1 MiB reserve kept. A matted 466 px still replaces another there
by letting the shown one go first (the built-in avatar shows meanwhile), and a
replacement that fails brings the shown one back from its slot.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_avatar_context import function  # noqa: E402
from pixel_test_sanitizers import ASAN_OPTIONS  # noqa: E402
from host_cjson import cjson_dir, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MIB = 1024 * 1024
S3_206_FREE = 3 * MIB   # docs/avatar-validation-s3-206.md: "about 3 MiB of PSRAM remained"

HEAP_H = r'''
#pragma once
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 1u
#define MALLOC_CAP_8BIT 2u
#define MALLOC_CAP_INTERNAL 4u
void *heap_caps_malloc(size_t n, unsigned caps);
void *heap_caps_calloc(size_t n, size_t bytes, unsigned caps);
void heap_caps_free(void *p);
size_t heap_caps_get_free_size(unsigned caps);
'''

PRELUDE = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "muse_avatar.h"
#include "muse_avatar_matte.h"
#include "avatar_webp.h"
#include "avatar_request.h"
#include "avatar_identity.h"
#include "avatar_cache.h"
#define portENTER_CRITICAL(p) ((void)0)
#define portEXIT_CRITICAL(p) ((void)0)
#define ESP_LOGI(...) ((void)0)
/* Counts warnings and keeps the last one: a refusal under the reserve has to leave a line in the log. */
static unsigned warnings;
static char last_warning[160];
#define ESP_LOGW(tag, ...) ((void)warnings++, (void)snprintf(last_warning, sizeof(last_warning), __VA_ARGS__))
/* The free PSRAM the last warning reports. */
static unsigned logged_free(void) {
    const char *s=strstr(last_warning,"free PSRAM ");unsigned f=0;
    assert(s && sscanf(s,"free PSRAM %u",&f)==1);return f;
}
#define pdMS_TO_TICKS(n) (n)
/* Cache filenames are private temporary fixtures. Never create /files. */
static int test_mkdir(const char *path,unsigned mode) {assert(!strcmp(path,"/files/.muse-avatar-v1") && mode==0700);return 0;}
#define mkdir(path,mode) test_mkdir(path,mode)
#define MUSE_MODE_LISTENING 1
#define MUSE_MODE_SPEAKING 2
#define MUSE_MODE_THINKING 3
typedef int muse_mode_t;
#define MIB (1024u*1024u)
static atomic_uint s_source=MUSE_AVATAR_PERSONAL,s_generation=1,s_content_epoch=1,s_metadata_epoch;
static atomic_bool s_binding_blocked;
static atomic_size_t s_last_peak;
static atomic_int s_last_ms;
static atomic_uint s_file_reads,s_identity_reads,s_bytes_received,s_cache_writes,s_cache_loads;
static atomic_uint s_path_id,s_revision_id,s_cached_path_id,s_cached_revision_id;
static _Atomic(const char *) s_status="test";
static unsigned s_revision,s_cache_sequence;
static uint32_t s_cache_newest;
static int s_cache_slot=-1;
static bool s_image_saved;
static bool s_reload;
static uint8_t s_binding[32];
static avatar_identity_t s_identity;
/* The VM: the identity's updated_ms, and the still it serves with its strong ETag. */
#define STILL "/api/gadget/identity/avatar?variant=base&media=image&appearance=light"
static unsigned vm_revision=1;
static char vm_etag[32]="\"still-1\"";
static const uint8_t *fixture;
static size_t fixture_len;
static int vm_status;   /* nonzero: the still's reply is this error, ETag and all */
/* PSRAM: total, the avatar's own blocks, and everything else on the board. */
static size_t heap_total=8u*MIB,heap_used,heap_other,heap_peak,min_free=SIZE_MAX;
static unsigned heap_blocks,alloc_calls;
static size_t fail_payload,owner_bytes;
static unsigned fail_payload_count;
/* Refuse the Nth allocation after one of output_bytes (the decoder's output): with the output, VP8New and
 * then the lossy rescaler, which libwebp reports as USER_ABORT rather than OUT_OF_MEMORY. */
static size_t output_bytes;
static unsigned fail_after_output,after_output;
static bool fail_encoded,fail_queue_after_owner,post_pressure,files_ok=true;
static const muse_avatar_image_t *release_on_free,*release_on_delay;
static unsigned nulls,delays,release_after_delays;
typedef union { max_align_t align; size_t bytes; } heap_header_t;
typedef union { max_align_t align; size_t bytes; } webp_header_t;
void *heap_caps_malloc(size_t n,unsigned caps) {
    assert(caps==(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));alloc_calls++;
    if(fail_encoded && n==fixture_len) {fail_encoded=false;return NULL;}
    if(fail_payload_count && n==fail_payload+sizeof(webp_header_t)) {if(!--fail_payload_count)fail_payload=0;return NULL;}
    if(n>heap_total-heap_used-heap_other)return NULL;
    if(fail_after_output && after_output && ++after_output==fail_after_output+1) {fail_after_output=0;after_output=0;return NULL;}
    if(fail_after_output && output_bytes && n==output_bytes+sizeof(webp_header_t))after_output=1;
    heap_header_t *h=malloc(sizeof(*h)+n);assert(h);h->bytes=n;
    heap_used+=n;heap_blocks++;if(heap_used>heap_peak)heap_peak=heap_used;
    if(heap_total-heap_used-heap_other<min_free)min_free=heap_total-heap_used-heap_other;
    if(fail_queue_after_owner && n==owner_bytes) {fail_queue_after_owner=false;fail_payload=1024;fail_payload_count=1;}
    if(post_pressure) {post_pressure=false;heap_other=heap_total-heap_used-AVATAR_WEBP_RESERVE_BYTES+1;}
    return h+1;
}
void *heap_caps_calloc(size_t n,size_t bytes,unsigned caps) {
    if(bytes && n>SIZE_MAX/bytes)return NULL;
    void *p=heap_caps_malloc(n*bytes,caps);if(p)memset(p,0,n*bytes);return p;
}
void heap_caps_free(void *p) {
    if (!p) {
        return;
    }
    heap_header_t *h=(heap_header_t *)p-1;
    assert(heap_used>=h->bytes && heap_blocks);heap_used-=h->bytes;heap_blocks--;free(h);
}
size_t heap_caps_get_free_size(unsigned caps) {
    if(caps&(MALLOC_CAP_INTERNAL))return 64u*1024u;
    assert(caps==MALLOC_CAP_SPIRAM);
    size_t free=heap_total-heap_used-heap_other;
    if(release_on_free) {const muse_avatar_image_t *held=release_on_free;release_on_free=NULL;muse_avatar_release(held);}
    return free;
}
/* n bytes free now, beside the avatar's own blocks. */
static void free_psram(size_t n) {assert(n<=heap_total-heap_used);heap_other=heap_total-heap_used-n;}
static muse_mode_t muse_state_mode(void *p) {(void)p;return 0;}
static bool muse_voice_in_call(void) {return false;}
static bool image_fetch_busy(void) {return false;}
static bool noise_tx_has_dma_headroom(void *p) {(void)p;return true;}
static bool noise_tx_has_contiguous_dma_headroom(void) {return true;}
static bool muse_state_asleep(void) {return false;}
static int64_t esp_timer_get_time(void) {return 1;}
/* A screen reader that lets the shown still go a few frames after it was asked to. */
static void vTaskDelay(unsigned ms) {
    (void)ms;delays++;
    if(release_on_delay && delays>=release_after_delays) {const muse_avatar_image_t *held=release_on_delay;release_on_delay=NULL;muse_avatar_release(held);}
}
static bool cancel_on_null;   /* the person picks Personal again while the built-in shows */
static void motion_binding(const avatar_identity_t *p) {   /* publish(NULL): the built-in shows */
    if(!p) {nulls++;if(cancel_on_null) {cancel_on_null=false;atomic_fetch_add(&s_generation,1);}}
}
static size_t noise_ctrl_req_max_body(void) {return 4096;}
static int64_t noise_ctrl_req_open_gadget_api(const char *method,const char *path,const char *const *headers,bool quiet,avatar_request_cb cb,void *ctx) {
    assert(!strcmp(method,"GET") && quiet && !headers && !strcmp(path,AVATAR_IDENTITY_PATH));
    char body[512];
    int n=snprintf(body,sizeof(body),"{\"ok\":true,\"result\":{\"updated_ms\":%u,\"avatar\":{\"image\":{\"light\":\"" STILL "\"},"
                   "\"still_renditions\":{\"sizes\":[128,256,512],\"formats\":[\"webp\",\"jpeg\"]}}}}",vm_revision);
    cb(ctx,200,(const uint8_t *)body,(size_t)n,true);
    return 1;
}
static int64_t noise_ctrl_req_open_gadget_api_hdr(const char *method,const char *path,const char *const *headers,bool quiet,
                                                  avatar_request_cb cb,avatar_request_hdr_cb hdr,void *ctx) {
    if(!strcmp(path,AVATAR_IDENTITY_PATH))return noise_ctrl_req_open_gadget_api(method,path,headers,quiet,cb,ctx);
    assert(!strcmp(method,"GET") && quiet && !strcmp(path,STILL "&size=512&format=webp"));
    const char *range=NULL,*match=NULL;
    for(unsigned i=0;headers[i];i+=2) {
        if(!strcmp(headers[i],"Range"))range=headers[i+1];
        else if(!strcmp(headers[i],"If-None-Match"))match=headers[i+1];
    }
    unsigned offset,end;assert(range && sscanf(range,"bytes=%u-%u",&offset,&end)==2 && offset<fixture_len);
    hdr(ctx,"ETag",4,vm_etag,strlen(vm_etag));
    if(vm_status) {cb(ctx,vm_status,(const uint8_t *)"bad gateway",11,true);return 1;}
    if(match && !strcmp(match,vm_etag)) {cb(ctx,304,NULL,0,true);return 1;}
    size_t n=fixture_len-offset;if(n>(size_t)end-offset+1)n=(size_t)end-offset+1;
    cb(ctx,206,fixture+offset,n,true);
    return 1;
}
static void noise_ctrl_req_cancel(int64_t id) {(void)id;assert(!"completed synthetic request was cancelled");}
bool muse_avatar_files_mount(void) {return files_ok;}
'''

MAIN = r'''
static uint8_t *small_fixture,*avatar_a,*avatar_b,*corrupt;
static size_t small_len,avatar_a_len,avatar_b_len,corrupt_len;
static uint8_t *read_file(const char *path,size_t *len) {
    FILE *f=fopen(path,"rb");assert(f);assert(!fseek(f,0,SEEK_END));long n=ftell(f);rewind(f);
    assert(n>12);uint8_t *p=malloc((size_t)n);assert(p);assert(fread(p,1,(size_t)n,f)==(size_t)n);fclose(f);
    *len=(size_t)n;return p;
}
/* The VM's next still: its bytes, ETag and the identity's updated_ms. */
static void serve(const uint8_t *bytes,size_t len,const char *etag) {
    fixture=bytes;fixture_len=len;snprintf(vm_etag,sizeof(vm_etag),"%s",etag);vm_revision++;
}
static bool refresh(void) {
    bool pending=false;unsigned retry_after=0;
    return sync_once(atomic_load(&s_generation),&pending,&retry_after);
}
static uint16_t *raw(void) {
    uint16_t *p=muse_webp_malloc(512);assert(p);
    for(unsigned i=0;i<256;i++)p[i]=0xffff;
    for(int y=4;y<12;y++)for(int x=4;x<12;x++)if(x==4 || x==11 || y==4 || y==11)p[y*16+x]=0;
    return p;
}
static image_t *seed(void) {
    avatar_webp_set_budget(AVATAR_PEAK);
    image_t *image=new_image(raw(),16,16,1);assert(image);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    assert(matte_image(image));
#endif
    publish(image);
    s_identity=(avatar_identity_t){STILL "&size=512&format=webp","A","\"seed\""};
    assert(cache_save(image,&s_identity,1));s_image_saved=true;return image;
}
static void disk_matches(const uint16_t *pixels,size_t bytes) {
    avatar_cache_header_t h;uint16_t *read=malloc(bytes);assert(read);
    assert(avatar_cache_read(s_cache_slot?CACHE_B:CACHE_A,s_binding,&h,read,bytes));
    assert(h.bytes==bytes && !memcmp(read,pixels,bytes));free(read);
}
static size_t image_bytes(const image_t *image) {return (size_t)image->view.data.width*image->view.data.height*2;}
/* S3 2.06: the shown still is A, matted and saved, with free_bytes of PSRAM free beside the avatar's own. */
static image_t *s3_seed(size_t free_bytes) {
    free_psram(free_bytes);serve(avatar_a,avatar_a_len,"\"avatar-a\"");
    assert(refresh() && s_image && s_image_saved==files_ok && s_image->view.data.width==466 && s_image->view.data.height==466);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    assert(s_image->alpha && !s_image->matte_pending && s_image->alpha[0]==0);
#endif
    return s_image;
}
static void stats(const char *which,size_t old_live) {
    printf("STATS %s old_live=%zu peak_used=%zu min_free=%zu nulls=%u last_peak=%zu\n",which,old_live,heap_peak,
           min_free,nulls,(size_t)atomic_load(&s_last_peak));
}
int main(int argc,char **argv) {
    assert(argc==7);owner_bytes=sizeof(image_t);
    small_fixture=read_file(argv[2],&small_len);avatar_a=read_file(argv[3],&avatar_a_len);
    avatar_b=read_file(argv[4],&avatar_b_len);corrupt=read_file(argv[5],&corrupt_len);
    size_t free_bytes=strtoul(argv[6],NULL,10);
    const char *which=argv[1];
    if(!strcmp(which,"three_mib")) {
        free_psram(3u*MIB);serve(small_fixture,small_len,"\"small-1\"");assert(refresh());
        assert(s_image && s_image->view.data.width==16 && s_image->view.data.height==16);
        assert(!strcmp(s_identity.etag,"\"small-1\""));
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        assert(s_image->alpha && !s_image->matte_pending && s_image->raw_pixels[0]==0xffff && s_image->alpha[0]==0);
#endif
        assert(atomic_load(&s_bytes_received)==small_len && heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>=AVATAR_RESERVE);
        assert(atomic_load(&s_last_peak)<=AVATAR_PEAK);disk_matches(s_image->raw_pixels,512);
        /* A new revision of the same picture: a 304, no download. */
        unsigned reads=atomic_load(&s_bytes_received);vm_revision++;image_t *shown=s_image;
        assert(refresh() && s_image==shown && atomic_load(&s_bytes_received)==reads);
    } else if(!strcmp(which,"error_etag")) {
        /* An error reply's ETag never names the still. */
        free_psram(3u*MIB);serve(small_fixture,small_len,"\"error-page\"");vm_status=502;
        char etag[sizeof(s_identity.etag)]="";bool unchanged=false,pending=false;unsigned retry=0;size_t len=0,budget=0;
        assert(!fetch_webp(STILL "&size=512&format=webp","",etag,&unchanged,&pending,&retry,1,&len,&budget));
        assert(!etag[0] && !unchanged && !pending);
        vm_status=0;uint8_t *bytes=fetch_webp(STILL "&size=512&format=webp","",etag,&unchanged,&pending,&retry,1,&len,&budget);
        assert(bytes && len==small_len && !strcmp(etag,"\"error-page\""));heap_caps_free(bytes);   /* the still's own reply does */
    } else if(!strcmp(which,"held_budget")) {
        /* Bytes already allocated (the encoded still) count against the peak, not against free PSRAM twice. */
        free_psram(3u*MIB);size_t free=heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        assert(allocation_budget_held(AVATAR_WORKSPACE,256u*1024u)==free-AVATAR_RESERVE-AVATAR_WORKSPACE);
        assert(allocation_budget(AVATAR_WORKSPACE+256u*1024u)==free-AVATAR_RESERVE-AVATAR_WORKSPACE-256u*1024u);
        assert(allocation_budget_held(0,AVATAR_PEAK)==0 && allocation_budget_held(SIZE_MAX,1)==0);
    } else if(!strcmp(which,"reserve")) {
        image_t *old=seed();const muse_avatar_image_t *held=muse_avatar_acquire();assert(held);
        free_psram(AVATAR_RESERVE+AVATAR_WORKSPACE);serve(small_fixture,small_len,"\"small-2\"");
        size_t live=avatar_webp_live_bytes();assert(!refresh() && s_image==old && avatar_webp_live_bytes()==live);
        assert(!atomic_load(&s_bytes_received) && !nulls);disk_matches(old->raw_pixels,512);
        free_psram(AVATAR_RESERVE);assert(!allocation_budget(0));assert(!muse_webp_malloc(1));
        muse_avatar_release(held);
    } else if(!strcmp(which,"held_cap")) {
        image_t *old=seed();const muse_avatar_image_t *held=muse_avatar_acquire();assert(held);
        size_t live=avatar_webp_live_bytes();void *extra=muse_webp_malloc(AVATAR_PEAK-live-sizeof(webp_header_t)-64);assert(extra);
        free_psram(3u*MIB);serve(small_fixture,small_len,"\"small-2\"");
        assert(!refresh() && s_image==old && held->data.width==16 && !nulls);disk_matches(old->raw_pixels,512);
        muse_webp_free(extra);free_psram(3u*MIB);assert(refresh() && !nulls);assert(held->data.width==16);
        muse_avatar_release(held);
    } else if(!strcmp(which,"cache")) {
        image_t *old=seed();uint16_t original[256];memcpy(original,old->raw_pixels,512);publish(NULL);
        free_psram(AVATAR_RESERVE);assert(!cache_load() && !s_image && !avatar_webp_live_bytes());
        free_psram(3u*MIB);assert(cache_load() && s_image && !memcmp(original,s_image->raw_pixels,512));disk_matches(original,512);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        assert(s_image->alpha && !s_image->matte_pending);
#endif
    } else if(!strcmp(which,"heap_failure")) {
        image_t *old=seed();const muse_avatar_image_t *held=muse_avatar_acquire();assert(held);
        size_t live=avatar_webp_live_bytes();free_psram(3u*MIB);fail_encoded=true;serve(small_fixture,small_len,"\"small-2\"");
        assert(!refresh() && s_image==old && avatar_webp_live_bytes()==live && !nulls);disk_matches(old->raw_pixels,512);
        assert(refresh() && held->data.width==16);muse_avatar_release(held);
    } else if(!strcmp(which,"decoder_failure")) {
        image_t *old=seed();const muse_avatar_image_t *held=muse_avatar_acquire();assert(held);
        size_t live=avatar_webp_live_bytes();free_psram(3u*MIB);fail_payload=512;fail_payload_count=1;
        serve(small_fixture,small_len,"\"small-2\"");
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        /* No memory to decode beside the shown still: it goes (the built-in shows), the reader still holds it, and
         * the decode runs again once the wait is over. */
        assert(refresh() && s_image!=old && nulls==1 && s_image->alpha && s_image_saved);(void)live;
        disk_matches(s_image->raw_pixels,512);
#else
        assert(!refresh() && s_image==old && avatar_webp_live_bytes()==live);disk_matches(old->raw_pixels,512);
        assert(refresh());
#endif
        assert(held->data.width==16 && held->data.pixels);muse_avatar_release(held);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    } else if(!strcmp(which,"decoder_failure_restores")) {
        /* Neither decode finds memory: the shown still comes back from its slot, matted, as it was. */
        image_t *old=seed();uint16_t original[256];memcpy(original,old->raw_pixels,512);uint32_t sequence=s_cache_sequence;
        free_psram(3u*MIB);fail_payload=512;fail_payload_count=2;serve(small_fixture,small_len,"\"small-2\"");
        assert(!refresh() && s_image && nulls==1 && s_image_saved && atomic_load(&s_cache_loads)==1);
        assert(!memcmp(s_image->raw_pixels,original,512) && s_image->alpha && !s_image->matte_pending);
        assert(s_cache_sequence==sequence && !strcmp(s_identity.etag,"\"seed\""));disk_matches(original,512);
        assert(refresh() && !strcmp(s_identity.etag,"\"small-2\""));
#endif
    } else if(!strcmp(which,"post_pressure")) {
        image_t *old=seed();size_t live=avatar_webp_live_bytes();free_psram(3u*MIB);
        assert(allocation_budget(AVATAR_WORKSPACE));post_pressure=true;
        assert(!muse_webp_malloc(128) && avatar_webp_live_bytes()==live && s_image==old);disk_matches(old->raw_pixels,512);
        free_psram(3u*MIB);post_pressure=true;assert(!request_alloc(128));free_psram(3u*MIB);
    } else if(!strcmp(which,"reserve_decline_logged")) {
        /* Free PSRAM at the reserve: every request is refused, and the first refusal of a run is logged once. */
        free_psram(AVATAR_RESERVE);warnings=0;
        assert(!request_alloc(0) && warnings==0);   /* a zero-byte request isn't the reserve's doing */
        assert(!request_alloc(128) && warnings==1 && logged_free()<=AVATAR_RESERVE);assert(!request_alloc(128) && warnings==1);
        /* Room again: a request goes through, and the next refusal starts a new run. */
        free_psram(3u*MIB);void *p=request_alloc(128);assert(p && warnings==1);heap_caps_free(p);
        free_psram(AVATAR_RESERVE+64);assert(!request_alloc(128) && warnings==2);
        /* Taken, then given back for leaving less than the reserve: logged with the reading that refused it. */
        free_psram(3u*MIB);p=request_alloc(128);assert(p);heap_caps_free(p);
        post_pressure=true;assert(!request_alloc(128) && warnings==3 && logged_free()<AVATAR_RESERVE);free_psram(3u*MIB);
    } else if(!strcmp(which,"release_sampling")) {
        image_t *old=seed();const muse_avatar_image_t *held=muse_avatar_acquire();assert(held);publish(NULL);
        size_t before=heap_used;free_psram(3u*MIB);release_on_free=held;
        size_t limit=allocation_budget(AVATAR_WORKSPACE);
        assert(!avatar_webp_live_bytes() && heap_used<before && !release_on_free);
        assert(limit==(3u*MIB-AVATAR_RESERVE-AVATAR_WORKSPACE<AVATAR_PEAK-AVATAR_WORKSPACE?
            3u*MIB-AVATAR_RESERVE-AVATAR_WORKSPACE:AVATAR_PEAK-AVATAR_WORKSPACE));
        (void)old;
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    } else if(!strcmp(which,"matte_retry")) {
        avatar_webp_set_budget(AVATAR_PEAK);fail_payload=1024;fail_payload_count=1;
        image_t *old=new_image(raw(),16,16,1);assert(old && !matte_image(old) && old->matte_pending);publish(old);
        const muse_avatar_image_t *held=muse_avatar_acquire();assert(held);
        free_psram(AVATAR_RESERVE);assert(!retry_matte(1) && s_image==old && old->raw_pixels[0]==0xffff);
        free_psram(3u*MIB);size_t before=avatar_webp_live_bytes();
        assert(retry_matte(1) && s_image->alpha && !s_image->matte_pending);
        /* No second copy of the still: the matted image shares the unmatted one's pixels. */
        assert(s_image->raw_pixels==old->raw_pixels && s_image->base==&old->view);
        assert(avatar_webp_live_bytes()-before==muse_webp_size(s_image->alpha)+muse_webp_size(s_image->view.data.pixels));
        assert(held->data.pixels[0]==0xffff);muse_avatar_release(held);
    } else if(!strcmp(which,"replacement_matte_swap")) {
        image_t *old=seed();free_psram(3u*MIB);fail_queue_after_owner=true;serve(small_fixture,small_len,"\"small-2\"");
        assert(refresh() && s_image!=old && nulls==1 && s_image->alpha && !s_image->matte_pending);
        disk_matches(s_image->raw_pixels,512);
    } else if(!strcmp(which,"s3_replace")) {
        image_t *a=s3_seed(free_bytes);size_t old_live=avatar_webp_live_bytes();uint32_t crc_a=a->crc;
        heap_peak=heap_used;min_free=SIZE_MAX;unsigned before=nulls;
        serve(avatar_b,avatar_b_len,"\"avatar-b\"");assert(refresh());
        assert(s_image && s_image->crc!=crc_a && s_image->alpha && !s_image->matte_pending && s_image_saved);
        assert(!strcmp(s_identity.etag,"\"avatar-b\"") && avatar_webp_live_bytes()<=old_live+64);
        disk_matches(s_image->raw_pixels,image_bytes(s_image));
        assert(min_free>=AVATAR_RESERVE);
        printf("SWAPPED %u\n",nulls-before);stats(which,old_live);
    } else if(!strcmp(which,"s3_restore")) {
        image_t *a=s3_seed(free_bytes);size_t bytes=image_bytes(a);uint16_t *original=malloc(bytes);assert(original);
        memcpy(original,a->raw_pixels,bytes);uint32_t crc_a=a->crc;
        fail_payload=bytes;fail_payload_count=2;serve(avatar_b,avatar_b_len,"\"avatar-b\"");
        assert(!refresh() && s_image && s_image->crc==crc_a && !memcmp(s_image->raw_pixels,original,bytes));
        assert(s_image->alpha && !s_image->matte_pending && s_image_saved && nulls==1 && !strcmp(s_identity.etag,"\"avatar-a\""));
        disk_matches(original,bytes);
        assert(refresh() && s_image->crc!=crc_a && !strcmp(s_identity.etag,"\"avatar-b\"") && s_image->alpha);
        assert(!s_reload);free(original);
    } else if(!strcmp(which,"s3_restore_fails")) {
        /* Nothing comes back from flash either (the files gone meanwhile): the built-in shows, and the worker is
         * asked to load the saved still again rather than giving up on it. */
        image_t *a=s3_seed(free_bytes);size_t bytes=image_bytes(a);
        fail_payload=bytes;fail_payload_count=2;files_ok=false;serve(avatar_b,avatar_b_len,"\"avatar-b\"");
        assert(!refresh() && !s_image && nulls==1 && s_reload);
        files_ok=true;assert(cache_load() && s_image && s_image->alpha);
    } else if(!strcmp(which,"s3_cancelled")) {
        /* The swap is cancelled (Personal picked again) after the shown still went: the worker reloads its slot. */
        image_t *a=s3_seed(free_bytes);size_t bytes=image_bytes(a);fail_payload=bytes;fail_payload_count=1;
        cancel_on_null=true;serve(avatar_b,avatar_b_len,"\"avatar-b\"");
        assert(!refresh() && !s_image && nulls==1 && s_reload);
        assert(cache_load() && s_image && s_image->alpha);
    } else if(!strcmp(which,"s3_rescaler")) {
        /* The decoder's rescaler is refused beside the shown still: that's no memory, so the shown still goes. */
        image_t *a=s3_seed(free_bytes);uint32_t crc_a=a->crc;output_bytes=image_bytes(a);fail_after_output=2;
        serve(avatar_b,avatar_b_len,"\"avatar-b\"");
        assert(refresh() && !fail_after_output && s_image->crc!=crc_a && nulls==1 && s_image->alpha);
    } else if(!strcmp(which,"s3_tight")) {
        /* Less free than matting even one still needs: B shows unmatted (not A), and is matted once there's room. */
        image_t *a=s3_seed(free_bytes);uint32_t crc_a=a->crc;
        free_psram(heap_total-heap_used-heap_other-3*MIB/4);serve(avatar_b,avatar_b_len,"\"avatar-b\"");
        assert(refresh() && s_image->crc!=crc_a && s_image->matte_pending && !s_image->alpha && s_image_saved && nulls==1);
        assert(!retry_matte(atomic_load(&s_generation)) && s_image->matte_pending);
        free_psram(heap_total-heap_used-heap_other+3*MIB/4);
        assert(retry_matte(atomic_load(&s_generation)) && s_image->alpha && !s_image->matte_pending);
    } else if(!strcmp(which,"s3_unsaved")) {
        /* A shown still that isn't saved stays until B is shown (unmatted), then B is matted. */
        files_ok=false;image_t *a=s3_seed(free_bytes);uint32_t crc_a=a->crc;assert(!s_image_saved);
        serve(avatar_b,avatar_b_len,"\"avatar-b\"");unsigned before=nulls;
        assert(refresh() && s_image->crc!=crc_a && s_image->matte_pending && nulls==before);
        assert(retry_matte(atomic_load(&s_generation)) && s_image->alpha && !s_image->matte_pending);
    } else if(!strcmp(which,"s3_invalid")) {
        image_t *a=s3_seed(free_bytes);unsigned before=nulls;serve(corrupt,corrupt_len,"\"corrupt\"");
        assert(!refresh() && s_image==a && nulls==before && s_image->alpha);
    } else if(!strcmp(which,"s3_held")) {
        /* The screen reads the shown still for a few more frames: the swap waits for it. */
        s3_seed(free_bytes);release_on_delay=muse_avatar_acquire();assert(release_on_delay);release_after_delays=3;
        serve(avatar_b,avatar_b_len,"\"avatar-b\"");
        assert(refresh() && delays>=3 && !release_on_delay && nulls==1 && s_image->alpha && !s_image->matte_pending);
#endif
    } else assert(!"unknown case");
    publish(NULL);assert(!avatar_webp_live_bytes() && !heap_used && !heap_blocks);
    free(small_fixture);free(avatar_a);free(avatar_b);free(corrupt);
    printf("PASS %s peak=%zu cap=%u\n",which,heap_peak,(unsigned)AVATAR_PEAK);
}
'''


def avatar_still(path, hue):
    """A synthetic 512 px still on white, as the VM's WebP copy is: a figure the matte keeps."""
    image = Image.new('RGB', (512, 512), 'white')
    draw = ImageDraw.Draw(image)
    draw.ellipse((156, 60, 356, 260), fill=hue, outline='black', width=6)
    draw.rounded_rectangle((116, 250, 396, 470), 60, fill=hue, outline='black', width=6)
    draw.ellipse((206, 130, 236, 160), fill='white')
    draw.ellipse((276, 130, 306, 160), fill='white')
    image.save(path, 'WEBP', quality=80, method=4)
    image.close()


class AvatarBudget(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='avatar-budget-')
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.stage = Path(cls.tmp.name)
        (cls.stage / 'esp_heap_caps.h').write_text(HEAP_H)
        (cls.stage / 'sdkconfig.h').write_text('')
        source = (ROOT / 'main/avatar_sync.c').read_text()
        budget = source[source.index('#if CONFIG_MUSE_AVATAR_WHITE_MATTE\n#define AVATAR_PEAK'):
                        source.index('#if CONFIG_SPIRAM_FETCH_INSTRUCTIONS')]
        retry = re.search(r'^#define SAVE_RETRY_MIN_US .*?^static int64_t s_save_retry_at, s_save_retry_wait;\n',
                          source, re.S | re.M).group()
        ops = re.search(r'^static const avatar_request_ops_t s_ops = \{.*?\};\n', source, re.S | re.M).group()
        image_type = re.findall(r'typedef struct \{ muse_avatar_image_t view;[^\n]+\} image_t;', source)[1]
        names = ('const muse_avatar_image_t *muse_avatar_acquire(', 'void muse_avatar_release(',
                 'static void publish(', 'static image_t *new_image(', 'static bool busy(',
                 'static bool cancelled(', 'static void *request_alloc(size_t n) {',
                 'static bool request_stop(', 'static void request_yield(void) {')
        functions = '\n'.join(function(source, name) for name in names)
        functions += '\n#if CONFIG_MUSE_AVATAR_WHITE_MATTE\n' + function(source, 'static bool matte_image(') + '\n#endif\n'
        functions += '\n' + ops + '\n'.join(function(source, name) for name in (
            'static avatar_response_t *get(', 'static uint8_t *fetch_webp(', 'static int cache_loadable(',
            'static bool cache_load(', 'static bool cache_proceed(', 'static void cached_identity(',
            'static bool cache_there(', 'static bool cache_opens(', 'static bool cache_write(',
            'static bool cache_save(', 'static bool cache_retry(', 'static int decode_still('))
        functions += '\n#if CONFIG_MUSE_AVATAR_WHITE_MATTE\n' + function(source, 'static void make_room(') + '\n#endif\n'
        functions += '\n' + function(source, 'static bool sync_once(')
        functions += '\n#if CONFIG_MUSE_AVATAR_WHITE_MATTE\n' + function(source, 'static bool retry_matte(') + '\n#endif\n'
        cache_defs = '\n'.join(f'#define CACHE_{name} "{cls.stage / file}"' for name, file in (
            ('A', 'a.dat'), ('B', 'b.dat'), ('META', 'metadata.dat'), ('META_TMP', 'metadata.tmp')))
        code = PRELUDE + '\n' + budget + '\n' + retry + '\n' + cache_defs + '\n' + image_type
        code += '\nstatic image_t *s_image;\nstatic void *request_alloc(size_t n);\n' + functions + MAIN
        (cls.stage / 'budget.c').write_text(code)
        fixture = Image.new('RGB', (16, 16), 'white')
        ImageDraw.Draw(fixture).rectangle((4, 4, 11, 11), fill='blue', outline='black')
        cls.small = cls.stage / 'synthetic.webp'
        fixture.save(cls.small, 'WEBP', lossless=True)
        fixture.close()
        cls.avatar_a, cls.avatar_b = cls.stage / 'avatar-a.webp', cls.stage / 'avatar-b.webp'
        avatar_still(cls.avatar_a, (40, 90, 200))
        avatar_still(cls.avatar_b, (30, 160, 70))
        data = bytearray(cls.avatar_a.read_bytes())
        for i in range(len(data) // 2, len(data)):   # the RIFF header stays, the picture data doesn't decode
            data[i] ^= 0x5a
        cls.corrupt = cls.stage / 'corrupt.webp'
        cls.corrupt.write_bytes(bytes(data))
        cjson = require_cjson(cjson_dir())
        repo = str(ROOT).replace('\\', '/')
        san = ' '.join(sanitizer_flags())
        cmake = f'''cmake_minimum_required(VERSION 3.24)
project(avatar_budget_tests C)
set(CMAKE_C_STANDARD 11)
foreach(matte 0 1)
  add_executable(budget_${{matte}} budget.c "{repo}/main/avatar_webp.c" "{repo}/main/avatar_cache.c"
                 "{repo}/main/avatar_request.c" "{repo}/main/avatar_identity.c" "{repo}/components/muse/muse_avatar_matte.c"
                 "{str(cjson).replace(chr(92), '/')}/cJSON.c")
  target_include_directories(budget_${{matte}} PRIVATE "{cls.stage}" "{repo}/main" "{repo}/components/muse"
                             "{str(cjson).replace(chr(92), '/')}")
  target_compile_definitions(budget_${{matte}} PRIVATE ESP_PLATFORM=1 CONFIG_MUSE_AVATAR_WHITE_MATTE=${{matte}} _POSIX_C_SOURCE=200809L)
  target_compile_options(budget_${{matte}} PRIVATE -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable {san})
  target_link_options(budget_${{matte}} PRIVATE {san})
  include("{repo}/cmake/avatar_webp.cmake")
  muse_avatar_add_webp(budget_${{matte}})
  target_link_libraries(budget_${{matte}} PRIVATE m)
endforeach()
'''
        (cls.stage / 'CMakeLists.txt').write_text(cmake)
        tool = shutil.which('cmake')
        if not tool:
            raise AssertionError('cmake is required for the actual bounded decoder regression')
        args = [tool, '-S', str(cls.stage), '-B', str(cls.stage / 'build')]
        if os.environ.get('AVATAR_WEBP_SOURCE_DIR'):
            args += ['-DFETCHCONTENT_SOURCE_DIR_MUSE_AVATAR_WEBP=' + os.environ['AVATAR_WEBP_SOURCE_DIR'],
                     '-DFETCHCONTENT_FULLY_DISCONNECTED=ON']
        for command in (args, [tool, '--build', str(cls.stage / 'build'), '-j', '4']):
            built = subprocess.run(command, capture_output=True, text=True)
            if built.returncode:
                raise AssertionError(built.stdout + built.stderr)

    @classmethod
    def run_binary(cls, case, matte=1, free=S3_206_FREE):
        return subprocess.run([str(cls.stage / 'build' / f'budget_{matte}'), case, str(cls.small), str(cls.avatar_a),
                               str(cls.avatar_b), str(cls.corrupt), str(free)],
                              capture_output=True, text=True, timeout=60,
                              env={**os.environ, 'ASAN_OPTIONS': ASAN_OPTIONS,
                                   'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'})

    def run_case(self, case, matte=1, free=S3_206_FREE):
        ran = self.run_binary(case, matte, free)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn('PASS ' + case, ran.stdout)
        return ran.stdout

    def test_three_mib_free_accepts_real_small_webp_with_matte(self):
        self.run_case('three_mib')

    def test_feature_off_retains_original_lower_cap(self):
        self.run_case('three_mib', matte=0)

    def test_an_error_replys_etag_does_not_name_the_still(self):
        self.run_case('error_etag')

    def test_held_bytes_count_against_the_peak_not_free_psram_twice(self):
        self.run_case('held_budget')

    def test_s3_206_cancelled_swap_reloads_the_saved_still(self):
        self.run_case('s3_cancelled')

    def test_reserve_refusal_preserves_live_and_durable_image(self):
        self.run_case('reserve')

    def test_held_allocations_still_count_against_maximum_before_replacement(self):
        self.run_case('held_cap')

    def test_cache_restore_uses_effective_budget_and_retries_without_raw_changes(self):
        self.run_case('cache')

    def test_real_encoded_allocation_failure_preserves_prior_image(self):
        self.run_case('heap_failure')

    def test_real_decoder_allocation_failure_replaces_through_the_built_in(self):
        self.run_case('decoder_failure')

    def test_feature_off_decoder_allocation_failure_preserves_prior_image(self):
        self.run_case('decoder_failure', matte=0)

    def test_a_replacement_that_cannot_decode_restores_the_saved_still(self):
        self.run_case('decoder_failure_restores')

    def test_pressure_after_admission_rolls_back_allocations_without_taking_reserve(self):
        self.run_case('post_pressure')

    def test_a_request_refused_for_the_reserve_is_logged_once_per_run(self):
        self.run_case('reserve_decline_logged')

    def test_live_release_during_sampling_is_not_double_counted(self):
        self.run_case('release_sampling')

    def test_matte_retry_shares_the_pinned_raw_until_success(self):
        self.run_case('matte_retry')

    def test_replacement_matte_without_room_lets_the_shown_still_go_first(self):
        self.run_case('replacement_matte_swap')

    def test_s3_206_replaces_a_matted_466_still(self):
        out = self.run_case('s3_replace')
        self.assertIn('SWAPPED 1\n', out)   # the built-in shows while the shown still makes room

    def test_s3_206_failed_replacement_restores_the_shown_still_from_flash(self):
        self.run_case('s3_restore')

    def test_s3_206_with_too_little_for_any_matte_shows_the_new_still_unmatted(self):
        self.run_case('s3_tight')

    def test_s3_206_unsaved_still_is_not_let_go(self):
        self.run_case('s3_unsaved')

    def test_s3_206_replacement_with_nothing_on_flash_asks_for_a_reload(self):
        self.run_case('s3_restore_fails')

    def test_s3_206_refused_rescaler_counts_as_no_memory(self):
        self.run_case('s3_rescaler')

    def test_s3_206_invalid_replacement_keeps_the_shown_still(self):
        self.run_case('s3_invalid')

    def test_s3_206_swap_waits_for_the_screen_to_let_go(self):
        self.run_case('s3_held')

    def test_roomier_boards_replace_in_place(self):
        # With more PSRAM free (the P4's 32 MiB), the shown still stays until the new one is ready.
        out = self.run_case('s3_replace', free=6 * MIB)
        self.assertIn('SWAPPED 0\n', out)


if __name__ == '__main__':
    unittest.main()
