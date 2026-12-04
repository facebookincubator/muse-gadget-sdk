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
#include "GigaCallLogic.h"
#include "GigaGadget.h"
#include "GigaVideo.h"
#include "GigaVideoBlit.h"
#include "voice/giga_voice.h"
#include <Arduino_GigaDisplay_GFX.h>
#include <math.h>
#include <string.h>
static GigaDisplay_GFX panel;
static uint16_t *strip=nullptr;
static uint16_t *videoMap=nullptr;   // GigaVideoBlit's per-row map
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
// The call view: its picture is drawn as it comes (GigaVideo), everything
// else when it changes (callDirty) or once a second.
static bool inCallView=false,callDirty=true,calmDirty=true;
static uint32_t lastDraw=0,lastCallSide=0,lastCallScreen=0,callTextHash=0;
static uint32_t lastSubsGen=0;
static mg_giga::FpsWindow videoFps;
bool giga_display_begin() {
    panel.begin();panel.setRotation(1);
    if(!panel.getBuffer() || panel.width()!=800 || panel.height()!=480 || !giga_memory_begin())return false;
    // Frames reach the panel through present() only: the GFX library's own
    // refresh thread never copies (buffering stays on).
    panel.startBuffering();
    strip=static_cast<uint16_t *>(giga_alloc(Canvas*StripRows*sizeof(uint16_t)));
    videoMap=static_cast<uint16_t *>(giga_alloc(mg_giga::video::PanelW*sizeof(uint16_t)));
    ready=strip!=nullptr && videoMap!=nullptr;fps.reset(millis());videoFps.reset(millis());return ready;
}
void giga_display_mode(muse_mode_t next,float value) {if(mode!=next)modeStart=millis()/1000.0f;mode=next;level=fmaxf(0,fminf(value,1));}
void giga_display_happy() {happyStart=millis()/1000.0f;}
void giga_display_pair_prompt(bool pending) {pairPrompt=pending;}
void giga_display_pair_instructions() {instructionsUntil=millis()+60000u;}
void giga_display_ptt(bool armed,float fill) {
    float f=fmaxf(0,fminf(fill,1));
    if(armed!=pttArmed || fabsf(f-pttFill)>0.05f)calmDirty=true;
    pttArmed=armed;pttFill=f;
}
void giga_display_call_changed() {callDirty=true;calmDirty=true;}
bool giga_display_has_caption() {
    bool instructions=instructionsUntil && static_cast<int32_t>(instructionsUntil-millis())>0;
    return captionScroll.total()!=0 && !pairPrompt && !instructions && !inCallView;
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
// The panel buffer's native rows [first, first + rows) onto the displayed
// frame by DMA2D (dsi_lcdDrawImage cleans the data cache first). A landscape
// column band is a native row band: the canvas is rows 160..639.
static void present(int first,int rows) {
    uint16_t *src=panel.getBuffer()+static_cast<size_t>(first)*mg_giga::video::PanelW;
    uint16_t *dst=reinterpret_cast<uint16_t *>(dsi_getActiveFrameBuffer())+static_cast<size_t>(first)*mg_giga::video::PanelW;
    dsi_lcdDrawImage(src,dst,mg_giga::video::PanelW,rows,DMA2D_INPUT_RGB565);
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
    if(color==0x0000) {mg_giga::video::darken(panel.getBuffer(),x,y,x+w,y+h,alpha);return;}
    for(int yy=y;yy<y+h;++yy)for(int xx=x;xx<x+w;++xx)
        panel.drawPixel(xx,yy,mg_giga::blend565(panel.getPixel(xx,yy),color,alpha));
}
static void centered(const char *text,int cx,int y,int size,uint16_t color) {
    int w=static_cast<int>(strlen(text))*6*size;
    panel.setTextSize(size);panel.setTextColor(color);panel.setCursor(cx-w/2,y);panel.print(text);
}
// The grey HOLD TO TALK circle, its arc filling while a hold arms, and its label.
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
    // A microphone glyph, scaled to the circle: capsule, cradle, stem, base.
    panel.fillRoundRect(TalkX-8,TalkY-24,16,28,8,0xffff);
    for(int r=14;r<=15;++r)panel.drawCircleHelper(TalkX,TalkY-4,r,0x4|0x8,0xffff);
    panel.drawFastVLine(TalkX-15,TalkY-10,6,0xffff);panel.drawFastVLine(TalkX-14,TalkY-10,6,0xffff);
    panel.drawFastVLine(TalkX+14,TalkY-10,6,0xffff);panel.drawFastVLine(TalkX+15,TalkY-10,6,0xffff);
    panel.fillRect(TalkX-1,TalkY+11,3,9,0xffff);panel.fillRect(TalkX-9,TalkY+19,19,3,0xffff);
    if(capture.capturing) {
        int width=(int)(capture.level*80);
        panel.fillRect(TalkX-40,TalkY+TalkRadius-14,width,4,0xffff);
    }
    bool call=giga_gadget_call_route();
    centered(capture.capturing?"RELEASE":"HOLD TO TALK",TalkX,TalkY+TalkRadius+14,2,capture.capturing?0xffff:0xc618);
    if(call && !capture.capturing)centered("to the call",TalkX,TalkY+TalkRadius+38,1,0x9cd3);
}
// A handset glyph (GigaUiLogic.h handset_pixel): the call icon, or the
// hang-up icon once a call is connected.
static void handset(int cx,int cy,int size,bool hangup,uint16_t color) {
    for(int py=0;py<size;++py)for(int px=0;px<size;++px)
        if(mg_giga::handset_pixel(px,py,size,hangup))panel.drawPixel(cx-size/2+px,cy-size/2+py,color);
}
static bool callAvailable() {return giga_gadget_enabled() && !giga_config_unknown() && giga_config_provisioned();}
// The right-hand column: CALL, PAIR, HOLD TO TALK.
static void rightColumn(bool validation) {
    using namespace mg_giga;
    panel.fillRect(640,0,160,480,Background);
    const CallModel &call=giga_gadget_call();
    CallButtonState cb=call_button_state(validation?CallButtonMode::Idle:call.button(callAvailable()));
    panel.fillRoundRect(CallButton.x,CallButton.y,CallButton.w,CallButton.h,16,cb.background);
    handset(CallButton.x+CallButton.w/2,CallButton.y+46,56,cb.hangup_icon,cb.foreground);
    centered(cb.label,CallButton.x+CallButton.w/2,CallButton.y+CallButton.h-30,2,cb.foreground);
    bool pairedDisabled=!validation && giga_display_pair_disabled();
    PairButtonState pair=pair_button_state(pairedDisabled,pairedDisabled);
    panel.fillRoundRect(PairButton.x,PairButton.y,PairButton.w,PairButton.h,12,pair.background);
    centered(pair.label,PairButton.x+PairButton.w/2,PairButton.y+PairButton.h/2-7,2,pair.foreground);
    if(!validation)micCircle();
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
// A short banner over the canvas (the end of a call, a problem), wrapped
// into lines of at most 36 characters.
static void banner(const char *text,int y) {
    if(!text)return;
    char line[40];size_t n=strlen(text),at=0;int row=0;
    tintRect(Left+20,y-12,Canvas-40,64,0x0000,200);
    while(at<n && row<2) {
        size_t take=n-at>36?36:n-at;
        if(at+take<n) {size_t cut=take;while(cut>0 && text[at+cut]!=' ')--cut;if(cut>0)take=cut;}
        memcpy(line,text+at,take);line[take]=0;
        centered(line,Left+Canvas/2,y+row*22,2,0xffff);
        at+=take;while(at<n && text[at]==' ')++at;++row;
    }
}
static void leftPanel(bool validation) {
    panel.fillRect(0,0,Left,480,Background);
    panel.setTextWrap(false);panel.setTextSize(2);panel.setTextColor(0xffff);
    panel.setCursor(12,20);panel.print("Muse GIGA");
    panel.setTextSize(1);panel.setTextColor(0x9cd3);panel.setCursor(12,52);panel.print("SDK renderer");
    panel.setCursor(12,68);panel.print(giga_avatar_origin());
    panel.setCursor(12,88);panel.print("FPS ");panel.print(fps.value(millis()),1);
    panel.setCursor(12,104);panel.print("SDRAM free");panel.setCursor(12,118);panel.print(giga_memory_free()/1024);panel.print(" KiB");
    if(validation)return;
    GigaNetworkStatus net;giga_network_status(net);
    panel.setTextColor(net.registered?0x07e0:0xad55);panel.setCursor(12,232);
    panel.print(net.registered?"Wi-Fi / Muse online":net.wifi?"Wi-Fi connected":"Wi-Fi offline");
    panel.setCursor(12,248);panel.print(net.registered?"Avatar sync enabled":"PAIR: configure Wi-Fi");
    panel.setTextColor(0x9cd3);
    panel.setCursor(12,148);panel.print(!strcmp(capture.source,"shield_pdm")?"Shield mic":"Jack A7 mic");panel.setCursor(12,164);panel.print(micStatus());
    panel.setCursor(12,188);panel.print(giga::voice::PhaseName(voiceView.phase));
    if(voiceView.error[0]) {panel.setCursor(12,204);panel.print("Voice error");}
    if(giga_gadget_enabled()) {
        const mg_giga::CallModel &call=giga_gadget_call();uint32_t now=millis();
        panel.setTextColor(giga_gadget_linked()?0x07e0:0x9cd3);panel.setCursor(12,280);
        panel.print(giga_gadget_client_ready()?"Phone link ready":giga_gadget_linked()?"Phone connecting":"Phone link idle");
        panel.setTextColor(0x9cd3);panel.setCursor(12,296);
        if(call.live()) {
            uint32_t s=call.live_ms(now)/1000u;
            panel.print("Call live ");panel.print(s/60u);panel.print(s%60u<10u?":0":":");panel.print(s%60u);
        } else if(call.active())panel.print("Calling");
        else panel.print("No call");
        if(giga_gadget_audio_playing()) {panel.setCursor(12,344);panel.print("Audio: 3.5 mm jack");}
        GigaVideoStats v;giga_video_stats(v);
        if(v.streaming) {
            panel.setCursor(12,312);panel.print("Video ");panel.print(v.width);panel.print("x");panel.print(v.height);
            panel.setCursor(12,328);panel.print(videoFps.value(now),1);panel.print(" fps ");
            panel.print(v.decode_us/1000u);panel.print(" ms dec");
        }
    }
}
// A call's subtitles: two lines over the bottom of the canvas, on a scrim.
static void subtitleBand(uint32_t now) {
    char lines[2][64];int n=giga_gadget_subtitle_lines(lines,2,36,now);
    if(n<=0)return;
    constexpr int Line=22,Pad=8;
    int h=n*Line+2*Pad,y=Canvas-12-h;
    mg_giga::video::darken(panel.getBuffer(),Left+12,y,Left+Canvas-12,y+h,168);   // MUSE_SUBS_SCRIM_VIDEO
    panel.setTextSize(2);panel.setTextColor(0xffff);
    for(int i=0;i<n;++i)panel.setCursor(Left+24,y+Pad+i*Line+3),panel.print(lines[i]);
}
// The avatar canvas as the idle screen draws it (strips, native order).
// speak >= 0: a call's reply level (0..1) drives the speaking motion instead.
static void avatarCanvas(float now,bool validation,float dim,float speak=-1) {
    const muse_avatar_image_t *image=muse_avatar_acquire();
    float age=now-happyStart,bounce=age>=0 && age<0.85f?fabsf(sinf(age*7.3919827f))*(1.0f-age/0.85f):0;
    int voice=speak>=0?(int)(speak*40):mode==MUSE_MODE_SPEAKING?(int)(level*15):0;
    int breath=mode==MUSE_MODE_IDLE?(int)((sinf(now*1.9634954f)+1.0f)*6):0;
    muse_avatar_transform_t transform={1000-(int)(bounce*30)-voice,1000-(int)(bounce*100)-voice-breath,-(int)(bounce*5),MUSE_AVATAR_BILINEAR};
    if(transform.zoom_y<900)transform.zoom_y=900;
    if(validation || (dim>0 && speak<0))transform={1000,1000,0,MUSE_AVATAR_BILINEAR};
    if(!image) {
        muse_mode_t m=speak>=0?MUSE_MODE_SPEAKING:mode;float lv=speak>=0?speak:level;
        muse_pose_t pose={m,now,now-modeStart,lv,age<0.85f?1.0f:0.0f,0};muse_pixel_render(&pose);muse_pixel_set_size(Canvas);muse_pixel_set_background(0x080c18);
    }
    uint16_t *fb=panel.getBuffer();
    for(int y=0;y<Canvas;y+=StripRows) {
        int last=y+StripRows-1;if(last>=Canvas)last=Canvas-1;
        bool ok=true;
        if(image)ok=muse_avatar_blit_alpha_transform(&image->data,muse_avatar_image_alpha(image),Canvas,&transform,Background,strip,Canvas,0,Canvas-1,y,last);
        else muse_pixel_scale(strip,Canvas,0,Canvas-1,y,last);
        if(!ok) {for(int i=0;i<Canvas*(last-y+1);++i)strip[i]=Background;}
        mg_giga::video::put_strip(fb,strip,Canvas,Left,y,last-y+1);
        // Fresh touch/release edges between strips, not only after a whole
        // CPU-rendered frame: the microphone must stop promptly on release.
        // And the radio's receive ring: a draw never outlasts it.
        if(!validation) {giga_input_poll(millis());giga_pairing_service();}
    }
    muse_avatar_release(image);
    if(dim>0)mg_giga::video::darken(fb,Left,0,Left+Canvas,Canvas,static_cast<unsigned>(dim*255));
}
static void draw(float now,bool validation) {
    if(!ready)return;
    uint32_t started=micros();if(!validation)audioUi();
    if(pairPrompt && !validation) {
        panel.fillScreen(Background);
        panel.fillCircle(400,240,78,0x04c9);panel.drawCircle(400,240,86,0x07d5);
        panel.setTextColor(0xffff);panel.setTextSize(4);panel.setCursor(220,60);panel.print("Pair with Muse");
        panel.setTextSize(3);panel.setCursor(347,229);panel.print("PAIR");
        panel.setTextSize(2);panel.setCursor(142,388);panel.print("Tap the green circle to confirm pairing");
        present(0,800);++frameCount;fps.frame(millis());lastUs=micros()-started;return;
    }
    panel.fillScreen(Background);
    avatarCanvas(now,validation,0);
    if(!validation)giga_pairing_service();
    leftPanel(validation);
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
    rightColumn(validation);
    if(!validation) {
        giga_pairing_service();
        if(!instructions)captions();
        banner(giga_gadget_call().banner(millis()),200);   // a call that just ended says how
    }
    present(0,800);++frameCount;fps.frame(millis());lastUs=micros()-started;
}
// ---- The call view ------------------------------------------------------
// Before the call's first picture: the avatar at 40 % with "Calling..." (as
// the SDK's call screen); then the phone's live avatar video, 2x, with the
// call's subtitles. The sides are redrawn on change or once a second.
static uint32_t textHash(const char *a,const char *b) {
    uint32_t h=2166136261u;
    for(const char *s:{a,b})for(;s && *s;++s)h=(h^static_cast<uint8_t>(*s))*16777619u;
    return h;
}
static uint32_t sidesUsMax=0;
uint32_t giga_display_sides_us_max() {return sidesUsMax;}
static void callSides(uint32_t now) {
    uint32_t t0=micros();
    audioUi();
    leftPanel(false);giga_pairing_service();rightColumn(false);giga_pairing_service();
    present(0,Left);giga_pairing_service();present(640,160);
    lastCallSide=now;calmDirty=false;
    uint32_t us=micros()-t0;if(us>sidesUsMax)sidesUsMax=us;
}
static void callTick(uint32_t now) {
    const mg_giga::CallModel &call=giga_gadget_call();
    if(!inCallView) {inCallView=true;callDirty=true;calmDirty=true;callTextHash=0;captionScroll.cancel();}
    // The talk circle follows a hold at once (its RELEASE and level), at most
    // ten times a second; the rest of the sides once a second.
    {
        GigaCaptureStatus c;giga_capture_status(c);
        static uint32_t lastLevel=0;
        if(c.capturing!=capture.capturing)calmDirty=true;
        else if(c.capturing && fabsf(c.level-capture.level)>=0.1f && static_cast<uint32_t>(now-lastLevel)>=100u) {
            calmDirty=true;lastLevel=now;
        }
    }
    GigaVideoPicture pic;
    if(giga_video_take(pic)) {
        uint32_t t0=micros();
        mg_giga::video::blit_canvas(pic.pixels,pic.w,pic.h,panel.getBuffer(),0x0000,videoMap);
        uint32_t blitUs=micros()-t0;
        giga_pairing_service();
        subtitleBand(now);
        uint32_t t1=micros();
        present(Left,Canvas);
        uint32_t presentUs=micros()-t1;
        giga_video_release();
        giga_gadget_frame_shown(pic.number,millis());
        giga_video_note_shown(pic.number,blitUs,presentUs);
        videoFps.frame(millis());++frameCount;fps.frame(millis());lastSubsGen=giga_gadget_subtitle_generation();
        lastCallScreen=now;
    } else {
        // No picture now. A live call whose phone sends no picture (or whose
        // picture stopped): the user's own avatar, moving with the reply's
        // voice, at about 6 frames a second, with a quiet note. Before live:
        // the calling screen; otherwise new subtitles over the last picture.
        const char *text=call.calling_text(giga_gadget_client_ready(),now);
        bool local=call.live() && (call.picture_stalled(now) || (!call.has_picture() && call.live_ms(now)>=mg_giga::CallNoPictureMs));
        const char *note=nullptr;
        uint32_t h=textHash(local?"local":text,note);
        bool subsChanged=giga_gadget_subtitle_generation()!=lastSubsGen;
        if(local) {
            if(static_cast<uint32_t>(now-lastCallScreen)>=160u || callDirty) {
                avatarCanvas(now/1000.0f,false,0,giga_gadget_reply_level());
                giga_pairing_service();
                panel.setTextSize(1);panel.setTextColor(0x9cd3);
                const char *msg="Phone video paused - local avatar";
                panel.setCursor(Left+Canvas/2-static_cast<int>(strlen(msg))*3,8);panel.print(msg);
                subtitleBand(now);
                present(Left,Canvas);callTextHash=h;lastCallScreen=now;lastSubsGen=giga_gadget_subtitle_generation();
                ++frameCount;fps.frame(millis());
            }
        } else if(text && (h!=callTextHash || callDirty)) {
            avatarCanvas(now/1000.0f,false,0.6f);
            centered(text,Left+Canvas/2,Canvas/2-12,3,0xffff);
            subtitleBand(now);
            present(Left,Canvas);callTextHash=h;lastCallScreen=now;lastSubsGen=giga_gadget_subtitle_generation();
        } else if(!text && subsChanged && static_cast<uint32_t>(now-lastCallScreen)>=300u) {
            // The picture paused but the words go on (a reply without
            // video frames): repaint the band over what is shown.
            subtitleBand(now);present(Left,Canvas);lastSubsGen=giga_gadget_subtitle_generation();lastCallScreen=now;
        }
        callDirty=false;
    }
    if(calmDirty || static_cast<uint32_t>(now-lastCallSide)>=1000u)callSides(now);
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
bool giga_display_due(uint32_t now) {
    if(giga_gadget_call().active() || giga_video_streaming())return true;   // the call view paces itself
    return static_cast<uint32_t>(now-lastDraw)>=80u;
}
void giga_display_tick(uint32_t now) {
    if(!ready)return;
    bool call=!pairPrompt && (giga_gadget_call().active() || giga_video_streaming());
    if(call) {callTick(now);return;}
    if(inCallView) {inCallView=false;}
    lastDraw=now;draw(now/1000.0f,false);
}
void giga_display_validation_frame() {draw(0,true);}
uint32_t giga_display_avatar_crc() {return ready?avatar_cache_crc(panel.getBuffer()+Left*480,480u*480u*2u):0;}
uint32_t giga_display_frames() {return frameCount;}
uint32_t giga_display_last_us() {return lastUs;}
float giga_display_fps() {return fps.value(millis());}
