/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "sdkconfig.h"
#if CONFIG_MUSE_PIXEL_AVATAR
#include "muse_pixel_avatar.h"
#include "muse_avatar.h"
#if CONFIG_MUSE_AVATAR_ANIMATIONS
#include "muse_avatar_motion.h"
#endif
#include "muse_state.h"
#include "muse_settings.h"
#include "muse_voice.h"
#if !CONFIG_MUSE_AVATAR_SYNC && CONFIG_MUSE_GADGET_BLE_LIVE_CALL
#include "muse_call.h"
#endif
#if !CONFIG_MUSE_AVATAR_SYNC && CONFIG_MUSE_VIDEO
#include "muse_video.h"
#endif
#include "config_store.h"
#if !CONFIG_MUSE_AVATAR_SYNC
#include "mg_face.h"
#endif
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if CONFIG_MUSE_AVATAR_SYNC
/* Parent integration supplies this key from the caller's pinned still image,
 * not from mutable global identity state. The duplicate declaration also lets
 * a backend-only host harness use the interface before copying the new header. */
extern bool muse_avatar_copy_image_key(const muse_avatar_image_t *image,uint8_t out[32]);
/* The pack shows on the My Muse source only. */
static bool pixel_source(void) {return muse_avatar_source()==MUSE_AVATAR_PERSONAL;}
#else
/* Without avatar sync the avatar face's stored picture is the source
 * (mg_face.c keys it); the Watch face's Pixel choice shows the pack. */
static bool pixel_source(void) {return true;}
#endif

#define PIXEL_FILE "/files/.muse-avatar-v1/pixel.dat"
#define PIXEL_TMP "/files/.muse-avatar-v1/pixel.tmp"
#define CACHE_HEADER 48
#define JOB_RELOAD 1u
#define JOB_CLEAR 2u
#define RESERVE (1024*1024)
#define OWNER_TEXT_MAX 4096
#define CACHE_WAIT_MS 5000
/* The worker that never ends (avatar sync, or no PSRAM stacks): internal, as ever. */
#define WORKER_CAPS (MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)
#define WORKER_STACK 6144
/* Without avatar sync, where flash writes keep the cache on: a shown pack
 * holds no internal RAM. The worker runs only while there's work, then
 * suspends itself and the next kick deletes it and frees its control block
 * (its stack is PSRAM, made once and kept); the cache mutex is PSRAM, and
 * the files volume is unmounted after each use unless Apps share it (their
 * store and reader keep it mounted and use it outside the cache mutex). */
#if !CONFIG_MUSE_AVATAR_SYNC && CONFIG_MUSE_STACKS_IN_PSRAM
#define PIXEL_WORKER_PARKS 1
#else
#define PIXEL_WORKER_PARKS 0
#endif
#if PIXEL_WORKER_PARKS && !CONFIG_MUSE_WASM_APPS
#define PIXEL_FILES_UNMOUNT 1
#else
#define PIXEL_FILES_UNMOUNT 0
#endif

/* Without avatar sync the stored face is the pack's only source, so a pack shows only for the key mg_face.c
 * publishes from it: never by owner alone (an erased face's pack stays hidden after a restart). Avatar-sync
 * builds keep the owner-only restore until the still's key is known. */
#if CONFIG_MUSE_AVATAR_SYNC
#define PIXEL_FACE_KEYED 0
#else
#define PIXEL_FACE_KEYED 1
#endif

/* Without avatar sync, the state the spinlock guards lives in PSRAM where the
 * build allows it; the spinlock, the atomics and the initialized words stay
 * internal. Avatar-sync builds keep it internal, as ever. */
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY && !CONFIG_MUSE_AVATAR_SYNC
#include "esp_attr.h"
#define PIXEL_PSRAM EXT_RAM_BSS_ATTR
#else
#define PIXEL_PSRAM
#endif

typedef struct { muse_pixel_avatar_t view; uint8_t owner[32]; unsigned refs; } model_t;
typedef enum { OWNER_INVALID, OWNER_VALID, OWNER_UNAVAILABLE } owner_result_t;
typedef struct { unsigned delay_s; int64_t next; } worker_state_t;
static portMUX_TYPE s_guard=portMUX_INITIALIZER_UNLOCKED;
static model_t *s_model PIXEL_PSRAM;
static uint8_t s_owner[32] PIXEL_PSRAM,s_identity[32] PIXEL_PSRAM;
static bool s_have_owner PIXEL_PSRAM,s_owner_known PIXEL_PSRAM,s_have_identity PIXEL_PSRAM,
    s_identity_required PIXEL_PSRAM,s_clear_pending PIXEL_PSRAM;
static unsigned s_epoch=1,s_clear_epoch PIXEL_PSRAM;
static _Atomic(SemaphoreHandle_t) s_cache_mutex;
static atomic_uint s_revision;
static atomic_bool s_selected,s_ready,s_running,s_exporting;
static atomic_uint s_jobs,s_cache_loads,s_installs;
static atomic_uint s_start_delay=1;
static atomic_int_fast64_t s_start_after;
static _Atomic(const char *) s_status="Not installed";
static uint8_t *s_upload PIXEL_PSRAM;
static size_t s_upload_size PIXEL_PSRAM,s_upload_offset PIXEL_PSRAM;
static uint8_t s_upload_owner[32] PIXEL_PSRAM,s_upload_identity[32] PIXEL_PSRAM;
static unsigned s_upload_epoch PIXEL_PSRAM;
static int64_t s_upload_deadline PIXEL_PSRAM;
static atomic_flag s_upload_guard=ATOMIC_FLAG_INIT;
static void upload_lock(void) {while(atomic_flag_test_and_set(&s_upload_guard))vTaskDelay(1);}
static void upload_unlock(void) {atomic_flag_clear(&s_upload_guard);}
static void kick(void);
static atomic_bool s_uploading;   /* an upload is open: the parking worker stays for its expiry */
static atomic_bool s_nopack;      /* the last load found no pack of this owner's (any job clears it) */
static void upload_release(void) {
    heap_caps_free(s_upload);s_upload=NULL;s_upload_size=s_upload_offset=0;atomic_store(&s_uploading,false);
}
static bool busy(void) {
    muse_mode_t mode=muse_state_mode(NULL);
    bool busy=muse_voice_in_call() || mode==MUSE_MODE_LISTENING || mode==MUSE_MODE_SPEAKING || mode==MUSE_MODE_THINKING;
#if !CONFIG_MUSE_AVATAR_SYNC
    /* The avatar face's pack: no storage work during a Live call or a video stream either, as the face's own. */
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    busy=busy || muse_call_active();
#endif
#if CONFIG_MUSE_VIDEO
    busy=busy || muse_video_decoding();
#endif
#endif
    return busy;
}
/* Only tasks performing persistence take this mutex. UI acquire/release and
 * invalidation use s_guard briefly, never wait for filesystem I/O. The sole
 * nested order is upload_guard -> cache_mutex -> s_guard; the worker never
 * takes upload_guard while holding cache_mutex. */
static bool cache_lock(void) {
    SemaphoreHandle_t mutex=atomic_load(&s_cache_mutex);
    if(!mutex) {
#if PIXEL_WORKER_PARKS
        SemaphoreHandle_t fresh=xSemaphoreCreateMutexWithCaps(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
#else
        SemaphoreHandle_t fresh=xSemaphoreCreateMutex();
#endif
        if(!fresh)return false;
        SemaphoreHandle_t expected=NULL;
        if(atomic_compare_exchange_strong(&s_cache_mutex,&expected,fresh))mutex=fresh;
#if PIXEL_WORKER_PARKS
        else {vSemaphoreDeleteWithCaps(fresh);mutex=expected;}
#else
        else {vSemaphoreDelete(fresh);mutex=expected;}
#endif
    }
    return xSemaphoreTake(mutex,pdMS_TO_TICKS(CACHE_WAIT_MS))==pdTRUE;
}
static void cache_unlock(void) {xSemaphoreGive(atomic_load(&s_cache_mutex));}
/* The files volume let go after each use (cache_mutex held): mounted, it
 * holds littlefs's caches in internal RAM. */
static void files_done(void) {
#if PIXEL_FILES_UNMOUNT
    muse_avatar_files_unmount();
#endif
}
/* Stored pairing, explicit endpoint/VM settings and the VM last connected to
 * (avatar_vm, saved for offline use as the still cache's binding uses it) define
 * ownership, so a pack shows only on the account and VM it was made for. No live
 * VM token or cloud request participates in this digest.
 * Allocation/crypto failure is UNKNOWN, not proof that pairing was erased. */
/* A journal's presence (including lookup failure) means the raw keys may be
 * provisional or only partly rolled back. Do not invoke the committed token
 * getters here: those may apply a legacy journal and write flash recursively.
 * Both journal marker set/erase paths invalidate our epoch after NVS closes. */
static bool owner_journals_closed(void) {
    return config_key_lookup("rp_open")==CONFIG_KEY_NOT_FOUND &&
        config_key_lookup("tok_update")==CONFIG_KEY_NOT_FOUND;
}
static owner_result_t owner_key_read(uint8_t out[32]) {
    if(!owner_journals_closed())return OWNER_UNAVAILABLE;
    /* A setup marker that can't be read now isn't a confirmed unpairing: try
     * again rather than forget the known generation. */
    if(config_is_provisioned() && !config_setup_complete() && config_setup_complete_or_unreadable())
        return OWNER_UNAVAILABLE;
    if(!config_is_provisioned() || !config_setup_complete())
        return owner_journals_closed()?OWNER_INVALID:OWNER_UNAVAILABLE;
    char *value=heap_caps_calloc(1,OWNER_TEXT_MAX,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!value)return OWNER_UNAVAILABLE;
    mbedtls_md_context_t md;mbedtls_md_init(&md);
    bool ok=!mbedtls_md_setup(&md,mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),0) && !mbedtls_md_starts(&md);
    const char domain[]="muse-pixel-owner-v1";
    if(ok)ok=!mbedtls_md_update(&md,(const uint8_t *)domain,sizeof(domain));
    const char *keys[]={"refresh_token","node_id","noise_host","vm_url"};
    for(unsigned i=0;ok && i<4;i++) {
        value[0]=0;bool found=config_get_str(keys[i],value,OWNER_TEXT_MAX);
        if(i<2 && (!found || !value[0])) {ok=false;break;}
#if PIXEL_FACE_KEYED
        /* The face's own key binds the pack to its picture; the refresh token, which the server rotates, isn't
         * the owner here (a rotation never hides the installed pack). */
        if(i==0)continue;
#endif
        ok=!mbedtls_md_update(&md,(const uint8_t *)value,strlen(value)+1);
    }
    if(ok) {muse_settings_server_host(value);ok=!mbedtls_md_update(&md,(const uint8_t *)value,strlen(value)+1);}
    if(ok) {muse_settings_vm_id(value);ok=!mbedtls_md_update(&md,(const uint8_t *)value,strlen(value)+1);}
    if(ok) {muse_settings_device_token(value);ok=!mbedtls_md_update(&md,(const uint8_t *)value,strlen(value)+1);}
    if(ok) {
        value[0]=0;config_get_str("avatar_vm",value,OWNER_TEXT_MAX);
        ok=!mbedtls_md_update(&md,(const uint8_t *)value,strlen(value)+1);
    }
    if(ok)ok=!mbedtls_md_finish(&md,out);
    mbedtls_platform_zeroize(value,OWNER_TEXT_MAX);heap_caps_free(value);mbedtls_md_free(&md);
    /* The worker also rejects an epoch change, so even a journal that opened
     * and closed entirely within this probe cannot publish its old snapshot. */
    return ok && owner_journals_closed()?OWNER_VALID:OWNER_UNAVAILABLE;
}
bool muse_pixel_avatar_owner_key(uint8_t out[32]) {return owner_key_read(out)==OWNER_VALID;}
static void release_model(model_t *model) {
    if(!model)return;
    portENTER_CRITICAL(&s_guard);bool last=--model->refs==0;portEXIT_CRITICAL(&s_guard);
    if(last) {heap_caps_free((void *)model->view.pack.data);heap_caps_free(model);}
}
void muse_pixel_avatar_release(const muse_pixel_avatar_t *view) {release_model((model_t *)view);}
/* s_guard held; caller releases the displaced ownership reference outside it. */
static model_t *replace_locked(model_t *model) {model_t *old=s_model;s_model=model;return old;}
static bool matches_locked(const model_t *model) {
    return !s_clear_pending && s_have_owner && model && !memcmp(model->owner,s_owner,32) &&
        (!(s_identity_required || PIXEL_FACE_KEYED) ||
         (s_have_identity && !memcmp(model->view.pack.source_key,s_identity,32)));
}
static bool context_locked(unsigned epoch,const uint8_t owner[32]) {
    return epoch==s_epoch && !s_clear_pending && s_have_owner && !memcmp(owner,s_owner,32) &&
        pixel_source();
}
/* Cache mutex is held, but invalidation can revoke visibility immediately.
 * Validation and pointer replacement are one operation under s_guard. */
static bool publish_current(model_t *model,unsigned epoch,bool install) {
    portENTER_CRITICAL(&s_guard);
    bool ok=context_locked(epoch,model->owner) && matches_locked(model) && atomic_load(&s_selected);
    model_t *old=NULL;
    if(ok) {old=replace_locked(model);if(install)s_epoch++;}
    portEXIT_CRITICAL(&s_guard);
    release_model(old);return ok;
}
const muse_pixel_avatar_t *muse_pixel_avatar_acquire(void) {
    if(!atomic_load(&s_selected) || !pixel_source())return NULL;
    portENTER_CRITICAL(&s_guard);
    model_t *model=atomic_load(&s_selected) && pixel_source() && matches_locked(s_model)?s_model:NULL;
    if(model)model->refs++;
    portEXIT_CRITICAL(&s_guard);return model?&model->view:NULL;
}
/* The pack is parsed straight into its PSRAM model (about 1.1 KB: never on the console's or worker's stack).
 * *invalid: the bytes aren't a pack, as against no memory for the model. */
static model_t *new_model(uint8_t *bytes,size_t size,const uint8_t owner[32],bool *invalid) {
    *invalid=false;
    model_t *model=heap_caps_calloc(1,sizeof(*model),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!model)return NULL;
    if(!muse_pixel_pack_parse(bytes,size,&model->view.pack)) {*invalid=true;heap_caps_free(model);return NULL;}
    model->view.revision=atomic_fetch_add(&s_revision,1)+1;model->refs=1;memcpy(model->owner,owner,32);return model;
}
static void put32(uint8_t *p,uint32_t v) {for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(v>>(8*i));}
static uint32_t get32(const uint8_t *p) {return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
/* All callers hold cache_mutex: an open old inode can never outlive a newer
 * commit and subsequently republish its model. */
/* Why the shown pack isn't there, said once per reason on the console (a pixel: line), so a lost pack is never
 * silent. The owner is a digest: which of its parts differs can't be told, only that one does. */
static void say_no_pack(const char *why) {
    static const char *said;
    if(why==said)return;
    said=why;
    if(why)printf("pixel: no matching pack: %s\n",why);
}
/* *absent: no pack of this owner's to load (no file, another owner's, a
 * damaged one), as against a failure that may pass (the mount, memory). */
/* A clip playing holds PSRAM below what a pack load or upload keeps free: it
 * steps aside for one when that makes the room, never for one that can't fit
 * either way. */
static bool clip_aside(size_t need) {
#if CONFIG_MUSE_AVATAR_ANIMATIONS
    if(muse_avatar_motion_frees(need)) {
        muse_avatar_motion_yield(true);
        if(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)<need)muse_avatar_motion_drop_frame();   /* its kept frame too */
        return true;
    }
#else
    (void)need;
#endif
    return false;
}
static void clip_back(bool aside) {
#if CONFIG_MUSE_AVATAR_ANIMATIONS
    if(aside)muse_avatar_motion_yield(false);
#else
    (void)aside;
#endif
}
static model_t *cache_load_locked(const uint8_t owner[32],bool *absent) {
    *absent=false;
    if(!muse_avatar_files_mount())return NULL;
    FILE *f=fopen(PIXEL_FILE,"rb");
    if(!f) {*absent=errno==ENOENT;files_done();if(*absent)say_no_pack("none installed");return NULL;}
    /* A read error (the stream's error indicator) is tried again (with the worker's backoff), as a mount or an
     * allocation that failed is. What the file holds (another owner's, a bad header or size, shorter or longer
     * than its size, a bad checksum or structure) is an answer: no pack, until a job. */
    uint8_t header[CACHE_HEADER];
    size_t got=fread(header,1,sizeof(header),f);bool io=ferror(f);
    bool header_ok=got==sizeof(header) && !memcmp(header,"MSPCACH1",8);
    bool ok=header_ok && !memcmp(header+8,owner,32);
    size_t size=ok?get32(header+40):0;
    ok=ok && size>=64 && size<=MUSE_PIXEL_PACK_MAX;
    bool aside=ok && clip_aside(size+RESERVE);   /* this pack's own size */
    bool room=heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>=size+RESERVE;
    uint8_t *bytes=ok && room?heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT):NULL;
    bool read=false;
    if(bytes) {
        got=fread(bytes,1,size,f);
        int extra=got==size?fgetc(f):EOF;   /* a byte past the header's size: longer than its size */
        io=ferror(f);
        read=!io && got==size && extra==EOF && get32(header+44)==muse_pixel_pack_crc(bytes,size);
    }
    clip_back(aside);
    fclose(f);files_done();
    bool invalid=false;model_t *model=read?new_model(bytes,size,owner,&invalid):NULL;
    bool valid=read && !invalid;
    *absent=!io && (!ok || (bytes && !valid));
    if(*absent) {
        say_no_pack(!header_ok?"a damaged file (its header)":memcmp(header+8,owner,32)?
                    "another owner's (the owner digest differs: a re-pairing, a hand-set server, VM or token, or a "
                    "pack saved by older firmware)":"a damaged file (its size, checksum or structure)");
    }
    if(!model)heap_caps_free(bytes);
    return model;
}
/* Prepare bytes first. The final generation check is the acceptance boundary
 * of a successful atomic rename. A revocation BEFORE acceptance cancels and
 * preserves pixel.dat. A revocation AFTER acceptance is ordered after that
 * commit: it hides the model, but must not retroactively report "failed" after
 * a successful durable replacement. No post-rename failure is fabricated.
 * Clear/restore/other commits are serialized by cache_mutex. */
static bool cache_save_locked(const uint8_t *bytes,size_t size,const uint8_t owner[32],unsigned epoch) {
    if(!muse_avatar_files_mount() || !muse_avatar_files_space(size+CACHE_HEADER+64*1024)) {files_done();return false;}
    mkdir("/files/.muse-avatar-v1",0700);
    uint8_t header[CACHE_HEADER]={0};memcpy(header,"MSPCACH1",8);memcpy(header+8,owner,32);
    put32(header+40,(uint32_t)size);put32(header+44,muse_pixel_pack_crc(bytes,size));
    FILE *f=fopen(PIXEL_TMP,"wb");if(!f) {files_done();return false;}
    bool ok=fwrite(header,1,sizeof(header),f)==sizeof(header) && fwrite(bytes,1,size,f)==size && !fflush(f) && !fsync(fileno(f));
    if(fclose(f))ok=false;
    bool idle=!busy();
    portENTER_CRITICAL(&s_guard);
    bool accepted=idle && context_locked(epoch,owner) && s_have_identity && !memcmp(bytes+24,s_identity,32);
    portEXIT_CRITICAL(&s_guard);
    ok=ok && accepted && !rename(PIXEL_TMP,PIXEL_FILE);
    if(!ok)unlink(PIXEL_TMP);
    files_done();
    return ok;
}
void muse_pixel_avatar_identity(const uint8_t source[32]) {
    /* NULL means the still fallback is temporarily absent. Only explicit owner
     * invalidation/clear may erase authoritative generation knowledge. */
    if(!source)return;
    portENTER_CRITICAL(&s_guard);
    bool changed=!s_have_identity || memcmp(source,s_identity,32);
    model_t *old=NULL;
    if(changed) {
        s_identity_required=true;s_have_identity=true;memcpy(s_identity,source,32);s_epoch++;
        if(!matches_locked(s_model))old=replace_locked(NULL);
    }
    portEXIT_CRITICAL(&s_guard);release_model(old);
    if(changed) {atomic_fetch_or(&s_jobs,JOB_RELOAD);kick();}
}
void muse_pixel_avatar_identity_unavailable(void) {
    /* Validated online metadata with an uncomputable generation is different
     * from boot without metadata: do not reopen any owner-only cached pack. */
    portENTER_CRITICAL(&s_guard);
    bool changed=!s_identity_required || s_have_identity;
    s_identity_required=true;s_have_identity=false;
    model_t *old=replace_locked(NULL);if(changed)s_epoch++;
    portEXIT_CRITICAL(&s_guard);release_model(old);
    if(changed) {atomic_fetch_or(&s_jobs,JOB_RELOAD);kick();}
}
/* An export between its context check and the print that follows it (export_print): set before the check, cleared
 * after the print. A revocation, then this clear, means nothing of the revoked context prints after (seq_cst). */
static atomic_bool s_export_printing;
bool muse_pixel_avatar_export_wait(void) {
    for(unsigned i=0;i<100 && atomic_load(&s_export_printing);i++)vTaskDelay(pdMS_TO_TICKS(10));
    return !atomic_load(&s_export_printing);
}
void muse_pixel_avatar_journal_changed(void) {
    /* A journal transition revokes snapshots/uploads, but is not a committed
     * owner change. Keep the prior owner digest/identity so a rollback cannot
     * erase an authoritative online mismatch and reopen its stale cache. */
    portENTER_CRITICAL(&s_guard);
    s_have_owner=false;s_epoch++;model_t *old=replace_locked(NULL);
    portEXIT_CRITICAL(&s_guard);release_model(old);
    atomic_fetch_or(&s_jobs,JOB_RELOAD);kick();
}
void muse_pixel_avatar_invalidate(void) {
    /* Revoke now, but keep the known owner and generation: the worker forgets the
     * generation only when the owner digest it reads next differs or pairing is
     * gone, so a boundary that changed nothing (a VM switch that failed) can't
     * reopen a pack already known to be stale. */
    portENTER_CRITICAL(&s_guard);
    s_have_owner=false;s_epoch++;model_t *old=replace_locked(NULL);
    portEXIT_CRITICAL(&s_guard);release_model(old);
    atomic_fetch_or(&s_jobs,JOB_RELOAD);kick();
}
void muse_pixel_avatar_source_changed(void) {
    portENTER_CRITICAL(&s_guard);s_epoch++;model_t *old=replace_locked(NULL);portEXIT_CRITICAL(&s_guard);
    release_model(old);atomic_fetch_or(&s_jobs,JOB_RELOAD);kick();
}
void muse_pixel_avatar_clear(void) {
    portENTER_CRITICAL(&s_guard);
    s_clear_pending=true;s_have_identity=false;s_identity_required=false;s_clear_epoch=++s_epoch;model_t *old=replace_locked(NULL);
    atomic_fetch_or(&s_jobs,JOB_CLEAR|JOB_RELOAD);
    portEXIT_CRITICAL(&s_guard);release_model(old);kick();
}
static bool remove_cache_file(const char *path) {return !unlink(path) || errno==ENOENT;}
/* A single production iteration is also exercised by a fake scheduler in host
 * tests. It is not a test-only implementation or an alternate restore path. */
#if PIXEL_FACE_KEYED
/* Asks mg_face.c for the stored face's key. A record it couldn't read is asked about again after the worker's
 * backoff, never taken for no face (which would settle the pack as missing). True once answered: the key
 * published, or no stored face. */
static atomic_int_fast64_t s_key_next;   /* the next ask after a failed read (0: now) */
static atomic_uint s_key_delay_s;        /* its backoff, 1 s doubling to 30 (0: 1 s) */
static bool face_key_ask(void) {
    if(esp_timer_get_time()<atomic_load(&s_key_next))return false;
    if(mg_face_pixel_identity()!=MG_FACE_PIXEL_RETRY) {atomic_store(&s_key_delay_s,1);atomic_store(&s_key_next,0);return true;}
    unsigned delay=atomic_load(&s_key_delay_s);if(!delay)delay=1;
    atomic_store(&s_key_next,esp_timer_get_time()+(int64_t)delay*1000000);
    atomic_store(&s_key_delay_s,delay<15?delay*2:30);
    return false;
}
#endif
static void worker_step(worker_state_t *state) {
#if !CONFIG_MUSE_AVATAR_SYNC
    /* A call or a stream first: no NVS, hashing or storage work at all then (the jobs wait). */
    if(busy())return;
    /* An owner change (a token rotation) forgot the face's key: mg_face.c
     * publishes it again from the stored picture. */
    portENTER_CRITICAL(&s_guard);bool forgot=s_have_owner && !s_have_identity && !s_clear_pending;portEXIT_CRITICAL(&s_guard);
    if(forgot)(void)face_key_ask();
#endif
    /* Pixel style not shown (off, or the Built-in source) and the owner known: no
     * owner reads until a job asks for one (selecting it, an owner change, a
     * clear). An owner not known yet (a probe that failed) is probed again. */
    portENTER_CRITICAL(&s_guard);bool settled=s_have_owner && !s_clear_pending;portEXIT_CRITICAL(&s_guard);
    if(settled && !atomic_load(&s_jobs) && (!atomic_load(&s_selected) || !pixel_source()))return;
    portENTER_CRITICAL(&s_guard);
    unsigned jobs=atomic_exchange(&s_jobs,0),probe_epoch=s_epoch,clear_epoch=s_clear_epoch;
    portEXIT_CRITICAL(&s_guard);
#if !CONFIG_MUSE_AVATAR_SYNC
    if(busy()) {atomic_fetch_or(&s_jobs,jobs);return;}   /* a call or a stream: the jobs wait, no storage or NVS work */
#endif
    if(jobs)atomic_store(&s_nopack,false);   /* any job looks again */
    if(jobs&JOB_RELOAD) {state->next=0;state->delay_s=1;}
    uint8_t owner[32];owner_result_t have=owner_key_read(owner);
    if(!cache_lock()) {atomic_fetch_or(&s_jobs,jobs);atomic_store(&s_status,"Storage busy");return;}
#if !CONFIG_MUSE_AVATAR_SYNC
    /* A call that started while the mutex was awaited (up to 5 s): nothing touched, the jobs wait. */
    if(busy()) {cache_unlock();atomic_fetch_or(&s_jobs,jobs);return;}
#endif
    if(jobs&JOB_CLEAR) {
        bool cleared=muse_avatar_files_mount() && remove_cache_file(PIXEL_FILE) && remove_cache_file(PIXEL_TMP);
        files_done();
        if(!cleared) {
            atomic_fetch_or(&s_jobs,JOB_CLEAR);atomic_store(&s_status,"Storage unavailable");cache_unlock();return;
        }
        portENTER_CRITICAL(&s_guard);
        if(clear_epoch==s_clear_epoch)s_clear_pending=false;
        portEXIT_CRITICAL(&s_guard);
    }
    portENTER_CRITICAL(&s_guard);
    bool valid_probe=probe_epoch==s_epoch && !s_clear_pending;
    bool changed=false;model_t *old=NULL;
    if(valid_probe && have!=OWNER_UNAVAILABLE) {
        bool valid=have==OWNER_VALID;
        changed=valid!=s_have_owner || (valid && memcmp(owner,s_owner,32));
        if(changed) {
            if(!valid || (s_owner_known && memcmp(owner,s_owner,32))) {
                s_have_identity=false;s_identity_required=false;
            }
            s_have_owner=valid;s_owner_known=valid;
            if(valid)memcpy(s_owner,owner,32);
            s_epoch++;old=replace_locked(NULL);
        }
    }
    unsigned epoch=s_epoch;
    bool loaded=matches_locked(s_model);
    bool can_load=s_have_owner && !s_clear_pending && atomic_load(&s_selected) && pixel_source();
    if(!atomic_load(&s_selected) || !pixel_source()) {
        if(!old)old=replace_locked(NULL);
        loaded=false;
    }
    portEXIT_CRITICAL(&s_guard);release_model(old);
    if(!valid_probe || have==OWNER_UNAVAILABLE) {
        atomic_store(&s_status,valid_probe?"Memory pressure":"Owner changed");cache_unlock();return;
    }
#if PIXEL_FACE_KEYED
    /* The face's key isn't known here (this probe changed the owner, or a token rotation forgot it): mg_face.c
     * publishes it from the stored picture before any load, so the load can match it; none published means no
     * stored face, and the pack stays hidden. */
    portENTER_CRITICAL(&s_guard);bool unkeyed=s_have_owner && !s_have_identity && !s_clear_pending;portEXIT_CRITICAL(&s_guard);
    if(unkeyed) {
        if(!face_key_ask()) {
            /* The stored face couldn't be read: not "no face". Asked again after the backoff; nothing settles. */
            atomic_store(&s_status,"Reading the face");cache_unlock();return;
        }
        /* The reload a published key asks for is this step's load, below (any job after this keeps its bit). */
        atomic_fetch_and(&s_jobs,~(unsigned)JOB_RELOAD);state->next=0;
        portENTER_CRITICAL(&s_guard);
        epoch=s_epoch;loaded=matches_locked(s_model) && atomic_load(&s_selected) && pixel_source();
        portEXIT_CRITICAL(&s_guard);
    }
#endif
    if(changed) {state->next=0;state->delay_s=1;}
    if(can_load && !loaded && !busy() && esp_timer_get_time()>=state->next) {
        bool absent;model_t *model=cache_load_locked(owner,&absent);
        if(!model && absent)atomic_store(&s_nopack,true);   /* the parking worker stops looking until a job */
        if(model) {
            if(publish_current(model,epoch,false)) {atomic_fetch_add(&s_cache_loads,1);loaded=true;say_no_pack(NULL);}
            else {
                /* A valid pack of this owner's for another picture (an older face), or for none now (the
                 * face erased): settled, no pack for this one, while the owner and the generation are still
                 * the ones it was read for. */
                portENTER_CRITICAL(&s_guard);
                bool other=epoch==s_epoch && !s_clear_pending && s_have_owner && !memcmp(model->owner,s_owner,32) &&
                    (s_identity_required || PIXEL_FACE_KEYED) &&
                    (!s_have_identity || memcmp(model->view.pack.source_key,s_identity,32));
                portEXIT_CRITICAL(&s_guard);
                if(other) {
                    atomic_store(&s_nopack,true);
                    /* Said only against a face's known key: with none (no stored face) there is nothing to match. */
                    portENTER_CRITICAL(&s_guard);bool keyed=s_have_identity;portEXIT_CRITICAL(&s_guard);
                    if(keyed)say_no_pack("one for another picture (its source key isn't the face's)");
                }
                release_model(model);
            }
        }
        state->next=esp_timer_get_time()+(int64_t)state->delay_s*1000000;
        if(state->delay_s<30)state->delay_s=state->delay_s<15?state->delay_s*2:30;
    }
    atomic_store(&s_status,have==OWNER_INVALID?"Waiting for pairing":loaded?"Ready":"No matching pixel pack");
    cache_unlock();
}
static bool current_upload(void) {
    portENTER_CRITICAL(&s_guard);
    bool ok=context_locked(s_upload_epoch,s_upload_owner) && s_have_identity && !memcmp(s_identity,s_upload_identity,32);
    portEXIT_CRITICAL(&s_guard);return ok;
}
static void expire_upload(void) {
    if(!atomic_flag_test_and_set(&s_upload_guard)) {
        if(s_upload && (esp_timer_get_time()>s_upload_deadline || !current_upload()))upload_release();
        upload_unlock();
    }
}
static atomic_uint s_steps;
static bool worker_wanted(void);
#if PIXEL_WORKER_PARKS
static atomic_bool s_wanted;
static StackType_t *s_w_stack PIXEL_PSRAM;   /* PSRAM, made once and kept */
static StaticTask_t *s_w_tcb PIXEL_PSRAM;    /* internal, per run */
static TaskHandle_t s_w_task PIXEL_PSRAM;    /* the run's task until reap() deletes it */
static atomic_bool s_w_done;                 /* the run suspended itself */
static atomic_flag s_kick_guard=ATOMIC_FLAG_INIT;
/* Nothing left for the worker: no job, no command, no open upload, and the
 * pack (if shown) loaded. */
static bool worker_idle(void) {
    atomic_store(&s_wanted,false);
    return !worker_wanted();
}
#endif
static void worker(void *arg) {
    (void)arg;worker_state_t state={1,0};
    for(;;) {
        worker_step(&state);
        atomic_fetch_add(&s_steps,1);
        expire_upload();
#if PIXEL_WORKER_PARKS
        /* A call or a video stream parks it too (its work waits: no kick starts it then). */
        if(busy() || worker_idle()) {
            atomic_store(&s_running,false);
            /* Work that came in meanwhile (an upload opened) keeps it: no kick can start another
             * worker while this one hasn't suspended (reap waits for that). */
            bool expected=false;
            if(busy() || !(worker_wanted() && atomic_compare_exchange_strong(&s_running,&expected,true))) {
                atomic_store(&s_w_done,true);
                for(;;)vTaskSuspend(NULL);   /* deleted by the next kick (reap): never deletes itself */
            }
        }
#endif
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#if CONFIG_MUSE_AVATAR_SYNC
static bool worker_wanted(void) {return true;}
static void demand(void) {}
#elif PIXEL_WORKER_PARKS
/* Work for the worker: a job, a pixel command, an open upload (its expiry),
 * or the shown pack not loaded yet (and not known to be missing). */
static bool worker_wanted(void) {
    if(atomic_load(&s_jobs) || atomic_load(&s_wanted) || atomic_load(&s_uploading))return true;
    if(!atomic_load(&s_selected) || atomic_load(&s_nopack))return false;
    portENTER_CRITICAL(&s_guard);bool loaded=s_have_owner && !s_clear_pending && matches_locked(s_model);portEXIT_CRITICAL(&s_guard);
    return !loaded;
}
static void demand(void) {
    atomic_store(&s_wanted,true);
    if(atomic_load(&s_running))return;
    unsigned steps=atomic_load(&s_steps);kick();
    for(unsigned i=0;i<60 && atomic_load(&s_running) && atomic_load(&s_steps)==steps;i++)vTaskDelay(pdMS_TO_TICKS(50));
}
/* The last run's task, once it suspended itself: deleted (not running, so at
 * once) and its control block freed. True when none is left. */
static bool reap(void) {
    if(!s_w_task)return true;
    if(!atomic_load(&s_w_done) || eTaskGetState(s_w_task)!=eSuspended)return false;
    vTaskDelete(s_w_task);heap_caps_free(s_w_tcb);
    s_w_task=NULL;s_w_tcb=NULL;atomic_store(&s_w_done,false);
    return true;
}
static bool worker_start(void) {
    if(!s_w_stack)s_w_stack=heap_caps_malloc(WORKER_STACK,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    s_w_tcb=heap_caps_malloc(sizeof(StaticTask_t),MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    s_w_task=s_w_stack && s_w_tcb?xTaskCreateStatic(worker,"pixel_avatar",WORKER_STACK,NULL,2,s_w_stack,s_w_tcb):NULL;
    if(!s_w_task) {heap_caps_free(s_w_tcb);s_w_tcb=NULL;}
    return s_w_task!=NULL;
}
#else
/* Without avatar sync the worker (its control block internal) starts only
 * once there's work: the pack shown, a clear, or a pixel console command. */
static atomic_bool s_wanted;
static bool worker_wanted(void) {
    return atomic_load(&s_selected) || atomic_load(&s_wanted) || (atomic_load(&s_jobs)&JOB_CLEAR);
}
/* A pixel command: the worker started, and its first pass (the owner, the
 * face's key) waited for, up to 3 s. */
static void demand(void) {
    bool started=atomic_load(&s_running);
    atomic_store(&s_wanted,true);
    if(started)return;
    unsigned steps=atomic_load(&s_steps);kick();
    for(unsigned i=0;i<60 && atomic_load(&s_running) && atomic_load(&s_steps)==steps;i++)vTaskDelay(pdMS_TO_TICKS(50));
}
#endif
static void kick(void) {
#if PIXEL_WORKER_PARKS
    if(atomic_flag_test_and_set(&s_kick_guard))return;   /* another kick is at it */
    bool gone=reap();   /* every kick (each UI frame's poll) frees a finished run */
    if(gone && atomic_load(&s_ready) && worker_wanted() && !busy() && esp_timer_get_time()>=atomic_load(&s_start_after)) {
#else
    if(!atomic_load(&s_ready) || !worker_wanted() || esp_timer_get_time()<atomic_load(&s_start_after))return;
    {
#endif
        bool expected=false;
        if(atomic_compare_exchange_strong(&s_running,&expected,true)) {
#if PIXEL_WORKER_PARKS
            bool started=worker_start();
#else
            bool started=xTaskCreateWithCaps(worker,"pixel_avatar",WORKER_STACK,NULL,2,NULL,WORKER_CAPS)==pdPASS;
#endif
            if(!started) {
                unsigned delay=atomic_load(&s_start_delay);
                atomic_store(&s_start_after,esp_timer_get_time()+(int64_t)delay*1000000);
                atomic_store(&s_start_delay,delay<15?delay*2:30);
                atomic_store(&s_running,false);atomic_store(&s_status,"No memory");
            } else {atomic_store(&s_start_delay,1);atomic_store(&s_start_after,0);}
        }
    }
#if PIXEL_WORKER_PARKS
    atomic_flag_clear(&s_kick_guard);
#endif
}
bool muse_pixel_avatar_poll(void) {
#if PIXEL_WORKER_PARKS
    /* An upload's 30 s deadline served here too (no NVS or file work, only the PSRAM buffer freed): the
     * worker parks for a call or a stream and a kick won't start it then. */
    if(atomic_load(&s_uploading))expire_upload();
#endif
    kick();return atomic_load(&s_ready) && !atomic_load(&s_running) && worker_wanted();
}
void muse_pixel_avatar_start(void) {
    char selected[8]={0};config_get_str("pixel_style",selected,sizeof(selected));
    atomic_store(&s_selected,!strcmp(selected,"1"));atomic_store(&s_ready,true);kick();
}
static bool parse_hex(const char *text,uint8_t out[32]) {
    if(strlen(text)!=64)return false;
    for(unsigned i=0;i<32;i++) {
        unsigned v=0;
        for(unsigned j=0;j<2;j++) {
            char c=text[2*i+j];unsigned n=c>='0'&&c<='9'?(unsigned)(c-'0'):c>='a'&&c<='f'?(unsigned)(c-'a'+10):c>='A'&&c<='F'?(unsigned)(c-'A'+10):16;
            if(n>15)return false;
            v=v*16+n;
        }
        out[i]=(uint8_t)v;
    }
    return true;
}
static void status(void) {
    portENTER_CRITICAL(&s_guard);model_t *m=s_model;bool matching=matches_locked(m);
    unsigned width=m?m->view.pack.width:0,height=m?m->view.pack.height:0,colors=m?m->view.pack.colors:0;
    unsigned bytes=m?(unsigned)m->view.pack.size:0,revision=m?m->view.revision:0;portEXIT_CRITICAL(&s_guard);
    upload_lock();unsigned uploading=(unsigned)s_upload_size;upload_unlock();
    printf("@pixel {\"enabled\":%s,\"matching\":%s,\"status\":\"%s\",\"width\":%u,\"height\":%u,\"colors\":%u,\"bytes\":%u,\"revision\":%u,\"cache_loads\":%u,\"installs\":%u,\"upload_bytes\":%u}\n",
        atomic_load(&s_selected)?"true":"false",matching?"true":"false",atomic_load(&s_status),width,height,colors,bytes,revision,atomic_load(&s_cache_loads),atomic_load(&s_installs),uploading);
}
static bool begin(size_t size,const uint8_t source[32]) {
    bool aside=size<=MUSE_PIXEL_PACK_MAX && clip_aside(size+RESERVE+1);
    upload_lock();upload_release();
    portENTER_CRITICAL(&s_guard);
    bool ok=!s_clear_pending && s_have_owner && s_have_identity && pixel_source() && !memcmp(source,s_identity,32);
    if(ok) {s_upload_epoch=s_epoch;memcpy(s_upload_owner,s_owner,32);memcpy(s_upload_identity,s_identity,32);}
    portEXIT_CRITICAL(&s_guard);
#if PIXEL_WORKER_PARKS
    /* The volume's room, under the cache mutex as every use of it (each one unmounts it after). */
    ok=ok && size>=64 && size<=MUSE_PIXEL_PACK_MAX && !busy() && heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>size+RESERVE;
    if(ok) {
        ok=cache_lock();
        if(ok) {ok=muse_avatar_files_mount() && muse_avatar_files_space(size+CACHE_HEADER+64*1024);files_done();cache_unlock();}
    }
#else
    ok=ok && size>=64 && size<=MUSE_PIXEL_PACK_MAX && !busy() && muse_avatar_files_mount() &&
        muse_avatar_files_space(size+CACHE_HEADER+64*1024) && heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>size+RESERVE;
#endif
    if(ok)s_upload=heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    ok=ok && s_upload;
    if(ok) {s_upload_size=size;s_upload_deadline=esp_timer_get_time()+30000000;atomic_store(&s_uploading,true);}
    upload_unlock();
    clip_back(aside);
#if PIXEL_WORKER_PARKS
    /* The worker may have parked since this command's demand(): started again for the upload's
     * expiry (a run still suspending is reaped by a kick a moment later). */
    for(unsigned i=0;ok && i<20 && !atomic_load(&s_running);i++) {kick();if(!atomic_load(&s_running))vTaskDelay(pdMS_TO_TICKS(10));}
#endif
    return ok;
}
static bool commit(void) {
    upload_lock();
    if(s_upload && esp_timer_get_time()>s_upload_deadline)upload_release();   /* expired: whatever polled or not */
    bool ok=s_upload && s_upload_offset==s_upload_size && current_upload() && !busy();
    bool invalid=false;model_t *model=ok?new_model(s_upload,s_upload_size,s_upload_owner,&invalid):NULL;
    ok=model && !memcmp(model->view.pack.source_key,s_upload_identity,32) && cache_lock();
    if(ok) {
        ok=cache_save_locked(s_upload,s_upload_size,s_upload_owner,s_upload_epoch);
        if(ok) {
            /* Accepted durable replacement owns the upload bytes. Late owner
             * revocation can prevent publication, never fabricate disk failure. */
            s_upload=NULL;s_upload_size=s_upload_offset=0;atomic_store(&s_uploading,false);
            if(!publish_current(model,s_upload_epoch,true))release_model(model);
            atomic_fetch_add(&s_installs,1);atomic_store(&s_status,"Installed");
        }
        cache_unlock();
    }
    if(!ok) {
        if(model) {model->view.pack.data=NULL;heap_caps_free(model);}
        upload_release();
    }
    upload_unlock();return ok;
}
static bool export_current(unsigned epoch,const uint8_t key[32]) {
    portENTER_CRITICAL(&s_guard);
    bool ok=epoch==s_epoch && !s_clear_pending && s_have_owner && s_have_identity && !memcmp(key,s_identity,32) &&
        pixel_source();
    portEXIT_CRITICAL(&s_guard);return ok;
}
/* Prints one line of the export only while its context holds, the check and the print as one step for
 * muse_pixel_avatar_export_wait (a Forget's answer waits for it). */
static bool export_print(unsigned epoch,const uint8_t identity[32],const char *fmt,...) {
    atomic_store(&s_export_printing,true);
    bool ok=export_current(epoch,identity);
    if(ok) {char line[256];va_list ap;va_start(ap,fmt);vsnprintf(line,sizeof(line),fmt,ap);va_end(ap);printf("%s",line);}
    atomic_store(&s_export_printing,false);
    return ok;
}
static void export_image(void *arg) {
    (void)arg;
    portENTER_CRITICAL(&s_guard);unsigned epoch=s_epoch;portEXIT_CRITICAL(&s_guard);
    uint8_t identity[32];int width=0,height=0;
#if CONFIG_MUSE_AVATAR_SYNC
    const muse_avatar_image_t *image=muse_avatar_acquire();
    const uint16_t *pixels=image && muse_avatar_copy_image_key(image,identity)?image->data.pixels:NULL;
    if(pixels) {width=image->data.width;height=image->data.height;}
#else
    uint16_t *pixels=mg_face_pixel_picture(&width,&height,identity);
#endif
    bool ok=pixels && export_current(epoch,identity) &&
        width>=1 && height>=1 && width<=MUSE_AVATAR_MAX_EDGE && height<=MUSE_AVATAR_MAX_EDGE;
    if(!ok)printf("@pixel_export_error unavailable\n");
    else {
        size_t rgb_size=(size_t)width*height*2;
        const uint8_t *bytes=(const uint8_t *)pixels,*available_alpha=NULL;
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        available_alpha=muse_avatar_image_alpha(image);
#endif
        const uint8_t *alpha=(uintptr_t)arg?available_alpha:NULL;
        size_t alpha_size=alpha?rgb_size/2:0,size=rgb_size+alpha_size;
        uint32_t crc=muse_pixel_pack_crc(bytes,rgb_size);
        if(alpha)crc=muse_pixel_crc_append(crc,alpha,alpha_size);
        char key[65];for(unsigned i=0;i<32;i++)snprintf(key+2*i,3,"%02x",identity[i]);
        ok=export_print(epoch,identity,"@pixel_image {\"width\":%d,\"height\":%d,\"bytes\":%u,\"alpha_bytes\":%u,\"alpha_available\":%s,\"crc\":%u,\"source_key\":\"%s\"}\n",width,height,(unsigned)size,(unsigned)alpha_size,available_alpha?"true":"false",(unsigned)crc,key);
        for(size_t off=0;ok && off<size;off+=144) {
            size_t n=size-off;if(n>144)n=144;uint8_t chunk[144];size_t copied=0;
            if(off<rgb_size) {copied=rgb_size-off;if(copied>n)copied=n;memcpy(chunk,bytes+off,copied);}
            if(copied<n)memcpy(chunk+copied,alpha+(off+copied-rgb_size),n-copied);
            unsigned char text[193];size_t length=0;
            if(mbedtls_base64_encode(text,sizeof(text),&length,chunk,n)) {ok=false;break;}
            if(!export_print(epoch,identity,"@pixel_bytes %.*s\n",(int)length,text)) {ok=false;break;}
        }
        if(!ok || !export_print(epoch,identity,"@pixel_end\n"))printf("@pixel_export_error context_changed\n");
    }
#if CONFIG_MUSE_AVATAR_SYNC
    muse_avatar_release(image);
#else
    free(pixels);
#endif
    fflush(stdout);atomic_store(&s_exporting,false);vTaskDelete(NULL);
}
#if CONFIG_LV_USE_SNAPSHOT
bool muse_pixel_avatar_test_boot_offline(void) {
    char off[2]={0};
    return config_get_str("pix_test_off",off,sizeof(off)) && off[0]=='1';
}
#endif
bool muse_pixel_avatar_console(const char *line) {
#if !CONFIG_MUSE_AVATAR_SYNC
    /* tools/muse/pixel_avatar.py asks this first: the avatar face's picture, opaque. */
    if(!strcmp(line,"avatar")) {printf("@avatar {\"source\":\"face\",\"alpha\":false,\"alpha_export\":true}\n");return true;}
#endif
    if(strncmp(line,"pixel",5))return false;
    demand();
    if(!strcmp(line,"pixel")) {status();return true;}
#if CONFIG_LV_USE_SNAPSHOT
    if(!strcmp(line,"pixel.test_wifi=0") || !strcmp(line,"pixel.test_wifi=1")) {
        bool on=line[16]=='1';char saved[2]={0};const char *value=on?"0":"1";
        bool ok=config_set_str("pix_test_off",value) &&
            config_get_str("pix_test_off",saved,sizeof(saved)) && !strcmp(saved,value);
        if(ok)muse_settings_set_wifi_on(on);
        printf("@pixel_test_wifi %s\n",ok?"ok":"error");return true;
    }
#endif
    if(!strcmp(line,"pixel.on") || !strcmp(line,"pixel.off")) {
        const char *value=!strcmp(line,"pixel.on")?"1":"0";char saved[8]={0};
        bool ok=config_set_str("pixel_style",value) && config_get_str("pixel_style",saved,sizeof(saved)) && !strcmp(saved,value);
        if(ok) {
            bool selected=value[0]=='1';
            bool changed=atomic_exchange(&s_selected,selected)!=selected;
            if(changed)muse_pixel_avatar_source_changed();else kick();
            muse_state_set_asleep(false);muse_state_poke();
        }
        printf("@pixel_setting %s\n",ok?"ok":"error");return true;
    }
    if(!strcmp(line,"pixel.abort")) {upload_lock();upload_release();upload_unlock();printf("@pixel_install ok\n");return true;}
    if(!strcmp(line,"pixel.commit")) {printf("@pixel_install %s\n",commit()?"ok":"error");return true;}
    if(!strncmp(line,"pixel.begin=",12)) {
        char *end;unsigned long size=strtoul(line+12,&end,10);uint8_t source[32];
        bool ok=end!=line+12 && *end==',' && size<=MUSE_PIXEL_PACK_MAX && parse_hex(end+1,source) && begin((size_t)size,source);
        printf("@pixel_install %s\n",ok?"ok":"error");return true;
    }
    if(!strncmp(line,"pixel.chunk=",12)) {
        char *end;unsigned long offset=strtoul(line+12,&end,10);uint8_t bytes[600];size_t size=0;
        bool ok=end!=line+12 && *end==':' && offset<=MUSE_PIXEL_PACK_MAX && strlen(end+1)<=800 &&
            !mbedtls_base64_decode(bytes,sizeof(bytes),&size,(const uint8_t *)end+1,strlen(end+1));
        upload_lock();
        /* Its 30 s deadline checked here as well as by the worker and the polls (a call parks the worker, direct video
         * pauses LVGL): an expired upload takes no chunk, it's released. */
        if(s_upload && esp_timer_get_time()>s_upload_deadline)upload_release();
        ok=ok && s_upload && offset==s_upload_offset && size && size<=s_upload_size-s_upload_offset && current_upload();
        if(ok) {memcpy(s_upload+offset,bytes,size);s_upload_offset+=size;s_upload_deadline=esp_timer_get_time()+30000000;}
        upload_unlock();printf("@pixel_install %s\n",ok?"ok":"error");return true;
    }
    if(!strcmp(line,"pixel.assets")) {
        portENTER_CRITICAL(&s_guard);bool have=s_have_owner && s_have_identity && !s_clear_pending;uint8_t key[32];if(have)memcpy(key,s_identity,32);portEXIT_CRITICAL(&s_guard);
        if(have && pixel_source()) {char hex[65];for(unsigned i=0;i<32;i++)snprintf(hex+2*i,3,"%02x",key[i]);printf("@pixel_assets {\"source_key\":\"%s\"}\n",hex);}
        else printf("@pixel_export_error identity_unavailable\n");
        return true;
    }
    if(!strcmp(line,"pixel.image") || !strcmp(line,"pixel.image_alpha")) {
        bool with_alpha=!strcmp(line,"pixel.image_alpha");
        bool expected=false;
        if(!atomic_compare_exchange_strong(&s_exporting,&expected,true)) {printf("@pixel_export_error busy\n");return true;}
        muse_state_set_asleep(false);muse_state_poke();
        /* A plain task (internal stack) that deletes itself: a WithCaps one would need ESP-IDF's
         * cleanup task, which aborts when internal RAM is short. A second pixel.image is refused above. */
        if(xTaskCreatePinnedToCore(export_image,"pixel_export",4096,(void *)(uintptr_t)with_alpha,2,NULL,tskNO_AFFINITY)!=pdPASS) {
            atomic_store(&s_exporting,false);printf("@pixel_export_error memory\n");
        }
        return true;
    }
    return false;
}
#endif
