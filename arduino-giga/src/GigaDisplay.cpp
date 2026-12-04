/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaDisplay.h"
#include "GigaAvatar.h"
#include "GigaMemory.h"
#include "GigaNetwork.h"
#include "GigaConfig.h"
#include "GigaUiLogic.h"
#include "GigaPairing.h"
#include "GigaCapture.h"
#include "GigaInput.h"
#include "GigaAudioUiLogic.h"
#include "GigaCaptionLogic.h"
#include "voice/giga_voice.h"
#include <Arduino_GigaDisplay_GFX.h>
#include <math.h>
#include <string.h>
static GigaDisplay_GFX panel;
static uint16_t *strip=nullptr;
static muse_mode_t mode=MUSE_MODE_IDLE;
static float level=0,happyStart=-10,modeStart=0;
static uint32_t frameCount=0,lastUs=0;
static bool ready=false,pairPrompt=false,pttArmed=false;
static float pttFill=0;
static uint32_t instructionsUntil=0;
static constexpr int Canvas=480,StripRows=16,Left=160;
static constexpr uint16_t Background=0x0863;
static mg_giga::FpsWindow fps;
static giga::voice::View voiceView;
static GigaCaptureStatus capture;
static char caption[giga::voice::kReplyMax];
static mg_giga::CaptionScroll captionScroll;
static giga::voice::Phase priorPhase=giga::voice::Phase::Idle;
bool giga_display_begin() {
    panel.begin();panel.setRotation(1);
    if(!panel.getBuffer() || panel.width()!=800 || panel.height()!=480 || !giga_memory_begin())return false;
    strip=static_cast<uint16_t *>(giga_alloc(Canvas*StripRows*sizeof(uint16_t)));
    ready=strip!=nullptr;fps.reset(millis());return ready;
}
void giga_display_mode(muse_mode_t next,float value) {if(mode!=next)modeStart=millis()/1000.0f;mode=next;level=fmaxf(0,fminf(value,1));}
void giga_display_happy() {happyStart=millis()/1000.0f;}
void giga_display_pair_prompt(bool pending) {pairPrompt=pending;}
void giga_display_pair_instructions() {instructionsUntil=millis()+60000u;}
void giga_display_ptt(bool armed,float fill) {pttArmed=armed;pttFill=fmaxf(0,fminf(fill,1));}
bool giga_display_has_caption() {
    bool instructions=instructionsUntil && static_cast<int32_t>(instructionsUntil-millis())>0;
    return captionScroll.total()!=0 && !pairPrompt && !instructions;
}
bool giga_display_pair_disabled() {
    // Connected means the saved pairing has a registered Muse Link, not
    // merely a Wi-Fi IP or an unauthenticated Bluetooth central.
    return !giga_config_unknown() && giga_config_provisioned() && giga_network_binding()!=0;
}
void giga_display_caption_next() {if(giga_display_has_caption())captionScroll.next();}
void giga_display_caption_down(int x,int y,uint32_t now) {
    if(giga_display_has_caption())(void)captionScroll.down(x,y,now);
}
void giga_display_caption_move(int x,int y,uint32_t now) {
    if(giga_display_has_caption())captionScroll.move(x,y,now);else captionScroll.cancel();
}
void giga_display_caption_up() {captionScroll.up();}
void giga_display_caption_cancel() {captionScroll.cancel();}
void giga_display_caption_tick(uint32_t now) {
    if(giga_display_has_caption())captionScroll.tick(now);else captionScroll.cancel();
}
void giga_display_caption_status(GigaCaptionStatus &out) {
    out.lines=captionScroll.total();out.first_line=captionScroll.first();
    out.scrollable=captionScroll.scrollable();out.visible=giga_display_has_caption();
    out.follow_tail=captionScroll.following();out.dragging=captionScroll.dragging();
    out.gestures=captionScroll.gestures();out.changes=captionScroll.changes();
}
static void flushPanel() {
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
    uintptr_t start=(uintptr_t)panel.getBuffer()&~(uintptr_t)31;
    uintptr_t end=((uintptr_t)panel.getBuffer()+800u*480u*2u+31u)&~(uintptr_t)31;
    SCB_CleanDCache_by_Addr(reinterpret_cast<uint32_t *>(start),static_cast<int32_t>(end-start));
#endif
    panel.endBuffering();
}
static void audioUi() {
    giga_capture_status(capture);
    (void)giga_voice_view(voiceView,voiceView.seq);
    const char *text=voiceView.reply[0]?voiceView.reply:voiceView.heard[0]?voiceView.heard:voiceView.error;
    uint8_t kind=voiceView.reply[0]?1:voiceView.heard[0]?2:voiceView.error[0]?3:0;
    mg_giga::caption_ascii(text,caption,sizeof(caption));
    captionScroll.update(voiceView.turn,kind,mg_giga::CaptionLines::count(caption));
    using Phase=giga::voice::Phase;
    if(capture.capturing)giga_display_mode(MUSE_MODE_LISTENING,capture.level);
    else if(voiceView.phase==Phase::Talking)giga_display_mode(MUSE_MODE_LISTENING);
    else if(voiceView.phase==Phase::Sending || voiceView.phase==Phase::Waiting)giga_display_mode(MUSE_MODE_THINKING);
    else if(voiceView.phase==Phase::Replying)giga_display_mode(MUSE_MODE_SPEAKING,0.15f);
    else if(voiceView.phase==Phase::Failed && voiceView.phase!=priorPhase)giga_display_mode(MUSE_MODE_ERROR);
    else if((voiceView.phase==Phase::Done || voiceView.phase==Phase::Idle) && voiceView.phase!=priorPhase) {
        giga_display_mode(MUSE_MODE_IDLE);if(voiceView.phase==Phase::Done)giga_display_happy();
    }
    priorPhase=voiceView.phase;
}
static void tintRect(int x,int y,int w,int h,uint16_t color,uint8_t alpha) {
    for(int yy=y;yy<y+h;++yy)for(int xx=x;xx<x+w;++xx)
        panel.drawPixel(xx,yy,mg_giga::blend565(panel.getPixel(xx,yy),color,alpha));
}
static void micCircle() {
    using namespace mg_giga;
    float fill=pttArmed?pttFill:0;
    for(int y=-TalkRadius;y<=TalkRadius;++y)for(int x=-TalkRadius;x<=TalkRadius;++x) {
        int d=x*x+y*y;if(d>TalkRadius*TalkRadius)continue;
        float a=atan2f((float)x,(float)-y);if(a<0)a+=6.283185307f;
        bool filled=pttArmed && a<=fill*6.283185307f;
        bool rim=d>=(TalkRadius-2)*(TalkRadius-2);
        uint16_t grey=filled?0xc618:0x8410;
        uint8_t alpha=rim?190:filled?160:75;
        int xx=TalkX+x,yy=TalkY+y;
        panel.drawPixel(xx,yy,blend565(panel.getPixel(xx,yy),grey,alpha));
    }
    panel.drawRoundRect(TalkX-7,TalkY-17,14,24,7,0xffff);
    panel.drawRoundRect(TalkX-12,TalkY-10,24,22,10,0xffff);
    panel.drawFastVLine(TalkX,TalkY+12,9,0xffff);panel.drawFastHLine(TalkX-7,TalkY+21,15,0xffff);
    if(capture.capturing) {
        int width=(int)(capture.level*54);
        panel.fillRect(TalkX-27,TalkY+29,width,3,0xffff);
    }
    panel.setTextSize(1);panel.setTextColor(0xad55);panel.setCursor(675,470);
    panel.print(capture.capturing?"RELEASE TO SEND":"HOLD TO TALK");
}
static void captions() {
    using mg_giga::CaptionLines;
    using Scroll=mg_giga::CaptionScroll;
    if(!captionScroll.total())return;
    tintRect(Scroll::Left,Scroll::Top,Scroll::Right-Scroll::Left,Scroll::Bottom-Scroll::Top,0x0000,216);
    panel.setTextSize(1);panel.setTextColor(0xad55);panel.setCursor(170,371);
    panel.print(voiceView.reply[0]?"Muse":voiceView.heard[0]?"Heard":"Voice");panel.print(" ");
    panel.print(captionScroll.first()+1);panel.print("-");
    unsigned last=captionScroll.first()+CaptionLines::Rows;
    if(last>captionScroll.total())last=captionScroll.total();
    panel.print(last);panel.print("/");panel.print(captionScroll.total());
    if(captionScroll.scrollable())panel.print(captionScroll.following()?"  Swipe to scroll":"  Scroll paused");
    if(voiceView.reply_clipped)panel.print("  Clipped: see Muse app");
    CaptionLines lines(caption);char line[CaptionLines::Cols+1];
    for(size_t i=0;i<captionScroll.first();++i)if(!lines.next(line))break;
    panel.setTextSize(2);panel.setTextColor(0xffff);
    for(size_t row=0;row<CaptionLines::Rows && lines.next(line);++row) {
        panel.setCursor(170,389+static_cast<int>(row)*Scroll::LineHeight);panel.print(line);
    }
    Scroll::Bar bar=captionScroll.bar();
    if(bar.visible) {
        panel.fillRoundRect(Scroll::TrackX,Scroll::TrackY,Scroll::TrackWidth,Scroll::TrackHeight,3,0x4a69);
        panel.fillRoundRect(Scroll::TrackX,bar.y,Scroll::TrackWidth,bar.height,3,0xffff);
    }
}
static const char *micStatus() {
    // Speak only once the capture has warmed up and the voice turn started
    // (streaming); before that the shield microphone is still settling.
    if(capture.capturing)return capture.streaming?"Speak now":"Mic starting";
    if(!capture.ready)return "Mic not initialized";
    if(!strcmp(capture.error,"input_needs_bias"))return "Input needs bias";
    if(!strcmp(capture.error,"no_audio_signal"))return "No audio signal";
    if(!strcmp(capture.error,"too_short"))return "Hold a bit longer";
    if(!strcmp(capture.error,"voice_ended"))return "Voice input stopped";
    if(!strcmp(capture.error,"voice_not_ready"))return "Muse not ready";
    if(!strcmp(capture.error,"none") || !strcmp(capture.error,"capture_cancelled"))return "Hold circle to talk";
    return capture.error;
}
static void draw(float now,bool validation) {
    if(!ready)return;
    uint32_t started=micros();if(!validation)audioUi();
    if(pairPrompt && !validation) {
        panel.startBuffering();panel.fillScreen(Background);
        panel.fillCircle(400,240,78,0x04c9);panel.drawCircle(400,240,86,0x07d5);
        panel.setTextColor(0xffff);panel.setTextSize(4);panel.setCursor(220,60);panel.print("Pair with Muse");
        panel.setTextSize(3);panel.setCursor(347,229);panel.print("PAIR");
        panel.setTextSize(2);panel.setCursor(142,388);panel.print("Tap the green circle to confirm pairing");
        flushPanel();++frameCount;fps.frame(millis());lastUs=micros()-started;return;
    }
    const muse_avatar_image_t *image=muse_avatar_acquire();
    float age=now-happyStart,bounce=age>=0 && age<0.85f?fabsf(sinf(age*7.3919827f))*(1.0f-age/0.85f):0;
    int voice=mode==MUSE_MODE_SPEAKING?(int)(level*15):0;
    int breath=mode==MUSE_MODE_IDLE?(int)((sinf(now*1.9634954f)+1.0f)*6):0;
    muse_avatar_transform_t transform={1000-(int)(bounce*30)-voice,1000-(int)(bounce*100)-voice-breath,-(int)(bounce*5),MUSE_AVATAR_BILINEAR};
    if(transform.zoom_y<900)transform.zoom_y=900;
    if(validation)transform={1000,1000,0,MUSE_AVATAR_BILINEAR};
    if(!image) {muse_pose_t pose={mode,now,now-modeStart,level,age<0.85f?1.0f:0.0f,0};muse_pixel_render(&pose);muse_pixel_set_size(Canvas);muse_pixel_set_background(0x080c18);}
    panel.startBuffering();panel.fillScreen(Background);
    for(int y=0;y<Canvas;y+=StripRows) {
        int last=y+StripRows-1;if(last>=Canvas)last=Canvas-1;
        bool ok=true;
        if(image)ok=muse_avatar_blit_alpha_transform(&image->data,muse_avatar_image_alpha(image),Canvas,&transform,Background,strip,Canvas,0,Canvas-1,y,last);
        else muse_pixel_scale(strip,Canvas,0,Canvas-1,y,last);
        if(!ok) {for(int i=0;i<Canvas*(last-y+1);++i)strip[i]=Background;}
        for(int row=y;row<=last;++row)for(int x=0;x<Canvas;++x)
            panel.drawPixel(Left+x,row,strip[(row-y)*Canvas+x]);
        // Fresh touch/release edges between strips, not only after a whole
        // CPU-rendered frame: the microphone must stop promptly on release.
        if(!validation)giga_input_poll(millis());
    }
    muse_avatar_release(image);
    panel.setTextWrap(false);panel.setTextSize(2);panel.setTextColor(0xffff);
    panel.setCursor(12,20);panel.print("Muse GIGA");
    panel.setTextSize(1);panel.setTextColor(0x9cd3);panel.setCursor(12,52);panel.print("SDK renderer");
    panel.setCursor(12,68);panel.print(giga_avatar_origin());
    panel.setCursor(12,88);panel.print("FPS ");panel.print(fps.value(millis()),1);
    panel.setCursor(12,104);panel.print("SDRAM free");panel.setCursor(12,118);panel.print(giga_memory_free()/1024);panel.print(" KiB");
    if(!validation) {
        GigaNetworkStatus net;giga_network_status(net);
        panel.setTextColor(net.registered?0x07e0:0xad55);panel.setCursor(12,232);
        panel.print(net.registered?"Wi-Fi / Muse online":net.wifi?"Wi-Fi connected":"Wi-Fi offline");
        panel.setCursor(12,248);panel.print(net.registered?"Avatar sync enabled":"PAIR: configure Wi-Fi");
        panel.setTextColor(0x9cd3);
        panel.setCursor(12,148);panel.print(!strcmp(capture.source,"shield_pdm")?"Shield mic":"Jack A7 mic");panel.setCursor(12,164);panel.print(micStatus());
        panel.setCursor(12,188);panel.print(giga::voice::PhaseName(voiceView.phase));
        if(voiceView.error[0]) {panel.setCursor(12,204);panel.print("Voice error");}
    }
    bool instructions=!validation && instructionsUntil && static_cast<int32_t>(instructionsUntil-millis())>0;
    if(instructions) {
        panel.fillRect(160,0,480,480,Background);
        panel.setTextSize(3);panel.setTextColor(0xffff);panel.setCursor(208,56);panel.print("Pair from Muse AI");
        panel.setTextSize(2);panel.setCursor(188,136);panel.print("1. Open device pairing");
        panel.setCursor(188,176);panel.print("2. Select GIGA on phone");
        panel.setCursor(188,236);panel.print("The green confirm circle");
        panel.setCursor(188,266);panel.print("appears AFTER the secure");
        panel.setCursor(188,296);panel.print("phone handshake.");
        panel.setCursor(188,320);panel.print("Configure current Wi-Fi");
        panel.setTextColor(0x9cd3);panel.setCursor(188,366);panel.print(giga_pairing_status());
    }
    bool pairedDisabled=!validation && giga_display_pair_disabled();
    auto pair=mg_giga::pair_button_state(pairedDisabled,pairedDisabled);
    const char *labels[]={"IDLE","THINK","HAPPY",pair.label};
    for(int i=0;i<4;++i) {
        panel.fillRoundRect(658,40+i*90,124,56,10,i==3?pair.background:0x04c9);
        panel.setTextSize(2);panel.setTextColor(i==3?pair.foreground:0xffff);
        panel.setCursor(i==3 && pair.disabled?684:670,60+i*90);panel.print(labels[i]);
    }
    if(!validation) {micCircle();if(!instructions)captions();}
    flushPanel();++frameCount;fps.frame(millis());lastUs=micros()-started;
}
bool giga_display_ready() {return ready;}
const char *giga_display_mode_name() {
    switch(mode) {
    case MUSE_MODE_IDLE:return "idle";
    case MUSE_MODE_THINKING:return "thinking";
    case MUSE_MODE_LISTENING:return "listening";
    case MUSE_MODE_SPEAKING:return "speaking";
    case MUSE_MODE_ERROR:return "error";
    default:return "other";
    }
}
void giga_display_tick(uint32_t now) {draw(now/1000.0f,false);}
void giga_display_validation_frame() {draw(0,true);}
uint32_t giga_display_avatar_crc() {return ready?avatar_cache_crc(panel.getBuffer()+Left*480,480u*480u*2u):0;}
uint32_t giga_display_frames() {return frameCount;}
uint32_t giga_display_last_us() {return lastUs;}
float giga_display_fps() {return fps.value(millis());}
