# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Production backend races with real pthread locks and private synthetic FS.

The digest is deliberately fake: these are lifecycle/transaction tests, not
SHA-256 evidence. No device, credentials, network, or private assets are used.
"""
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402
from test_pixel_art import pack_bytes
from pixel_test_sanitizers import ASAN_OPTIONS
from test_muse_ptt_ui import LINK_GC
from avatar_pixel import compile_actions  # noqa: E402
from avatar_pixel.tests.fixtures import encode  # noqa: E402
from PIL import Image  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
FAKES = r'''
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <pthread.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
#define pdPASS 1
#define pdTRUE 1
#define pdMS_TO_TICKS(n) (n)
#define portMUX_INITIALIZER_UNLOCKED PTHREAD_MUTEX_INITIALIZER
#define portENTER_CRITICAL(p) test_enter_guard(p)
#define portEXIT_CRITICAL(p) test_exit_guard(p)
typedef pthread_mutex_t portMUX_TYPE;
typedef struct test_semaphore *SemaphoreHandle_t;
typedef void *TaskHandle_t;
typedef enum {MUSE_MODE_BOOT,MUSE_MODE_IDLE,MUSE_MODE_LISTENING,MUSE_MODE_THINKING,MUSE_MODE_SPEAKING,MUSE_MODE_ERROR,MUSE_MODE_OFF} muse_mode_t;
void test_enter_guard(portMUX_TYPE *p);
void test_exit_guard(portMUX_TYPE *p);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateMutexWithCaps(unsigned caps);
void vSemaphoreDeleteWithCaps(SemaphoreHandle_t p);
typedef uint8_t StackType_t;
typedef struct {uint8_t opaque[360];} StaticTask_t;
typedef enum {eRunning,eReady,eBlocked,eSuspended,eDeleted} eTaskState;
TaskHandle_t xTaskCreateStatic(void (*fn)(void *),const char *name,unsigned depth,void *arg,unsigned priority,StackType_t *stack,StaticTask_t *tcb);
void vTaskSuspend(TaskHandle_t task);
eTaskState eTaskGetState(TaskHandle_t task);
void muse_avatar_files_unmount(void);
void vSemaphoreDelete(SemaphoreHandle_t p);
int xSemaphoreTake(SemaphoreHandle_t p,unsigned timeout);
void xSemaphoreGive(SemaphoreHandle_t p);
void *heap_caps_malloc(size_t n,unsigned caps);
void *heap_caps_calloc(size_t count,size_t n,unsigned caps);
void heap_caps_free(void *p);
size_t heap_caps_get_free_size(unsigned caps);
int64_t esp_timer_get_time(void);
void vTaskDelay(unsigned ticks);
void vTaskDeleteWithCaps(TaskHandle_t task);
void vTaskDelete(TaskHandle_t task);
#define tskNO_AFFINITY 0x7fffffff
int xTaskCreatePinnedToCore(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,TaskHandle_t *task,int core);
int xTaskCreateWithCaps(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,TaskHandle_t *task,unsigned caps);
bool config_is_provisioned(void);
bool config_setup_complete(void);
bool config_setup_complete_or_unreadable(void);
typedef enum {CONFIG_KEY_LOOKUP_ERROR=-1,CONFIG_KEY_NOT_FOUND=0,CONFIG_KEY_FOUND=1} config_key_lookup_t;
config_key_lookup_t config_key_lookup(const char *key);
bool config_get_str(const char *key,char *out,size_t cap);
bool config_set_str(const char *key,const char *value);
void muse_settings_server_host(char *out);
void muse_settings_vm_id(char *out);
void muse_settings_device_token(char *out);
void muse_settings_set_wifi_on(bool on);
muse_mode_t muse_state_mode(float *t);
bool muse_voice_in_call(void);
bool muse_avatar_motion_frees(size_t need);
bool muse_avatar_motion_yield(bool yield);
bool muse_avatar_motion_drop_frame(void);
void muse_state_set_asleep(bool on);
void muse_state_poke(void);
#define MBEDTLS_MD_SHA256 1
typedef struct {uint32_t hash;} mbedtls_md_context_t;
void mbedtls_md_init(mbedtls_md_context_t *md);
void mbedtls_md_free(mbedtls_md_context_t *md);
const void *mbedtls_md_info_from_type(int type);
int mbedtls_md_setup(mbedtls_md_context_t *md,const void *info,int hmac);
int mbedtls_md_starts(mbedtls_md_context_t *md);
int mbedtls_md_update(mbedtls_md_context_t *md,const uint8_t *data,size_t size);
int mbedtls_md_finish(mbedtls_md_context_t *md,uint8_t out[32]);
int mbedtls_base64_encode(unsigned char *out,size_t cap,size_t *n,const uint8_t *input,size_t size);
int mbedtls_base64_decode(uint8_t *out,size_t cap,size_t *n,const uint8_t *input,size_t size);
static inline void mbedtls_platform_zeroize(void *p,size_t n) {volatile unsigned char *q=(volatile unsigned char *)p;while(n--)*q++=0;}
size_t test_fread(void *p,size_t size,size_t n,FILE *f);
int test_ferror(FILE *f);
int test_fsync(int fd);
int test_rename(const char *a,const char *b);
int test_unlink(const char *p);
int test_printf(const char *format,...);
'''
def function(text, signature):
    """One function's source (its signature to its closing brace)."""
    start = text.index(signature)
    depth = 0
    for i in range(text.index('{', start), len(text)):
        depth += {'{': 1, '}': -1}.get(text[i], 0)
        if depth == 0:
            return text[start:i + 1]
    raise AssertionError(signature)


HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define fread test_fread
#define ferror test_ferror
#define fsync test_fsync
#define rename test_rename
#define unlink test_unlink
#define printf test_printf
#include "backend.c"
#undef fread
#undef fsync
#undef rename
#undef unlink
#undef printf

enum {H_NONE,H_OWNER,H_READ,H_FSYNC,H_RENAME,H_KEY,H_CHUNK,H_UNLINK};
static pthread_mutex_t hook_mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hook_cond=PTHREAD_COND_INITIALIZER;
static int armed_hook,hit_hook;
static bool release_hook;
static atomic_int lock_attempts,allocations,fail_malloc,fail_owner,fail_model,fail_fsync,fail_rename,fail_mount,fail_start,fail_mutex,fail_read;
static atomic_int no_pack_lines;static char last_no_pack[512];   /* the console's "pixel: no matching pack" lines */
static atomic_int start_attempts,image_refs,export_headers,export_ends,export_chunks,wifi_sets,config_writes;
#ifndef CONFIG_MUSE_WASM_APPS
#define CONFIG_MUSE_WASM_APPS 0
#endif
static atomic_int task_state=eDeleted,tasks_made,tasks_deleted,internal_blocks,unmounts;
static int fake_task;
static atomic_bool paired=true,setup=true,personal=true,style=true,wifi_on=true;
static atomic_int_fast64_t clock_us;
static _Thread_local unsigned guard_depth;
static _Thread_local bool one_worker;
static void (*queued_worker)(void *);
static uint8_t *asset_a,*asset_b;
static size_t asset_size;
static char last_control[512],last_header[512];
static uint16_t image_pixels[32*32];
static muse_avatar_image_t image_a={.data={image_pixels,32,32},.revision=1};
static muse_avatar_image_t image_b={.data={image_pixels,32,32},.revision=2};
static _Atomic(const muse_avatar_image_t *) canonical;
static uint8_t key_a[32],key_b[32];
static bool take_failure(atomic_int *value) {int n=atomic_load(value);while(n>0){if(atomic_compare_exchange_weak(value,&n,n-1))return true;}return false;}
static struct timespec deadline(void) {struct timespec t;assert(!clock_gettime(CLOCK_REALTIME,&t));t.tv_sec+=5;return t;}
static void checkpoint(int which) {
    assert(!guard_depth);
    pthread_mutex_lock(&hook_mutex);
    if(armed_hook==which) {
        armed_hook=H_NONE;hit_hook=which;pthread_cond_broadcast(&hook_cond);
        struct timespec until=deadline();
        while(!release_hook)assert(!pthread_cond_timedwait(&hook_cond,&hook_mutex,&until));
    }
    pthread_mutex_unlock(&hook_mutex);
}
static void arm(int which) {pthread_mutex_lock(&hook_mutex);armed_hook=which;hit_hook=0;release_hook=false;pthread_mutex_unlock(&hook_mutex);}
static void wait_hit(int which) {pthread_mutex_lock(&hook_mutex);struct timespec until=deadline();while(hit_hook!=which)assert(!pthread_cond_timedwait(&hook_cond,&hook_mutex,&until));pthread_mutex_unlock(&hook_mutex);}
static void unblock(void) {pthread_mutex_lock(&hook_mutex);release_hook=true;pthread_cond_broadcast(&hook_cond);pthread_mutex_unlock(&hook_mutex);}
static void wait_locks(int count) {pthread_mutex_lock(&hook_mutex);struct timespec until=deadline();while(atomic_load(&lock_attempts)<count)assert(!pthread_cond_timedwait(&hook_cond,&hook_mutex,&until));pthread_mutex_unlock(&hook_mutex);}
void test_enter_guard(portMUX_TYPE *p) {assert(!guard_depth);assert(!pthread_mutex_lock(p));guard_depth++;}
void test_exit_guard(portMUX_TYPE *p) {assert(guard_depth==1);guard_depth--;assert(!pthread_mutex_unlock(p));}
struct test_semaphore {pthread_mutex_t lock;};
SemaphoreHandle_t xSemaphoreCreateMutex(void) {assert(!guard_depth);if(take_failure(&fail_mutex))return NULL;SemaphoreHandle_t p=calloc(1,sizeof(*p));assert(p && !pthread_mutex_init(&p->lock,NULL));return p;}
void vSemaphoreDelete(SemaphoreHandle_t p) {assert(!guard_depth && !pthread_mutex_destroy(&p->lock));free(p);}
int xSemaphoreTake(SemaphoreHandle_t p,unsigned timeout) {
    (void)timeout;assert(!guard_depth);
    pthread_mutex_lock(&hook_mutex);atomic_fetch_add(&lock_attempts,1);pthread_cond_broadcast(&hook_cond);pthread_mutex_unlock(&hook_mutex);
    assert(!pthread_mutex_lock(&p->lock));return pdTRUE;
}
void xSemaphoreGive(SemaphoreHandle_t p) {assert(!guard_depth && !pthread_mutex_unlock(&p->lock));}
void *heap_caps_malloc(size_t n,unsigned caps) {
    assert(!guard_depth && (caps&MALLOC_CAP_8BIT));if(take_failure(&fail_malloc))return NULL;void *p=malloc(n);
    if(p) {atomic_fetch_add(&allocations,1);if(caps&MALLOC_CAP_INTERNAL)atomic_fetch_add(&internal_blocks,1);}
    return p;
}
void *heap_caps_calloc(size_t count,size_t n,unsigned caps) {
    assert(!guard_depth && (caps&MALLOC_CAP_8BIT));
    if((n==4096 && take_failure(&fail_owner)) || (n==sizeof(model_t) && take_failure(&fail_model)))return NULL;
    void *p=calloc(count,n);if(p)atomic_fetch_add(&allocations,1);return p;
}
void heap_caps_free(void *p) {
    assert(!guard_depth);if(!p)return;atomic_fetch_sub(&allocations,1);
#if PIXEL_WORKER_PARKS
    if(p==(void *)s_w_tcb)atomic_fetch_sub(&internal_blocks,1);   /* the only internal block this build makes */
#endif
    free(p);
}
size_t heap_caps_get_free_size(unsigned caps) {(void)caps;return 16*1024*1024;}
/* A clip playing (muse_avatar_motion): whether stepping aside makes the room asked for, and its steps. */
static atomic_bool motion_frees;static atomic_int motion_asides,motion_held;static atomic_size_t motion_need;
bool muse_avatar_motion_frees(size_t need) {assert(need>1024*1024);atomic_store(&motion_need,need);return atomic_load(&motion_frees);}
bool muse_avatar_motion_yield(bool yield) {
    if(yield) {atomic_fetch_add(&motion_asides,1);atomic_fetch_add(&motion_held,1);} else assert(atomic_fetch_sub(&motion_held,1)>0);
    return true;
}
bool muse_avatar_motion_drop_frame(void) {assert(atomic_load(&motion_held)>0);return false;}
int64_t esp_timer_get_time(void) {return atomic_load(&clock_us);}
/* Held delays: a delay on a thread that set held_delays_here waits, while hold_delays() is on, until
 * release_delays(); held_delays counts them. A wait that polls with delays (a Forget's for an export) then lasts as
 * long as the case says, whatever real time the other threads take. */
static _Thread_local bool held_delays_here;
static atomic_bool delays_held;static int held_delays;static bool delays_released;
static void hold_delays(void) {pthread_mutex_lock(&hook_mutex);held_delays=0;delays_released=false;atomic_store(&delays_held,true);pthread_mutex_unlock(&hook_mutex);}
static void wait_held_delays(int count) {pthread_mutex_lock(&hook_mutex);struct timespec until=deadline();while(held_delays<count)assert(!pthread_cond_timedwait(&hook_cond,&hook_mutex,&until));pthread_mutex_unlock(&hook_mutex);}
static void release_delays(void) {pthread_mutex_lock(&hook_mutex);delays_released=true;atomic_store(&delays_held,false);pthread_cond_broadcast(&hook_cond);pthread_mutex_unlock(&hook_mutex);}
void vTaskDelay(unsigned n) {
    assert(!guard_depth);atomic_fetch_add(&clock_us,(int64_t)n*1000);if(one_worker && n>=1000)pthread_exit(NULL);
    if(held_delays_here && atomic_load(&delays_held)) {
        pthread_mutex_lock(&hook_mutex);held_delays++;pthread_cond_broadcast(&hook_cond);struct timespec until=deadline();
        while(!delays_released)assert(!pthread_cond_timedwait(&hook_cond,&hook_mutex,&until));
        pthread_mutex_unlock(&hook_mutex);
    }
    sched_yield();
}
void vTaskDeleteWithCaps(TaskHandle_t task) {assert(!task && !guard_depth);}
/* The one static worker task (the parking build): its state, and how many were made/deleted. */
void vTaskDelete(TaskHandle_t task) {
    assert(!guard_depth);if(!task)return;
    assert(task==&fake_task && atomic_load(&task_state)==eSuspended);atomic_store(&task_state,eDeleted);atomic_fetch_add(&tasks_deleted,1);
}
TaskHandle_t xTaskCreateStatic(void (*fn)(void *),const char *name,unsigned depth,void *arg,unsigned priority,StackType_t *stack,StaticTask_t *tcb) {
    assert(!guard_depth && !strcmp(name,"pixel_avatar") && depth==6144 && stack && tcb);(void)arg;(void)priority;
    assert(atomic_load(&task_state)==eDeleted);atomic_store(&task_state,eReady);atomic_fetch_add(&tasks_made,1);queued_worker=fn;return &fake_task;
}
void vTaskSuspend(TaskHandle_t task) {assert(!task && !guard_depth);atomic_store(&task_state,eSuspended);if(one_worker)pthread_exit(NULL);}
eTaskState eTaskGetState(TaskHandle_t task) {assert(task==&fake_task);return (eTaskState)atomic_load(&task_state);}
SemaphoreHandle_t xSemaphoreCreateMutexWithCaps(unsigned caps) {assert(caps&MALLOC_CAP_SPIRAM);return xSemaphoreCreateMutex();}
void vSemaphoreDeleteWithCaps(SemaphoreHandle_t p) {vSemaphoreDelete(p);}
void muse_avatar_files_unmount(void) {assert(!guard_depth);atomic_fetch_add(&unmounts,1);}
int xTaskCreatePinnedToCore(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,TaskHandle_t *task,int core) {
    assert(!guard_depth);(void)fn;(void)name;(void)stack;(void)arg;(void)priority;(void)task;(void)core;return pdPASS;
}
int xTaskCreateWithCaps(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,TaskHandle_t *task,unsigned caps) {
    assert(!guard_depth);(void)stack;(void)arg;(void)priority;(void)task;assert(caps&MALLOC_CAP_INTERNAL);
    if(!strcmp(name,"pixel_avatar")) {atomic_fetch_add(&start_attempts,1);if(take_failure(&fail_start))return 0;queued_worker=fn;}
    return pdPASS;
}
bool config_is_provisioned(void) {return atomic_load(&paired);}
bool config_setup_complete(void) {return atomic_load(&setup);}
static atomic_bool setup_unreadable;
bool config_setup_complete_or_unreadable(void) {return atomic_load(&setup) || atomic_load(&setup_unreadable);}
config_key_lookup_t config_key_lookup(const char *key) {(void)key;return CONFIG_KEY_NOT_FOUND;}
static atomic_bool test_offline;
static atomic_uint test_flag_writes,owner_reads;
static _Atomic(const char *) connected_vm="";   /* avatar_vm: the VM last connected to */
static _Atomic(const char *) credential="synthetic-credential";   /* refresh_token: rotates */
bool config_get_str(const char *key,char *out,size_t cap) {
    assert(!guard_depth);
    if(!strcmp(key,"refresh_token"))atomic_fetch_add(&owner_reads,1);
    const char *value=!strcmp(key,"avatar_vm")?atomic_load(&connected_vm):!strcmp(key,"refresh_token")?atomic_load(&credential):!strcmp(key,"node_id")?"synthetic-node":!strcmp(key,"pixel_style")?(atomic_load(&style)?"1":"0"):!strcmp(key,"pix_test_off")?(atomic_load(&test_offline)?"1":"0"):"";
    assert(strlen(value)<cap);strcpy(out,value);return true;
}
bool config_set_str(const char *key,const char *value) {
    assert(!guard_depth);
    if(!strcmp(key,"pix_test_off")) {atomic_store(&test_offline,value[0]=='1');atomic_fetch_add(&test_flag_writes,1);return true;}
    assert(!strcmp(key,"pixel_style"));atomic_fetch_add(&config_writes,1);atomic_store(&style,value[0]=='1');return true;
}
void muse_settings_server_host(char *out) {strcpy(out,"synthetic-host");}
static char hand_set_vm[32];   /* the Muse VM set by hand (Settings or the console) */
void muse_settings_vm_id(char *out) {strcpy(out,hand_set_vm);}
void muse_settings_device_token(char *out) {out[0]=0;}
void muse_settings_set_wifi_on(bool on) {assert(!guard_depth);atomic_store(&wifi_on,on);atomic_fetch_add(&wifi_sets,1);}
muse_mode_t muse_state_mode(float *t) {(void)t;return MUSE_MODE_IDLE;}
static atomic_bool in_call;
bool muse_voice_in_call(void) {return atomic_load(&in_call);}
void muse_state_set_asleep(bool on) {(void)on;}
void muse_state_poke(void) {}
muse_avatar_source_t muse_avatar_source(void) {return atomic_load(&personal)?MUSE_AVATAR_PERSONAL:MUSE_AVATAR_BUILTIN;}
const muse_avatar_image_t *muse_avatar_acquire(void) {const muse_avatar_image_t *p=atomic_load(&canonical);if(p)atomic_fetch_add(&image_refs,1);return p;}
void muse_avatar_release(const muse_avatar_image_t *p) {if(p)atomic_fetch_sub(&image_refs,1);}
bool muse_avatar_copy_image_key(const muse_avatar_image_t *p,uint8_t out[32]) {checkpoint(H_KEY);if(p==&image_a)memcpy(out,key_a,32);else if(p==&image_b)memcpy(out,key_b,32);else return false;return true;}
bool muse_avatar_files_mount(void) {assert(!guard_depth);return !take_failure(&fail_mount);}
bool muse_avatar_files_space(size_t size) {assert(!guard_depth && size<200000);return true;}
/* Fake deterministic digest, deliberately NOT cryptographic validation. */
void mbedtls_md_init(mbedtls_md_context_t *md) {md->hash=1;}
void mbedtls_md_free(mbedtls_md_context_t *md) {(void)md;}
const void *mbedtls_md_info_from_type(int type) {assert(type==1);return (void *)1;}
int mbedtls_md_setup(mbedtls_md_context_t *md,const void *info,int hmac) {(void)md;(void)info;(void)hmac;return 0;}
int mbedtls_md_starts(mbedtls_md_context_t *md) {md->hash=1;return 0;}
int mbedtls_md_update(mbedtls_md_context_t *md,const uint8_t *data,size_t size) {while(size--)md->hash=md->hash*33+*data++;return 0;}
int mbedtls_md_finish(mbedtls_md_context_t *md,uint8_t out[32]) {for(unsigned i=0;i<32;i++)out[i]=(uint8_t)(md->hash>>(8*(i%4)));checkpoint(H_OWNER);return 0;}
static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
int mbedtls_base64_encode(unsigned char *out,size_t cap,size_t *n,const uint8_t *input,size_t size) {
    size_t want=4*((size+2)/3);if(cap<want+1)return -1;size_t at=0;
    for(size_t i=0;i<size;i+=3) {unsigned v=(unsigned)input[i]<<16;if(i+1<size)v|=(unsigned)input[i+1]<<8;if(i+2<size)v|=input[i+2];out[at++]=alphabet[v>>18];out[at++]=alphabet[(v>>12)&63];out[at++]=i+1<size?alphabet[(v>>6)&63]:'=';out[at++]=i+2<size?alphabet[v&63]:'=';}
    out[at]=0;*n=at;return 0;
}
int mbedtls_base64_decode(uint8_t *out,size_t cap,size_t *n,const uint8_t *input,size_t size) {
    if (size%4) {
        return -1;
    }
    size_t at=0;
    for(size_t i=0;i<size;i+=4) {unsigned v=0,pad=0;for(unsigned j=0;j<4;j++){const char *p=strchr(alphabet,input[i+j]);if(input[i+j]=='='){v<<=6;pad++;}else if(p && !pad)v=(v<<6)|(unsigned)(p-alphabet);else return -1;}
        unsigned bytes=3-pad;if(pad>2 || at+bytes>cap)return -1;out[at++]=(uint8_t)(v>>16);if(bytes>1)out[at++]=(uint8_t)(v>>8);if(bytes>2)out[at++]=(uint8_t)v;
    }*n=at;return 0;
}
static FILE *_Atomic read_failed;   /* the stream whose read failed: its error indicator set */
size_t test_fread(void *p,size_t size,size_t n,FILE *f) {
    assert(!guard_depth);
    if(n==asset_size && take_failure(&fail_read)) {atomic_store(&read_failed,f);return n/2;}   /* a read error */
    if(atomic_load(&read_failed)==f)atomic_store(&read_failed,NULL);
    size_t got=fread(p,size,n,f);if(n==asset_size)checkpoint(H_READ);return got;
}
#undef ferror   /* backend.c above reads it through test_ferror; here, the real one */
int test_ferror(FILE *f) {return atomic_load(&read_failed)==f || ferror(f);}
int test_fsync(int fd) {assert(!guard_depth);checkpoint(H_FSYNC);if(take_failure(&fail_fsync)){errno=EIO;return -1;}return fsync(fd);}
int test_rename(const char *a,const char *b) {assert(!guard_depth);checkpoint(H_RENAME);if(take_failure(&fail_rename)){errno=EIO;return -1;}return rename(a,b);}
int test_unlink(const char *p) {assert(!guard_depth);checkpoint(H_UNLINK);return unlink(p);}
int test_printf(const char *format,...) {
    assert(!guard_depth);char text[512];va_list ap;va_start(ap,format);int n=vsnprintf(text,sizeof(text),format,ap);va_end(ap);assert(n>=0 && (size_t)n<sizeof(text));
    if(!strncmp(text,"@pixel_image ",13)){strcpy(last_header,text);atomic_fetch_add(&export_headers,1);}
    if(!strncmp(text,"@pixel_bytes ",13)){atomic_fetch_add(&export_chunks,1);checkpoint(H_CHUNK);}
    if(!strcmp(text,"@pixel_end\n"))atomic_fetch_add(&export_ends,1);
    if(!strncmp(text,"pixel: no matching pack: ",25)) {atomic_fetch_add(&no_pack_lines,1);strcpy(last_no_pack,text);}
    strcpy(last_control,text);return n;
}
#if !CONFIG_MUSE_AVATAR_SYNC
/* The avatar face's side (mg_face.c): the stored picture and its key. */
static atomic_int face_identity_asks;
uint16_t *mg_face_pixel_picture(int *w,int *h,uint8_t key[32]) {
    uint16_t *p=malloc(sizeof(image_pixels));assert(p);memcpy(p,image_pixels,sizeof(image_pixels));memcpy(key,key_a,32);*w=*h=32;return p;
}
static atomic_bool face_erased;   /* face.erase: no stored picture, so no key to publish */
static atomic_int face_read_fails;   /* the stored record's reads that fail (flash, memory) */
int mg_face_pixel_identity(void) {
    assert(!guard_depth);atomic_fetch_add(&face_identity_asks,1);
    if(atomic_load(&face_erased))return MG_FACE_PIXEL_NONE;
    if(atomic_load(&face_read_fails)>0) {atomic_fetch_sub(&face_read_fails,1);return MG_FACE_PIXEL_RETRY;}
    muse_pixel_avatar_identity(key_a);return MG_FACE_PIXEL_KEY;
}
/* face.erase itself: mg_face.c's Forget (face_forget.c, taken from it), with the face worker never run. */
static atomic_int face_erases,face_kicks;
static atomic_uint s_forgets;
static bool config_erase_face(void) {atomic_store(&face_erased,true);atomic_fetch_add(&face_erases,1);return true;}
static void face_kick(void) {atomic_fetch_add(&face_kicks,1);}   /* the worker's part waits (a call, low memory) */
#define ESP_LOGI(tag,fmt,...) ((void)(tag),(void)(fmt),(void)sizeof(printf(fmt,__VA_ARGS__)))
#define portMAX_DELAY 0xffffffffu
static const char *TAG="mg.face";
#include "face_forget.c"
static atomic_int forget_result=-1;   /* -1: Forget hasn't returned; else its answer */
static void *forget_job(void *p) {(void)p;held_delays_here=true;atomic_store(&forget_result,mg_face_forget("face.erase")?1:0);return NULL;}
#endif
static void read_asset(const char *path,uint8_t **out,size_t *size) {FILE *f=fopen(path,"rb");assert(f && !fseek(f,0,SEEK_END));long n=ftell(f);assert(n>64 && n<65536);rewind(f);*out=malloc((size_t)n);assert(*out && fread(*out,1,(size_t)n,f)==(size_t)n);fclose(f);*size=(size_t)n;}
static void disk_is(const uint8_t *wanted) {FILE *f=fopen(PIXEL_FILE,"rb");assert(f);uint8_t header[48];assert(fread(header,1,48,f)==48);uint8_t *b=malloc(asset_size);assert(b && fread(b,1,asset_size,f)==asset_size && fgetc(f)==EOF);assert(!memcmp(b,wanted,asset_size));free(b);fclose(f);}
static void live_is(const uint8_t *wanted) {const muse_pixel_avatar_t *p=muse_pixel_avatar_acquire();assert(p && p->pack.size==asset_size && !memcmp(p->pack.data,wanted,asset_size));muse_pixel_avatar_release(p);}
static void upload(const uint8_t *bytes) {
    char key[65],command[900];for(unsigned i=0;i<32;i++)snprintf(key+2*i,3,"%02x",bytes[24+i]);
    snprintf(command,sizeof(command),"pixel.begin=%u,%s",(unsigned)asset_size,key);assert(muse_pixel_avatar_console(command) && s_upload && s_upload_size==asset_size);
    for(size_t at=0;at<asset_size;at+=256) {size_t len=asset_size-at;if(len>256)len=256;unsigned char encoded[345];size_t n;
        assert(!mbedtls_base64_encode(encoded,sizeof(encoded),&n,bytes+at,len));snprintf(command,sizeof(command),"pixel.chunk=%u:%s",(unsigned)at,encoded);
        assert(muse_pixel_avatar_console(command) && s_upload_offset==at+len);
    }
}
static void seed(void) {muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);worker_state_t state={1,0};worker_step(&state);upload(asset_a);assert(commit());live_is(asset_a);disk_is(asset_a);}
static void drop_and_select(void) {assert(muse_pixel_avatar_console("pixel.off"));assert(!muse_pixel_avatar_acquire());assert(muse_pixel_avatar_console("pixel.on"));assert(!s_model);}
struct job {worker_state_t state;bool ok;atomic_bool done;};
static void *worker_job(void *p) {struct job *j=p;worker_step(&j->state);expire_upload();atomic_store(&j->done,true);return NULL;}
static void *commit_job(void *p) {struct job *j=p;j->ok=commit();atomic_store(&j->done,true);return NULL;}
static void *export_job(void *p) {(void)p;export_image(NULL);return NULL;}
static bool have_identity(void) {portENTER_CRITICAL(&s_guard);bool v=s_have_identity;portEXIT_CRITICAL(&s_guard);return v;}
static void *queued_job(void *p) {(void)p;one_worker=true;queued_worker(NULL);return NULL;}
static void cleanup(void) {
    upload_lock();upload_release();upload_unlock();portENTER_CRITICAL(&s_guard);model_t *old=replace_locked(NULL);portEXIT_CRITICAL(&s_guard);release_model(old);
    SemaphoreHandle_t m=atomic_exchange(&s_cache_mutex,NULL);if(m)vSemaphoreDelete(m);
#if PIXEL_WORKER_PARKS
    heap_caps_free(s_w_tcb);s_w_tcb=NULL;s_w_task=NULL;heap_caps_free(s_w_stack);s_w_stack=NULL;
#endif
    assert(!atomic_load(&allocations) && !atomic_load(&image_refs));
}
int main(int argc,char **argv) {
    assert(argc==4);const char *which=argv[1];size_t b_size;
    read_asset(argv[2],&asset_a,&asset_size);read_asset(argv[3],&asset_b,&b_size);assert(b_size==asset_size);
    memcpy(key_a,asset_a+24,32);memcpy(key_b,key_a,32);key_b[0]^=1;
    if(!strcmp(which,"version2_install")) {
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        worker_state_t state={1,0};worker_step(&state);assert(!s_model);
        upload(asset_a);assert(commit());live_is(asset_a);disk_is(asset_a);
        const muse_pixel_avatar_t *installed=muse_pixel_avatar_acquire();
        assert(installed && installed->pack.format==2 && installed->pack.action_count==2);
        assert(installed->pack.coverage&(1u<<MUSE_PIXEL_ACTION_IDLE));
        assert(installed->pack.coverage&(1u<<MUSE_PIXEL_ACTION_SPEAKING));
        muse_pixel_avatar_release(installed);
    } else if(!strcmp(which,"offline") || !strcmp(which,"start_retry")) {
        if(!strcmp(which,"start_retry"))atomic_store(&fail_start,1);
        muse_pixel_avatar_start();assert(!s_have_identity);
        if(!strcmp(which,"start_retry")) {
            assert(!atomic_load(&s_running) && atomic_load(&start_attempts)==1);
            for (int i=0;i<10;i++) {
                muse_pixel_avatar_poll();
            }
            assert(atomic_load(&start_attempts)==1);
            atomic_store(&clock_us,1000000);muse_pixel_avatar_poll();assert(atomic_load(&start_attempts)==2 && atomic_load(&s_running));
            pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));live_is(asset_a);
        } else {
            worker_state_t state={1,0};atomic_store(&fail_mount,1);worker_step(&state);assert(!s_model);
            atomic_store(&clock_us,1000000);atomic_store(&fail_malloc,1);worker_step(&state);assert(!s_model);
            atomic_store(&clock_us,3000000);atomic_store(&fail_model,1);worker_step(&state);assert(!s_model);
            atomic_store(&clock_us,7000000);worker_step(&state);live_is(asset_a);assert(!s_have_identity);
        }
#if PIXEL_WORKER_PARKS
    } else if(!strcmp(which,"park")) {
        /* A shown, loaded pack: the run finds nothing to do and suspends itself; the next kick
         * (a UI frame's poll) deletes it and frees its control block, and nothing restarts it
         * until there's work. The files volume was let go after each use. */
        muse_pixel_avatar_start();assert(atomic_load(&s_running) && atomic_load(&tasks_made)==1);
        muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        /* Pixel selected and no pack yet: the load finds none, and it parks (until a job). */
        assert(atomic_load(&s_nopack) && !atomic_load(&s_running) && atomic_load(&task_state)==eSuspended);
        assert(!muse_pixel_avatar_poll() && atomic_load(&task_state)==eDeleted);
        muse_pixel_avatar_poll();assert(atomic_load(&tasks_made)==1);
        /* A call: a job waits, no start until it ends. */
        atomic_store(&in_call,true);muse_pixel_avatar_source_changed();muse_pixel_avatar_poll();
        assert(atomic_load(&tasks_made)==1 && !atomic_load(&s_running));
        atomic_store(&in_call,false);muse_pixel_avatar_poll();assert(atomic_load(&tasks_made)==2 && atomic_load(&s_running));
        /* A call starting while it runs: its storage work waits and it parks. */
        atomic_store(&in_call,true);
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!atomic_load(&s_running) && atomic_load(&task_state)==eSuspended && atomic_load(&s_jobs));
        atomic_store(&in_call,false);muse_pixel_avatar_poll();assert(atomic_load(&tasks_made)==3);
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!atomic_load(&s_running) && !atomic_load(&s_jobs));   /* the job done, none found: parked */
        upload(asset_a);assert(commit());live_is(asset_a);assert(atomic_load(&unmounts)>=(CONFIG_MUSE_WASM_APPS?0:1));
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!atomic_load(&s_running) && atomic_load(&task_state)==eSuspended && atomic_load(&internal_blocks)==1);
        assert(!muse_pixel_avatar_poll());
        assert(atomic_load(&task_state)==eDeleted && !atomic_load(&internal_blocks));
        int made=atomic_load(&tasks_made);
        muse_pixel_avatar_poll();assert(atomic_load(&tasks_made)==made);   /* no work: not started again */
        live_is(asset_a);   /* the pack still shows */
        muse_pixel_avatar_invalidate();assert(atomic_load(&tasks_made)==made+1 && atomic_load(&s_running));   /* a job: started */
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        while(atomic_load(&s_running)) {assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));}
        muse_pixel_avatar_poll();assert(!atomic_load(&s_running) && atomic_load(&task_state)==eDeleted && !atomic_load(&internal_blocks));live_is(asset_a);
#endif
#if PIXEL_WORKER_PARKS
    } else if(!strcmp(which,"upload_keeps_worker")) {
        /* pixel.begin after the worker parked (its demand() run finished first): the open upload starts it
         * again and keeps it until the upload goes (here: its 30 s expiry), then it parks. */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        upload(asset_a);assert(commit());live_is(asset_a);
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!muse_pixel_avatar_poll() && atomic_load(&task_state)==eDeleted);   /* parked and reaped */
        int made=atomic_load(&tasks_made);
        assert(begin(asset_size,key_a));
        assert(atomic_load(&tasks_made)==made+1 && atomic_load(&s_running));   /* started for the upload */
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(atomic_load(&s_running) && atomic_load(&task_state)!=eSuspended && s_upload);   /* stays */
        atomic_fetch_add(&clock_us,31000000);   /* past the upload's deadline */
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!s_upload && !atomic_load(&s_running) && atomic_load(&task_state)==eSuspended);
        assert(!muse_pixel_avatar_poll() && atomic_load(&task_state)==eDeleted && !atomic_load(&internal_blocks));
        live_is(asset_a);
    } else if(!strcmp(which,"older_face_parks")) {
        /* The pack installed for face A; then face B is published (a new picture). The cached pack is valid,
         * the owner's, but for A: settled no-pack, the worker parks instead of reloading it forever. */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        upload(asset_a);assert(commit());live_is(asset_a);
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!muse_pixel_avatar_poll() && atomic_load(&task_state)==eDeleted);
        muse_pixel_avatar_identity(key_b);assert(!muse_pixel_avatar_acquire());   /* face B: A's pack hidden */
        assert(atomic_load(&s_running));
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(atomic_load(&s_nopack) && !atomic_load(&s_running) && atomic_load(&task_state)==eSuspended);
        assert(!muse_pixel_avatar_poll() && atomic_load(&task_state)==eDeleted && !atomic_load(&internal_blocks));
        int made=atomic_load(&tasks_made);muse_pixel_avatar_poll();assert(atomic_load(&tasks_made)==made);
        /* A damaged cache (bad structure, checksum fixed up) is settled no-pack too. */
        FILE *f=fopen(PIXEL_FILE,"r+b");assert(f);uint8_t hdr[48];assert(fread(hdr,1,48,f)==48);
        uint8_t *b=malloc(asset_size);assert(b && fread(b,1,asset_size,f)==asset_size);
        b[20]^=0xFF;uint32_t c=muse_pixel_pack_crc(b,asset_size);put32(hdr+44,c);
        assert(!fseek(f,0,SEEK_SET) && fwrite(hdr,1,48,f)==48 && fwrite(b,1,asset_size,f)==asset_size);fclose(f);free(b);
        muse_pixel_avatar_identity(key_a);assert(atomic_load(&s_running));   /* a job: started, it looks again */
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(atomic_load(&s_nopack) && !atomic_load(&s_running));
        /* A mount failure stays a retry, not no-pack. */
        muse_pixel_avatar_poll();muse_pixel_avatar_source_changed();assert(atomic_load(&s_running));
        atomic_store(&fail_mount,1);worker_state_t st={1,0};worker_step(&st);assert(!atomic_load(&s_nopack));
    } else if(!strcmp(which,"hand_set_vm_and_face_erase_hide_pack")) {
        /* A hand-set Muse VM change (muse_app.c's server/VM setting: invalidate) makes another owner: the
         * cached pack is that of the last one, so it's hidden and the worker settles and parks. */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        upload(asset_a);assert(commit());live_is(asset_a);
        strcpy(hand_set_vm,"vm-2");muse_pixel_avatar_invalidate();assert(!muse_pixel_avatar_acquire());
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!muse_pixel_avatar_acquire() && atomic_load(&s_nopack) && !atomic_load(&s_running));
        /* Back to the first VM: its pack shows again. */
        hand_set_vm[0]=0;muse_pixel_avatar_invalidate();
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        live_is(asset_a);
        /* face.erase (mg_face.c's face_forget_now: identity unavailable): the pack goes with the face, and
         * the worker parks rather than reloading a pack it can't match. */
        atomic_store(&face_erased,true);muse_pixel_avatar_identity_unavailable();assert(!muse_pixel_avatar_acquire());
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!muse_pixel_avatar_acquire() && atomic_load(&s_nopack) && !atomic_load(&s_running));
        atomic_store(&face_erased,false);
    } else if(!strcmp(which,"read_error_retries")) {
        /* A read error loading the shown pack is tried again (backoff), not taken for "no pack". */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        upload(asset_a);assert(commit());live_is(asset_a);
        muse_pixel_avatar_source_changed();assert(!muse_pixel_avatar_acquire());
        atomic_store(&fail_read,1);worker_state_t st={1,0};worker_step(&st);
        assert(!muse_pixel_avatar_acquire() && !atomic_load(&s_nopack) && st.next>esp_timer_get_time());
        atomic_fetch_add(&clock_us,2000000);worker_step(&st);live_is(asset_a);   /* the retry loads it */
        /* A pack cut short at the end of the file (truncated) is an answer: no pack. */
        FILE *f=fopen(PIXEL_FILE,"r+b");assert(f);assert(!fseek(f,0,SEEK_END));long end=ftell(f);fclose(f);
        assert(!truncate(PIXEL_FILE,end-10));
        muse_pixel_avatar_source_changed();worker_state_t st2={1,0};worker_step(&st2);
        assert(!muse_pixel_avatar_acquire() && atomic_load(&s_nopack));
        /* ...and one longer than its size (bytes past the end): an answer too, the worker parks. */
        assert(!truncate(PIXEL_FILE,end));f=fopen(PIXEL_FILE,"r+b");assert(f);
        assert(!fseek(f,0,SEEK_END));assert(fwrite("xx",1,2,f)==2);fclose(f);
        atomic_store(&read_failed,NULL);
        muse_pixel_avatar_source_changed();worker_state_t st3={1,0};worker_step(&st3);
        assert(!muse_pixel_avatar_acquire() && atomic_load(&s_nopack));
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!atomic_load(&s_running));
    } else if(!strcmp(which,"erased_face_restart_a")) {
        /* Before the restart: the face's pack installed and shown. */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        upload(asset_a);assert(commit());live_is(asset_a);
    } else if(!strcmp(which,"erased_face_restart_b")) {
        /* The face erased (no stored record), then a restart offline: the cached pack never shows by owner alone. */
        atomic_store(&face_erased,true);muse_pixel_avatar_start();
        for(int i=0;i<3;i++) {
            pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
            assert(!muse_pixel_avatar_acquire());
        }
        assert(atomic_load(&s_nopack) && !atomic_load(&s_running));
        /* A face stored again (its key published by mg_face): its pack shows. */
        atomic_store(&face_erased,false);muse_pixel_avatar_source_changed();
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        live_is(asset_a);
    } else if(!strcmp(which,"call_while_waiting_mutex")) {
        /* A call that starts while the worker waits for the cache mutex: nothing touched, the clear's job kept. */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        upload(asset_a);assert(commit());live_is(asset_a);
        muse_pixel_avatar_clear();
        assert(cache_lock());int locks=atomic_load(&lock_attempts),unm=atomic_load(&unmounts);
        struct job j={{1,0},false,false};assert(!pthread_create(&t,NULL,worker_job,&j));
        wait_locks(locks+1);atomic_store(&in_call,true);cache_unlock();assert(!pthread_join(t,NULL));
        assert(atomic_load(&s_jobs)&JOB_CLEAR);assert(atomic_load(&unmounts)==unm);
        FILE *f=fopen(PIXEL_FILE,"rb");assert(f);fclose(f);   /* still there */
        /* ...and a call already up: the step does nothing, not even the owner's NVS read. */
        /* The face's key forgotten (as after a token rotation): without the call, mg_face_pixel_identity's NVS read
         * and hash would run first. */
        portENTER_CRITICAL(&s_guard);s_have_identity=false;bool pending=s_clear_pending;s_clear_pending=false;portEXIT_CRITICAL(&s_guard);
        unsigned reads=atomic_load(&owner_reads);int asks=atomic_load(&face_identity_asks);worker_state_t st={1,0};worker_step(&st);
        assert(atomic_load(&owner_reads)==reads && atomic_load(&face_identity_asks)==asks && (atomic_load(&s_jobs)&JOB_CLEAR));
        portENTER_CRITICAL(&s_guard);s_clear_pending=pending;portEXIT_CRITICAL(&s_guard);
        atomic_store(&in_call,false);worker_step(&st);assert(!(atomic_load(&s_jobs)&JOB_CLEAR));
        f=fopen(PIXEL_FILE,"rb");assert(!f);
    } else if(!strcmp(which,"upload_expires_in_call")) {
        /* An upload opened just before a call: the worker parks for the call, and the UI poll frees the
         * upload's buffer at its deadline during the call (no storage work). */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        upload(asset_a);assert(commit());live_is(asset_a);
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));muse_pixel_avatar_poll();
        assert(begin(asset_size,key_a) && s_upload && atomic_load(&s_running));
        atomic_store(&in_call,true);int unm=atomic_load(&unmounts);
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!atomic_load(&s_running) && s_upload);   /* parked for the call, the upload still open */
        assert(s_upload);
        /* No poll at all (direct video pauses LVGL, the worker parked): 31 s later a chunk comes. It's refused as
         * expired and the upload goes; a commit after it is refused too. */
        atomic_fetch_add(&clock_us,31000000);
        char chunk[64];unsigned char enc[16];size_t en;assert(!mbedtls_base64_encode(enc,sizeof(enc),&en,asset_a,4));
        snprintf(chunk,sizeof(chunk),"pixel.chunk=0:%s",enc);
        assert(muse_pixel_avatar_console(chunk));
        assert(!s_upload && !atomic_load(&s_uploading) && !s_upload_offset);
        assert(!commit());
        assert(atomic_load(&unmounts)==unm);
        atomic_store(&in_call,false);
    } else if(!strcmp(which,"apps_keep_files")) {
        /* An Apps build shares "files" with the Apps store and reader, which keep it open outside the
         * cache mutex: the pack's loads, saves and clears never unmount it (the worker still parks). */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        upload(asset_a);assert(commit());live_is(asset_a);
        drop_and_select();assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));live_is(asset_a);
        muse_pixel_avatar_clear();assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
#if CONFIG_MUSE_WASM_APPS
        assert(!atomic_load(&unmounts));
#else
        assert(atomic_load(&unmounts)>=3);
#endif
#endif
#if !CONFIG_MUSE_AVATAR_SYNC
    } else if(!strcmp(which,"face_rotation")) {
        /* No avatar sync: the stored face is the source. A token rotation isn't an owner change here: the face's
         * key is kept, and the export works with the same face once the owner is read again. */
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);worker_state_t state={1,0};worker_step(&state);
        assert(s_have_owner && s_have_identity);export_image(NULL);assert(atomic_load(&export_ends)==1);
        atomic_store(&credential,"rotated-credential");muse_pixel_avatar_invalidate();
        assert(!s_have_owner);export_image(NULL);assert(atomic_load(&export_ends)==1);   /* nothing until the probe */
        worker_step(&state);   /* the probe finds the same owner: the key stays, no need to ask mg_face.c */
        assert(s_have_owner && s_have_identity && !atomic_load(&face_identity_asks));
        export_image(NULL);assert(atomic_load(&export_ends)==2 && strstr(last_header,"source_key"));
        assert(muse_pixel_avatar_console("pixel.assets") && !strncmp(last_control,"@pixel_assets ",14));
#endif
#if !CONFIG_MUSE_AVATAR_SYNC
    } else if(!strcmp(which,"token_rotated_restart")) {
        /* After the pack was installed, the server rotated the refresh token (NVS), then a restart: the installed
         * pack is still the owner's, and it shows. */
        atomic_store(&credential,"rotated-credential");muse_pixel_avatar_start();
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        live_is(asset_a);assert(!atomic_load(&no_pack_lines));
    } else if(!strcmp(which,"other_owner_restart")) {
        /* Another owner's pack (here the Muse's VM differs) after a restart: not shown, and the console says why. */
        atomic_store(&connected_vm,"another-vm");muse_pixel_avatar_start();
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(!muse_pixel_avatar_acquire() && atomic_load(&no_pack_lines)==1 && strstr(last_no_pack,"another owner's"));
    } else if(!strcmp(which,"face_read_retry")) {
        /* A restart (the face's key not known yet) whose first read of the stored face fails: not "no face". The
         * worker doesn't park; after its backoff it asks again, and the pack shows, with no new job. */
        atomic_store(&face_read_fails,1);muse_pixel_avatar_start();
        pthread_t t;assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));
        assert(atomic_load(&face_identity_asks)>=1 && !s_have_identity && !muse_pixel_avatar_acquire());
        assert(!atomic_load(&s_nopack) && atomic_load(&s_running) && !atomic_load(&s_jobs));   /* still looking */
        assert(!pthread_create(&t,NULL,queued_job,NULL));assert(!pthread_join(t,NULL));   /* its next step, 1 s on */
        assert(s_have_identity);live_is(asset_a);
    } else if(!strcmp(which,"face_erase_export")) {
        /* face.erase while an export of the face's picture is printing a chunk, the face worker not run. */
        s_pub_lock=xSemaphoreCreateMutex();
        muse_pixel_avatar_start();muse_pixel_avatar_identity(key_a);worker_state_t state={1,0};worker_step(&state);
        assert(s_have_owner && s_have_identity);
        /* (1) The writer is let go within the wait: Forget is still waiting while the writer is held (recorded
         * before the release), answers ok after it, and no chunk prints after the erase. Forget's wait is held at its
         * first delay until the writer has ended, so the order, not real time, decides it. */
        atomic_store(&s_exporting,true);arm(H_CHUNK);pthread_t e,f;assert(!pthread_create(&e,NULL,export_job,NULL));wait_hit(H_CHUNK);
        hold_delays();atomic_store(&forget_result,-1);assert(!pthread_create(&f,NULL,forget_job,NULL));
        wait_held_delays(1);   /* Forget is waiting for the export, its first 10 ms */
        assert(!have_identity());   /* face.erase revoked the face's key itself, before it waits (read under its guard) */
        int while_held=atomic_load(&forget_result);
        unblock();assert(!pthread_join(e,NULL));   /* the writer's print ends, and the export with it */
        release_delays();assert(!pthread_join(f,NULL));atomic_store(&s_exporting,false);
        assert(while_held==-1 && atomic_load(&forget_result)==1);
        assert(atomic_load(&export_headers)==1 && atomic_load(&export_chunks)==1 && !atomic_load(&export_ends));
        assert(!strcmp(last_control,"@pixel_export_error context_changed\n"));
        assert(atomic_load(&face_erases)==1 && atomic_load(&face_kicks)==1 && !muse_pixel_avatar_acquire());
        /* (2) The writer held past Forget's 1 s: it answers a timeout, never ok, while the writer is still held, and
         * the held chunk is the export's last. */
        muse_pixel_avatar_identity(key_a);worker_step(&state);assert(s_have_identity);
        atomic_store(&s_exporting,true);arm(H_CHUNK);assert(!pthread_create(&e,NULL,export_job,NULL));wait_hit(H_CHUNK);
        atomic_store(&forget_result,-1);assert(!pthread_create(&f,NULL,forget_job,NULL));assert(!pthread_join(f,NULL));
        assert(atomic_load(&forget_result)==0);   /* answered while the writer is held: a timeout */
        unblock();assert(!pthread_join(e,NULL));atomic_store(&s_exporting,false);
        assert(atomic_load(&export_headers)==2 && atomic_load(&export_chunks)==2 && !atomic_load(&export_ends));
        assert(atomic_load(&face_erases)==2 && !muse_pixel_avatar_acquire());
#endif
    } else if(!strcmp(which,"diagnostic")) {
#if CONFIG_LV_USE_SNAPSHOT
        assert(muse_pixel_avatar_console("pixel.test_wifi=0"));assert(!atomic_load(&wifi_on));assert(!strcmp(last_control,"@pixel_test_wifi ok\n"));
        assert(muse_pixel_avatar_test_boot_offline());
        assert(muse_pixel_avatar_console("pixel.test_wifi=1"));assert(atomic_load(&wifi_on) && atomic_load(&wifi_sets)==2);
        assert(!muse_pixel_avatar_test_boot_offline() && atomic_load(&test_flag_writes)==2);
#else
        assert(!muse_pixel_avatar_console("pixel.test_wifi=0"));assert(!muse_pixel_avatar_console("pixel.test_wifi=1"));assert(!atomic_load(&wifi_sets) && !atomic_load(&test_flag_writes));
#endif
        assert(!atomic_load(&config_writes));
    } else {
        seed();
        if(!strcmp(which,"prepare")) {}
        else if(!strcmp(which,"owner_race")) {
            const muse_pixel_avatar_t *held=muse_pixel_avatar_acquire();assert(held);arm(H_OWNER);
            struct job j={{1,0},false,false};pthread_t t;assert(!pthread_create(&t,NULL,worker_job,&j));wait_hit(H_OWNER);
            atomic_store(&paired,false);atomic_store(&setup,false);muse_pixel_avatar_invalidate();assert(!muse_pixel_avatar_acquire());
            unblock();assert(!pthread_join(t,NULL));assert(!s_have_owner && !s_model);assert(held->pack.colors==3);muse_pixel_avatar_release(held);
        } else if(!strcmp(which,"restore_install")) {
            drop_and_select();upload(asset_b);arm(H_READ);struct job w={{1,0},false,false},c={{1,0},false,false};pthread_t wt,ct;
            assert(!pthread_create(&wt,NULL,worker_job,&w));wait_hit(H_READ);int attempts=atomic_load(&lock_attempts);
            assert(!pthread_create(&ct,NULL,commit_job,&c));wait_locks(attempts+1);assert(!atomic_load(&c.done));unblock();
            assert(!pthread_join(wt,NULL) && !pthread_join(ct,NULL) && c.ok);live_is(asset_b);disk_is(asset_b);
        } else if(!strcmp(which,"install_restore")) {
            drop_and_select();upload(asset_b);arm(H_FSYNC);struct job w={{1,0},false,false},c={{1,0},false,false};pthread_t wt,ct;
            assert(!pthread_create(&ct,NULL,commit_job,&c));wait_hit(H_FSYNC);int attempts=atomic_load(&lock_attempts);
            assert(!pthread_create(&wt,NULL,worker_job,&w));wait_locks(attempts+1);assert(!atomic_load(&w.done));unblock();
            assert(!pthread_join(ct,NULL) && !pthread_join(wt,NULL) && c.ok);live_is(asset_b);disk_is(asset_b);
        } else if(!strcmp(which,"preaccept")) {
            const muse_pixel_avatar_t *held=muse_pixel_avatar_acquire();upload(asset_b);arm(H_FSYNC);struct job c={{1,0},false,false};pthread_t t;
            assert(!pthread_create(&t,NULL,commit_job,&c));wait_hit(H_FSYNC);muse_pixel_avatar_identity(key_b);assert(!muse_pixel_avatar_acquire());
            unblock();assert(!pthread_join(t,NULL) && !c.ok);disk_is(asset_a);assert(held->pack.colors==3);muse_pixel_avatar_release(held);
        } else if(!strcmp(which,"postaccept_clear")) {
            upload(asset_b);arm(H_RENAME);struct job c={{1,0},false,false},w={{1,0},false,false};pthread_t ct,wt;
            assert(!pthread_create(&ct,NULL,commit_job,&c));wait_hit(H_RENAME);atomic_store(&paired,false);muse_pixel_avatar_invalidate();muse_pixel_avatar_clear();assert(!muse_pixel_avatar_acquire());
            int attempts=atomic_load(&lock_attempts);assert(!pthread_create(&wt,NULL,worker_job,&w));wait_locks(attempts+1);assert(!atomic_load(&w.done));
            unblock();assert(!pthread_join(ct,NULL) && !pthread_join(wt,NULL) && c.ok);assert(!s_model && access(PIXEL_FILE,F_OK)!=0 && access(PIXEL_TMP,F_OK)!=0);
        } else if(!strcmp(which,"clear_preaccept")) {
            upload(asset_b);arm(H_FSYNC);struct job c={{1,0},false,false};pthread_t t;assert(!pthread_create(&t,NULL,commit_job,&c));wait_hit(H_FSYNC);
            muse_pixel_avatar_clear();muse_pixel_avatar_identity(key_a);assert(s_clear_pending && !muse_pixel_avatar_acquire());unblock();
            assert(!pthread_join(t,NULL) && !c.ok);assert(!begin(asset_size,key_a));disk_is(asset_a);worker_state_t state={1,0};worker_step(&state);assert(!s_clear_pending && access(PIXEL_FILE,F_OK)!=0);
        } else if(!strcmp(which,"double_clear")) {
            muse_pixel_avatar_clear();arm(H_UNLINK);struct job w={{1,0},false,false};pthread_t t;
            assert(!pthread_create(&t,NULL,worker_job,&w));wait_hit(H_UNLINK);
            muse_pixel_avatar_clear();muse_pixel_avatar_identity(key_a);unblock();assert(!pthread_join(t,NULL));
            assert(s_clear_pending && (atomic_load(&s_jobs)&JOB_CLEAR));assert(!begin(asset_size,key_a));
            worker_state_t state={1,0};worker_step(&state);assert(!s_clear_pending && !(atomic_load(&s_jobs)&JOB_CLEAR));
            upload(asset_b);assert(commit());worker_step(&state);disk_is(asset_b);live_is(asset_b);
        } else if(!strcmp(which,"read_fence")) {
            drop_and_select();arm(H_READ);struct job w={{1,0},false,false};pthread_t t;assert(!pthread_create(&t,NULL,worker_job,&w));wait_hit(H_READ);
            muse_pixel_avatar_identity(key_b);unblock();assert(!pthread_join(t,NULL));assert(!s_model && !muse_pixel_avatar_acquire());
        } else if(!strcmp(which,"faults")) {
            uint32_t revision=s_model->view.revision;upload(asset_b);atomic_store(&fail_fsync,1);assert(!commit());disk_is(asset_a);live_is(asset_a);assert(s_model->view.revision==revision);
            upload(asset_b);atomic_store(&fail_rename,1);assert(!commit());disk_is(asset_a);live_is(asset_a);
            uint8_t *bad=malloc(asset_size);assert(bad);memcpy(bad,asset_b,asset_size);bad[60]^=1;upload(bad);assert(!commit());disk_is(asset_a);live_is(asset_a);free(bad);
        } else if(!strcmp(which,"null_identity")) {
            muse_pixel_avatar_identity(key_b);muse_pixel_avatar_identity(NULL);assert(s_have_identity && !memcmp(s_identity,key_b,32));worker_state_t state={1,0};worker_step(&state);assert(!muse_pixel_avatar_acquire());disk_is(asset_a);
        } else if(!strcmp(which,"unknown_identity")) {
            muse_pixel_avatar_identity_unavailable();muse_pixel_avatar_identity(NULL);
            assert(s_identity_required && !s_have_identity && !muse_pixel_avatar_acquire());
            worker_state_t state={1,0};worker_step(&state);assert(!s_model);disk_is(asset_a);
            atomic_store(&personal,false);muse_pixel_avatar_source_changed();
            atomic_store(&personal,true);muse_pixel_avatar_source_changed();worker_step(&state);assert(!s_model);
            muse_pixel_avatar_identity(key_a);worker_step(&state);live_is(asset_a);
            muse_pixel_avatar_invalidate();worker_step(&state);live_is(asset_a);
        } else if(!strcmp(which,"owner_memory")) {
            atomic_store(&fail_owner,1);worker_state_t state={1,0};worker_step(&state);live_is(asset_a);assert(s_have_owner);
        } else if(!strcmp(which,"source_roundtrip")) {
            upload(asset_b);atomic_store(&personal,false);muse_pixel_avatar_source_changed();assert(!muse_pixel_avatar_acquire());atomic_store(&personal,true);muse_pixel_avatar_source_changed();assert(!commit());disk_is(asset_a);
            worker_state_t state={1,0};worker_step(&state);live_is(asset_a);
        } else if(!strcmp(which,"clip_steps_aside")) {
            /* A clip playing holds the room a pack upload or load keeps free: it steps aside for each, once,
             * only when that makes the room, and comes back after. */
            atomic_store(&motion_frees,true);
            upload(asset_b);assert(atomic_load(&motion_asides)==1 && !atomic_load(&motion_held));
            assert(atomic_load(&motion_need)==asset_size+RESERVE+1);   /* room for this upload, not the largest */
            assert(commit());live_is(asset_b);
            drop_and_select();worker_state_t state={1,0};worker_step(&state);live_is(asset_b);
            assert(atomic_load(&motion_asides)==2 && !atomic_load(&motion_held));
            assert(atomic_load(&motion_need)==asset_size+RESERVE);     /* ...and for this pack, from its header */
            atomic_store(&motion_frees,false);   /* stepping aside wouldn't make the room: the clip plays on */
            upload(asset_a);assert(commit());drop_and_select();worker_state_t again={1,0};worker_step(&again);live_is(asset_a);
            assert(atomic_load(&motion_asides)==2);
        } else if(!strcmp(which,"bounds_expiry")) {
            assert(begin(asset_size,key_a));assert(muse_pixel_avatar_console("pixel.chunk=1:YWJj"));assert(!s_upload_offset);
            atomic_store(&clock_us,31000000);expire_upload();assert(!s_upload);disk_is(asset_a);
            assert(begin(asset_size,key_a));muse_pixel_avatar_source_changed();expire_upload();assert(!s_upload);
        } else if(!strcmp(which,"export_key")) {
            atomic_store(&canonical,&image_a);arm(H_KEY);pthread_t t;assert(!pthread_create(&t,NULL,export_job,NULL));wait_hit(H_KEY);
            muse_pixel_avatar_identity(key_b);atomic_store(&canonical,&image_b);unblock();assert(!pthread_join(t,NULL));assert(!atomic_load(&export_headers) && !atomic_load(&export_ends));
        } else if(!strcmp(which,"export_revoke")) {
            atomic_store(&canonical,&image_a);arm(H_CHUNK);pthread_t t;assert(!pthread_create(&t,NULL,export_job,NULL));wait_hit(H_CHUNK);
            atomic_store(&paired,false);muse_pixel_avatar_invalidate();unblock();assert(!pthread_join(t,NULL));assert(atomic_load(&export_headers)==1 && atomic_load(&export_chunks)==1 && !atomic_load(&export_ends));
        } else if(!strcmp(which,"export_good")) {
            atomic_store(&canonical,&image_a);export_image(NULL);assert(atomic_load(&export_headers)==1 && atomic_load(&export_ends)==1 && atomic_load(&export_chunks)>1);assert(strstr(last_header,"source_key"));
        } else if(!strcmp(which,"failed_switch")) {
            /* A boundary that changed nothing (a VM switch that failed) keeps the known generation: stale A stays hidden. */
            worker_state_t state={1,0};muse_pixel_avatar_identity(key_b);worker_step(&state);assert(!muse_pixel_avatar_acquire());
            muse_pixel_avatar_invalidate();worker_step(&state);
            assert(!muse_pixel_avatar_acquire() && s_have_identity && s_identity_required && !memcmp(s_identity,key_b,32));
            /* Another VM: a different owner, so the generation goes and A's pack (made on the first VM) doesn't show. */
            atomic_store(&connected_vm,"vm-2");muse_pixel_avatar_invalidate();worker_step(&state);
            assert(!s_identity_required && !s_have_identity && !muse_pixel_avatar_acquire());disk_is(asset_a);
            /* Back on the first VM it does. */
            atomic_store(&connected_vm,"");muse_pixel_avatar_invalidate();atomic_store(&clock_us,60000000);worker_step(&state);live_is(asset_a);
        } else if(!strcmp(which,"unreadable_setup")) {
            /* The setup marker can't be read for a moment: the known generation stays (stale A stays hidden). */
            worker_state_t state={1,0};muse_pixel_avatar_identity(key_b);worker_step(&state);assert(!muse_pixel_avatar_acquire());
            atomic_store(&setup,false);atomic_store(&setup_unreadable,true);muse_pixel_avatar_invalidate();worker_step(&state);
            assert(s_have_identity && s_identity_required && !muse_pixel_avatar_acquire());
            atomic_store(&setup,true);atomic_store(&setup_unreadable,false);atomic_store(&clock_us,60000000);worker_step(&state);
            assert(s_have_identity && !memcmp(s_identity,key_b,32) && !muse_pixel_avatar_acquire());
        } else if(!strcmp(which,"idle_unknown_owner")) {
            /* Style off and the first owner probe fails: it's probed again, so an install with the style off works. */
            assert(muse_pixel_avatar_console("pixel.off"));muse_pixel_avatar_invalidate();atomic_store(&fail_owner,1);
            worker_state_t state={1,0};worker_step(&state);assert(!s_have_owner);
            atomic_store(&clock_us,60000000);worker_step(&state);assert(s_have_owner);
            upload(asset_b);assert(commit());disk_is(asset_b);
        } else if(!strcmp(which,"idle")) {
            /* Pixel style off: no owner reads until it's selected again. */
            worker_state_t state={1,0};assert(muse_pixel_avatar_console("pixel.off"));worker_step(&state);
            unsigned reads=atomic_load(&owner_reads);for(int i=0;i<5;i++)worker_step(&state);
            assert(atomic_load(&owner_reads)==reads && !muse_pixel_avatar_acquire());
            assert(muse_pixel_avatar_console("pixel.on"));worker_step(&state);assert(atomic_load(&owner_reads)>reads);live_is(asset_a);
            atomic_store(&personal,false);muse_pixel_avatar_source_changed();worker_step(&state);reads=atomic_load(&owner_reads);
            worker_step(&state);assert(atomic_load(&owner_reads)==reads);
            atomic_store(&personal,true);muse_pixel_avatar_source_changed();worker_step(&state);live_is(asset_a);
        } else if(!strcmp(which,"mutex_retry")) {
            drop_and_select();SemaphoreHandle_t m=atomic_exchange(&s_cache_mutex,NULL);vSemaphoreDelete(m);atomic_store(&fail_mutex,1);worker_state_t state={1,0};worker_step(&state);assert(!s_model);worker_step(&state);live_is(asset_a);
        } else assert(!"unknown case");
    }
    cleanup();free(asset_a);free(asset_b);puts("PASS production pixel lifecycle/transaction case");return 0;
}
'''


class PixelBackend(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='pixel-backend-races-')
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.stage = Path(cls.tmp.name)
        (cls.stage / 'fakes.h').write_text(FAKES)
        for name in ('muse_state.h', 'muse_settings.h', 'muse_voice.h', 'config_store.h', 'muse_avatar_motion.h',
                     'esp_heap_caps.h', 'esp_timer.h', 'mbedtls/md.h', 'mbedtls/base64.h', 'mbedtls/platform_util.h',
                     'freertos/FreeRTOS.h', 'freertos/task.h', 'freertos/semphr.h',
                     'freertos/idf_additions.h'):
            path = cls.stage / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "fakes.h"\n')
        for name in ('muse_avatar.h', 'muse_avatar_render.h', 'muse_pixel_avatar.h', 'muse_pixel_art.h'):
            shutil.copyfile(MUSE / name, cls.stage / name)
        source = (ROOT / 'main/pixel_avatar.c').read_text()
        source = source.replace('"/files/.muse-avatar-v1/pixel.dat"', '"' + str(cls.stage / 'pixel.dat') + '"')
        source = source.replace('"/files/.muse-avatar-v1/pixel.tmp"', '"' + str(cls.stage / 'pixel.tmp') + '"')
        source = source.replace('mkdir("/files/.muse-avatar-v1",0700);', '')
        (cls.stage / 'backend.c').write_text(source)
        (cls.stage / 'test.c').write_text(HARNESS)
        # face.erase's own path (mg_face_forget and what it calls), from main/mg_face.c, for the face builds.
        face = (ROOT / 'main/mg_face.c').read_text()
        (cls.stage / 'face_forget.c').write_text(
            'static atomic_uint s_face_gen;\nstatic SemaphoreHandle_t s_pub_lock;\nstatic atomic_bool s_forget_export_stuck;\n'
            'static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;\n'
            '#define taskENTER_CRITICAL portENTER_CRITICAL\n#define taskEXIT_CRITICAL portEXIT_CRITICAL\n' +
            '\n'.join(function(face, sig) for sig in ('static SemaphoreHandle_t pub_lock(', 'static void pub_take(',
                                                       'static void pub_give(', 'static void face_pixel_gen_bump(',
                                                       'static void face_pixel_identity_locked(',
                                                       'static void face_pixel_identity(',
                                                       'static bool face_pixel_export_wait(', 'bool mg_face_forget(')) + '\n')
        original = pack_bytes()
        candidate = bytearray(original)
        candidate[66] ^= 0x1F  # Same generation/owner, visibly different palette.
        struct.pack_into('<I', candidate, 56, zlib.crc32(candidate[64:]))
        struct.pack_into('<I', candidate, 60, zlib.crc32(candidate[:60]))
        (cls.stage / 'a.msp').write_bytes(original)
        (cls.stage / 'b.msp').write_bytes(candidate)
        key = bytes(range(32)).hex()
        action_images = {}
        for name, color in (('idle', (255, 0, 0, 255)), ('speaking', (0, 0, 255, 255))):
            with Image.new('RGBA', (16, 16), color) as image:
                action_images[name] = [encode(image)]
        animation = compile_actions(action_images, profile=32, colors=2, source_key=key).pack
        (cls.stage / 'c.msp').write_bytes(animation)
        (cls.stage / 'd.msp').write_bytes(animation)
        cls.executables = {}
        for snapshot in (0, 1):
            cls.build(snapshot, '#define CONFIG_MUSE_AVATAR_SYNC 1\n#define CONFIG_MUSE_PIXEL_AVATAR 1\n'
                      f'#define CONFIG_MUSE_AVATAR_ANIMATIONS 1\n#define CONFIG_LV_USE_SNAPSHOT {snapshot}\n')
        # No avatar sync: the avatar face's stored picture is the source (mg_face.h's side faked).
        (cls.stage / 'mg_face.h').write_text('#include "fakes.h"\nuint16_t *mg_face_pixel_picture(int *w,int *h,uint8_t key[32]);\n'
                                             '#define MG_FACE_PIXEL_KEY 0\n#define MG_FACE_PIXEL_NONE 1\n#define MG_FACE_PIXEL_RETRY 2\n'
                                             'int mg_face_pixel_identity(void);\n')
        cls.build('face', '#define CONFIG_MUSE_PIXEL_AVATAR 1\n#define CONFIG_LV_USE_SNAPSHOT 0\n')
        # ...where flash writes keep the cache on: the worker parks between runs...
        cls.build('face-psram', '#define CONFIG_MUSE_PIXEL_AVATAR 1\n#define CONFIG_MUSE_STACKS_IN_PSRAM 1\n'
                  '#define CONFIG_LV_USE_SNAPSHOT 0\n')
        # ...and with Apps, which share the files volume.
        cls.build('face-psram-apps', '#define CONFIG_MUSE_PIXEL_AVATAR 1\n#define CONFIG_MUSE_STACKS_IN_PSRAM 1\n'
                  '#define CONFIG_MUSE_WASM_APPS 1\n#define CONFIG_LV_USE_SNAPSHOT 0\n')

    @classmethod
    def build(cls, name, config):
        (cls.stage / 'sdkconfig.h').write_text(config)
        exe = cls.stage / f'backend-test-{name}'
        built = subprocess.run([
            *shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-D_POSIX_C_SOURCE=200809L',
            '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
            '-ffunction-sections', '-fdata-sections', *LINK_GC, *sanitizer_flags(), '-pthread', '-I', str(cls.stage),
            str(cls.stage / 'test.c'), str(MUSE / 'muse_pixel_art.c'), '-o', str(exe),
        ], capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stdout + built.stderr)
        cls.executables[name] = exe

    def setUp(self):
        for name in ('pixel.dat', 'pixel.tmp'):
            (self.stage / name).unlink(missing_ok=True)

    def run_case(self, case, *, snapshot=1, prepare=False, assets=('a.msp', 'b.msp')):
        if prepare:
            self.run_case('prepare', snapshot=snapshot)
        result = subprocess.run(
            [str(self.executables[snapshot]), case, str(self.stage / assets[0]), str(self.stage / assets[1])],
            capture_output=True, text=True, timeout=30,
            env={**os.environ, 'ASAN_OPTIONS': ASAN_OPTIONS,
                 'UBSAN_OPTIONS': 'halt_on_error=1'},
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS production pixel lifecycle/transaction case', result.stdout)

    def test_offline_cold_boot_retries_mount_and_allocations(self):
        self.run_case('offline', prepare=True)

    def test_initial_task_creation_failure_retries_without_cloud_callback(self):
        self.run_case('start_retry', prepare=True)

    def test_pre_invalidation_owner_probe_cannot_revalidate_erased_pairing(self):
        self.run_case('owner_race')

    def test_restore_started_before_install_cannot_overwrite_new_model(self):
        self.run_case('restore_install')

    def test_install_started_before_restore_supersedes_old_probe(self):
        self.run_case('install_restore')

    def test_invalidation_during_staging_preserves_previous_disk_asset(self):
        self.run_case('preaccept')

    def test_post_acceptance_revocation_hides_model_and_clear_is_serialized(self):
        self.run_case('postaccept_clear')

    def test_clear_revokes_staging_before_file_transaction_finishes(self):
        self.run_case('clear_preaccept')

    def test_new_clear_during_old_clear_remains_pending_until_its_own_transaction(self):
        self.run_case('double_clear')

    def test_generation_change_during_cache_read_prevents_publication(self):
        self.run_case('read_fence')

    def test_fsync_rename_and_validation_failures_preserve_previous_asset(self):
        self.run_case('faults')

    def test_null_teardown_does_not_erase_known_online_mismatch(self):
        self.run_case('null_identity')

    def test_authoritative_digest_failure_blocks_owner_only_restore_until_valid_identity(self):
        self.run_case('unknown_identity')

    def test_owner_probe_allocation_failure_keeps_valid_model(self):
        self.run_case('owner_memory')

    def test_source_roundtrip_cancels_upload_and_preserves_cache(self):
        self.run_case('source_roundtrip')

    def test_chunk_bounds_and_stale_or_expired_upload_cleanup(self):
        self.run_case('bounds_expiry')

    def test_export_pins_image_key_instead_of_labeling_old_pixels_as_new(self):
        self.run_case('export_key')

    def test_export_stops_after_owner_revocation(self):
        self.run_case('export_revoke')

    def test_face_source_key_stays_through_a_token_rotation(self):
        self.run_case('face_rotation', snapshot='face')
        self.setUp()
        self.run_case('face_rotation', snapshot='face-psram')

    def test_a_shown_pack_holds_no_worker_or_volume_between_runs(self):
        self.run_case('park', snapshot='face-psram')
        self.setUp()   # a fresh volume
        self.run_case('park', snapshot='face-psram-apps')   # the worker parks on an Apps build too

    def test_an_upload_opened_after_parking_restarts_and_keeps_the_worker(self):
        self.run_case('upload_keeps_worker', snapshot='face-psram')

    def test_a_cached_pack_for_an_older_face_or_damaged_settles_as_no_pack(self):
        self.run_case('older_face_parks', snapshot='face-psram')

    def test_a_hand_set_vm_change_and_face_erase_hide_the_pack(self):
        self.run_case('hand_set_vm_and_face_erase_hide_pack', snapshot='face-psram')

    def test_a_pack_read_error_is_retried_not_taken_for_no_pack(self):
        self.run_case('read_error_retries', snapshot='face-psram')

    def test_a_playing_clip_steps_aside_for_a_pack_upload_or_load_only_when_that_makes_room(self):
        self.run_case('clip_steps_aside')

    def test_a_refresh_token_rotation_keeps_the_installed_pack(self):
        self.run_case('erased_face_restart_a', snapshot='face-psram')   # the face's pack installed and shown
        self.run_case('token_rotated_restart', snapshot='face-psram')   # a new process: rotated token, files kept
        self.run_case('other_owner_restart', snapshot='face-psram')     # another owner's: hidden, and said

    def test_a_failed_read_of_the_stored_face_is_retried_not_parked(self):
        self.run_case('erased_face_restart_a', snapshot='face-psram')   # the face's pack installed
        self.run_case('face_read_retry', snapshot='face-psram')         # a new process: the restart, files kept

    def test_face_erase_stops_an_export_before_it_returns(self):
        self.run_case('face_erase_export', snapshot='face')

    def test_an_erased_faces_pack_stays_hidden_after_an_offline_restart(self):
        self.run_case('erased_face_restart_a', snapshot='face-psram')
        self.run_case('erased_face_restart_b', snapshot='face-psram')   # a new process: the restart, files kept

    def test_a_call_starting_while_the_mutex_is_awaited_touches_no_storage(self):
        self.run_case('call_while_waiting_mutex', snapshot='face-psram')

    def test_an_upload_opened_before_a_call_expires_during_it(self):
        self.run_case('upload_expires_in_call', snapshot='face-psram')

    def test_an_apps_build_never_unmounts_the_shared_files_volume(self):
        self.run_case('apps_keep_files', snapshot='face-psram')
        self.setUp()
        self.run_case('apps_keep_files', snapshot='face-psram-apps')
        files = (ROOT / 'main/avatar_files.c').read_text()
        unmount = files[files.index('void muse_avatar_files_unmount(void) {'):]
        unmount = unmount[:unmount.index('\n}\n')]
        self.assertLess(unmount.index('#if CONFIG_MUSE_WASM_APPS\n    return;'), unmount.index('esp_vfs_littlefs_unregister'))
        store = (ROOT / 'components/muse_apps/muse_apps_store.c').read_text()
        start = store[store.index('void muse_apps_store_start(void) {'):]
        start = start[:start.index('\n}\n')]
        # One mount owner: Apps' first mount goes through the avatar's, serialized with the pack's.
        self.assertIn('#if CONFIG_MUSE_AVATAR_SYNC || CONFIG_MUSE_PIXEL_AVATAR\n    s_files = muse_avatar_files_mount();', start)

    def test_export_matching_immutable_image_completes(self):
        self.run_case('export_good')

    def test_a_boundary_that_changed_nothing_keeps_the_known_generation_and_another_vm_hides_the_pack(self):
        self.run_case('failed_switch')

    def test_an_unreadable_setup_marker_keeps_the_known_generation(self):
        self.run_case('unreadable_setup')

    def test_an_owner_probe_that_failed_is_retried_with_the_style_off(self):
        self.run_case('idle_unknown_owner')

    def test_no_owner_reads_while_pixel_style_is_not_shown(self):
        self.run_case('idle')

    def test_cache_mutex_allocation_failure_is_retried(self):
        self.run_case('mutex_retry')

    def test_snapshot_only_wifi_diagnostic_does_not_erase_configuration(self):
        for snapshot in (0, 1):
            with self.subTest(snapshot=snapshot):
                self.run_case('diagnostic', snapshot=snapshot)

    def test_v2_pack_uses_existing_source_bound_storage_transaction(self):
        self.run_case('version2_install', assets=('c.msp', 'd.msp'))


if __name__ == '__main__':
    unittest.main()
