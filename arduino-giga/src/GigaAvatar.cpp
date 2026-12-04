/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaAvatar.h"
#include "GigaMemory.h"
#include <mbed.h>
#include <string.h>
#include <limits.h>
struct OwnedImage { muse_avatar_image_t view; unsigned refs; uint8_t *bytes; const uint8_t *alpha; GigaAvatarOrigin origin;
    void (*release)(void *,const void *); void *releaseCtx; const void *token; };
static rtos::Mutex imageGuard;
static OwnedImage *current=nullptr;
static muse_avatar_source_t selection=MUSE_AVATAR_BUILTIN;
static uint32_t revision=0,epoch=0;
static const char *state="Waiting for avatar";
static void (*refreshHook)()=nullptr;
static bool (*filesHook)()=nullptr;
bool giga_avatar_publish(uint8_t *data,size_t bytes,int w,int h,bool alpha,uint32_t crc,GigaAvatarOrigin origin) {
    if(!data || w<1 || h<1 || w>MUSE_AVATAR_MAX_EDGE || h>MUSE_AVATAR_MAX_EDGE ||
       bytes!=(size_t)w*h*(alpha?3u:2u) || avatar_cache_crc(data,bytes)!=crc)return false;
    auto *image=static_cast<OwnedImage *>(giga_alloc(sizeof(OwnedImage)));
    if(!image)return false;
    memset(image,0,sizeof(*image));image->view.data={reinterpret_cast<uint16_t *>(data),w,h};
    image->refs=1;image->bytes=data;image->alpha=alpha?data+(size_t)w*h*2:nullptr;image->origin=origin;
    imageGuard.lock();if(++revision==0)++revision;image->view.revision=revision;
    OwnedImage *old=current;current=image;selection=MUSE_AVATAR_PERSONAL;if(++epoch==0)++epoch;
    state=origin==GigaAvatarOrigin::AuthenticatedSync?"SDK synced avatar":"Development still (not synced)";
    imageGuard.unlock();if(old)muse_avatar_release(&old->view);return true;
}
bool giga_avatar_publish_borrowed(const uint16_t *pixels,const uint8_t *alpha,int w,int h,GigaAvatarOrigin origin,
                                  void (*release)(void *,const void *),void *ctx,const void *token) {
    if(!pixels || !release || w<1 || h<1 || w>MUSE_AVATAR_MAX_EDGE || h>MUSE_AVATAR_MAX_EDGE)return false;
    auto *image=static_cast<OwnedImage *>(giga_alloc(sizeof(OwnedImage)));
    if(!image)return false;
    memset(image,0,sizeof(*image));image->view.data={const_cast<uint16_t *>(pixels),w,h};
    image->refs=1;image->alpha=alpha;image->origin=origin;image->release=release;image->releaseCtx=ctx;image->token=token;
    imageGuard.lock();if(++revision==0)++revision;image->view.revision=revision;
    OwnedImage *old=current;current=image;selection=MUSE_AVATAR_PERSONAL;if(++epoch==0)++epoch;
    state=origin==GigaAvatarOrigin::AuthenticatedSync?"SDK synced avatar":"Development still (not synced)";
    imageGuard.unlock();if(old)muse_avatar_release(&old->view);return true;
}
const char *giga_avatar_origin() {
    imageGuard.lock();const char *out=!current?"builtin":current->origin==GigaAvatarOrigin::AuthenticatedSync?"sdk_synced":"development_sideload";
    imageGuard.unlock();return out;
}
void giga_avatar_set_refresh(void (*fn)()) { imageGuard.lock();refreshHook=fn;imageGuard.unlock(); }
void giga_avatar_set_files(bool (*fn)()) { imageGuard.lock();filesHook=fn;imageGuard.unlock(); }
extern "C" {
void muse_avatar_start() {}
muse_avatar_source_t muse_avatar_source() { imageGuard.lock();auto s=selection;imageGuard.unlock();return s; }
void muse_avatar_select(muse_avatar_source_t s) { imageGuard.lock();selection=s;imageGuard.unlock();if(s==MUSE_AVATAR_PERSONAL)muse_avatar_refresh(); }
void muse_avatar_refresh() { imageGuard.lock();auto fn=refreshHook;if(!fn)state="Waiting for SDK pairing";imageGuard.unlock();if(fn)fn(); }
void muse_avatar_clear() {
    imageGuard.lock();OwnedImage *old=current;current=nullptr;selection=MUSE_AVATAR_BUILTIN;state="Waiting for avatar";if(++epoch==0)++epoch;
    imageGuard.unlock();if(old)muse_avatar_release(&old->view);
}
const char *muse_avatar_status() { imageGuard.lock();const char *s=state;imageGuard.unlock();return s; }
const muse_avatar_image_t *muse_avatar_acquire() {
    imageGuard.lock();OwnedImage *image=selection==MUSE_AVATAR_PERSONAL?current:nullptr;
    if(image && image->refs<UINT_MAX)++image->refs;else image=nullptr;
    imageGuard.unlock();return image?&image->view:nullptr;
}
void muse_avatar_release(const muse_avatar_image_t *view) {
    if(!view)return;
    auto *image=reinterpret_cast<OwnedImage *>(const_cast<muse_avatar_image_t *>(view));
    imageGuard.lock();bool last=image->refs && --image->refs==0;imageGuard.unlock();
    if(last) {
        if(image->release)image->release(image->releaseCtx,image->token);
        else giga_free(image->bytes);
        giga_free(image);
    }
}
const uint8_t *muse_avatar_image_alpha(const muse_avatar_image_t *view) {
    return view?reinterpret_cast<const OwnedImage *>(view)->alpha:nullptr;
}
void muse_avatar_pairing_changed() { muse_avatar_clear();muse_avatar_refresh(); }
uint32_t muse_avatar_content_epoch() { imageGuard.lock();uint32_t e=epoch;imageGuard.unlock();return e; }
bool muse_avatar_files_mount() { imageGuard.lock();auto fn=filesHook;imageGuard.unlock();return fn && fn(); }
}
