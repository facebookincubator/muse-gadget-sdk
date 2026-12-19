/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "muse_theme.h"
#if CONFIG_MUSE_UI_THEME
#include "muse_settings.h"
#include <stdatomic.h>
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#endif
_Static_assert(MUSE_THEME_LIGHT < 4, "mode fits in 2 bits");
/* s_state packs (request_seq << 2) | mode so a newer request is saved
 * even when its value matches the panel default. */
static atomic_uint s_state,s_done,s_hint,s_epoch=1;
static atomic_int s_error;
static atomic_bool s_saving;
static bool theme_pending(void) {
    unsigned state=atomic_load(&s_state);
    return (state&~3u)!=atomic_load(&s_done);
}
void muse_theme_start(void) {
    unsigned mode=(unsigned)muse_settings_theme()&3u;
    unsigned cur=atomic_load(&s_state);
    for(;;) {
        unsigned next=(cur&~3u)|mode;
        if(atomic_compare_exchange_weak(&s_state,&cur,next)) {
            if((cur&3u)!=mode)atomic_fetch_add(&s_epoch,1);
            break;
        }
    }
}
muse_theme_mode_t muse_theme_mode(void) {return (muse_theme_mode_t)(atomic_load(&s_state)&3u);}
uint32_t muse_theme_hint(void) {return atomic_load(&s_hint);}
uint32_t muse_theme_epoch(void) {return atomic_load(&s_epoch);}
int muse_theme_save_error(void) {return atomic_load(&s_error);}
void muse_theme_set_hint(bool valid,uint32_t rgb) {
    unsigned hint=valid?(0x1000000u|(rgb&0xffffff)):0;
    if(atomic_exchange(&s_hint,hint)!=hint)atomic_fetch_add(&s_epoch,1);
}
static void kick(void);
static void save_mode(void *unused) {
    (void)unused;
    for(;;) {
        unsigned req=atomic_load(&s_state);
        if((req&~3u)==atomic_load(&s_done))break;
        unsigned wanted=req&3u;
        esp_err_t error=muse_settings_set_theme((muse_theme_mode_t)wanted);
        atomic_store(&s_error,error);
        atomic_store(&s_done,req&~3u);
        if(error!=ESP_OK) {
            unsigned cur=req;
            unsigned fallback=(unsigned)muse_settings_theme()&3u;
            unsigned rolled=(req&~3u)|fallback;
            if(atomic_compare_exchange_strong(&s_state,&cur,rolled) && wanted!=fallback)atomic_fetch_add(&s_epoch,1);
            break;
        }
        if((atomic_load(&s_state)&~3u)==(req&~3u))break;
    }
    atomic_store(&s_saving,false);
    if(theme_pending())kick();
#ifdef ESP_PLATFORM
    vTaskDeleteWithCaps(NULL);
#endif
}
static void kick(void) {
    for(;;) {
        bool expected=false;
        if(!atomic_compare_exchange_strong(&s_saving,&expected,true))return;
        if(!theme_pending()) {
            atomic_store(&s_saving,false);
            if(!theme_pending())return;
            continue;
        }
#ifdef ESP_PLATFORM
        if(xTaskCreateWithCaps(save_mode,"muse_theme",4096,NULL,2,NULL,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)==pdPASS)return;
        atomic_store(&s_error,ESP_ERR_NO_MEM);
        unsigned cur=atomic_load(&s_state);
        for(;;) {
            unsigned fallback=(unsigned)muse_settings_theme()&3u;
            unsigned rolled=(cur&~3u)|fallback;
            if(atomic_compare_exchange_weak(&s_state,&cur,rolled)) {
                atomic_store(&s_done,cur&~3u);
                if((cur&3u)!=fallback)atomic_fetch_add(&s_epoch,1);
                break;
            }
        }
        atomic_store(&s_saving,false);
        if(!theme_pending())return;
#else
        save_mode(NULL);
        return;
#endif
    }
}
void muse_theme_request_mode(muse_theme_mode_t mode) {
    if(mode<MUSE_THEME_AUTO || mode>MUSE_THEME_LIGHT)return;
    unsigned cur=atomic_load(&s_state);
    for(;;) {
        unsigned next=((cur+4u)&~3u)|(unsigned)mode;
        if(atomic_compare_exchange_weak(&s_state,&cur,next)) {
            if((cur&3u)!=(unsigned)mode)atomic_fetch_add(&s_epoch,1);
            break;
        }
    }
    kick();
}
#endif
