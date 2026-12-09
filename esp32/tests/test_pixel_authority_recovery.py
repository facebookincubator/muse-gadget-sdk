# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Executable production sync/cache authority regression on synthetic data only.

Uses the real cache format/read/write and owning sync functions. Cloud responses,
WebP fetch/decode, and digest are fakes; this is generation-lifecycle evidence,
not SHA-256 or network evidence. The pixel backend's rejection behavior is
separately exercised by test_pixel_backend.

A pack is bound to the still's content: the Gadget API URL of the copy fetched
and its strong ETag. The identity's revision (updated_ms) changes on any
identity edit, a rename included, so it isn't part of the key.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_avatar_context import function  # noqa: E402
from pixel_test_sanitizers import ASAN_OPTIONS  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'

PRELUDE = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "muse_avatar.h"
#include "muse_pixel_avatar.h"
#include "avatar_identity.h"
#include "avatar_request.h"
#include "avatar_webp.h"
#include "avatar_cache.h"
#define portENTER_CRITICAL(p) ((void)0)
#define portEXIT_CRITICAL(p) ((void)0)
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define JOB_REFRESH 1u
#define JOB_CLEAR 2u
#define JOB_BINDING 4u
#define AVATAR_PEAK (1536*1024)
#define AVATAR_WORKSPACE (16u*1024u)
#define ESP_OK 0
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define MBEDTLS_MD_SHA256 1
typedef struct {uint32_t hash;} mbedtls_md_context_t;
static atomic_uint s_source=MUSE_AVATAR_PERSONAL,s_generation=1,s_content_epoch=1,s_metadata_epoch,s_jobs;
static atomic_bool s_binding_blocked;
static atomic_uint s_path_id,s_revision_id,s_cached_path_id,s_cached_revision_id,s_cache_loads,s_cache_writes,s_identity_reads;
static atomic_size_t s_last_peak;
static atomic_int s_last_ms;
static _Atomic(const char *) s_status="test";
static uint8_t s_binding[32];
static unsigned s_revision,s_cache_sequence;
static uint32_t s_cache_newest;
static int s_cache_slot=-1;
static bool s_image_saved;
static int64_t s_save_retry_wait;
static uint32_t s_pixel_authority_epoch;
static bool s_key_checked;
static uint8_t s_pixel_authority_key[32];
static bool s_pixel_authority_valid;
static int fail_digest,fail_alloc,fail_mount,downloads,cache_failures,key_a_calls,unavailable_calls,decodes;
static uint8_t pixel_key[32],digest_a[32],digest_b[32];
static bool pixel_known,pixel_required,pixel_visible;
/* After #521 the still's URL is constant: what tells two pictures apart is the copy's ETag. */
#define STILL "/api/gadget/identity/avatar?variant=base&media=image&appearance=light&size=512&format=webp"
static avatar_identity_t id_a={STILL,"100","\"a\""},id_b={STILL,"200","\"b\""};
static avatar_identity_t s_identity;
/* The VM: the identity it reports, and how the still's download goes. */
typedef enum {FETCH_FIRST_PIECE_THEN_FAIL,FETCH_NOT_MODIFIED,FETCH_WHOLE,FETCH_NOTHING} fetch_mode_t;
static avatar_identity_t vm_identity;
static char vm_etag[96];
static fetch_mode_t vm_fetch=FETCH_FIRST_PIECE_THEN_FAIL;
static uint16_t vm_pixel=0x2222;
static const uint16_t *vm_raw;   /* the picture the still decodes to: vm_raw's 16 pixels, else vm_pixel */
static void worker_kick(void) {}
static void mbedtls_md_init(mbedtls_md_context_t *p) {p->hash=1;}
static void mbedtls_md_free(mbedtls_md_context_t *p) {(void)p;}
static const void *mbedtls_md_info_from_type(int type) {assert(type==1);return (void *)1;}
static int mbedtls_md_setup(mbedtls_md_context_t *p,const void *info,int hmac) {(void)p;(void)info;(void)hmac;return fail_digest?-1:0;}
static int mbedtls_md_starts(mbedtls_md_context_t *p) {p->hash=1;return 0;}
static int mbedtls_md_update(mbedtls_md_context_t *p,const uint8_t *b,size_t n) {while(n--)p->hash=p->hash*33+*b++;return 0;}
static int mbedtls_md_finish(mbedtls_md_context_t *p,uint8_t out[32]) {for(unsigned i=0;i<32;i++)out[i]=(uint8_t)(p->hash>>(8*(i%4)));return 0;}
bool avatar_identity_etag_ok(const char *etag) {size_t n=strlen(etag);return n>=2 && etag[0]=='"' && etag[n-1]=='"';}
const char *avatar_identity_known_etag(const avatar_identity_t *shown,bool have_image,const char *path) {
    return have_image && !strcmp(shown->path,path) && avatar_identity_etag_ok(shown->etag)?shown->etag:"";
}
void muse_pixel_avatar_identity(const uint8_t key[32]) {
    if(!key)return;
    memcpy(pixel_key,key,32);pixel_required=pixel_known=true;
    pixel_visible=!memcmp(key,digest_a,32);   /* the installed pack was made for still A */
    if(pixel_visible)key_a_calls++;
}
void muse_pixel_avatar_identity_unavailable(void) {pixel_required=true;pixel_known=pixel_visible=false;unavailable_calls++;}
void muse_pixel_avatar_invalidate(void) {pixel_required=pixel_known=pixel_visible=false;}
void muse_pixel_avatar_clear(void) {muse_pixel_avatar_invalidate();}
void muse_pixel_avatar_source_changed(void) {pixel_visible=false;}
static void motion_binding(const avatar_identity_t *id);
static void *heap_caps_calloc(size_t n,size_t size,unsigned caps) {(void)caps;return calloc(n,size);}
static void heap_caps_free(void *p) {free(p);}
static void *request_alloc(size_t n) {return heap_caps_calloc(1,n,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
static size_t allocation_budget(size_t pending) {(void)pending;return AVATAR_PEAK;}
void *muse_webp_malloc(size_t size) {if(fail_alloc){fail_alloc--;return NULL;}return malloc(size);}
void muse_webp_free(void *p) {free(p);}
size_t avatar_webp_peak_bytes(void) {return 0;}
bool muse_avatar_files_mount(void) {if(fail_mount){fail_mount--;return false;}return true;}
static bool busy(void) {return false;}
static int64_t esp_timer_get_time(void) {return 1;}
static avatar_response_t response={(uint8_t *)"identity",8,200,false,"",0};
static avatar_response_t *get(const char *path,const char *const *headers,size_t cap,unsigned gen) {(void)headers;(void)cap;(void)gen;assert(!strcmp(path,AVATAR_IDENTITY_PATH));return &response;}
void avatar_request_release(avatar_response_t *r) {assert(r==&response);}
int avatar_identity_parse(const char *json,size_t len,avatar_identity_t *out) {
    assert(len==8 && !memcmp(json,"identity",8));*out=vm_identity;out->etag[0]=0;return 1;   /* the identity never carries an ETag */
}
static uint8_t *fetch_webp(const char *path,const char *known,char etag[96],bool *unchanged,bool *pending,unsigned *retry_after,
                           unsigned gen,size_t *len,size_t *budget) {
    (void)pending;(void)retry_after;(void)gen;assert(!strcmp(path,STILL));downloads++;*budget=AVATAR_PEAK;
    if(vm_fetch==FETCH_NOTHING)return NULL;
    if(vm_fetch==FETCH_NOT_MODIFIED || (known[0] && !strcmp(known,vm_etag))) {assert(!strcmp(known,vm_etag));*unchanged=true;return NULL;}
    if(avatar_identity_etag_ok(vm_etag))strcpy(etag,vm_etag);   /* the first piece's, when it's one to keep */
    if(vm_fetch==FETCH_FIRST_PIECE_THEN_FAIL)return NULL;
    *len=16;return calloc(1,16);
}
bool avatar_webp_decode(const uint8_t *b,size_t n,int max,size_t budget,avatar_webp_result_t *out) {
    (void)b;(void)n;(void)max;(void)budget;decodes++;
    memset(out,0,sizeof(*out));out->pixels=malloc(32);assert(out->pixels);
    for(unsigned i=0;i<16;i++)out->pixels[i]=vm_raw?vm_raw[i]:vm_pixel;
    out->width=out->height=4;return true;
}
static bool cache_save(void *image,const avatar_identity_t *id,unsigned gen) {(void)image;(void)id;(void)gen;return true;}
static bool cache_retry(const avatar_identity_t *id,unsigned gen) {(void)id;(void)gen;return s_image_saved;}
static void cached_identity(const avatar_identity_t *id) {(void)id;}
static int muse_settings_set_avatar_source(muse_avatar_source_t source) {(void)source;return ESP_OK;}
'''

MAIN = r'''
static void motion_binding(const avatar_identity_t *id) {pixel_identity(id);}
muse_avatar_source_t muse_avatar_source(void) {return (muse_avatar_source_t)atomic_load(&s_source);}
static bool refresh(void) {bool pending=false;unsigned retry_after=0;return sync_once(atomic_load(&s_generation),&pending,&retry_after);}
static void vm(const avatar_identity_t *id,const char *etag,fetch_mode_t mode) {vm_identity=*id;snprintf(vm_etag,sizeof(vm_etag),"%s",etag);vm_fetch=mode;}
/* Still A on flash, as a boot finds it. */
static uint16_t raw[16];
static void slot_a(void) {
    for(unsigned i=0;i<16;i++)raw[i]=(uint16_t)(i*101);
    avatar_cache_header_t h;avatar_cache_header_init(&h,1,4,4,s_binding,&id_a,raw);
    assert(avatar_cache_write(CACHE_A,&h,raw));
}
static void key_of_still(uint8_t out[32]) {assert(muse_avatar_copy_image_key(&s_image->view,out));}
int main(int argc,char **argv) {
    assert(argc==2);const char *which=argv[1];
    assert(pixel_identity_key(&id_a,digest_a) && pixel_identity_key(&id_b,digest_b) && memcmp(digest_a,digest_b,32));
    /* The revision isn't in the key; the ETag and the copy's URL are. */
    avatar_identity_t renamed=id_a;strcpy(renamed.revision,"150");uint8_t key[32];
    assert(pixel_identity_key(&renamed,key) && !memcmp(key,digest_a,32));
    avatar_identity_t other_copy=id_a;strcpy(other_copy.path,"/api/gadget/identity/avatar?variant=base&media=image&appearance=light");
    assert(pixel_identity_key(&other_copy,key) && memcmp(key,digest_a,32));
    avatar_identity_t weak=id_a;strcpy(weak.etag,"W/\"a\"");assert(!pixel_identity_key(&weak,key));
    avatar_identity_t none=id_a;none.etag[0]=0;assert(!pixel_identity_key(&none,key));
    slot_a();
    if(!strcmp(which,"recovery") || !strcmp(which,"digest_failure")) {
        bool digest_failure=!strcmp(which,"digest_failure");
        /* Exact failure/recovery order: first cached still A is temporarily unavailable, online the still
         * is B (its first piece names it) but the rest of its download fails, then the durable cache A
         * becomes readable. */
        fail_mount=1;assert(!cache_load() && !s_image);cache_failures++;
        fail_digest=digest_failure;vm(&id_b,"\"b\"",FETCH_FIRST_PIECE_THEN_FAIL);
        assert(!refresh() && downloads==1);
        assert(s_pixel_authority_epoch==atomic_load(&s_content_epoch));
        if(digest_failure)assert(!s_pixel_authority_valid && pixel_required && !pixel_known);
        else assert(s_pixel_authority_valid && pixel_known && !memcmp(pixel_key,digest_b,32));
        fail_digest=0;
        assert(cache_load() && s_image && !memcmp(s_image->raw_pixels,raw,sizeof(raw)));
        uint8_t still_key[32];key_of_still(still_key);assert(!memcmp(still_key,digest_a,32));
        assert(key_a_calls==0 && !pixel_visible);
        if(digest_failure)assert(pixel_required && !pixel_known);
        else assert(pixel_known && !memcmp(pixel_key,digest_b,32));
        /* A pinned still and its cache key remain A, while B's online authority survives temporary
         * still loss and Personal -> Built-in -> Personal. */
        muse_avatar_select(MUSE_AVATAR_BUILTIN);publish(NULL);
        muse_avatar_select(MUSE_AVATAR_PERSONAL);assert(cache_load());
        assert(key_a_calls==0 && !pixel_visible);
        if(digest_failure) {
            assert(!refresh());
            assert(pixel_known && !memcmp(pixel_key,digest_b,32));
        }
        /* Digest-independent allocation failure cannot erase B's authority. */
        publish(NULL);fail_alloc=1;assert(!cache_load());assert(cache_load());
        assert(key_a_calls==0 && !pixel_visible);
        /* Real owner/content boundaries revoke authority by moving the content epoch; cached identity
         * may bootstrap offline only in that new epoch. */
        muse_avatar_pairing_changed();assert(!pixel_required);
        atomic_store(&s_binding_blocked,false);publish(NULL);assert(cache_load());
        assert(pixel_visible && key_a_calls==1 && !memcmp(pixel_key,digest_a,32));
        muse_avatar_clear();publish(NULL);assert(!pixel_required);assert(cache_load());assert(pixel_visible);
        assert(cache_failures==1);
    } else if(!strcmp(which,"rename")) {
        /* Offline boot: A and its pack. Online, a rename moves updated_ms; the still answers 304. */
        assert(cache_load() && pixel_visible && key_a_calls==1);
        image_t *shown=s_image;avatar_identity_t r=id_a;strcpy(r.revision,"101");vm(&r,"\"a\"",FETCH_NOT_MODIFIED);
        assert(refresh() && s_image==shown && !decodes && pixel_visible && !unavailable_calls);
        assert(!memcmp(pixel_key,digest_a,32) && !strcmp(s_identity.revision,"101") && !strcmp(s_identity.etag,"\"a\""));
        assert(s_pixel_authority_valid && s_pixel_authority_epoch==atomic_load(&s_content_epoch));
        /* The VM sends the whole still again (the same picture and ETag): the pack and still stay. */
        strcpy(r.revision,"102");vm(&r,"\"a\"",FETCH_WHOLE);vm_raw=raw;
        s_identity.etag[0]=0;   /* no If-None-Match this time */
        assert(refresh() && decodes==1 && pixel_visible && !memcmp(pixel_key,digest_a,32) && !unavailable_calls);
        /* Up to date (the same revision): nothing changes. */
        assert(refresh() && pixel_visible);
    } else if(!strcmp(which,"new_avatar")) {
        assert(cache_load() && pixel_visible);
        vm(&id_b,"\"b\"",FETCH_WHOLE);
        assert(refresh() && decodes==1 && !pixel_visible && pixel_known && !memcmp(pixel_key,digest_b,32));
        uint8_t still_key[32];key_of_still(still_key);assert(!memcmp(still_key,digest_b,32));
        /* Another rename of B keeps B's key: still no pack for it. */
        avatar_identity_t r=id_b;strcpy(r.revision,"201");vm(&r,"\"b\"",FETCH_NOT_MODIFIED);
        assert(refresh() && !pixel_visible && !memcmp(pixel_key,digest_b,32));
    } else if(!strcmp(which,"new_avatar_download_fails")) {
        /* B's first piece arrives (its ETag names it) and the rest fails: A's pack hides, A's still stays. */
        assert(cache_load() && pixel_visible);image_t *shown=s_image;
        vm(&id_b,"\"b\"",FETCH_FIRST_PIECE_THEN_FAIL);
        assert(!refresh() && s_image==shown && !pixel_visible && !memcmp(pixel_key,digest_b,32));
        /* A download that fails before any piece says nothing about the picture: no change. */
        assert(!refresh());
        muse_avatar_pairing_changed();atomic_store(&s_binding_blocked,false);publish(NULL);assert(cache_load() && pixel_visible);
        vm(&id_b,"\"b\"",FETCH_NOTHING);assert(!refresh() && pixel_visible && !memcmp(pixel_key,digest_a,32));
    } else if(!strcmp(which,"no_etag")) {
        /* A whole still without a strong ETag has no content key: packs hide, the still shows, no export. */
        assert(cache_load() && pixel_visible);
        vm(&id_b,"",FETCH_WHOLE);
        assert(refresh() && decodes==1 && !pixel_visible && pixel_required && !pixel_known && unavailable_calls>=1);
        uint8_t still_key[32];assert(!muse_avatar_copy_image_key(&s_image->view,still_key) && s_image->raw_pixels[5]==vm_pixel);
        /* A slot saved without an ETag (cache format MAVTR01) still loads, without a key. */
        publish(NULL);avatar_identity_t old=id_a;old.etag[0]=0;
        avatar_cache_header_t h;avatar_cache_header_init(&h,7,4,4,s_binding,&old,raw);assert(avatar_cache_write(CACHE_B,&h,raw));
        muse_avatar_pairing_changed();atomic_store(&s_binding_blocked,false);
        assert(cache_load() && s_image && !muse_avatar_copy_image_key(&s_image->view,still_key) && !pixel_visible && pixel_required);
    } else if(!strcmp(which,"unkeyed_still")) {
        /* A slot saved without an ETag, and the identity unchanged since: the still is asked for again (once),
         * so it gets its key. */
        publish(NULL);avatar_identity_t old=id_a;old.etag[0]=0;
        avatar_cache_header_t h;avatar_cache_header_init(&h,7,4,4,s_binding,&old,raw);assert(avatar_cache_write(CACHE_B,&h,raw));
        assert(cache_load() && !s_image->pixel_key_valid && !pixel_visible);
        vm(&id_a,"\"a\"",FETCH_WHOLE);vm_raw=raw;
        assert(refresh() && downloads==1 && s_image->pixel_key_valid && pixel_visible && !memcmp(pixel_key,digest_a,32));
        assert(refresh() && downloads==1 && pixel_visible);   /* keyed now: up to date without a download */
    } else assert(!"unknown case");
    publish(NULL);puts("PASS pixel authority");
}
'''


class PixelAuthorityRecovery(unittest.TestCase):
    def test_online_generation_is_not_replaced_by_late_cached_still(self):
        self.run_case('recovery')

    def test_digest_failure_after_valid_metadata_fails_closed_through_cache_recovery(self):
        self.run_case('digest_failure')

    def test_a_rename_keeps_the_pack(self):
        self.run_case('rename')

    def test_a_new_picture_hides_the_pack(self):
        self.run_case('new_avatar')

    def test_a_new_picture_hides_the_pack_even_when_its_download_fails(self):
        self.run_case('new_avatar_download_fails')

    def test_a_still_without_a_strong_etag_has_no_pack(self):
        self.run_case('no_etag')

    def test_a_still_saved_without_its_etag_is_asked_for_again(self):
        self.run_case('unkeyed_still')

    def run_case(self, case):
        source = (ROOT / 'main/avatar_sync.c').read_text()
        image_type = re.search(r'typedef struct \{ muse_avatar_image_t view;[^\n]+pixel_key_valid; \} image_t;', source).group()
        signatures = (
            'static bool pixel_identity_key(', 'static void pixel_identity(',
            'static void pixel_authoritative_identity(', 'static bool set_image_pixel_key(',
            'bool muse_avatar_copy_image_key(', 'void muse_avatar_release(',
            'static void publish(', 'static image_t *new_image(',
            'static bool cancelled(', 'static int cache_loadable(', 'static bool cache_load(',
            'static int decode_still(', 'static bool sync_once(',
            'void muse_avatar_select(', 'void muse_avatar_clear(', 'void muse_avatar_pairing_changed(',
        )
        functions = '\n'.join(function(source, sig) for sig in signatures)
        with tempfile.TemporaryDirectory(prefix='pixel-authority-recovery-') as tmp:
            stage = Path(tmp)
            (stage / 'sdkconfig.h').write_text('#define CONFIG_MUSE_PIXEL_AVATAR 1\n')
            cache_defs = '\n'.join(f'#define CACHE_{name} "{stage / file}"' for name, file in (
                ('A', 'a.dat'), ('B', 'b.dat'), ('META', 'metadata.dat'), ('META_TMP', 'metadata.tmp')))
            code = PRELUDE + '\n' + cache_defs + '\n' + image_type + '\nstatic image_t *s_image;\n' + functions + MAIN
            (stage / 'test.c').write_text(code)
            exe = stage / 'authority-test'
            built = subprocess.run([
                *shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-D_POSIX_C_SOURCE=200809L',
                '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                '-Wno-unused-variable', *sanitizer_flags(),
                '-I', str(stage), '-I', str(MUSE), '-I', str(ROOT / 'main'),
                str(stage / 'test.c'), str(ROOT / 'main/avatar_cache.c'), '-o', str(exe),
            ], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(exe), case], capture_output=True, text=True, timeout=30,
                                 env={**os.environ, 'ASAN_OPTIONS': ASAN_OPTIONS,
                                      'UBSAN_OPTIONS': 'halt_on_error=1'})
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn('PASS pixel authority', ran.stdout)


if __name__ == '__main__':
    unittest.main()
