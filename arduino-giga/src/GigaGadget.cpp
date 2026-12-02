/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaGadget.h"
#include "GigaBlePolicy.h"
#include "GigaPairing.h"
#include "GigaVideo.h"
#include "GigaConfig.h"
#include "GigaMemory.h"
#include "GigaCrypto.h"
#include "GigaSerialLog.h"
#include "GigaVersion.h"
#include "GigaAudioUiLogic.h"
#include "GigaJack.h"
#include "GigaCrash.h"
#include "GigaDisplay.h"
#include "GigaJackResample.h"
#include <ArduinoBLE.h>
#include <utility/ATT.h>
#include <utility/HCI.h>
#include <mbed.h>
#include <atomic>
#include <math.h>
#include <string.h>
extern "C" {
#include "mg_proto.h"
#include "muse_subs_core.h"
}
#ifndef GIGA_ENABLE_BENCH_CONSOLE
#define GIGA_ENABLE_BENCH_CONSOLE 0
#endif
// The musegadgets service is up (MG_GIGA_BLE_GADGET built in and started).
bool giga_gadget_enabled();
namespace {
// ---- GATT (protocols/mgcommands.h: musegadgets, Battery, Nordic UART) ----
BLEService gadgetService(MG_SERVICE_UUID),batteryService("180F"),consoleService(MG_NUS_SERVICE_UUID);
BLECharacteristic control(MG_CONTROL_UUID,BLEWriteWithoutResponse|BLEWrite|BLENotify,MG_MAX_ATT_VALUE);
BLECharacteristic dataChannel(MG_DATA_UUID,BLEWriteWithoutResponse|BLENotify,MG_MAX_ATT_VALUE);
BLECharacteristic batteryLevel("2A19",BLERead|BLENotify,1);
BLECharacteristic consoleRx(MG_NUS_RX_UUID,BLEWrite|BLEWriteWithoutResponse,128),consoleTx(MG_NUS_TX_UUID,BLENotify,128);
bool ready=false;
mg_proto_t *proto=nullptr;
muse_vstream_t vstream;uint8_t *ring=nullptr;
constexpr uint32_t kRing=kGigaVideoRing;   // video credit window (mgcommands.h)
mg_video_caps_t videoCaps;
mg_subs_caps_t subsCaps;
muse_subs_t *subs=nullptr;uint32_t subsGen=0,frameExt=0;bool frameReset=true;
mg_giga::CallModel call;
// ---- Reply audio (mg_command_stream_audio) to the 3.5 mm jack (GigaJack.h).
// The protocol and its ring are shared by the main thread (BLE, every
// mg_proto call) and the player thread (pops and decodes): protoGuard. The
// player never notifies: a played-out stream goes back to the main thread
// (streamDone) for mg_proto_stream_finished.
constexpr uint32_t kPlayBuffer=16384;   // the SDK's default ring (CONFIG_MUSE_GADGET_BLE_PLAY_BUFFER)
mg_play_t play;
// speaker_volume (0-100): 100 (the default) is +6 dB over the decoded reply,
// since the jack's safe unbuffered output is quiet into headphones; a peak
// limiter keeps loud syllables under full scale (GigaJackResample.h).
std::atomic<uint8_t> volume{100};
mg_giga::jack::Limiter limiter;
std::atomic<bool> streamDone{false},haveShown{false};
std::atomic<uint32_t> shownFrame{0};
rtos::Mutex protoGuard;
struct Guard {Guard() {protoGuard.lock();} ~Guard() {protoGuard.unlock();}};
rtos::Thread *player=nullptr;
constexpr uint32_t PlayWake=1;
int16_t *playFifo=nullptr;mg_dec_t *playDec=nullptr;uint8_t *playFrames=nullptr;
struct PlayDiag {
    uint32_t streams=0,chunks=0,conceals=0,silences=0,flushes=0,open_fail=0,holds=0,no_jack=0,tones=0;
    // The loudest decoded sample, and samples at or above 31000 (near clipping).
    uint32_t peak=0,near_clip=0;
} playDiag;
std::atomic<bool> toneWanted{false};
// The jack's check (console jack.tone): 1.5 s of 440 Hz, -12 dBFS before the
// call's own gain and limiter (so it plays at a reply's level), faded in and
// out, when no stream plays.
void playTone() {
    if(!giga_jack_start()) {++playDiag.no_jack;return;}
    ++playDiag.tones;
    constexpr uint32_t Total=24000,Fade=1600;
    int16_t chunk[160];uint32_t done=0;float phase=0;
    while(done<Total) {
        size_t room=giga_jack_room();
        if(room<160) {rtos::ThisThread::sleep_for(std::chrono::milliseconds(4));continue;}
        for(size_t i=0;i<160;++i,++done) {
            float env=done<Fade?done/static_cast<float>(Fade):Total-done<Fade?(Total-done)/static_cast<float>(Fade):1.0f;
            chunk[i]=limiter.run((static_cast<int32_t>(8192.0f*env*sinf(phase))*mg_giga::jack::volume_gain_q12(volume.load(std::memory_order_relaxed)))>>12);phase+=2.0f*3.14159265f*440.0f/16000.0f;
            if(phase>6.2831853f)phase-=6.2831853f;
        }
        giga_jack_write(chunk,160,4096);
    }
    giga_jack_silence(320);
    giga_jack_stop();
}
GigaConfig *keyView=nullptr;
uint16_t attHandle=0xffff,mtuSeen=0;
bool linked=false;
uint8_t assistant=0;
uint32_t lastTick=0,lastKeyframe=0,connectedAt=0,lastParams=0,callEndedAt=0;
uint8_t modeAsked=0xff;uint8_t linkMode=mg_link_mode_ready;
struct Diag {
    uint32_t connects=0,disconnects=0,writes=0,write_bytes=0,data_writes=0,data_bytes=0,queue_drops=0;
    uint32_t notifies=0,notify_fail=0,subscribes=0,client_mic=0,ptt_turns=0,ptt_bytes=0,ptt_dropped=0;
    uint32_t calls_asked=0,calls_live=0,param_requests=0,keyframes_asked=0;
    uint32_t v_starts=0,v_refused=0,v_ends=0;uint8_t v_refuse_why=0;uint16_t v_req_w=0,v_req_h=0,v_req_kbps=0;uint8_t v_req_fps=0;
    uint32_t v_updates=0;   // this video stream's buffer_updates (its credit)
    // Drain passes that held Data behind queued Control commands, and those
    // that went on after 100 ms.
    uint32_t drain_paused=0,drain_forced=0;
    uint32_t notify_busy=0;   // notifications refused: the controller's ACL buffers were full
} diag;
// ---- The video credit window. This controller has no Data Length
// Extension and no 2M PHY (it answers LE Set Data Length and LE Set PHY with
// 0x01, unknown command): every 182-byte write crosses the air as seven
// 27-byte packets, about 6.7 KB/s. A credit of the ring's whole 128 KB let the
// phone queue far more than that, and whole writes went missing before they
// reached the GIGA. The reported room is capped at kVideoWindow bytes in
// flight, the grant never moves back (a shrinking grant would drop bytes
// already sent), and a stream's first grant is at least kVideoEarly (its
// early keyframe).
constexpr uint32_t kVideoEarly=8192,kVideoWindow=4096;
uint32_t vGrant=0;
// ---- This video stream's start and its Data's last write, for the keyframe
// watchdog (giga_gadget_poll), and the keyframes that watchdog asked for. ----
struct VStream {bool active=false;uint32_t startAt=0,lastData=0,kfWatch=0,lastKfWatch=0;} vt;
// The reply audio's level for the local avatar (0..1000, smoothed RMS).
std::atomic<uint32_t> replyLevel{0};
// ---- ArduinoBLE handlers only queue (they also run inside a notification,
// from HCI polling, while mg_proto is mid-call): one byte ring, in order. ----
enum : uint8_t {RecConnect=1,RecDisconnect,RecSubscribe,RecWrite};
constexpr size_t kRx=32u*1024u;
uint8_t *rx=nullptr;size_t rxHead=0,rxTail=0,rxUsed=0;
uint8_t record[4+MG_MAX_ATT_VALUE];
bool rxPush(uint8_t kind,uint8_t ch,const uint8_t *d,size_t n) {
    if(!rx || n>MG_MAX_ATT_VALUE || rxUsed+4+n>kRx) {++diag.queue_drops;return false;}
    uint8_t h[4]={kind,ch,static_cast<uint8_t>(n),static_cast<uint8_t>(n>>8)};
    for(size_t i=0;i<4+n;++i) {rx[rxHead]=i<4?h[i]:d[i-4];rxHead=(rxHead+1)%kRx;}
    rxUsed+=4+n;return true;
}
bool rxPop(uint8_t &kind,uint8_t &ch,size_t &n) {
    if(rxUsed<4)return false;
    for(size_t i=0;i<4;++i)record[i]=rx[(rxTail+i)%kRx];
    kind=record[0];ch=record[1];n=static_cast<size_t>(record[2])|static_cast<size_t>(record[3])<<8;
    for(size_t i=0;i<n;++i)record[4+i]=rx[(rxTail+4+i)%kRx];
    rxTail=(rxTail+4+n)%kRx;rxUsed-=4+n;return true;
}
void onControl(BLEDevice,BLECharacteristic c) {rxPush(RecWrite,MG_CH_CONTROL,c.value(),static_cast<size_t>(c.valueLength()));}
void onData(BLEDevice,BLECharacteristic c) {rxPush(RecWrite,MG_CH_DATA,c.value(),static_cast<size_t>(c.valueLength()));}
void subscribed(mg_ch_t ch,bool on) {uint8_t b=on?1:0;rxPush(RecSubscribe,static_cast<uint8_t>(ch),&b,1);}
void onControlSub(BLEDevice,BLECharacteristic) {subscribed(MG_CH_CONTROL,true);}
void onControlUnsub(BLEDevice,BLECharacteristic) {subscribed(MG_CH_CONTROL,false);}
void onDataSub(BLEDevice,BLECharacteristic) {subscribed(MG_CH_DATA,true);}
void onDataUnsub(BLEDevice,BLECharacteristic) {subscribed(MG_CH_DATA,false);}
void onConsole(BLEDevice,BLECharacteristic) {}   // the Nordic UART: present (mgcommands.h), inert here
// ---- Push-to-talk into the call: the capture worker produces 16 kHz PCM,
// the main thread encodes it (LC3, mg_proto_turn_format) and sends it. Turns
// are numbered: a release or cancel is for its own turn only, and a turn the
// main thread ended (the link went, the outbox refused it) refuses its audio.
constexpr size_t kPcm=64000;          // 4 s of mono PCM16 (a stalled link no longer ends the turn)
int16_t *pcm=nullptr;
std::atomic<uint32_t> pcmHead{0},pcmTail{0},pcmStart{0};
std::atomic<uint32_t> turnPressed{0},turnReleased{0},turnCancelled{0},turnEnded{0};
std::atomic<bool> callRoute{false};
uint32_t turnOpen=0,turnHandled=0,releaseHandled=0,cancelHandled=0;
mg_encoder_t *encoder=nullptr;
uint8_t encoded[MG_CODEC_MAX_FRAME_BYTES*4];
bool pttOpen=false;
// ---- mg_proto's platform ----
uint32_t controlSent=0;   // Control notifications the controller took, not yet told to the protocol
bool opNotify(void *,mg_ch_t ch,const uint8_t *d,size_t n) {
    BLECharacteristic &c=ch==MG_CH_DATA?dataChannel:control;
    // The link as drained (BLE.connected() would poll HCI, dispatching
    // packets from inside this protocol call).
    if(!linked || attHandle==0xffff || !c.subscribed()) {++diag.notify_fail;return false;}
    // ATT cuts a notification to the MTU without saying so: refused whole.
    if(mtuSeen>3u && n>static_cast<size_t>(mtuSeen-3u)) {++diag.notify_fail;return false;}
    // Never wait for the controller here (sendAclPkt polls until a buffer
    // frees, stalling the main loop up to 1.6 s and nesting dispatch): refuse,
    // keeping one buffer for ArduinoBLE's own responses. mg_proto retries
    // (the reply outbox, credit next tick, the capture outbox). Two buffers
    // stay free: a nested poll waits only when ArduinoBLE answers twice at once.
    if(HCI.maxPackets() && HCI.pendingPackets()+2u>=HCI.maxPackets()) {++diag.notify_busy;return false;}
    bool ok=c.writeValue(d,static_cast<int>(n))>0;
    if(ok)++diag.notifies;else ++diag.notify_fail;
    if(ok && ch==MG_CH_CONTROL && n>=2 && d[0]==mg_command_stream_video) {
        if(d[1]==mg_stream_video_buffer_update && n>=10) {
            // The grant this update gave: received + available (the window's ratchet).
            uint32_t avail=static_cast<uint32_t>(d[2])|static_cast<uint32_t>(d[3])<<8|static_cast<uint32_t>(d[4])<<16|static_cast<uint32_t>(d[5])<<24;
            uint32_t recv=static_cast<uint32_t>(d[6])|static_cast<uint32_t>(d[7])<<8|static_cast<uint32_t>(d[8])<<16|static_cast<uint32_t>(d[9])<<24;
            ++diag.v_updates;
            if(recv+avail>vGrant)vGrant=recv+avail;
        }
    }
    // writeValue returns once the controller holds the packet (ArduinoBLE
    // waits for an ACL buffer): NimBLE's NOTIFY_TX, told after the protocol call.
    if(ok && ch==MG_CH_CONTROL)++controlSent;
    return ok;
}
void controlSentPump() {while(controlSent) {--controlSent;mg_proto_control_sent(proto);}}
void opDisconnect(void *) {giga_pairing_disconnect();}
void opCapture(void *,bool start,const mg_audio_format_t *) {
    // A client's start_mic: this gadget captures only for its own talk holds
    // (Wi-Fi notes outside a call, the call's push-to-talk in one).
    if(start)++diag.client_mic;
}
void *opCapqAlloc(void *,size_t want,size_t *got) {void *p=giga_alloc(want);*got=p?want:0;return p;}
void opCapqFree(void *,void *p) {giga_free(p);}
void opMicGain(void *,uint8_t) {}
void opSettingsChanged(void *) {}   // per boot: nothing of it is stored here
uint32_t opNow(void *) {return millis();}
int64_t opMono(void *) {
    static uint32_t last=0;static int64_t high=0;uint32_t now=millis();
    if(now<last)high+=static_cast<int64_t>(1)<<32;
    last=now;return high+now;
}
bool opRandom(void *,uint8_t *out,size_t n) {return giga_secure_random(nullptr,out,n)==0;}
void opKick(void *) {if(player)player->flags_set(PlayWake);}
uint8_t opSpeakerVolume(void *) {return volume.load(std::memory_order_relaxed);}
void opSetSpeakerVolume(void *,uint8_t v) {volume.store(v>100?100:v,std::memory_order_relaxed);}
}
// The console's volume=N (0-100, RAM only): what the phone's speaker_volume sets.
void giga_gadget_set_volume(uint8_t v) {volume.store(v>100?100:v,std::memory_order_relaxed);}
uint8_t giga_gadget_volume() {return volume.load(std::memory_order_relaxed);}
namespace {
// The call picture on the panel now, for the reply's A/V anchor (mg_play_t.shown32).
bool shown32(uint32_t *frame) {
    if(!haveShown.load(std::memory_order_acquire))return false;
    *frame=shownFrame.load(std::memory_order_acquire);return true;
}
void opAssistant(void *,uint8_t s) {assistant=s;}
bool opProofKey(void *,uint8_t k[MG_TOKEN_PROOF_KEY_LEN]) {
    if(!keyView || giga_config_unknown())return false;
    giga_config_copy(*keyView);
    bool ok=(keyView->setupFlags&1)!=0;
    if(ok)memcpy(k,keyView->proofKey,MG_TOKEN_PROOF_KEY_LEN);
    mg_token_proof_wipe(keyView,sizeof(*keyView));
    return ok;
}
bool opSetUp(void *) {return giga_config_unknown() || giga_config_provisioned();}
// The owner's Forget (token proof clear after a match): erased once the
// protocol call that asked for it has returned (giga_gadget_poll), never from
// inside it (the erase resets the protocol's proof state).
bool forgetPending=false;
void opProofClear(void *) {forgetPending=true;}
bool opVideoBegin(void *,const mg_video_params_t *vp) {
    GigaVideoParams p;
    p.codec=vp->codec==mg_data_type_video_h264?MUSE_VIDEO_CODEC_H264:0;
    p.width=vp->width;p.height=vp->height;p.fps=vp->fps;p.kbps=vp->kbps;
    diag.v_req_w=vp->width;diag.v_req_h=vp->height;diag.v_req_fps=vp->fps;diag.v_req_kbps=vp->kbps;
    int why=vp->content==mg_video_content_ui || vp->tiles>1?1:giga_video_start(p,&vstream);   // a call's picture only
    if(why) {++diag.v_refused;diag.v_refuse_why=static_cast<uint8_t>(why);return false;}
    ++diag.v_starts;frameExt=0;frameReset=true;haveShown.store(false,std::memory_order_release);
    diag.v_updates=0;
    vGrant=kVideoEarly;   // the first grant covers the early keyframe
    vt=VStream();vt.active=true;vt.startAt=millis();
    return true;
}
void opVideoEnd(void *) {
    ++diag.v_ends;vt.active=false;
    giga_video_stop();haveShown.store(false,std::memory_order_release);if(subs)muse_subs_no_frame(subs);}
void opLiveCall(void *,uint8_t state) {
    uint32_t now=millis();
    bool wasLive=call.live();
    call.client(state,proto?mg_proto_live_call_failure_reason(proto):0,now);
    if(call.live() && !wasLive)++diag.calls_live;
    if(!call.active())callEndedAt=now;
    callRoute.store(call.phase()==mg_giga::CallPhase::Connecting || call.live(),std::memory_order_release);
}
void opSubtitle(void *,const mg_subs_event_t *ev) {
    if(!subs)return;
    int64_t now=millis();
    switch(ev->sub) {
    case 2:muse_subs_state(subs,ev->active!=0,ev->timing?MUSE_SUBS_MS:MUSE_SUBS_FRAME);break;
    case 3: {
        muse_subs_in_word_t w[MG_SUBS_MAX_WORDS];int n=ev->count>MG_SUBS_MAX_WORDS?MG_SUBS_MAX_WORDS:ev->count;
        for(int i=0;i<n;++i) {w[i].show_at=ev->words[i].show_at;w[i].utf8=ev->words[i].utf8;w[i].len=ev->words[i].len;}
        muse_subs_words(subs,ev->reply_id,ev->flags,ev->char_offset,w,n,now);break;
    }
    case 4:muse_subs_reply_end(subs,ev->reply_id,ev->show_at,now);break;
    case 5:muse_subs_clear(subs,ev->reply_id);break;
    case 6:muse_subs_clock(subs,ev->reply_id,ev->playout_ms,now);break;
    default:break;
    }
    ++subsGen;
}
uint8_t opLinkMode(void *) {return linkMode;}
bool opSetLinkMode(void *,uint8_t mode) {if(mode>mg_link_mode_active)return false;linkMode=mode;return true;}
void opLinkParams(void *,uint8_t out[6]) {memset(out,0,6);}
// ---- Link parameters: a call or its picture wants the active link
// (12/12/0/400, 15 ms: mgcommands.h "Link modes"), else ready (24/36/5/400).
// An L2CAP connection parameter update request, at most one per 2 s. ----
void requestParams(uint8_t mode,uint32_t now) {
    if(attHandle==0xffff || mode==modeAsked || static_cast<uint32_t>(now-lastParams)<2000u)return;
    if(HCI.maxPackets() && HCI.pendingPackets()+2u>=HCI.maxPackets())return;   // next pass: never wait
    struct __attribute__((packed)) {uint8_t code,id;uint16_t len,min,max,latency,timeout;} req;
    req.code=0x12;req.id=static_cast<uint8_t>(0x40+(diag.param_requests&0x3f));req.len=8;
    if(mode==mg_link_mode_active) {req.min=12;req.max=12;req.latency=0;}
    else {req.min=24;req.max=36;req.latency=0;}
    req.timeout=400;
    HCI.sendAclPkt(attHandle,0x0005,sizeof(req),&req);
    modeAsked=mode;lastParams=now;++diag.param_requests;
}
void pttEnd(bool send) {
    // Ends the open turn on the link: what was encoded goes (send), then the
    // release and stop_mic; a turn not sent (cancelled) sends nothing more.
    if(proto && pttOpen) {
        if(send) {
            size_t out=encoder?mg_encoder_flush(encoder,encoded,sizeof(encoded)):0;
            if(out && mg_proto_live(proto))(void)mg_proto_send_data(proto,encoded,out);
        } else if(encoder) (void)mg_encoder_flush(encoder,encoded,sizeof(encoded));   // the residue, discarded
        (void)mg_proto_gesture(proto,mg_gesture_button_up);
        if(send || !mg_proto_live_discard(proto)) {if(mg_proto_live(proto))mg_proto_live_end(proto,true);}
    }
    if(proto)mg_proto_claim_turn(proto,false);
    pttOpen=false;turnEnded.store(turnOpen,std::memory_order_release);
}
void pttPump(uint32_t now) {
    (void)now;
    // A release or cancel first: an old turn's end never closes a newer one.
    uint32_t released=turnReleased.load(std::memory_order_acquire),cancelled=turnCancelled.load(std::memory_order_acquire);
    if(cancelled!=cancelHandled) {cancelHandled=cancelled;if(pttOpen && cancelled==turnOpen)pttEnd(false);}
    // A release ends its turn once the ring is drained (below): every sample
    // the capture published before it goes out first. Read before the ring's
    // head, so the head holds all of it. Never marked handled early: a press
    // and its release can both arrive between two passes, and the turn the
    // press opens below must still end.
    uint32_t pressed=turnPressed.load(std::memory_order_acquire);
    if(pressed!=turnHandled) {
        turnHandled=pressed;
        if(pttOpen)pttEnd(true);
        turnOpen=pressed;
        // The audio of this turn starts where the press found the ring.
        pcmTail.store(pcmStart.load(std::memory_order_acquire),std::memory_order_release);
        if(proto && encoder && mg_proto_ready(proto) && callRoute.load(std::memory_order_acquire)) {
            mg_proto_press(proto,MG_PRESS_SRC_PANEL);
            (void)mg_proto_gesture(proto,mg_gesture_button_down);
            mg_audio_format_t fmt;mg_proto_turn_format(proto,&fmt);
            if(fmt.rate_hz!=MG_CODEC_RATE) {
                uint16_t kbps=static_cast<uint16_t>(fmt.frame_bytes*8000u/(fmt.frame_us?fmt.frame_us:10000));
                mg_codec_format_at(fmt.type,MG_CODEC_RATE,kbps,&fmt);
            }
            pttOpen=mg_encoder_open_fmt(encoder,&fmt) && mg_proto_live_begin_fmt(proto,&fmt);
            // The turn holds the speaker: the reply being talked over is
            // flushed (a call's one stream stays open) and the next waits.
            if(pttOpen) {++diag.ptt_turns;mg_proto_claim_turn(proto,true);}
            else (void)mg_proto_gesture(proto,mg_gesture_button_up);
        }
        if(!pttOpen)turnEnded.store(turnOpen,std::memory_order_release);
        // A release or cancel that came before this pass handled the press.
        if(pttOpen && turnCancelled.load(std::memory_order_acquire)==turnOpen) {cancelHandled=turnOpen;pttEnd(false);}
    }
    if(pttOpen) {
        uint32_t head=pcmHead.load(std::memory_order_acquire),tail=pcmTail.load(std::memory_order_relaxed);
        bool ok=true;size_t budget=3200;   // 200 ms of audio a pass: a backlog never stalls the loop
        while(tail!=head && budget) {
            size_t at=tail%kPcm,n=head-tail;if(n>kPcm-at)n=kPcm-at;if(n>320)n=320;if(n>budget)n=budget;
            budget-=n;
            size_t out=mg_encoder_feed(encoder,pcm+at,n,encoded,sizeof(encoded));
            tail+=static_cast<uint32_t>(n);
            if(out && !mg_proto_send_data(proto,encoded,out)) {++diag.ptt_dropped;ok=false;break;}
            diag.ptt_bytes+=out;
        }
        pcmTail.store(tail,std::memory_order_release);
        if(!ok || !mg_proto_live(proto) || !callRoute.load(std::memory_order_acquire))pttEnd(ok);
        else if(tail==head && released==turnOpen) {
            releaseHandled=turnOpen;pttEnd(true);   // pttEnd clears pttOpen: it ends once
        }
    }
}
uint32_t pausedSince=0;
void drain() {
    uint8_t kind=0,ch=0;size_t n=0;
    for(;;) {
        // The protocol held Control commands behind replies the link refused
        // (mg_cmdq_t): Data after them waits too, so a change_data_type is
        // never overtaken by the writes it routes (100 ms at most).
        if(proto->cmdq.n && rxUsed) {
            uint32_t now=millis();
            if(!pausedSince)pausedSince=now?now:1;
            if(static_cast<uint32_t>(now-pausedSince)<100u) {++diag.drain_paused;break;}
            ++diag.drain_forced;
        } else pausedSince=0;
        if(!rxPop(kind,ch,n))break;
        Guard g;
        switch(kind) {
        case RecConnect:
            // The handle comes in the record: a reconnect queued behind the
            // last link's disconnect gets it after that record cleared it.
            attHandle=n>=2?static_cast<uint16_t>(record[4]|record[5]<<8):0xffff;
            ++diag.connects;linked=true;connectedAt=millis();mtuSeen=0;modeAsked=0xff;linkMode=mg_link_mode_ready;
            mg_proto_connect(proto);
            break;
        case RecDisconnect:
            ++diag.disconnects;linked=false;attHandle=0xffff;
            if(pttOpen)mg_proto_claim_turn(proto,false);
            pttOpen=false;turnEnded.store(turnOpen,std::memory_order_release);
            mg_proto_disconnect(proto);
            break;
        case RecSubscribe:
            if(linked) {mg_proto_subscribe(proto,static_cast<mg_ch_t>(ch),record[4]!=0);++diag.subscribes;}
            break;
        case RecWrite:
            if(!linked)break;
            if(ch==MG_CH_DATA) {
                ++diag.data_writes;diag.data_bytes+=n;
                if(vt.active && proto->rx_type==mg_data_type_video_h264)vt.lastData=millis();
            } else {++diag.writes;diag.write_bytes+=n;}
            mg_proto_write(proto,static_cast<mg_ch_t>(ch),record+4,n);
            if(ch==MG_CH_DATA)giga_video_kick();
            break;
        default:break;
        }
        memset(record,0,4+n);
    }
}
// The reply audio's playback task, as the ESP32 SDK's mg_ble.c player():
// about 10 ms of whole frames popped from the ring under the lock, decoded
// outside it, written to the jack in 10 ms chunks; silence while
// prebuffering, a concealed chunk for each gap. The jack paces it: one step
// for each 10 ms of room. Without the jack, a 10 ms software pace keeps the
// stream's credits moving (its audio goes nowhere).
void playerRun() {
    constexpr size_t Chunk=MG_PLAY_OUT_RATE*(MG_PLAY_CHUNK_US/1000)/1000;   // 160 samples
    constexpr size_t Cap=MG_PLAY_MAX_OUT+Chunk;
    size_t nfifo=0;bool open=false,doneSent=false,noJack=false;uint32_t stream=0,flushSeen=0,paceAt=0;
    for(;;) {
        bool busy=open || giga_jack_running();
        rtos::ThisThread::flags_wait_any_for(PlayWake,std::chrono::milliseconds(busy?4:250));
        if(!open && !busy && toneWanted.exchange(false,std::memory_order_acq_rel)) {playTone();continue;}
        for(int step=0;step<8;++step) {
            size_t room=0;
            if(giga_jack_running())room=giga_jack_room();
            else if(open && noJack) {
                uint32_t now=us_ticker_read();
                if(static_cast<uint32_t>(now-paceAt)>=10000u) {paceAt+=10000u;if(static_cast<uint32_t>(now-paceAt)>40000u)paceAt=now;room=Chunk;}
            }
            mg_play_state_t state;mg_play_params_t pp;uint32_t newStream,flushSeq;bool fresh,held,conceal=false;size_t n=0;
            {
                Guard g;
                state=play.state;newStream=play.stream;flushSeq=play.flush_seq;pp=play.params;
                bool playing=state==MG_PLAY_PREBUFFER || state==MG_PLAY_PLAYING || state==MG_PLAY_DRAINING;
                // DONE is never fresh: a played-out stream stays closed until
                // the main thread makes it idle (mg_proto_stream_finished).
                fresh=state!=MG_PLAY_IDLE && state!=MG_PLAY_DONE && (!open || newStream!=stream);
                held=playing && mg_proto_play_held(proto);
                if(!fresh && !held && playing && room>=Chunk)n=mg_play_pop(&play,playFrames,MG_PLAY_MAX_POP,MG_PLAY_CHUNK_US);
                conceal=!fresh && !held && playing && room>=Chunk && !n && mg_play_concealing(&play);
            }
            if(open && (fresh || state==MG_PLAY_IDLE)) {mg_dec_close(playDec);open=false;nfifo=0;}   // dropped, or replaced
            if(state==MG_PLAY_IDLE) {
                {Guard g;if(play.state==MG_PLAY_IDLE)mg_play_release(&play);}
                doneSent=false;
                if(giga_jack_running())giga_jack_stop();
                break;
            }
            if(held) {++playDiag.holds;break;}   // a talk turn: the jack plays out what it holds, then silence
            if(fresh) {
                stream=newStream;flushSeen=flushSeq;nfifo=0;doneSent=false;++playDiag.streams;
                memset(playDec,0,sizeof(*playDec));
                open=mg_dec_open(playDec,&pp);
                if(!open) {
                    ++playDiag.open_fail;
                    {Guard g;if(play.stream==stream && mg_play_active(&play)) {mg_play_stop(&play,false);play.state=MG_PLAY_DONE;}}
                    doneSent=true;   // finished here: the DONE pass below must not finish it again
                    streamDone.store(true,std::memory_order_release);break;
                }
                noJack=!giga_jack_start();
                if(noJack) {++playDiag.no_jack;paceAt=us_ticker_read();}
                continue;
            }
            if(state==MG_PLAY_DONE) {
                if(newStream!=stream) {
                    // A newer stream that ended before it was opened here:
                    // the last one's leftovers go; this one is finished too.
                    if(open) {mg_dec_close(playDec);open=false;}
                    stream=newStream;nfifo=0;doneSent=false;
                }
                if(!doneSent) {
                    if(open && nfifo) {
                        size_t padded=(nfifo+Chunk-1)/Chunk*Chunk;
                        memset(playFifo+nfifo,0,(padded-nfifo)*sizeof(int16_t));
                        giga_jack_write(playFifo,padded,4096);
                    }
                    nfifo=0;
                    if(giga_jack_running())giga_jack_silence(2*Chunk);
                    if(open) {mg_dec_close(playDec);open=false;}
                    doneSent=true;
                    streamDone.store(true,std::memory_order_release);   // the main thread notifies stop_streaming
                }
                break;
            }
            if(flushSeq!=flushSeen) {
                // A flush (barge-in): the decoded audio and what the jack has
                // queued ahead go; the decoder starts over.
                flushSeen=flushSeq;nfifo=0;(void)mg_dec_flush(playDec);giga_jack_flush_ahead();++playDiag.flushes;
            }
            if(room<Chunk)break;
            if(n) {
                size_t before=nfifo;
                nfifo+=mg_dec_run(playDec,playFrames,n,playFifo+nfifo,Cap-nfifo);
                for(size_t i=before;i<nfifo;++i) {
                    int32_t a=playFifo[i]<0?-static_cast<int32_t>(playFifo[i]):playFifo[i];
                    if(static_cast<uint32_t>(a)>playDiag.peak)playDiag.peak=static_cast<uint32_t>(a);
                    if(a>=31000)++playDiag.near_clip;
                }
            } else if(conceal) {
                nfifo+=mg_dec_conceal(playDec,playFifo+nfifo,Cap-nfifo,MG_PLAY_CHUNK_US);++playDiag.conceals;
            }
            if(nfifo>=Chunk) {
                size_t whole=nfifo/Chunk*Chunk;
                int32_t gain=mg_giga::jack::volume_gain_q12(volume.load(std::memory_order_relaxed));
                {
                    // The reply's level for the local avatar's mouth (smoothed, 0..1000).
                    uint64_t sq=0;for(size_t i=0;i<whole;++i)sq+=static_cast<int64_t>(playFifo[i])*playFifo[i];
                    float rms=sqrtf(static_cast<float>(sq/whole))/8000.0f;if(rms>1)rms=1;
                    uint32_t prev=replyLevel.load(std::memory_order_relaxed);
                    uint32_t now=static_cast<uint32_t>(rms*1000);
                    replyLevel.store(now>prev?(prev+now)/2:(prev*3+now)/4,std::memory_order_relaxed);
                }
                for(size_t i=0;i<whole;++i)playFifo[i]=limiter.run((static_cast<int32_t>(playFifo[i])*gain)>>12);
                giga_jack_write(playFifo,whole,4096);
                memmove(playFifo,playFifo+whole,(nfifo-whole)*sizeof(int16_t));nfifo-=whole;++playDiag.chunks;
                Guard g;
                if(play.stream==stream && play.flush_seq==flushSeq)
                    mg_play_set_pending(&play,static_cast<uint32_t>(nfifo*1000000u/MG_PLAY_OUT_RATE));
            } else if(!n) {
                giga_jack_silence(Chunk);++playDiag.silences;
                replyLevel.store(replyLevel.load(std::memory_order_relaxed)*3/4,std::memory_order_relaxed);
            }
        }
    }
}
}
bool giga_gadget_enabled() {return ready;}
// The room the protocol reports (sdk_mg_proto.c: muse_vstream_available).
extern "C" uint32_t giga_vstream_window(const muse_vstream_t *s) {
    uint32_t real=muse_vstream_available(s);
    uint32_t recv=muse_vstream_received(s),floor=vGrant>recv?vGrant-recv:0,w=kVideoWindow>floor?kVideoWindow:floor;
    return real<w?real:w;
}
bool giga_gadget_begin() {
    if(ready || !mg_giga::kBleGadgetService)return ready;
    rx=static_cast<uint8_t *>(giga_alloc(kRx));ring=static_cast<uint8_t *>(giga_alloc(kRing));
    proto=static_cast<mg_proto_t *>(giga_alloc(sizeof(mg_proto_t)));subs=static_cast<muse_subs_t *>(giga_alloc(sizeof(muse_subs_t)));
    keyView=static_cast<GigaConfig *>(giga_alloc(sizeof(GigaConfig)));pcm=static_cast<int16_t *>(giga_alloc(kPcm*sizeof(int16_t)));
    encoder=static_cast<mg_encoder_t *>(giga_alloc(sizeof(mg_encoder_t)));
    playFifo=static_cast<int16_t *>(giga_alloc((MG_PLAY_MAX_OUT+160)*sizeof(int16_t)));
    playDec=static_cast<mg_dec_t *>(giga_alloc(sizeof(mg_dec_t)));playFrames=static_cast<uint8_t *>(giga_alloc(MG_PLAY_MAX_POP));
    constexpr size_t PlayerStack=8192;
    void *playerStack=giga_alloc(PlayerStack);
    if(!rx || !ring || !proto || !subs || !keyView || !pcm || !encoder || !playFifo || !playDec || !playFrames || !playerStack) {
        giga_log().println("MG_GIGA ERROR gadget_memory");return false;
    }
    memset(proto,0,sizeof(*proto));memset(encoder,0,sizeof(*encoder));
    muse_subs_init(subs);
    muse_vstream_init(&vstream,ring,kRing,kRing/2);
    (void)giga_video_begin();
    // The 480 x 480 avatar canvas; pictures up to 240 square, drawn 2x.
    memset(&videoCaps,0,sizeof(videoCaps));
    videoCaps.display_w=480;videoCaps.display_h=480;videoCaps.round=false;
    videoCaps.max_w=kGigaVideoMax;videoCaps.max_h=kGigaVideoMax;videoCaps.max_fps=30;
    // Near the SDK's ESP32 boards (30 fps, 450 kb/s at 240 px): the phone's
    // encoder adapts down to what this link carries (~14 fps, ~50 kb/s measured).
    videoCaps.sug_w=kGigaVideoMax;videoCaps.sug_h=kGigaVideoMax;videoCaps.sug_fps=24;videoCaps.sug_kbps=400;
    // No built-in speaker, but a line output: the call's words always come as
    // subtitles, and its reply audio too, for the jack (wants_audio_too).
    memset(&subsCaps,0,sizeof(subsCaps));
    subsCaps.flags=mg_subtitle_capability_no_speaker|mg_subtitle_capability_wants_audio_too|
                   mg_subtitle_capability_frame_timing|mg_subtitle_capability_ms_timing|
                   mg_subtitle_capability_latin1_only;
    subsCaps.lines=MUSE_SUBS_VIDEO_LINES;subsCaps.chars_per_line=36;subsCaps.max_words_bytes=480;
    mg_play_init(&play,kPlayBuffer);
    play.out_us=kGigaJackAheadUs;   // the jack's queue, for queued ms and the live depth's floor
    play.shown32=shown32;
    mg_proto_config_t cfg;memset(&cfg,0,sizeof(cfg));
    cfg.play=&play;cfg.assistant=true;cfg.video=&videoCaps;cfg.vstream=&vstream;cfg.live_call=true;cfg.subtitles=&subsCaps;
    cfg.output_proof=true;cfg.press_gate=true;cfg.proof_inputs=!GIGA_ENABLE_BENCH_CONSOLE;
    cfg.bench_streams=GIGA_ENABLE_BENCH_CONSOLE!=0;
    mg_proto_ops_t ops;memset(&ops,0,sizeof(ops));
    ops.notify=opNotify;ops.disconnect=opDisconnect;ops.capture=opCapture;ops.capq_alloc=opCapqAlloc;ops.capq_free=opCapqFree;
    ops.mic_gain=opMicGain;ops.settings_changed=opSettingsChanged;ops.now_ms=opNow;ops.mono_ms=opMono;ops.random=opRandom;
    ops.play_kick=opKick;ops.assistant_state=opAssistant;ops.proof_key=opProofKey;ops.set_up=opSetUp;ops.proof_clear=opProofClear;
    ops.video_begin=opVideoBegin;ops.video_end=opVideoEnd;ops.live_call=opLiveCall;ops.subtitle=opSubtitle;
    ops.link_mode=opLinkMode;ops.set_link_mode=opSetLinkMode;ops.link_params=opLinkParams;
    ops.speaker_volume=opSpeakerVolume;ops.set_speaker_volume=opSetSpeakerVolume;
    giga_crash_boot();
    mg_settings_t settings;mg_settings_defaults(&settings);
    mg_proto_init(proto,&cfg,&ops,&settings);
    gadgetService.addCharacteristic(control);gadgetService.addCharacteristic(dataChannel);
    batteryService.addCharacteristic(batteryLevel);
    const uint8_t powered=100;   // USB powered, no gauge: the fixed convention
    batteryLevel.writeValue(&powered,1);
    consoleService.addCharacteristic(consoleRx);consoleService.addCharacteristic(consoleTx);
    BLE.addService(gadgetService);BLE.addService(batteryService);BLE.addService(consoleService);
    control.setEventHandler(BLEWritten,onControl);dataChannel.setEventHandler(BLEWritten,onData);
    control.setEventHandler(BLESubscribed,onControlSub);control.setEventHandler(BLEUnsubscribed,onControlUnsub);
    dataChannel.setEventHandler(BLESubscribed,onDataSub);dataChannel.setEventHandler(BLEUnsubscribed,onDataUnsub);
    consoleRx.setEventHandler(BLEWritten,onConsole);
    // Above the main loop (BLE, touch, drawing) and the video decoder, like
    // the microphone: the jack has 30 ms queued.
    player=new rtos::Thread(osPriorityAboveNormal,PlayerStack,static_cast<unsigned char *>(playerStack),"giga-play");
    if(!player || player->start(playerRun)!=osOK)giga_log().println("MG_GIGA ERROR player_thread");
    ready=true;return true;
}
void giga_gadget_link_up(uint16_t handle) {
    if(!ready)return;
    uint8_t h[2]={static_cast<uint8_t>(handle),static_cast<uint8_t>(handle>>8)};
    (void)rxPush(RecConnect,0,h,2);
}
void giga_gadget_link_down() {if(ready)(void)rxPush(RecDisconnect,0,nullptr,0);}
void giga_gadget_setup_changed() {if(ready) {Guard g;mg_proto_proof_reset(proto);}}
// How promptly the protocol runs: the gaps between its passes, since the last status line.
static bool inPoll=false;
static uint32_t lastPollAt=0,pollGapMax=0,pollGapSum=0,pollGapCount=0,servicePasses=0,pollGapCallMax=0;
void giga_gadget_poll(uint32_t now) {
    if(!ready || inPoll)return;
    struct Busy {Busy() {inPoll=true;} ~Busy() {inPoll=false;}} busy;
    {static bool armed=false;if(!armed && millis()>=30000u) {armed=true;giga_crash_arm_reboot();}}
    {
        uint32_t at=millis();
        if(lastPollAt) {
            uint32_t gap=at-lastPollAt;if(gap>pollGapMax)pollGapMax=gap;pollGapSum+=gap;++pollGapCount;
            if(call.active() && gap>pollGapCallMax)pollGapCallMax=gap;
        }
        lastPollAt=at;
    }
    drain();
    if(forgetPending) {forgetPending=false;giga_pairing_forget();}   // proof_clear, outside the protocol call
    Guard g;   // the rest in one hold: each step is short, none blocks for long
    if(linked && attHandle!=0xffff) {
        uint16_t m=ATT.mtu(attHandle);
        if(m && m!=mtuSeen) {mtuSeen=m;mg_proto_set_mtu(proto,m);}
    }
    // A stream the player has played out: stop_streaming from here, the
    // protocol's own thread for BLE.
    if(streamDone.exchange(false,std::memory_order_acq_rel)) {mg_proto_stream_finished(proto);if(player)player->flags_set(PlayWake);}
    controlSentPump();
    pttPump(now);
    (void)mg_proto_capture_pump(proto);
    controlSentPump();
    if(mg_proto_video_active(proto)) {
        // This stream's: shown, dropped and the average decode since start_streaming.
        GigaVideoStats vs;giga_video_stats(vs);
        uint32_t avg=vs.s_pics?static_cast<uint32_t>(vs.s_decode_us_total/vs.s_pics/1000u):0;
        mg_proto_video_stats(proto,static_cast<uint16_t>(vs.s_shown),static_cast<uint16_t>(vs.s_dropped),
                             static_cast<uint8_t>(avg>255u?255u:avg));
        mg_proto_video_tick(proto);
        // The decoder could not open (no memory): the stream ends from this side.
        if(giga_video_take_failure()) {mg_proto_video_stop(proto);vt.active=false;}
        // The request is taken only when it can be sent (it was lost under the rate limit).
        if(static_cast<uint32_t>(now-lastKeyframe)>=300u && giga_video_take_keyframe_request()) {
            lastKeyframe=now;++diag.keyframes_asked;mg_proto_video_request_keyframe(proto);
        }
        // A stream that never completed its first picture and whose Data went
        // quiet for a second: ask for a keyframe, once a second, five times at
        // most (mgcommands.h: request_keyframe when the device can't decode
        // until the next keyframe).
        // Ages are signed and from a fresh clock: the pass's `now` was taken
        // before drain() may have started this stream (startAt later than now).
        GigaVideoStats vw;giga_video_stats(vw);
        uint32_t at=millis();
        auto age=[at](uint32_t since) {return static_cast<int32_t>(at-since);};
        if(vt.active && !vw.s_pics && vt.kfWatch<5 && age(vt.startAt)>=1500 &&
           age(vt.lastData?vt.lastData:vt.startAt)>=1000 && (!vt.lastKfWatch || age(vt.lastKfWatch)>=1000)) {
            vt.lastKfWatch=at;++vt.kfWatch;++diag.keyframes_asked;mg_proto_video_request_keyframe(proto);
        }
    }
    // Reply audio's credit: every pass while it plays (mgcommands.h: every 5
    // ms), and a flush's answer, owed even with no stream open.
    if(mg_play_active(&play) || proto->flush_update_owed)mg_proto_stream_tick(proto);
    if(static_cast<uint32_t>(now-lastTick)>=1000u) {lastTick=now;mg_proto_tick(proto);}
    if(call.tick(now)==mg_giga::CallModel::Request::End) {
        mg_proto_live_call_request(proto,false);callEndedAt=now;callRoute=false;
    }
    if(subs && muse_subs_update(subs,now))++subsGen;
    // The link: active while a call is under way or its picture plays, ready
    // 5 s after; asked once the phone's own first update had time (1.5 s).
    if(linked && static_cast<uint32_t>(now-connectedAt)>=1500u) {
        bool busy=call.active() || mg_proto_video_active(proto) || pttOpen || mg_play_active(&play);
        if(busy)requestParams(mg_link_mode_active,now);
        else if(static_cast<uint32_t>(now-callEndedAt)>=5000u)requestParams(mg_link_mode_ready,now);
    }
}
// Between the steps of a long draw (the main thread's own): the protocol's
// whole pass, so the phone's commands are answered and its video and audio
// credit returned within a few ms, not after a 100-300 ms frame. At most every
// 4 ms; never inside a pass (giga_gadget_poll guards itself).
void giga_gadget_service() {
    if(!ready || inPoll)return;
    static uint32_t last=0;uint32_t now=millis();
    if(static_cast<uint32_t>(now-last)<4u)return;
    last=now;++servicePasses;giga_gadget_poll(now);
}
void giga_gadget_call_tap(uint32_t now) {
    if(!ready || !giga_config_provisioned())return;
    Guard g;
    auto r=call.tap(now);
    if(r==mg_giga::CallModel::Request::Start) {++diag.calls_asked;mg_proto_live_call_request(proto,true);}
    else if(r==mg_giga::CallModel::Request::End) {mg_proto_live_call_request(proto,false);callEndedAt=now;}
    callRoute.store(call.phase()==mg_giga::CallPhase::Connecting || call.live(),std::memory_order_release);
}
const mg_giga::CallModel &giga_gadget_call() {return call;}
bool giga_gadget_client_ready() {if(!ready || !linked)return false;Guard g;return mg_proto_ready(proto);}
bool giga_gadget_linked() {return ready && linked;}
bool giga_gadget_wants_fast_advertising() {return ready && call.phase()==mg_giga::CallPhase::Asked && !linked;}
uint8_t giga_gadget_assistant_state() {return call.active()?assistant:0;}
void giga_gadget_frame_shown(uint16_t number,uint32_t now) {
    if(!ready)return;
    Guard g;
    mg_proto_video_shown(proto,number,now);
    call.picture(now);
    uint32_t ext=muse_subs_extend_frame(&frameExt,&frameReset,number);
    shownFrame.store(ext,std::memory_order_release);haveShown.store(true,std::memory_order_release);
    if(subs)muse_subs_frame(subs,ext);
}
static int measure(void *,const char *s,int n) {
    int chars=0;for(int i=0;i<n;++i)if((static_cast<uint8_t>(s[i])&0xc0)!=0x80)++chars;
    return chars*12;   // GFX text size 2: 12 px a character
}
int giga_gadget_subtitle_lines(char (*out)[64],int maxLines,int maxChars,uint32_t now) {
    (void)now;
    if(!ready || !subs || !muse_subs_visible(subs) || maxLines<=0)return 0;
    static char lines[MUSE_SUBS_VIDEO_LINES][MUSE_SUBS_LINE_MAX];
    if(maxLines>MUSE_SUBS_VIDEO_LINES)maxLines=MUSE_SUBS_VIDEO_LINES;
    int n=muse_subs_layout(subs,measure,nullptr,maxChars*12,lines,maxLines);
    for(int i=0;i<n;++i)mg_giga::caption_ascii(lines[i],out[i],64);
    return n;
}
uint32_t giga_gadget_subtitle_generation() {return subsGen;}
bool giga_gadget_audio_playing() {return ready && giga_jack_running();}
float giga_gadget_reply_level() {return giga_jack_running()?replyLevel.load(std::memory_order_relaxed)/1000.0f:0.0f;}
bool giga_gadget_jack_tone() {
    if(!ready || !player)return false;
    toneWanted.store(true,std::memory_order_release);player->flags_set(PlayWake);return true;
}
bool giga_gadget_call_route() {return callRoute.load(std::memory_order_acquire);}
// The capture worker's side. A turn opens once its audio is ready (the
// capture's own pre-roll and signal checks, GigaCapturePdm.cpp).
namespace {uint32_t workerTurn=0;}
bool giga_gadget_ptt_press() {
    if(!ready || !callRoute.load(std::memory_order_acquire))return false;
    pcmStart.store(pcmHead.load(std::memory_order_relaxed),std::memory_order_release);
    workerTurn=turnPressed.load(std::memory_order_relaxed)+1;
    if(!workerTurn)workerTurn=1;
    turnPressed.store(workerTurn,std::memory_order_release);
    return true;
}
bool giga_gadget_ptt_accepting() {
    return ready && workerTurn && callRoute.load(std::memory_order_acquire) &&
           turnEnded.load(std::memory_order_acquire)!=workerTurn;
}
bool giga_gadget_ptt_audio(const int16_t *d,size_t n) {
    if(!giga_gadget_ptt_accepting())return false;
    uint32_t head=pcmHead.load(std::memory_order_relaxed),tail=pcmTail.load(std::memory_order_acquire);
    if(kPcm-(head-tail)<n) {
        // The link fell 4 s behind: the capture stops (voice_backlog) with no
        // release or cancel, so release here; the turn ends once what is
        // queued has gone, instead of staying open with the speaker claimed.
        turnReleased.store(workerTurn,std::memory_order_release);return false;
    }
    for(size_t i=0;i<n;++i)pcm[(head+i)%kPcm]=d[i];
    pcmHead.store(head+static_cast<uint32_t>(n),std::memory_order_release);return true;
}
void giga_gadget_ptt_release() {if(workerTurn)turnReleased.store(workerTurn,std::memory_order_release);}
void giga_gadget_ptt_cancel() {if(workerTurn)turnCancelled.store(workerTurn,std::memory_order_release);}
void giga_gadget_print_diagnostics() {
    if(!ready) {giga_log().println("MG_GIGA GADGET enabled=0");return;}
    Guard g;
    GigaVideoStats v;giga_video_stats(v);
    giga_log().print("MG_GIGA GADGET enabled=1 linked=");giga_log().print(linked?1:0);
    giga_log().print(" ready=");giga_log().print(mg_proto_ready(proto)?1:0);
    giga_log().print(" proven=");giga_log().print(mg_proto_proof_matched(proto)?1:0);
    giga_log().print(" output=");giga_log().print(mg_proto_output_state(proto));
    giga_log().print(" mtu=");giga_log().print(mtuSeen);giga_log().print(" conn=");giga_log().print(diag.connects);
    giga_log().print(" disc=");giga_log().print(diag.disconnects);giga_log().print(" ctl_rx=");giga_log().print(diag.writes);
    giga_log().print(" data_rx=");giga_log().print(diag.data_writes);giga_log().print(" data_bytes=");giga_log().print(diag.data_bytes);
    giga_log().print(" q_drops=");giga_log().print(diag.queue_drops);giga_log().print(" ntf=");giga_log().print(diag.notifies);
    giga_log().print(" ntf_fail=");giga_log().print(diag.notify_fail);giga_log().print(" client_mic=");giga_log().print(diag.client_mic);
    giga_log().print(" call=");giga_log().print(static_cast<int>(call.phase()));
    giga_log().print(" last_end=");giga_log().print(static_cast<int>(call.last_end()));
    giga_log().print(" last_end_phase=");giga_log().print(static_cast<int>(call.last_end_phase()));
    giga_log().print(" last_fail_reason=");giga_log().print(call.last_fail_reason());
    giga_log().print(" last_call_ms=");giga_log().print(call.last_duration_ms());
    giga_log().print(" call_state=");giga_log().print(mg_proto_live_call_state(proto));
    giga_log().print(" pending=");giga_log().print(mg_proto_live_call_pending(proto)?1:0);
    giga_log().print(" calls=");giga_log().print(diag.calls_asked);giga_log().print(" live_calls=");giga_log().print(diag.calls_live);
    giga_log().print(" ptt_turns=");giga_log().print(diag.ptt_turns);giga_log().print(" ptt_bytes=");giga_log().print(diag.ptt_bytes);
    giga_log().print(" ptt_dropped=");giga_log().print(diag.ptt_dropped);
    giga_log().print(" params=");giga_log().print(diag.param_requests);giga_log().print(" link_mode=");giga_log().print(modeAsked);
    giga_log().print(" video=");giga_log().print(v.streaming?1:0);giga_log().print(" v_w=");giga_log().print(v.width);
    giga_log().print(" v_h=");giga_log().print(v.height);giga_log().print(" v_frames=");giga_log().print(v.frames);
    giga_log().print(" v_decoded=");giga_log().print(v.decoded);giga_log().print(" v_shown=");giga_log().print(v.shown);
    giga_log().print(" v_dropped=");giga_log().print(v.dropped);giga_log().print(" v_errors=");giga_log().print(v.errors);
    giga_log().print(" v_nomem=");giga_log().print(v.no_memory);giga_log().print(" v_keyreq=");giga_log().print(diag.keyframes_asked);
    giga_log().print(" decode_us=");giga_log().print(v.decode_us);giga_log().print(" decode_us_max=");giga_log().print(v.decode_us_max);
    giga_log().print(" convert_us=");giga_log().print(v.convert_us);giga_log().print(" blit_us=");giga_log().print(v.blit_us);
    giga_log().print(" present_us=");giga_log().print(v.present_us);giga_log().print(" tcm=");giga_log().print(v.tcm?1:0);
    uint32_t vw=0,vb=0;mg_proto_video_credit_overruns(proto,&vw,&vb);
    giga_log().print(" v_overruns=");giga_log().print(vw);
    giga_log().print(" v_starts=");giga_log().print(diag.v_starts);giga_log().print(" v_ends=");giga_log().print(diag.v_ends);
    giga_log().print(" v_refused=");giga_log().print(diag.v_refused);giga_log().print(" v_refuse_why=");giga_log().print(diag.v_refuse_why);
    giga_log().print(" v_req=");giga_log().print(diag.v_req_w);giga_log().print('x');giga_log().print(diag.v_req_h);
    giga_log().print('@');giga_log().print(diag.v_req_fps);giga_log().print('/');giga_log().print(diag.v_req_kbps);
    {
        mg_reply_stats_t rs;mg_proto_reply_stats(proto,&rs);
        giga_log().print(" cmdq_n=");giga_log().print(proto->cmdq.n);giga_log().print(" cmdq_most=");giga_log().print(proto->cmdq.most);
        giga_log().print(" ctlq_n=");giga_log().print(rs.waiting);giga_log().print(" ctlq_most=");giga_log().print(rs.most);
        giga_log().print(" ctlq_dropped=");giga_log().print(rs.dropped);giga_log().print(" link_refused=");giga_log().print(rs.link_refused);
        giga_log().print(" drain_paused=");giga_log().print(diag.drain_paused);giga_log().print(" drain_forced=");giga_log().print(diag.drain_forced);
    }
    giga_log().print(" rx_discarded=");giga_log().print(mg_proto_rx_discarded(proto));
    giga_log().print(" poll_gap_max_ms=");giga_log().print(pollGapMax);
    giga_log().print(" poll_gap_avg_ms=");giga_log().print(pollGapCount?pollGapSum/pollGapCount:0);
    giga_log().print(" service_passes=");giga_log().print(servicePasses);
    giga_log().print(" poll_gap_call_max_ms=");giga_log().print(pollGapCallMax);
    pollGapMax=pollGapSum=pollGapCount=0;
    giga_log().print(" notify_busy=");giga_log().print(diag.notify_busy);
    giga_log().print(" vwin=");giga_log().print(kVideoWindow);giga_log().print(" v_grant=");giga_log().print(vGrant);
    {uint32_t ow=0,ob=0;mg_proto_video_credit_overruns(proto,&ow,&ob);giga_log().print(" v_over_bytes=");giga_log().print(ob);}
    giga_log().print(" v_updates=");giga_log().print(diag.v_updates);giga_log().print(" kf_watch=");giga_log().print(vt.kfWatch);
    giga_log().print(" s_frames=");giga_log().print(v.s_frames);giga_log().print(" s_keys=");giga_log().print(v.s_keys);
    giga_log().print(" s_max_len=");giga_log().print(v.s_max_len);giga_log().print(" s_shown=");giga_log().print(v.s_shown);
    giga_log().print(" s_dropped=");giga_log().print(v.s_dropped);
    giga_log().print(" s_skipped=");giga_log().print(v.s_skipped);giga_log().print(" s_backlog_skips=");giga_log().print(v.s_backlog_skips);
    giga_log().print(" ring_used=");giga_log().print(kGigaVideoRing-muse_vstream_available(&vstream));
    giga_log().print(" sides_us_max=");giga_log().print(giga_display_sides_us_max());
    giga_log().print(" s_damaged=");giga_log().print(v.s_damaged);giga_log().print(" s_await=");giga_log().print(v.s_await);
    giga_log().print(" s_dec_err=");giga_log().print(v.s_dec_err);giga_log().print(" s_pics=");giga_log().print(v.s_pics);
    giga_log().print(" resyncs=");giga_log().print(v.resyncs);giga_log().print(" ring_over=");giga_log().print(v.ring_overruns);
    giga_log().print(" mem_free=");giga_log().print(static_cast<uint32_t>(giga_memory_free()));
    giga_log().print(" mem_largest=");giga_log().print(static_cast<uint32_t>(giga_memory_largest()));
    giga_log().print(" subs=");giga_log().print(subs && muse_subs_visible(subs)?1:0);
    giga_log().print(" subs_words=");giga_log().println(subs?subs->nwords:0);
    {
        // The connection's parameters as the controller reports them.
        giga_log().print("MG_GIGA LINK conn_itvl_x125=");giga_log().print(HCI.connInterval());
        giga_log().print(" conn_latency=");giga_log().print(HCI.connLatency());
        giga_log().print(" conn_timeout_x10=");giga_log().print(HCI.connTimeout());
        giga_log().print(" conn_updates=");giga_log().print(HCI.connUpdates());
        giga_log().print(" conn_update_status=");giga_log().print(HCI.connUpdateStatus());
        giga_log().print(" param_asks=");giga_log().print(diag.param_requests);
        giga_log().println();
    }
    giga_crash_print();
    GigaJackStats j;giga_jack_stats(j);
    const mg_play_stats_t &ps=play.st;
    giga_log().print("MG_GIGA AUDIO state=");giga_log().print(static_cast<int>(play.state));
    giga_log().print(" codec=");giga_log().print(play.params.codec);giga_log().print(" rate=");giga_log().print(play.params.rate);
    giga_log().print(" live_ms=");giga_log().print(play.params.live_depth_ms);giga_log().print(" keep_open=");giga_log().print(play.keep_open?1:0);
    giga_log().print(" volume=");giga_log().print(volume.load());
    giga_log().print(" streams=");giga_log().print(playDiag.streams);giga_log().print(" chunks=");giga_log().print(playDiag.chunks);
    giga_log().print(" silences=");giga_log().print(playDiag.silences);giga_log().print(" conceals=");giga_log().print(playDiag.conceals);
    giga_log().print(" flushes=");giga_log().print(playDiag.flushes);giga_log().print(" holds=");giga_log().print(playDiag.holds);
    giga_log().print(" open_fail=");giga_log().print(playDiag.open_fail);giga_log().print(" no_jack=");giga_log().print(playDiag.no_jack);
    giga_log().print(" rx_bytes=");giga_log().print(ps.bytes_received);giga_log().print(" frames_in=");giga_log().print(ps.frames_in);
    giga_log().print(" bad_frames=");giga_log().print(ps.bad_frames);giga_log().print(" underruns=");giga_log().print(ps.underruns);
    giga_log().print(" queued_ms=");giga_log().print(mg_play_queued_ms(&play));
    giga_log().print(" peak=");giga_log().print(playDiag.peak);giga_log().print(" near_clip=");giga_log().print(playDiag.near_clip);
    giga_log().print(" jack=");giga_log().print(j.running?1:0);giga_log().print(" jack_ready=");giga_log().print(j.ready?1:0);
    giga_log().print(" jack_line=");giga_log().print(giga_jack_line()?1:0);
    giga_log().print(" jack_starts=");giga_log().print(j.starts);giga_log().print(" jack_behind=");giga_log().print(j.underruns);
    giga_log().print(" jack_restarts=");giga_log().print(j.restarts);giga_log().print(" jack_dma_errors=");giga_log().print(j.dma_errors);
    giga_log().print(" jack_written=");giga_log().println(static_cast<uint32_t>(j.written));
}
bool giga_gadget_set_bench(bool on) {
#if GIGA_ENABLE_BENCH_CONSOLE
    if(!ready)return false;
    Guard g;mg_proto_set_output_bench(proto,on);return true;
#else
    (void)on;return false;
#endif
}
