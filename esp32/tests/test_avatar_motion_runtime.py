# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Run the production worker with a virtual clock/decoder and real bounded packs."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_avatar_clips import clips
from test_muse_ptt_ui import LINK_GC
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
FAKES = r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
typedef void *TaskHandle_t;
typedef void *TimerHandle_t;
typedef unsigned TickType_t;
typedef int BaseType_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define pdPASS 1
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
#define MUSE_VIDEO_CODEC_H264 1
typedef enum {MUSE_MODE_BOOT,MUSE_MODE_IDLE,MUSE_MODE_LISTENING,MUSE_MODE_THINKING,MUSE_MODE_SPEAKING,MUSE_MODE_ERROR,MUSE_MODE_OFF} muse_mode_t;
typedef struct {muse_mode_t mode;float t,mode_t,level,happy,working;} muse_pose_t;
muse_mode_t muse_state_mode(float *time);
bool muse_state_asleep(void);
bool muse_voice_in_call(void);
int64_t esp_timer_get_time(void);
void *heap_caps_malloc(size_t bytes,unsigned caps);
void *heap_caps_calloc(size_t count,size_t bytes,unsigned caps);
void heap_caps_free(void *ptr);
size_t heap_caps_get_free_size(unsigned caps);
void vTaskDelay(TickType_t ticks);
void vTaskDeleteWithCaps(TaskHandle_t task);
BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,TaskHandle_t *task,int core,unsigned caps);
TimerHandle_t xTimerCreate(const char *name,TickType_t ticks,BaseType_t repeat,void *id,void (*fn)(TimerHandle_t));
BaseType_t xTimerStart(TimerHandle_t timer,TickType_t ticks);
BaseType_t xTimerStop(TimerHandle_t timer,TickType_t ticks);
bool muse_video_is_open(void);
'''
HARNESS = r'''
#include <assert.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include "motion.c"
static pthread_t worker_thread;
static void nap(void) {struct timespec ts={0,20000};nanosleep(&ts,NULL);}
/* 11 and 13: sync asks the worker to yield. 14: an upload begins from another task while a clip plays. */
#define YIELDS (scenario==11 || scenario==13 || scenario==26)
static int64_t clock_us=1000000,decode_cost=20000,starts[512],pause_start;
static int scenario,phase,pause_ticks,allocations,opens,closes,decoded;
static size_t heap_total,heap_used,heap_min_free=(size_t)-1;
/* The fake decoder's own accounting, as muse_vdec's: pictures plus per-macroblock and fixed state. */
static size_t fake_dec_bytes(int w,int h) {return (size_t)w*h*3+(size_t)(w/16)*(h/16)*192+8192;}
static unsigned frozen_revision;
static size_t free_sram=64*1024*1024;
static muse_avatar_source_t selected=MUSE_AVATAR_PERSONAL;
static muse_mode_t mode=MUSE_MODE_IDLE;
static void (*queued)(void *);
struct muse_vdec {int width,height;};
static uint8_t y_plane[240*240],uv_plane[120*120];
muse_mode_t muse_state_mode(float *time) {(void)time;return mode;}
bool muse_state_asleep(void) {return false;}
bool muse_voice_in_call(void) {return scenario==7 || scenario==12 || (scenario>=24 && scenario<=26) || (scenario>=28 && scenario<=31);}
static bool video_shown;   /* 19: the camera's view opened over the avatar (29: during a call's paced rest) */
static int64_t changed_at;static int decoded_at_change;   /* 29, 30: when the view changed mid-rest, and pictures by then */
static unsigned loaded_hidden;   /* 30: the pack still loaded while hidden */
static unsigned paced_from,skipped_from;   /* 31: frames and skipped pictures when sustained paced playback began */
bool muse_video_is_open(void) {return video_shown;}
int64_t esp_timer_get_time(void) {return clock_us;}
muse_avatar_source_t muse_avatar_source(void) {return selected;}
bool muse_avatar_personal_allowed(void) {return selected==MUSE_AVATAR_PERSONAL;}
void muse_avatar_release(const muse_avatar_image_t *image) {assert(image && image->release);image->release(image);}
bool muse_avatar_files_mount(void) {return true;}
bool muse_avatar_files_space(size_t bytes) {(void)bytes;return true;}
/* Scenarios 10, 11 and 13-15 count every byte against a fixed PSRAM total. */
static pthread_mutex_t heap_lock=PTHREAD_MUTEX_INITIALIZER;
static const muse_avatar_image_t *pinned;   /* 15: a reader holding a frame (a console export) */
static int64_t released_at,shown_after;static unsigned frames_at_release;
static void *counted_alloc(size_t bytes,bool zero) {
    size_t *head=malloc(bytes+sizeof(size_t));if(!head)return NULL;*head=bytes;
    if(zero)memset(head+1,0,bytes);
    pthread_mutex_lock(&heap_lock);
    allocations++;if(heap_total){heap_used+=bytes;size_t free_now=heap_total-heap_used;if(free_now<heap_min_free)heap_min_free=free_now;}
    pthread_mutex_unlock(&heap_lock);
    return head+1;
}
static int fail_frames;   /* 21: RGB frames a fragmented heap can't place */
void *heap_caps_malloc(size_t bytes,unsigned caps) {
    (void)caps;if(bytes==240*240*2 && fail_frames>0) {fail_frames--;return NULL;}
    void *p=counted_alloc(bytes,false);if(scenario==6 && bytes==240*240*2)clock_us+=100000;return p;}
void *heap_caps_calloc(size_t n,size_t bytes,unsigned caps) {(void)caps;return counted_alloc(n*bytes,true);}
void heap_caps_free(void *p) {
    if(p){size_t *head=(size_t *)p-1;pthread_mutex_lock(&heap_lock);allocations--;if(heap_total)heap_used-=*head;pthread_mutex_unlock(&heap_lock);free(head);}
}
/* Scenario 9: what a Waveshare 1.75C with the wake word has free once online. */
size_t heap_caps_get_free_size(unsigned caps) {
    if(caps==MUSE_SIMD_CAPS)return free_sram;
    pthread_mutex_lock(&heap_lock);size_t used=heap_used;pthread_mutex_unlock(&heap_lock);
    return heap_total?heap_total-used:scenario==4 && phase==1?32*1024:scenario==9?1300*1024:64*1024*1024;
}
muse_vdec_sps_t muse_vdec_sps_needs(const uint8_t *au,uint32_t len,muse_vdec_needs_t *out) {
    (void)au;(void)len;*out=(muse_vdec_needs_t){1,fake_dec_bytes(240,240)};return MUSE_VDEC_SPS_READ;
}
size_t muse_vdec_max_bytes(int w,int h,unsigned refs) {(void)refs;return fake_dec_bytes(w,h);}
void vTaskDeleteWithCaps(TaskHandle_t task) {assert(!task);}
static int upload_timer;   /* 14: the upload's expiry timer, never fired here */
TimerHandle_t xTimerCreate(const char *n,TickType_t t,BaseType_t r,void *id,void (*fn)(TimerHandle_t)) {(void)n;(void)t;(void)r;(void)id;(void)fn;return &upload_timer;}
BaseType_t xTimerStart(TimerHandle_t timer,TickType_t ticks) {(void)timer;(void)ticks;return pdPASS;}
BaseType_t xTimerStop(TimerHandle_t timer,TickType_t ticks) {(void)timer;(void)ticks;return pdPASS;}
BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,TaskHandle_t *task,int core,unsigned caps) {
    if(scenario==22) {
        size_t task_cost=stack+1024;  /* model a stack and task overhead */
        assert(free_sram>=task_cost && caps==MUSE_SIMD_CAPS);
        free_sram-=task_cost;
    }
    (void)name;(void)arg;(void)priority;(void)task;(void)stack;(void)core;assert((caps&MALLOC_CAP_INTERNAL) && !queued);queued=fn;return pdPASS;
}
muse_vdec_t *muse_vdec_open(uint8_t codec,int w,int h) {
    assert(codec==MUSE_VIDEO_CODEC_H264);opens++;
    muse_vdec_t *d=heap_total?heap_caps_malloc(fake_dec_bytes(w,h),0):malloc(sizeof(*d));
    assert(d);d->width=w;d->height=h;return d;
}
void muse_vdec_limit_refs(muse_vdec_t *d,unsigned refs) {assert(d && refs==1);}
bool muse_vdec_no_memory(const muse_vdec_t *d) {(void)d;return false;}
void muse_vdec_close(muse_vdec_t *d) {if(d){closes++;if(heap_total)heap_caps_free(d);else free(d);}}
muse_vdec_result_t muse_vdec_decode(muse_vdec_t *d,const uint8_t *data,uint32_t len,muse_pic_t *pic) {
    assert(d && data && len);assert(decoded<512);starts[decoded++]=clock_us;
    if(phase==3) {assert(s_frame && s_frame->view.revision==frozen_revision);phase=4;}
    clock_us+=decode_cost;memset(y_plane,128,sizeof(y_plane));memset(uv_plane,128,sizeof(uv_plane));
    *pic=(muse_pic_t){y_plane,uv_plane,uv_plane,d->width,d->width/2,d->width,d->height,0,NULL,0,0};return MUSE_VDEC_PICTURE;
}
void vTaskDelay(TickType_t ticks) {
    if(scenario==14) {nap();if(!pthread_equal(pthread_self(),worker_thread))return;}   /* the uploader's waits: real time only */
    clock_us+=(int64_t)ticks*1000;
    if(scenario==31) {   /* 31: every wait wakes up to 2 ms late, as on a core shared with Wi-Fi */
        static uint32_t jitter=12345;jitter=jitter*1103515245u+12345u;clock_us+=(int64_t)((jitter>>8)%2000u);
    }
    /* 26: sync yields mid call-playback, after speaking frames have shown. */
    if(scenario==26 && phase==1 && ticks==2 && atomic_load(&s_frames)>=6 && !atomic_load(&s_yields))atomic_fetch_add(&s_yields,1);   /* inside the pace wait */
    /* 29: the camera's view opens, 30: a view hides the avatar (its ticks stop), inside a call's paced rest (every
     * picture decoded is shown: none is waiting for its time). */
    if((scenario==29 || scenario==30) && phase==1 && ticks==2 && atomic_load(&s_frames)>=6 &&
       (unsigned)decoded==atomic_load(&s_frames) && !changed_at) {
        changed_at=clock_us;decoded_at_change=decoded;if(scenario==29)video_shown=true;
    }
    if(scenario==15 && !pinned && atomic_load(&s_frames)==3)pinned=muse_avatar_motion_acquire();
    if(scenario==15 && pinned && atomic_load(&s_frames)>=4 && atomic_load(&s_skipped)>=4) {
        muse_avatar_release(pinned);pinned=NULL;phase=2;released_at=clock_us;frames_at_release=atomic_load(&s_frames);
    }
    if(scenario==15 && released_at && !shown_after && atomic_load(&s_frames)>frames_at_release)shown_after=clock_us;
    if(scenario==10 && phase==1 && atomic_load(&s_frames)>=9) {atomic_store(&s_want,MUSE_CLIP_WORKING);phase=2;}
    if(scenario==16 && phase==2 && atomic_load(&s_pending)) {
        /* A frame made and waiting for its time counts too: stopping frees it with the rest. */
        size_t free_now=heap_caps_get_free_size(0),held=atomic_load(&s_held)+atomic_load(&s_pending);
        assert(s_frame);held+=sizeof(frame_t)+240*240*2;
        assert(muse_avatar_motion_frees(free_now+held) && !muse_avatar_motion_frees(free_now+held+1));
        phase=3;selected=MUSE_AVATAR_BUILTIN;
    }
    if(!phase && atomic_load(&s_frames)==3) {
        frozen_revision=s_frame->view.revision;phase=1;pause_start=clock_us;
        if(YIELDS && scenario!=26)atomic_fetch_add(&s_yields,1); /* sync asking, from its own task */
        if(scenario==19)video_shown=true;
        if(scenario==16) {
            /* Playing: what it holds is the pack, scratch and decoder, and stopping it frees that and the frame
             * it keeps on screen, no more. */
            size_t free_now=heap_caps_get_free_size(0),held=atomic_load(&s_held);
            assert(held==atomic_load(&s_loaded)+MUSE_AVATAR_FRAME_MAX+fake_dec_bytes(240,240));
            assert(s_frame);held+=sizeof(frame_t)+240*240*2;
            assert(!muse_avatar_motion_frees(free_now) && muse_avatar_motion_frees(free_now+1));
            assert(muse_avatar_motion_frees(free_now+held) && !muse_avatar_motion_frees(free_now+held+1));
            phase=2;
        }
        if(scenario==3 || scenario==7 || scenario==12 || (scenario>=24 && scenario!=28))mode=MUSE_MODE_SPEAKING;
        if(scenario==4)atomic_store(&s_want,MUSE_CLIP_WORKING);
        if(scenario==5)atomic_store(&s_installing,true);
    }
    if(phase==1 && scenario!=2 && scenario!=6 && scenario!=8 && scenario!=9 && scenario!=10 && !YIELDS && scenario<14) {
        assert(s_frame && s_frame->view.revision==frozen_revision);
        if(ticks==40 && scenario==0 && ++pause_ticks==3)phase=2;
        /* A voice call's speaking pause, well past the 5 s Settings hold: the
         * pack and decoder are still loaded, so a working turn starts at once. */
        if(scenario==7 && clock_us-pause_start>10000000) {assert(atomic_load(&s_loaded)>0 && opens==1);mode=MUSE_MODE_IDLE;phase=3;}
    }
    if(scenario==30 && changed_at)atomic_store(&s_last_ui,changed_at-201000);   /* hidden from the change on */
    else if(phase!=1 || scenario==2 || scenario==3 || scenario==4 || scenario==6 || scenario==7 || scenario==8 || scenario==9 || scenario==10 || YIELDS || (scenario>=12 && scenario!=19 && scenario!=22))atomic_store(&s_last_ui,clock_us);
    else atomic_store(&s_last_ui,clock_us-201000);
    if(atomic_load(&s_frames)>=6 && (scenario==0 || scenario==2 || scenario==6 || scenario==8 || scenario==9 || phase>=3))selected=MUSE_AVATAR_BUILTIN;
    if(scenario==10 && atomic_load(&s_frames)>=14)selected=MUSE_AVATAR_BUILTIN;
    if(YIELDS && scenario!=26 && phase>=2 && atomic_load(&s_frames)>=6)selected=MUSE_AVATAR_BUILTIN;
    if(scenario==26 && phase>=2 && atomic_load(&s_frames)>=10)selected=MUSE_AVATAR_BUILTIN;
    if(scenario==28 && atomic_load(&s_frames)>=6)selected=MUSE_AVATAR_BUILTIN;
    if(scenario==31 && phase==1 && !paced_from && atomic_load(&s_frames)>=10) {
        paced_from=atomic_load(&s_frames);skipped_from=atomic_load(&s_skipped);
    }
    if(scenario==31 && paced_from && atomic_load(&s_frames)>=paced_from+240)selected=MUSE_AVATAR_BUILTIN;
    if(scenario==29 && atomic_load(&s_frames)>=12)selected=MUSE_AVATAR_BUILTIN;   /* bounded, should video not stop it */
    if(scenario==30 && changed_at && clock_us-changed_at>2000000 && selected==MUSE_AVATAR_PERSONAL) {
        loaded_hidden=atomic_load(&s_loaded);selected=MUSE_AVATAR_BUILTIN;   /* 2 s hidden */
    }
    if(scenario==14 && atomic_load(&s_frames)>=40)selected=MUSE_AVATAR_BUILTIN;   /* bounded, should the upload not stop it */
    if(scenario==15 && phase==2 && atomic_load(&s_frames)>=10)selected=MUSE_AVATAR_BUILTIN;
    if((scenario==20 || scenario==21) && atomic_load(&s_frames)>=6)selected=MUSE_AVATAR_BUILTIN;
    if((scenario==24 || scenario==25) && atomic_load(&s_frames)>=9)selected=MUSE_AVATAR_BUILTIN;
}
static atomic_bool worker_go;   /* 14: the worker runs once its thread is known */
static void *worker_main(void *arg) {(void)arg;while(!atomic_load(&worker_go))nap();void (*fn)(void *)=queued;queued=NULL;fn(NULL);return NULL;}
static void start_worker(void) {
    muse_pose_t pose={.mode=mode,.happy=1};muse_avatar_motion_tick(&pose);
    assert(queued);void (*fn)(void *)=queued;queued=NULL;fn(NULL);
}
int main(int argc,char **argv) {
    assert(argc==2);scenario=atoi(argv[1]);if(scenario==2 || scenario==24 || scenario==28)decode_cost=70000;
    if(scenario==8 || scenario==25)decode_cost=150000; /* over two frame intervals: decoding never catches up */
    if(scenario==31)decode_cost=90000;   /* an S3's decode in a call (~11 a second) */
    /* 10: barely room above the 512 KiB reserve for pack, decoder, frames and
     * scratch. 11: a 1.75C online, where playback leaves sync under its
     * 1 MiB reserve until the worker yields. */
    if(scenario==10)heap_total=512*1024+fake_dec_bytes(240,240)+2*(240*240*2+64)+32768+8192;
    if(scenario==11)heap_total=1300*1024;
    /* 13: room to play, but once yielded the kept frame alone leaves sync under its reserve. */
    if(scenario==13)heap_total=1100*1024;
    /* 14: a 700 KiB upload fits once the clip stops, not while it plays. */
    if(scenario==14)heap_total=1536*1024;
    /* 15: scenario 10's room, with a reader pinning a frame mid-clip. */
    if(scenario==15)heap_total=512*1024+fake_dec_bytes(240,240)+2*(240*240*2+64)+32768+8192;
    /* 16: a 1.75C online, as 11. */
    if(scenario==16)heap_total=1300*1024;
    if(scenario==28)mode=MUSE_MODE_LISTENING;   /* tick must start the worker in a call */
    uint8_t key[32]={0};muse_avatar_motion_bind(key,key);
    if(scenario==21) {
        /* A good clip whose frame a fragmented heap can't place once: tried again later, not failed for good. */
        fail_frames=1;
        start_worker();
        assert(!atomic_load(&s_failed) && !atomic_load(&s_running) && atomic_load(&s_retry_after)>clock_us && !fail_frames);
        clock_us=atomic_load(&s_retry_after);start_worker();
        assert(atomic_load(&s_frames)>=6 && !atomic_load(&s_failed));
        puts("PASS a frame without room is tried again");return 0;
    }
    if(scenario==20) {
        /* Too little memory to load a good pack (a voice note's recording holds it): tried again later, not
         * failed for good; once there's room it plays. */
        heap_total=512*1024+64;
        start_worker();
        assert(!atomic_load(&s_failed) && !atomic_load(&s_running) && atomic_load(&s_retry_after)>clock_us && !allocations);
        heap_total=0;clock_us=atomic_load(&s_retry_after);start_worker();
        assert(atomic_load(&s_frames)>=6 && !atomic_load(&s_failed) && !allocations);
        puts("PASS a pack without room is tried again");return 0;
    }
    if(scenario==18) {
        /* A frame kept with the clip stopped (counted heap): it's room a yield can give, so a caller short of
         * that much asks for it, gets it, and one short of more doesn't ask. */
        heap_total=1100*1024;
        muse_pic_t pic={y_plane,uv_plane,uv_plane,240,120,240,240,0,NULL,0,0};
        portENTER_CRITICAL(&s_guard);unsigned epoch=s_epoch;portEXIT_CRITICAL(&s_guard);
        bool no_room;publish(make_frame(&pic,240,240,0,epoch,&no_room));
        size_t free_now=heap_caps_get_free_size(0),frame=sizeof(frame_t)+240*240*2;
        assert(!muse_avatar_motion_frees(free_now) && muse_avatar_motion_frees(free_now+frame));
        assert(!muse_avatar_motion_frees(free_now+frame+1));
        assert(!muse_avatar_motion_drop_frame());   /* not without a yield */
        assert(muse_avatar_motion_yield(true) && muse_avatar_motion_drop_frame());
        assert(!s_frame && !allocations && heap_caps_get_free_size(0)==free_now+frame);
        assert(muse_avatar_motion_yield(false));
        puts("PASS a kept frame is room a yield gives");return 0;
    }
    if(scenario==17) {
        /* A frame kept for the pack in place; a new pack (or none) means it can't be shown again, so it goes at
         * once rather than holding room the new pack's clips need. */
        muse_pic_t pic={y_plane,uv_plane,uv_plane,240,120,240,240,0,NULL,0,0};
        portENTER_CRITICAL(&s_guard);unsigned epoch=s_epoch;portEXIT_CRITICAL(&s_guard);
        bool no_room;publish(make_frame(&pic,240,240,0,epoch,&no_room));
        const muse_avatar_image_t *shown=muse_avatar_motion_acquire();assert(shown && allocations==2);muse_avatar_release(shown);
        muse_avatar_motion_clear();
        assert(!s_frame && !allocations && !muse_avatar_motion_acquire());
        puts("PASS a new pack lets the old frame go");return 0;
    }
    if(scenario==14) {
        /* The upload begins on its own task while the clip plays: it stops the clip, stages, and the clip stays
         * stopped while installing. */
        muse_pose_t pose={.mode=mode,.happy=1};muse_avatar_motion_tick(&pose);assert(queued);
        pthread_t t;assert(!pthread_create(&t,NULL,worker_main,NULL));worker_thread=t;atomic_store(&worker_go,true);
        while(atomic_load(&s_frames)<3)nap();
        assert(heap_caps_get_free_size(0)<700*1024+RESERVE);   /* playing: no room yet */
        assert(muse_avatar_motion_install_begin(700*1024));
        pthread_join(t,NULL);
        assert(!atomic_load(&s_running) && atomic_load(&s_installing) && !atomic_load(&s_yields));
        muse_pose_t idle={.mode=MUSE_MODE_IDLE,.happy=1};muse_avatar_motion_tick(&idle);assert(!queued);
        muse_avatar_motion_install_abort();assert(!atomic_load(&s_installing));
        muse_avatar_motion_enable(false);assert(!allocations);
        puts("PASS upload stops a playing clip");return 0;
    }
    start_worker();assert(opens==closes && !atomic_load(&s_running));
    if(scenario==0) {assert(pause_ticks==3 && opens==1 && decoded==6 && !s_frame && !allocations);}
    if(scenario==2) {assert(decoded==6 && starts[1]-starts[0]<80000 && atomic_load(&s_late)>0 && !allocations);}
    if(scenario==6) {assert(decoded>6 && atomic_load(&s_skipped)>0 && !allocations);}
    if(scenario==7) {assert(opens==1 && decoded==6 && !s_frame && !allocations);}
    /* Still shows pictures, every other one here, instead of skipping them all. */
    if(scenario==8) {assert(atomic_load(&s_frames)>=6 && atomic_load(&s_skipped)>0 && decoded<20 && !allocations);}
    /* 1.3 MB free: room for a 240 px decoder above the reserve, so it plays. */
    if(scenario==9) {assert(atomic_load(&s_frames)>=6 && !atomic_load(&s_failed) && !allocations);}
    /* Counted heap across a loop end and an idle-to-working switch: no freeze,
     * no pack reload, and free PSRAM never dips under the 512 KiB reserve. */
    if(scenario==10) {assert(atomic_load(&s_frames)>=14 && opens>=3 && !atomic_load(&s_failed) && heap_min_free>=512*1024 && !allocations);}
    if(scenario==13) {
        /* Yielded, the kept frame alone leaves sync's 8 KB identity request short of its 1 MiB reserve: sync
         * asks for that frame too, the still shows, and the request fits. Not while playing. */
        assert(muse_avatar_motion_yield(true) && s_frame && heap_caps_get_free_size(0)<1024*1024+8192);
        assert(muse_avatar_motion_drop_frame());
        assert(!muse_avatar_motion_acquire() && !allocations && heap_caps_get_free_size(0)>1024*1024+8192);
        assert(!muse_avatar_motion_drop_frame());
        assert(muse_avatar_motion_yield(false) && muse_avatar_motion_yield(false));phase=2;start_worker();
        assert(atomic_load(&s_frames)>=6 && !allocations);
    }
    /* A reader pinning a frame: no third frame under the floor; the skipped slots pass on time, so pictures
     * resume within a frame or two of it letting go, not after the time those slots would have taken. */
    if(scenario==15) {
        assert(atomic_load(&s_frames)>=10 && atomic_load(&s_skipped)>=4 && heap_min_free>=512*1024 && !allocations);
        assert(shown_after && shown_after-released_at<=2*(1000000/16));   /* the test pack plays at 16 fps */
    }
    if(scenario==11) {
        /* Yielded: decoder, pack and scratch released, one frame retained, and
         * sync's 8 KB identity request fits above its 1 MiB reserve again. */
        assert(s_frame && atomic_load(&s_loaded)==0 && allocations==2);
        assert(muse_avatar_motion_yield(true));
        assert(heap_caps_get_free_size(0)>1024*1024+8192);
        void *identity=heap_caps_malloc(8192,0);assert(identity && heap_caps_get_free_size(0)>=1024*1024);
        heap_caps_free(identity);
        assert(muse_avatar_motion_yield(false) && muse_avatar_motion_yield(false));phase=2;start_worker();
        assert(atomic_load(&s_frames)>=6 && !allocations);
    }
    /* The camera's view over the avatar: the pack and decoder go at once, not after the 5 s hold. */
    if(scenario==19) {assert(s_frame && atomic_load(&s_loaded)==0 && clock_us-pause_start<1000000 && opens==closes);}
    /* A call pause past the 60 s hold releases the pack and decoder. */
    if(scenario==12) {assert(s_frame && atomic_load(&s_loaded)==0 && decoded==3 && clock_us-pause_start>60000000);}
    /* Opt-in call playback (built with CONFIG_MUSE_AVATAR_CALL_PLAYBACK): speaking in a call
     * keeps decoding, starts paced at 8 fps on a 16 fps pack, every picture decoded. */
    if(scenario==24) {assert(atomic_load(&s_frames)>=9 && (unsigned)decoded==atomic_load(&s_frames) && !atomic_load(&s_skipped) && starts[5]-starts[4]>=125000 && starts[6]-starts[5]>=125000 && !allocations);}
    /* A decode slower than the pace still rests at least 20 ms before the next start. */
    if(scenario==25) {assert(atomic_load(&s_frames)>=9 && starts[7]-starts[6]>=170000 && starts[8]-starts[7]>=170000 && !allocations);}
    /* Sync yield during call playback: worker steps aside, then resumes. */
    if(scenario==26) {
        /* Yielded mid-playback: decoder, pack and scratch gone, one frame kept. */
        assert(s_frame && atomic_load(&s_loaded)==0 && allocations==2 && atomic_load(&s_frames)==6 && decoded==6);
        unsigned before=atomic_load(&s_frames);
        /* Resume while still speaking in the call: tick restarts the worker. */
        assert(muse_avatar_motion_yield(false));phase=2;start_worker();
        assert(atomic_load(&s_frames)>=before+3 && atomic_load(&s_frames)>=10 && !allocations);
    }
    /* The camera's view opening inside a call's paced rest: the worker stops there, with the pack and decoder
     * gone and one frame kept, and decodes no picture after it. */
    if(scenario==29) {assert(changed_at && decoded==decoded_at_change && s_frame && atomic_load(&s_loaded)==0 &&
                             opens==closes && clock_us-changed_at<10000 && allocations==2);}
    /* A view hiding the avatar inside the rest: no picture is taken; it pauses as any hidden view in a call
     * does, the pack and decoder kept. */
    if(scenario==30) {assert(changed_at && decoded==decoded_at_change && loaded_hidden>0 && !allocations);}
    /* Sustained paced speaking (240 pictures, about 30 s) with late wake-ups: the pace is the timeline, so the
     * lateness never piles up into skipped pictures (a frozen avatar). */
    if(scenario==31) {assert(paced_from && atomic_load(&s_frames)>=paced_from+240 &&
                             atomic_load(&s_skipped)==skipped_from && !allocations);}
    /* Listening in a call from stopped: tick starts paced playback. */
    if(scenario==28) {assert(atomic_load(&s_frames)>=6 && starts[2]-starts[1]>=125000 && starts[3]-starts[2]>=125000 && !allocations);}
    if(scenario==4) {
        assert(s_frame && atomic_load(&s_retry_after)>clock_us && decoded==3);
        muse_avatar_motion_enable(false);assert(!s_frame && !allocations);
    }
    if(scenario==22) {
        /* Resume with a retained frame. Do not repeatedly start a worker
         * during a transfer, even if enough PSRAM is available. */
        assert(s_frame && decoded==3 && opens==1);
        muse_pose_t pose={.mode=MUSE_MODE_IDLE};
        phase=3;
        free_sram=48*1024-1;
        muse_avatar_motion_tick(&pose);
        assert(!queued && !atomic_load(&s_failed));
        free_sram=54*1024;
        muse_avatar_motion_tick(&pose);
        assert(!queued);
        clock_us+=1000001;
        muse_avatar_motion_tick(&pose);
        assert(queued && free_sram<48*1024);

        /* Another task can consume SRAM between admission and decode. */
        free_sram=40*1024-1;
        void (*fn)(void *)=queued;queued=NULL;fn(NULL);
        assert(opens==1 && s_frame && !atomic_load(&s_failed));
        free_sram=54*1024;
        assert(atomic_load(&s_retry_after)>clock_us);
        clock_us=atomic_load(&s_retry_after);
        start_worker();
        assert(decoded==6 && opens==2 && opens==closes && !s_frame && !allocations);
    }
    if(scenario==1 || scenario==3 || scenario==5 || scenario==27) {
        assert(s_frame && s_frame->view.revision==frozen_revision && atomic_load(&s_loaded)==0);
        const muse_avatar_image_t *held=muse_avatar_motion_acquire();assert(held==&s_frame->view);muse_avatar_release(held);
        if(scenario==3 || scenario==5 || scenario==27) {
            muse_pose_t voice={.mode=(scenario==3 || scenario==27)?MUSE_MODE_SPEAKING:MUSE_MODE_IDLE};muse_avatar_motion_tick(&voice);assert(!queued && s_frame);
            atomic_store(&s_installing,false);
            mode=MUSE_MODE_IDLE;phase=3;start_worker();assert(!s_frame && !allocations && opens==closes);
        } else {
            atomic_store(&s_want,MUSE_CLIP_WORKING); /* retained frame bridges a new clip's warm-up */
            held=muse_avatar_motion_acquire();assert(held);
            muse_avatar_motion_bind(NULL,NULL);assert(!muse_avatar_motion_acquire() && allocations==2);
            muse_avatar_release(held);assert(!allocations); /* pinned reader outlives invalidation */
        }
    }
    puts("PASS motion worker: continuity, bounded retention, pinned lifetime, voice suspension, call hold, slow-decode output, no added late-frame delay");
}
'''

BUILTIN = r"""
#include <assert.h>
#include <string.h>
#include "motion.c"
/* The symbols ESP-IDF's EMBED_FILES makes for avatar_motion.mav. */
__asm__(".data\n.globl _binary_avatar_motion_mav_start\n_binary_avatar_motion_mav_start:\n.incbin \"" PACK "\"\n"
        ".globl _binary_avatar_motion_mav_end\n_binary_avatar_motion_mav_end:\n.byte 0\n.text\n");
static int64_t clock_us=1000000;
static int allocations,decoded,mounts;
struct muse_vdec {int width,height;};
static uint8_t y_plane[240*240],uv_plane[120*120];
static void (*queued)(void *);
static muse_avatar_source_t selected=MUSE_AVATAR_PERSONAL;
muse_mode_t muse_state_mode(float *time) {(void)time;return MUSE_MODE_IDLE;}
bool muse_state_asleep(void) {return false;}
bool muse_voice_in_call(void) {return false;}
int64_t esp_timer_get_time(void) {return clock_us;}
muse_avatar_source_t muse_avatar_source(void) {return selected;}
bool muse_avatar_personal_allowed(void) {return selected==MUSE_AVATAR_PERSONAL;}
bool muse_avatar_files_mount(void) {mounts++;return true;}
bool muse_avatar_files_space(size_t bytes) {(void)bytes;return true;}
void *heap_caps_malloc(size_t bytes,unsigned caps) {(void)caps;void *p=malloc(bytes);if(p)allocations++;return p;}
void *heap_caps_calloc(size_t n,size_t bytes,unsigned caps) {(void)caps;void *p=calloc(n,bytes);if(p)allocations++;return p;}
void heap_caps_free(void *p) {if(p){allocations--;free(p);}}
size_t heap_caps_get_free_size(unsigned caps) {(void)caps;return 64*1024*1024;}
void vTaskDeleteWithCaps(TaskHandle_t task) {(void)task;}
BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,TaskHandle_t *task,int core,unsigned caps) {
    (void)name;(void)stack;(void)arg;(void)priority;(void)task;(void)core;(void)caps;queued=fn;return pdPASS;
}
muse_vdec_t *muse_vdec_open(uint8_t codec,int w,int h) {(void)codec;muse_vdec_t *d=malloc(sizeof(*d));assert(d);d->width=w;d->height=h;return d;}
void muse_vdec_limit_refs(muse_vdec_t *d,unsigned refs) {(void)d;(void)refs;}
bool muse_vdec_no_memory(const muse_vdec_t *d) {(void)d;return false;}
void muse_vdec_close(muse_vdec_t *d) {free(d);}
muse_vdec_result_t muse_vdec_decode(muse_vdec_t *d,const uint8_t *data,uint32_t len,muse_pic_t *pic) {
    assert(d && data && len);decoded++;clock_us+=20000;
    *pic=(muse_pic_t){y_plane,uv_plane,uv_plane,d->width,d->width/2,d->width,d->height,0,NULL,0,0};return MUSE_VDEC_PICTURE;
}
void vTaskDelay(TickType_t ticks) {clock_us+=(int64_t)ticks*1000;atomic_store(&s_last_ui,clock_us);if(decoded>=6)selected=MUSE_AVATAR_BUILTIN;}
muse_vdec_sps_t muse_vdec_sps_needs(const uint8_t *au,uint32_t len,muse_vdec_needs_t *out) {(void)au;(void)len;*out=(muse_vdec_needs_t){1,0};return MUSE_VDEC_SPS_NONE;}
size_t muse_vdec_max_bytes(int w,int h,unsigned refs) {(void)refs;return (size_t)w*h*3;}
int main(int argc,char **argv) {
    assert(argc==2);bool valid=atoi(argv[1]);
    /* Any paired binding and source: the built-in pack names neither. */
    uint8_t source[32],binding[32];memset(source,0xA5,32);memset(binding,0x5A,32);
    muse_pose_t pose={.mode=MUSE_MODE_IDLE,.happy=1};
    muse_avatar_motion_tick(&pose);assert(!queued); /* unpaired: nothing starts */
    muse_avatar_motion_bind(source,binding);muse_avatar_motion_tick(&pose);
    assert(queued);queued(NULL);
    /* Never the installed pack: no files access either way. */
    assert(!mounts && !allocations && !atomic_load(&s_running));
    if(valid) assert(decoded>=6 && !atomic_load(&s_failed));
    else assert(!decoded && atomic_load(&s_failed)); /* refused before the decoder sees a byte */
    puts("PASS built-in pack");
}
"""

def stage_motion(stage):
    """The production worker with fake platform headers, as motion.c in stage. The empty
    pack setting is what Kconfig writes by default: nothing may depend on optimization to
    drop the built-in pack's symbols (GCC keeps them at -O0)."""
    (stage / 'fakes.h').write_text(FAKES)
    for name in ('muse_pixel.h', 'muse_state.h', 'muse_voice.h', 'muse_vstream.h', 'muse_video.h', 'esp_heap_caps.h', 'esp_timer.h',
                 'freertos/FreeRTOS.h', 'freertos/task.h', 'freertos/timers.h', 'freertos/idf_additions.h'):
        path = stage / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "fakes.h"\n')
    for name in ('muse_avatar_motion.h', 'muse_avatar.h', 'muse_avatar_render.h', 'muse_avatar_pack.h', 'muse_vdec.h', 'muse_mem.h'):
        shutil.copyfile(MUSE / name, stage / name)
    (stage / 'sdkconfig.h').write_text('#define CONFIG_MUSE_AVATAR_ANIMATIONS 1\n#define CONFIG_MUSE_AVATAR_ANIMATIONS_PACK ""\n')
    source = (MUSE / 'muse_avatar_motion.c').read_text().replace('"/files/.muse-avatar-v1/motion.dat"', '"' + str(stage / 'pack.dat') + '"')
    source = source.replace('"/files/.muse-avatar-v1/motion.tmp"', '"' + str(stage / 'pack.tmp') + '"')
    (stage / 'motion.c').write_text(source)

class AvatarMotionRuntime(unittest.TestCase):
    def test_worker_transitions_and_frame_pacing(self):
        self.run_worker(False, range(22))

    def test_s3_18_resume_with_limited_internal_ram(self):
        self.run_worker(True, [22])

    def run_worker(self, s3_18, scenarios):
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            stage_motion(stage)
            if s3_18:
                with (stage / 'sdkconfig.h').open('a') as f:
                    f.write('#define CONFIG_MUSE_BOARD_WAVESHARE_S3_18 1\n')
            (stage / 'test.c').write_text(HARNESS)
            unit = b'\x00\x00\x00\x01\x09\x10\x00\x00\x01\x65abc'
            pack = bytes(32) + clips.make_pack(bytes(32), {'idle': [unit] * 8, 'working': [unit] * 8})
            exe = str(stage / 'motion')
            subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-D_POSIX_C_SOURCE=200809L',
                '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-ffunction-sections', '-fdata-sections', *LINK_GC,
                *sanitizer_flags(), '-DCONFIG_MUSE_VIDEO=1', '-I', tmp, str(stage / 'test.c'), str(MUSE / 'muse_avatar_pack.c'),
                '-o', exe], check=True)
            for scenario in scenarios:
                with self.subTest(scenario=scenario):
                    (stage / 'pack.dat').write_bytes(pack)   # each starts with the pack installed (17 clears it)
                    subprocess.run([exe, str(scenario)], check=True, timeout=10,
                        env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1'})

    def test_call_playback_opt_in(self):
        """CONFIG_MUSE_AVATAR_CALL_PLAYBACK: paced speaking playback, slow-decode rest,
        sync yield during it, a voice note (not in a call) still pausing, a video view
        or a hidden view inside the paced rest taking no further picture, and sustained
        paced playback with late wake-ups skipping no picture."""
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            stage_motion(stage)
            (stage / 'test.c').write_text(HARNESS)
            unit = b'\x00\x00\x00\x01\x09\x10\x00\x00\x01\x65abc'
            pack = bytes(32) + clips.make_pack(bytes(32), {'idle': [unit] * 8, 'working': [unit] * 8})
            exe = str(stage / 'motion')
            subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-D_POSIX_C_SOURCE=200809L',
                '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-ffunction-sections', '-fdata-sections', *LINK_GC,
                *sanitizer_flags(), '-DCONFIG_MUSE_VIDEO=1', '-DCONFIG_MUSE_AVATAR_CALL_PLAYBACK=1', '-I', tmp,
                str(stage / 'test.c'), str(MUSE / 'muse_avatar_pack.c'), '-o', exe], check=True)
            for scenario in (24, 25, 26, 27, 28, 29, 30, 31):
                with self.subTest(scenario=scenario):
                    (stage / 'pack.dat').write_bytes(pack)
                    subprocess.run([exe, str(scenario)], check=True, timeout=10,
                        env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1'})

    def test_built_in_pack(self):
        """CONFIG_MUSE_AVATAR_ANIMATIONS_PACK: plays for any paired binding, never reads the
        installed pack, and a corrupt one is refused before decoding."""
        unit = b'\x00\x00\x00\x01\x09\x10\x00\x00\x01\x65abc'
        good = clips.make_pack(bytes(32), {'idle': [unit] * 8, 'working': [unit] * 8})
        for valid, pack in ((1, good), (0, good[:-1] + bytes([good[-1] ^ 1]))):
            with self.subTest(valid=valid), tempfile.TemporaryDirectory() as tmp:
                stage = Path(tmp)
                stage_motion(stage)
                (stage / 'test.c').write_text(BUILTIN)
                (stage / 'built-in.mav').write_bytes(pack)
                exe = str(stage / 'motion')
                subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-D_POSIX_C_SOURCE=200809L',
                    '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-ffunction-sections', '-fdata-sections', *LINK_GC,
                    *sanitizer_flags(), '-DMUSE_AVATAR_BUILTIN_PACK=1', '-DPACK="%s"' % (stage / 'built-in.mav'),
                    '-I', tmp, str(stage / 'test.c'), str(MUSE / 'muse_avatar_pack.c'), '-o', exe], check=True)
                subprocess.run([exe, str(valid)], check=True, timeout=10,
                    env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1'})
