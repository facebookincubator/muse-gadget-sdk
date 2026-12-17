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
#include "muse_pixel_art.h"
#include <string.h>

static uint16_t u16(const uint8_t *p) { return (uint16_t)((unsigned)p[0] | (unsigned)p[1] << 8); }
static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
uint32_t muse_pixel_crc_append(uint32_t previous,const void *data,size_t size) {
    const uint8_t *bytes = data;
    uint32_t crc = ~previous;
    while (size--) {
        crc ^= *bytes++;
        for (unsigned i=0;i<8;i++) crc=(crc>>1) ^ (0xedb88320u & (0u-(crc&1u)));
    }
    return ~crc;
}
uint32_t muse_pixel_pack_crc(const void *data,size_t size) {return muse_pixel_crc_append(0,data,size);}
bool muse_pixel_pack_parse(const uint8_t *data, size_t size, muse_pixel_pack_t *out) {
    if (!data || !out || size<64 || size>MUSE_PIXEL_PACK_MAX || u32(data+8)!=size ||
        u16(data+18)!=0 || u32(data+20)!=MUSE_PIXEL_CAPABILITIES ||
        u32(data+60)!=muse_pixel_pack_crc(data,60) ||
        u32(data+56)!=muse_pixel_pack_crc(data+64,size-64)) return false;
    unsigned width=u16(data+12), height=u16(data+14), colors=u16(data+16);
    if (width<16 || width>MUSE_PIXEL_EDGE_MAX || height<16 || height>MUSE_PIXEL_EDGE_MAX) return false;
    size_t pixels=(size_t)width*height;
    /* Parsed in place (the pack is about 1.1 KB, too big for a console task's stack twice over): *out is
     * only the pack when this returns true. */
    memset(out,0,sizeof(*out));
    out->data=data;out->source_key=data+24;out->size=size;out->width=(uint16_t)width;out->height=(uint16_t)height;
    if (!memcmp(data,"MSPIX01\0",8)) {
        if (!colors || colors>MUSE_PIXEL_PALETTE_MAX || size!=64+2*colors+2*pixels) return false;
        const uint8_t *palette=data+64, *indices=palette+2*colors, *alpha=indices+pixels;
        bool visible=false;
        for (size_t i=0;i<pixels;i++) {
            if (indices[i]>=colors) return false;
            visible |= alpha[i]!=0;
        }
        if (!visible) return false;
        out->palette=palette;out->indices=indices;out->alpha=alpha;
        out->colors=(uint16_t)colors;out->format=1;
        return true;
    }
    if (memcmp(data,"MSPIX02\0",8) || !colors || colors>MUSE_PIXEL_ACTIONS_MAX) return false;
    out->format=2;out->action_count=(uint16_t)colors;
    size_t off=64;unsigned total_frames=0;uint16_t coverage=0;
    for (unsigned i=0;i<colors;i++) {
        if (size-off<8) return false;
        unsigned id=u16(data+off),flags=u16(data+off+2),frames=u16(data+off+4),reserved=u16(data+off+6);
        off+=8;
        if (id>=MUSE_PIXEL_ACTIONS_MAX || flags>1 || !frames ||
            frames>MUSE_PIXEL_ACTION_FRAMES_MAX || reserved || (coverage&(1u<<id)) ||
            total_frames+frames>MUSE_PIXEL_FRAMES_MAX || (id==MUSE_PIXEL_ACTION_IDLE && flags!=1)) return false;
        muse_pixel_action_t *action=&out->action[id];
        action->first_frame=(uint16_t)total_frames;action->frame_count=(uint16_t)frames;action->loop=flags==1;
        coverage|=(uint16_t)(1u<<id);
        for (unsigned f=0;f<frames;f++) {
            if (size-off<12) return false;
            unsigned duration=u16(data+off),frame_colors=u16(data+off+2);
            uint32_t bytes=u32(data+off+4),checksum=u32(data+off+8);off+=12;
            size_t expected=2u*(size_t)frame_colors+2u*pixels;
            if (duration<MUSE_PIXEL_FRAME_MIN_MS || duration>MUSE_PIXEL_FRAME_MAX_MS ||
                !frame_colors || frame_colors>MUSE_PIXEL_PALETTE_MAX || bytes!=expected ||
                bytes>size-off || action->duration_ms>MUSE_PIXEL_ACTION_MAX_MS-duration ||
                checksum!=muse_pixel_pack_crc(data+off,bytes)) return false;
            const uint8_t *palette=data+off,*indices=palette+2*frame_colors,*alpha=indices+pixels;
            bool visible=false;
            for (size_t px=0;px<pixels;px++) {
                if (indices[px]>=frame_colors) return false;
                visible|=alpha[px]!=0;
            }
            if (!visible) return false;
            out->frame[total_frames++]=(muse_pixel_frame_t){(uint32_t)off,(uint16_t)duration,(uint16_t)frame_colors};
            action->duration_ms+=duration;off+=bytes;
        }
    }
    if (off!=size || !(coverage&(1u<<MUSE_PIXEL_ACTION_IDLE))) return false;
    out->coverage=coverage;out->frame_count=(uint16_t)total_frames;
    muse_pixel_frame_view_t idle;
    if (!muse_pixel_pack_frame(out,MUSE_PIXEL_ACTION_IDLE,0,&idle)) return false;
    out->palette=idle.palette;out->indices=idle.indices;out->alpha=idle.alpha;out->colors=idle.colors;
    return true;
}

bool muse_pixel_pack_frame(const muse_pixel_pack_t *pack,unsigned action,unsigned frame,
                           muse_pixel_frame_view_t *out) {
    if (!pack || !out) return false;
    if (pack->format==1) {
        if (action!=MUSE_PIXEL_ACTION_IDLE || frame) return false;
        *out=(muse_pixel_frame_view_t){pack->palette,pack->indices,pack->alpha,pack->colors,0};
        return true;
    }
    if (pack->format!=2 || action>=MUSE_PIXEL_ACTIONS_MAX || !(pack->coverage&(1u<<action))) return false;
    const muse_pixel_action_t *clip=&pack->action[action];
    if (frame>=clip->frame_count || (unsigned)clip->first_frame+frame>=pack->frame_count) return false;
    const muse_pixel_frame_t *desc=&pack->frame[clip->first_frame+frame];
    const uint8_t *palette=pack->data+desc->offset,*indices=palette+2u*desc->colors;
    *out=(muse_pixel_frame_view_t){palette,indices,indices+(size_t)pack->width*pack->height,
                                   desc->colors,desc->duration_ms};
    return true;
}

static unsigned action_for_pose(const muse_pixel_pack_t *pack,const muse_pixel_pose_t *pose) {
    unsigned want=MUSE_PIXEL_ACTION_IDLE;
    switch (pose->mode) {
    case 0: want=MUSE_PIXEL_ACTION_BOOT;break;
    case 2: want=MUSE_PIXEL_ACTION_LISTENING;break;
    case 3: want=pose->working?MUSE_PIXEL_ACTION_WORKING:MUSE_PIXEL_ACTION_THINKING;break;
    case 4: want=MUSE_PIXEL_ACTION_SPEAKING;break;
    case 5: want=MUSE_PIXEL_ACTION_ERROR;break;
    case 6: want=MUSE_PIXEL_ACTION_OFF;break;
    default:
        if (pose->tap) want=MUSE_PIXEL_ACTION_TAP;
        else if (pose->happy) want=MUSE_PIXEL_ACTION_HAPPY;
        break;
    }
    if (pack->format!=2) return MUSE_PIXEL_ACTION_IDLE;
    if (want==MUSE_PIXEL_ACTION_WORKING && !(pack->coverage&(1u<<want)) &&
        (pack->coverage&(1u<<MUSE_PIXEL_ACTION_THINKING))) return MUSE_PIXEL_ACTION_THINKING;
    if (want==MUSE_PIXEL_ACTION_THINKING && !(pack->coverage&(1u<<want)) &&
        (pack->coverage&(1u<<MUSE_PIXEL_ACTION_WORKING))) return MUSE_PIXEL_ACTION_WORKING;
    if (want==MUSE_PIXEL_ACTION_TAP && !(pack->coverage&(1u<<want)) &&
        (pack->coverage&(1u<<MUSE_PIXEL_ACTION_HAPPY))) return MUSE_PIXEL_ACTION_HAPPY;
    if (want==MUSE_PIXEL_ACTION_HAPPY && !(pack->coverage&(1u<<want)) &&
        (pack->coverage&(1u<<MUSE_PIXEL_ACTION_TAP))) return MUSE_PIXEL_ACTION_TAP;
    return (pack->coverage&(1u<<want))?want:MUSE_PIXEL_ACTION_IDLE;
}

static unsigned frame_at_elapsed(const muse_pixel_pack_t *pack,unsigned action,uint32_t elapsed) {
    const muse_pixel_action_t *clip=&pack->action[action];
    if (clip->loop && clip->duration_ms) elapsed%=clip->duration_ms;
    else if (elapsed>=clip->duration_ms) return clip->frame_count-1;
    for (unsigned i=0;i<clip->frame_count;i++) {
        const muse_pixel_frame_t *frame=&pack->frame[clip->first_frame+i];
        if (elapsed<frame->duration_ms) return i;
        elapsed-=frame->duration_ms;
    }
    return clip->frame_count-1;
}

bool muse_pixel_playback_update(const muse_pixel_pack_t *pack,uint32_t revision,
                                const muse_pixel_pose_t *pose,uint32_t now_ms,
                                muse_pixel_playback_t *playback) {
    if (!pack || !pose || !playback || pack->format!=2 || pose->mode>6) return false;
    unsigned action=action_for_pose(pack,pose);
    bool first_or_revision=!playback->initialized || playback->revision!=revision;
    bool mode_changed=!playback->initialized || playback->mode!=pose->mode;
    bool action_changed=!playback->initialized || playback->action!=action;
    bool reaction_action=action==MUSE_PIXEL_ACTION_HAPPY || action==MUSE_PIXEL_ACTION_TAP;
    bool reaction_changed=reaction_action &&
        playback->reaction_seq!=pose->reaction_seq;
    bool reaction_switch=reaction_action && playback->initialized && playback->revision==revision &&
        (playback->action==MUSE_PIXEL_ACTION_HAPPY || playback->action==MUSE_PIXEL_ACTION_TAP) &&
        playback->action!=action;
    if (first_or_revision || mode_changed || action_changed || reaction_changed) {
        uint32_t elapsed=reaction_action?(reaction_switch?0:pose->reaction_ms):
            (first_or_revision?0:(mode_changed?pose->mode_ms:0));
        playback->started_ms=now_ms-elapsed;
    }
    unsigned frame=frame_at_elapsed(pack,action,now_ms-playback->started_ms);
    bool changed=!playback->initialized || playback->revision!=revision ||
        playback->action!=action || playback->mode!=pose->mode || playback->frame!=frame || reaction_changed;
    playback->revision=revision;playback->action=(uint8_t)action;playback->mode=pose->mode;
    playback->frame=(uint8_t)frame;playback->reaction_seq=pose->reaction_seq;playback->initialized=true;
    return changed;
}

static unsigned triangle(uint32_t time, uint32_t period) {
    unsigned phase=(unsigned)(time%period)*2000u/period;
    return phase<=1000u?phase:2000u-phase;
}
static uint16_t rgb565(unsigned r,unsigned g,unsigned b) {
    return (uint16_t)(((r>>3)<<11)|((g>>2)<<5)|(b>>3));
}
static uint16_t blend(uint16_t a,uint16_t b,unsigned amount) {
    if (!amount) return a;
    if (amount>=255) return b;
    unsigned ar=(a>>11)&31u, ag=(a>>5)&63u, ab=a&31u;
    unsigned br=(b>>11)&31u, bg=(b>>5)&63u, bb=b&31u;
    unsigned inv=255u-amount;
    return (uint16_t)((((ar*inv+br*amount+127u)/255u)<<11)|
                      (((ag*inv+bg*amount+127u)/255u)<<5)|
                      ((ab*inv+bb*amount+127u)/255u));
}
bool muse_pixel_geometry(const muse_pixel_pack_t *pack,int canvas_px,
                         const muse_pixel_pose_t *pose,muse_pixel_geometry_t *out) {
    if (!pack || !pose || !out || !pack->width || !pack->height ||
        pack->width>MUSE_PIXEL_EDGE_MAX || pack->height>MUSE_PIXEL_EDGE_MAX ||
        canvas_px<16 || canvas_px>512 || pose->mode>6 || pose->happy>1000 || pose->level>1000) return false;
    /* Leave room for local motion instead of cropping any source anatomy. */
    int longest=pack->width>pack->height?pack->width:pack->height;
    unsigned breath=triangle(pose->time_ms,3200);
    unsigned zoom=pose->mode==1?940u+breath/100u:945u;
    if (pose->happy) zoom-=pose->happy/50u;
    int edge=canvas_px*(int)zoom/1000;
    int width=pack->width*edge/longest, height=pack->height*edge/longest;
    if (width<1) width=1;
    if (height<1) height=1;
    int bob=pose->mode==1?((int)triangle(pose->time_ms,2400)-500)*canvas_px/64000:0;
    int tap=-(int)(pose->happy*triangle(pose->time_ms,650)*4u/1000000u);
    int top=(canvas_px-height)/2+bob+tap;
    if (top<0) top=0;
    if (top>canvas_px-height) top=canvas_px-height;
    uint16_t tint=0;
    unsigned strength=0;
    switch (pose->mode) {
    case 0: tint=rgb565(220,230,255);strength=10;break;
    case 2: tint=rgb565(90,190,255);strength=8u+pose->level/100u;break;
    case 3: tint=pose->working?rgb565(255,180,70):rgb565(210,120,240);
            strength=8u+triangle(pose->time_ms,1500)/100u;break;
    case 4: tint=pose->reply_has_audio?rgb565(100,230,170):rgb565(170,210,235);
            strength=pose->reply_has_audio?8u+pose->level/100u:8u;break;
    case 5: tint=rgb565(255,100,100);strength=18;break;
    case 6: tint=0;strength=60;break;
    default: break;
    }
    *out=(muse_pixel_geometry_t){width,height,(canvas_px-width)/2,top,tint,(uint8_t)strength};
    return true;
}
bool muse_pixel_art_blit(const muse_pixel_pack_t *pack,int canvas_px,
                         const muse_pixel_pose_t *pose,uint16_t background,
                         uint16_t *dst,int stride_px,int x0,int x1,int y0,int y1) {
    muse_pixel_geometry_t g;
    muse_pixel_frame_view_t frame;
    if (!pack || !pack->palette || !pack->indices || !pack->alpha || !dst || x0<0 || y0<0 ||
        x1<x0 || y1<y0 || x1>=canvas_px || y1>=canvas_px || stride_px<x1-x0+1 ||
        !muse_pixel_geometry(pack,canvas_px,pose,&g)) return false;
    /* A frame chosen against the pack before a replacement (fewer frames, or a still) draws its idle image. */
    if (!muse_pixel_pack_frame(pack,pose->action,pose->frame,&frame) &&
        !muse_pixel_pack_frame(pack,MUSE_PIXEL_ACTION_IDLE,0,&frame)) return false;
    for (int y=y0;y<=y1;y++) {
        uint16_t *row=dst+(size_t)(y-y0)*stride_px;
        for (int x=x0;x<=x1;x++) {
            uint16_t color=background;
            if (x>=g.left && x<g.left+g.width && y>=g.top && y<g.top+g.height) {
                unsigned sx=(unsigned)(x-g.left)*pack->width/(unsigned)g.width;
                unsigned sy=(unsigned)(y-g.top)*pack->height/(unsigned)g.height;
                size_t at=(size_t)sy*pack->width+sx;
                unsigned index=frame.indices[at];
                if (index>=frame.colors) return false; /* caller must supply a parsed immutable pack */
                uint16_t source=u16(frame.palette+2*index);
                source=blend(source,g.tint,g.tint_amount);
                color=blend(background,source,frame.alpha[at]);
            }
            row[x-x0]=color;
        }
    }
    return true;
}
