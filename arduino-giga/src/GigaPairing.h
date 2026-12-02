/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
extern "C" {
#include <mg_link_setup.h>
#include <mgls_util.h>
}
bool giga_pairing_begin();
void giga_pairing_poll(uint32_t now);
bool giga_pairing_ready();
// Long draws on the main thread call this between steps: BLE.poll() (at
// most every 2 ms, so the 16 KB HCI receive ring never fills mid-draw), then
// one musegadgets protocol pass for what it brought (giga_gadget_service).
void giga_pairing_service();
bool giga_pairing_active();
bool giga_pairing_pending();
void giga_pairing_confirm_touch();
const char *giga_pairing_status();
// The connected central's link ends (the musegadgets protocol's disconnect).
void giga_pairing_disconnect();
// The owner's Forget (mgcommands.h token proof clear): erase the pairing.
void giga_pairing_forget();
const char *giga_node_id();
const char *giga_device_id();
// A deliberate on-screen request advertises the Link setup service for 60 s,
// including recovery while paired but offline. With the musegadgets service
// (MG_GIGA_BLE_GADGET, the default) a set-up board otherwise advertises
// musegadgets for its phone's call link; without it, paired operation stays
// silent. Active setup/confirmation
// and a pending auth_ok are not interrupted. It changes no credentials or
// identity and confirms nothing; the green confirmation remains a fresh
// physical gesture after the secure handshake. False while a setup/prompt is
// already running, or before initialization.
bool giga_pairing_request_discovery(uint32_t now);
// One status line ("MG_GIGA PAIRING ...", numbers and stage names only),
// followed by a PAIRTRACE line for each setup message traced since the last
// call (so a periodic status print also streams the trace).
void giga_pairing_print_diagnostics();
// The last setup messages, one "MG_GIGA PAIRTRACE ..." line each: direction,
// sizes, framing, parse result, action/type/status and field NAMES, plus the
// values of protocol-literal fields only (never keys, nonces, tokens,
// ciphertext or addresses; identity fields as prefix class and length).
void giga_pairing_print_trace();

// Numbers and stage names only: never payloads, tokens, keys or addresses.
struct GigaPairingDiag {
    uint32_t connects=0,disconnects=0;          // BLE links seen
    uint8_t last_disconnect_status=0,last_disconnect_reason=0;
    uint32_t hci_disconnects=0,hci_malformed_disconnects=0;
    uint32_t subscribes=0,unsubscribes=0;       // TX notification CCCD changes
    bool tx_subscribed=false;
    uint32_t rx_writes=0,rx_bytes=0,rx_max=0;   // setup RX writes delivered to the core
    uint32_t control_writes=0;
    uint32_t queue_overflows=0;                 // writes that did not fit the event queue (link dropped)
    uint32_t deferred_in_core=0;                // BLE events that arrived while a core call was running
    uint32_t tx_ok=0,tx_again=0,tx_fail=0,tx_truncated=0,tx_bytes=0,tx_max=0;
    uint32_t borrows=0,borrow_failures=0,releases=0;
    uint32_t ev_started=0,ev_armed=0,ev_confirmed=0,ev_timeout=0,ev_ended=0;
    uint32_t ev_provisioned=0,ev_storage_failed=0,ev_no_sdk_token=0,ev_unpaired=0;
    uint16_t mtu=23;                            // ATT MTU of the current link
    uint16_t att_max_mtu=23;                    // what this device offers
    uint16_t hci_le_pkt_len=0;                  // controller LE ACL buffer length
    uint8_t hci_le_max_pkt=0;                   // controller LE ACL buffers
    bool session_active=false,confirm_armed=false;
    bool linked=false;                          // a BLE link is up
    uint32_t ble_rx_ring=0;                     // ArduinoBLE HCI receive ring bytes (isolated build: 8192)
    // Setup RX framing (numbers only).
    uint32_t rx_framed=0,rx_unframed=0;         // writes starting 0xFE / anything else
    uint8_t rx_last_idx=0,rx_last_total=0;      // header of the last framed write
    uint16_t rx_last_len=0;
    uint8_t rx_pending_next=0,rx_pending_total=0; // a message being reassembled (0/0: none)
    uint16_t rx_pending_bytes=0;
    uint32_t rx_pending_age_ms=0;
    uint32_t stale_disconnects=0,discovery_cleared=0;
    uint32_t setup_only_disconnects=0,blocked_connections=0;
    bool discovery_active=false;                // setup-only advertising window
    uint32_t discovery_requests=0,discovery_refused=0;
    uint32_t adv_setup=0,adv_gadget=0;          // advertisements attempted, by kind
    uint32_t adv_ok=0,adv_fail=0;
    int advertise_rc=0;
    bool advertise_config_ok=false;
    const char *last_event="none";
};
void giga_pairing_diagnostics(GigaPairingDiag &out);

namespace mg_giga {
// The ATT MTU this device may offer: ArduinoBLE's own bound from the
// controller's LE ACL buffer (it neither fragments outbound ACL data nor
// checks the length), within ATT's 23..247. An offer above the controller's
// buffer makes every long notification an oversized ACL packet.
inline uint16_t safe_att_mtu(uint16_t lePacketLength) {
    if(lePacketLength<23u+9u)return 23;
    uint16_t m=static_cast<uint16_t>(lePacketLength-9u);
    return m>247?247:m;
}

// BLE events between ArduinoBLE's handlers and the setup core. ArduinoBLE
// runs handlers from HCI polling, which also happens inside a notification
// (HCI.sendAclPkt polls while the controller's buffers are full), i.e. inside
// mgls_poll()'s notify hook. The core forbids re-entry, so handlers only copy
// here and giga_pairing_poll() delivers in order outside every core call.
// Link events always fit (two slots are kept for them); a write that does not
// fit sets the overflow flag and the link is dropped (never a silent loss).
class BleEventQueue {
public:
    enum Kind : uint8_t {None,Connect,Disconnect,SetupRx,ControlRx};
    static constexpr size_t kSlots=8,kMax=512,kLinkReserve=2;
    bool push(Kind kind,const uint8_t *data,size_t len) {
        if(kind==None || len>kMax || (len && !data)) {overflow_=true;return false;}
        bool link=kind==Connect || kind==Disconnect;
        if(count_>=kSlots || (!link && count_>=kSlots-kLinkReserve)) {overflow_=true;return false;}
        Slot &s=slots_[(head_+count_)%kSlots];
        s.kind=kind;s.len=static_cast<uint16_t>(len);if(len)memcpy(s.data,data,len);
        ++count_;return true;
    }
    bool pop(Kind &kind,uint8_t *out,size_t cap,size_t &len) {
        if(!count_)return false;
        Slot &s=slots_[head_];
        if(s.len>cap)return false;
        kind=s.kind;len=s.len;if(len)memcpy(out,s.data,len);
        memset(s.data,0,s.len);s.kind=None;s.len=0;
        head_=(head_+1)%kSlots;--count_;return true;
    }
    bool take_overflow() {bool o=overflow_;overflow_=false;return o;}
    size_t count() const {return count_;}
    void clear() {while(count_) {memset(slots_[head_].data,0,slots_[head_].len);head_=(head_+1)%kSlots;--count_;}overflow_=false;}
private:
    struct Slot {Kind kind=None;uint16_t len=0;uint8_t data[kMax]={};};
    Slot slots_[kSlots];
    size_t head_=0,count_=0;
    bool overflow_=false;
};

// Whether a notification that went out shorter than asked is acceptable: the
// core allows the stack to cut only a bare plaintext error status (at most 27
// bytes) on a link below MTU 30; anything else would corrupt the phone's
// reassembly, so it fails explicitly.
inline bool notify_cut_acceptable(size_t asked,size_t sent) {return sent>=asked || asked<=27;}

// ---- Stale pre-pairing links ------------------------------------------------------------
// A link on a gadget that is not set up, with no setup session and no prompt,
// that has carried no setup traffic for kStaleLinkMs is abandoned (an app that
// gave up, or a message whose rest never came): drop it so advertising
// resumes. A set-up gadget, a running session or a prompt is never dropped.
inline constexpr uint32_t kStaleLinkMs=30000;
inline constexpr uint32_t kDiscoveryClearIdleMs=3000;
// A caller may have sampled its loop clock before a notification updated the
// activity timestamp. Never turn that future timestamp into ~2^32 ms idle.
// All relevant deadlines are well below half the uint32_t wrap period.
inline uint32_t activity_age(uint32_t checkedAt,uint32_t lastActivity) {
    int32_t delta=static_cast<int32_t>(checkedAt-lastActivity);
    return delta<0?0:static_cast<uint32_t>(delta);
}
struct LinkState {bool connected=false,provisioned=false,session=false,armed=false;uint32_t idle_ms=0;};
inline bool link_droppable(const LinkState &l,uint32_t minIdleMs) {
    return l.connected && !l.provisioned && !l.session && !l.armed && l.idle_ms>=minIdleMs;
}

// ---- Setup message trace (categorical only) -----------------------------------------------
// Mirrors the setup framing ([0xFE, index, total] + fragment, or one unframed
// write) in both directions, parses each complete message with the core's own
// strict JSON reader (mgj_parse) on a scratch copy that is wiped afterwards,
// and keeps a ring of categorical records.
struct SetupTraceEntry {
    char dir='-';              // 'R' phone -> GIGA, 'T' GIGA -> phone
    uint16_t bytes=0;          // message bytes (JSON, framing removed)
    uint8_t writes=0;          // writes/notifications it took
    uint8_t framed=0;          // 1: [FE idx total] chunks, 0: one unframed write
    int8_t parse=0;            // 0 parsed; -1 invalid JSON; -2 not an object; -3 too long; -4 bare status;
                               // -5 partial: a framed message that never completed (safe= says why)
    char kind[33]={};          // action (R) / type (T) / bare status text, sanitized
    char fields[241]={};       // member names, comma separated, sanitized
    char safe[321]={};         // allowlisted literal values; identity fields as class/len
};

class SetupTrace {
public:
    static constexpr size_t kEntries=8,kMsgMax=3600;
    void rx_write(const uint8_t *d,size_t n,uint32_t now=0) {rx_.last=now;feed(rx_,'R',d,n);}
    void tx_notify(const uint8_t *d,size_t n) {feed(tx_,'T',d,n);}
    // A new link or a disconnect: an unfinished message is recorded as partial.
    void link_reset() {abandon(rx_,'R',"link_closed");abandon(tx_,'T',"link_closed");}
    // An RX message unfinished for maxAgeMs is recorded as partial (once).
    void expire(uint32_t now,uint32_t maxAgeMs) {if(rx_.on && rx_.len && (uint32_t)(now-rx_.last)>=maxAgeMs)abandon(rx_,'R',"timeout");}
    // The message being reassembled (next/total 0: none).
    void rx_pending(uint8_t &next,uint8_t &total,uint16_t &bytes,uint32_t now,uint32_t &ageMs) const {
        bool on=rx_.on && rx_.total;next=on?rx_.next:0;total=on?rx_.total:0;bytes=on?(uint16_t)rx_.len:0;ageMs=on?(uint32_t)(now-rx_.last):0;
    }
    size_t size() const {return count_;}
    uint32_t total() const {return total_;}   // messages traced since boot
    const SetupTraceEntry &at(size_t i) const {return ring_[(next_+kEntries-count_+i)%kEntries];}   // 0 = oldest
    uint32_t rx_fragments_lost=0,tx_fragments_lost=0;   // out-of-order/oversize chunks dropped
private:
    struct Asm {uint8_t buf[kMsgMax+1];size_t len=0;uint8_t total=0,next=0,writes=0;bool on=false;uint32_t last=0;};
    static void wipe(Asm &a) {memset(a.buf,0,a.len<sizeof a.buf?a.len+1:sizeof a.buf);a.len=0;a.total=a.next=a.writes=0;a.on=false;}
    // The action/type word of an unfinished message, if its prefix holds one.
    static void partial_kind(const Asm &a,char *out,size_t cap) {
        static const char *const keys[]={"\"action\":\"","\"action\": \"","\"type\":\"","\"type\": \""};
        for(const char *k:keys) {
            size_t kl=strlen(k);
            for(size_t i=0;i+kl<=a.len && i<64;i++) {
                if(memcmp(a.buf+i,k,kl))continue;
                size_t j=i+kl,u=0;
                while(j<a.len && u+2<cap && a.buf[j]!='"' && safe_char((char)a.buf[j]))out[u++]=(char)a.buf[j++];
                if(j>=a.len && u+1<cap)out[u++]='~';   // cut off where the message stopped
                out[u]=0;return;
            }
        }
        snprintf(out,cap,"(unknown)");
    }
    void abandon(Asm &a,char dir,const char *why,uint8_t badIdx=0xff) {
        if(!a.on || (!a.len && badIdx==0xff)) {wipe(a);return;}
        SetupTraceEntry &e=ring_[next_];e=SetupTraceEntry{};
        e.dir=dir;e.bytes=(uint16_t)a.len;e.writes=a.writes;e.framed=1;e.parse=-5;
        partial_kind(a,e.kind,sizeof e.kind);
        snprintf(e.fields,sizeof e.fields,"partial");
        if(badIdx!=0xff)snprintf(e.safe,sizeof e.safe,"chunks=%u/%u,reason=%s,got_idx=%u",a.next,a.total,why,badIdx);
        else snprintf(e.safe,sizeof e.safe,"chunks=%u/%u,reason=%s",a.next,a.total,why);
        next_=(next_+1)%kEntries;if(count_<kEntries)++count_;++total_;
        ++(dir=='R'?rx_fragments_lost:tx_fragments_lost);
        wipe(a);
    }
    static bool safe_char(char c) {return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='.'||c=='-';}
    static void put(char *out,size_t cap,const char *text,size_t maxLen=32) {
        size_t used=strlen(out);
        for(size_t i=0;text[i] && i<maxLen && used+1<cap;i++)out[used++]=safe_char(text[i])?text[i]:'?';
        out[used]=0;
    }
    static void putc_(char *out,size_t cap,char c) {size_t u=strlen(out);if(u+1<cap) {out[u]=c;out[u+1]=0;}}
    static void putnum(char *out,size_t cap,unsigned long v) {char b[16];snprintf(b,sizeof b,"%lu",v);put(out,cap,b);}
    void feed(Asm &a,char dir,const uint8_t *d,size_t n) {
        if(!d || !n)return;
        if(n<3 || d[0]!=0xFE) {   // unframed: one write is one message (bare status on TX)
            if(a.on)abandon(a,dir,"unframed_write");
            size_t m=n<kMsgMax?n:kMsgMax;memcpy(a.buf,d,m);a.len=m;a.writes=1;
            finish(a,dir,0,n>kMsgMax);return;
        }
        uint8_t idx=d[1],total=d[2];size_t fl=n-3;
        if(!total) {if(a.on)abandon(a,dir,"zero_total");else ++(dir=='R'?rx_fragments_lost:tx_fragments_lost);return;}
        if(idx==0 || !a.on || a.total!=total) {
            if(a.on)abandon(a,dir,idx==0?"restarted":"total_changed");
            uint32_t last=a.last;wipe(a);a.on=true;a.total=total;a.last=last;
        }
        if(idx!=a.next || idx>=total) {abandon(a,dir,"out_of_order",idx);return;}
        if(a.len+fl>kMsgMax) {finish(a,dir,1,true);return;}
        memcpy(a.buf+a.len,d+3,fl);a.len+=fl;++a.next;++a.writes;
        if(a.next==a.total)finish(a,dir,1,false);
    }
    void finish(Asm &a,char dir,uint8_t framed,bool tooLong) {
        SetupTraceEntry &e=ring_[next_];e=SetupTraceEntry{};
        e.dir=dir;e.bytes=(uint16_t)(a.len>0xffff?0xffff:a.len);e.writes=a.writes;e.framed=framed;
        if(tooLong) e.parse=-3;
        else classify(a,e);
        next_=(next_+1)%kEntries;if(count_<kEntries)++count_;++total_;
        wipe(a);
    }
    void classify(Asm &a,SetupTraceEntry &e) {
        size_t i=0;while(i<a.len && (a.buf[i]==' '||a.buf[i]=='\n'||a.buf[i]=='\r'||a.buf[i]=='\t'))++i;
        if(i>=a.len || a.buf[i]!='{') {
            // Not JSON: on TX a bare status string; on RX something else.
            bool text=a.len>0 && a.len<=40;for(size_t k=0;k<a.len && text;k++)text=safe_char((char)a.buf[k]);
            if(text) {e.parse=-4;a.buf[a.len]=0;put(e.kind,sizeof e.kind,(const char *)a.buf);}
            else {e.parse=-2;snprintf(e.kind,sizeof e.kind,"first_byte_0x%02x",i<a.len?a.buf[i]:0);}
            return;
        }
        uint8_t nf=0;
        if(mgj_parse((char *)a.buf,a.len,fields_,MGLS_JSON_MAX_FIELDS,&nf)!=0) {e.parse=-1;return;}
        const char *base=(const char *)a.buf;
        static const char *const literal[]={"status","version","pairing_protocol","pairing_auth",
            "pairing_auth_epoch","pairing_policy","model","wifi","mgcommands","firmware_version","counter"};
        static const char *const identity[]={"node_id","device_id","mac","session_id"};
        for(uint8_t k=0;k<nf;k++) {
            const char *key=base+fields_[k].key,*val=base+fields_[k].val;
            if(k)putc_(e.fields,sizeof e.fields,',');
            put(e.fields,sizeof e.fields,key,20);
            if((!strcmp(key,"action") || !strcmp(key,"type")) && fields_[k].type==MGJ_STRING)put(e.kind,sizeof e.kind,val);
            bool lit=false,id=false;
            for(const char *l:literal)lit=lit||!strcmp(key,l);
            for(const char *l:identity)id=id||!strcmp(key,l);
            if(lit) {
                bool ok=fields_[k].type!=MGJ_STRING || fields_[k].len<=24;
                for(size_t c=0;ok && fields_[k].type==MGJ_STRING && c<fields_[k].len;c++)ok=safe_char(val[c]);
                if(!ok)continue;
                if(e.safe[0])putc_(e.safe,sizeof e.safe,',');
                put(e.safe,sizeof e.safe,key,20);putc_(e.safe,sizeof e.safe,'=');
                if(fields_[k].type==MGJ_STRING || fields_[k].type==MGJ_NUMBER)
                    put(e.safe,sizeof e.safe,val,fields_[k].len<24?fields_[k].len:24);  // number text is not NUL-terminated
                else put(e.safe,sizeof e.safe,fields_[k].type==MGJ_TRUE?"true":fields_[k].type==MGJ_FALSE?"false":
                                                     fields_[k].type==MGJ_NULL?"null":"nested");
            } else if(id && fields_[k].type==MGJ_STRING) {
                // A lowercase-letters-only word of 3+ before the first '-'
                // or ':' (a scheme like "homelink"), and the length. Hex or
                // digits never show (a MAC or address byte).
                char prefix[16]={};size_t c=0;bool letters=true;
                while(c<fields_[k].len && c<15 && val[c]!='-' && val[c]!=':') {letters=letters && val[c]>='a' && val[c]<='z';prefix[c]=val[c];++c;}
                bool hexOnly=true;for(size_t q=0;q<c;q++)hexOnly=hexOnly && val[q]>='a' && val[q]<='f';
                if(c>=fields_[k].len || c>=15 || c<3 || !letters || hexOnly)memset(prefix,0,sizeof prefix);
                if(e.safe[0])putc_(e.safe,sizeof e.safe,',');
                put(e.safe,sizeof e.safe,key,20);putc_(e.safe,sizeof e.safe,'=');
                put(e.safe,sizeof e.safe,prefix[0]?prefix:"?");putc_(e.safe,sizeof e.safe,'/');putnum(e.safe,sizeof e.safe,fields_[k].len);
            }
        }
        if(!e.kind[0])put(e.kind,sizeof e.kind,"(none)");
        memset(fields_,0,sizeof fields_);
    }
    Asm rx_,tx_;
    mgls_jfield_t fields_[MGLS_JSON_MAX_FIELDS]={};
    SetupTraceEntry ring_[kEntries];
    size_t next_=0,count_=0;
    uint32_t total_=0;
};
}
