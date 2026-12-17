# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Compile the entire low-memory chat implementation against a fake Link transport."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_cjson import cjson_dir, cjson_source  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


class ChatLinkErrors(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        source = (ROOT / 'components/muse/muse_chat_link.c').read_text()
        # Keep all production declarations/functions together. Only platform
        # includes are replaced; the public and shared-helper APIs stay real.
        source = re.sub(r'^#include .*$', '', source, flags=re.MULTILINE)
        code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_compat.h"
#include "cJSON.h"
#include "muse_chat.h"
#include "muse_chat_priv.h"
#include "muse_text.h"
#define ESP_LOGW(tag,...) ((void)(tag))
#define ESP_LOGI(tag,...) ((void)(tag))
#define portMAX_DELAY 0
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
typedef int SemaphoreHandle_t;
static int xSemaphoreCreateMutex(void) { return 1; }
static void xSemaphoreTake(int lock, int wait) { (void)lock; (void)wait; }
static void xSemaphoreGive(int lock) { (void)lock; }
static void vTaskDelay(int ticks) { (void)ticks; }
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
/* The review copy as the replies kept, by message: what the chat keeps and takes back. */
static char kept[8][80];
static int nkept;
static uint32_t muse_review_turn(void) { nkept = 0; return 1; }
static void muse_review_store_reply(uint32_t turn, const char *message, const char *text, bool shortened) {
    (void)turn; (void)text; (void)shortened;
    if (nkept < 8) snprintf(kept[nkept++], sizeof(kept[0]), "%s", message);
}
static void muse_review_drop(const char *message) {
    for (int i = 0; i < nkept; i++) {
        if (strcmp(kept[i], message)) continue;
        memmove(kept[i], kept[i + 1], (size_t)(nkept - i - 1) * sizeof(kept[0]));
        nkept--;
        return;
    }
}
#endif
typedef struct { unsigned count, size; unsigned char data[8][80]; } fake_queue_t;
typedef fake_queue_t *QueueHandle_t;
static fake_queue_t queue;
static QueueHandle_t xQueueCreate(unsigned count, unsigned size) {
    assert(count == 8 && size <= 80); queue.size=size; return &queue;
}
static void xQueueReset(QueueHandle_t q) { q->count=0; }
static int xQueueSend(QueueHandle_t q, const void *p, int wait) {
    (void)wait; if(q->count==8) return 0;
    memcpy(q->data[q->count++],p,q->size); return 1;
}
static int xQueueReceive(QueueHandle_t q, void *p, int wait) {
    (void)wait; if(!q->count) return 0; memcpy(p,q->data[0],q->size);
    --q->count; memmove(q->data[0],q->data[1],q->count*sizeof(q->data[0])); return 1;
}
static int64_t now=10000000;
static int64_t esp_timer_get_time(void) { return now; }
static uint32_t esp_random(void) { return 42; }
static bool muse_link_hatch_linked(void) { return true; }
static bool muse_wifi_connected(void) { return true; }
static bool muse_link_req_ready(void) { return true; }
#define MUSE_LINK_REQ_TOO_LARGE (-2)   /* muse_link.h */
typedef void (*frame_fn)(void *,int,const uint8_t *,size_t,bool);
static struct { frame_fn cb; void *ctx; int id; } requests[2];
static int next_id, allocation_attempts, fail_allocation, fail_send;
static size_t largest_reallocation;
static int operations[20], operation_count;
static void operation(int n) { if(operation_count<20) operations[operation_count++]=n; }
static void *test_malloc(size_t n) {
    allocation_attempts++;
    if(fail_allocation) { fail_allocation--; return NULL; }
    return malloc(n);
}
static void *test_realloc(void *p,size_t n) {
    allocation_attempts++;
    if(n>largest_reallocation) largest_reallocation=n;
    if(fail_allocation) { fail_allocation--; return NULL; }
    return realloc(p,n);
}
static int64_t muse_link_req_open(const char *verb,const char *path,const char *const *headers,
                                 bool end,frame_fn cb,void *ctx) {
    assert(!strcmp(verb,"POST") && !end);
    int slot=!strcmp(path,"/chat/subscribe");
    assert(slot || !strcmp(path,"/chat/stream"));
    if(slot) {
        bool ndjson=false;
        for(int i=0;headers[i];i+=2) if(!strcmp(headers[i],"Accept")) ndjson=!strcmp(headers[i+1],"application/x-ndjson");
        assert(ndjson);
    }
    requests[slot].cb=cb; requests[slot].ctx=ctx; requests[slot].id=++next_id;
    operation(slot ? 3 : 1); return next_id;
}
static bool muse_link_req_send(int64_t id,const void *data,size_t len,bool end,int wait) {
    (void)wait;
    if(fail_send) { fail_send--; return false; }
    if(id==requests[1].id) { assert(end && len==2 && !memcmp(data,"{}",2)); operation(4); }
    else {
        assert(id==requests[0].id);
        if(end) operation(5);
        else if(len>20 && ((const char*)data)[0]=='{') {
            assert(strstr(data,"\"output_modality\":\"text\"")); operation(2);
        }
    }
    return true;
}
static void muse_link_req_cancel(int64_t id) { (void)id; }
void muse_hatch_wav_header(uint8_t p[MUSE_HATCH_WAV_HEADER],uint32_t rate) {
    assert(rate==16000); memset(p,0,MUSE_HATCH_WAV_HEADER);
}
size_t muse_hatch_base64(const uint8_t *p,size_t n,char *out) {
    (void)p; size_t len=(n+2)/3*4; memset(out,'A',len); return len;
}
void muse_hatch_tail_words(const char *text,char *out,size_t cap) { strlcpy(out,text,cap); }
const char *muse_chat_node_id(void) { return "gadget-0a1b2c"; }
bool muse_hatch_caption_at(const char *text,size_t at,char *out,size_t cap) {
    (void)at; strlcpy(out,text,cap); return text[0]!=0;
}
#define malloc test_malloc
#define realloc test_realloc
''' + source + r'''
#undef malloc
#undef realloc
static void feed(int slot,int status,const char *p,size_t n,bool end) {
    requests[slot].cb(requests[slot].ctx,status,(const uint8_t*)p,n,end);
}
static void sub(const char *p) { feed(RX_SUB,200,p,strlen(p),false); }
static void bytewise(const char *p) {
    for(size_t i=0;i<strlen(p);i++) feed(RX_SUB,200,p+i,1,false);
}
static void ack(const char *body) { feed(RX_NOTE,200,body,strlen(body),true); pump(); }
static void note_ack(void) { ack("{\"result\":{\"message_id\":\"note\",\"reply_to_message_id\":\"parent\"}}"); }
static void begin(void) {
    muse_hatch_turn_begin(); assert(s_turn.phase==T_TALKING);
    pump(); assert(s_turn.phase==T_TALKING);
}
static void release(void) { muse_hatch_turn_end(); assert(s_turn.phase==T_ACK); }
static void final(const char *id,const char *parent,const char *text) {
    char line[2048];
    snprintf(line,sizeof(line),"{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"%s\",\"reply_to_message_id\":\"%s\",\"display_text\":\"%s\"}}\n",id,parent,text);
    sub(line);
}
static void assert_replied(const char *text) {
    pump(); assert(s_turn.phase==T_REPLY && s_turn.replied); assert(!strcmp(s_turn.text,text));
}
static void streaming(void) {
    begin(); assert(operation_count==2 && operations[0]==1 && operations[1]==2);
    assert(!s_stream[RX_SUB]); release();
    assert(operation_count==5 && operations[2]==3 && operations[3]==4 && operations[4]==5);
    sub("{\"type\":\"event\",\"seq\":100,\"event\":\"agent.status\",\"payload\":{\"status\":\"idle\"}}\n");
    const char *events=
        "{\"type\":\"subscribed\"}\n"
        "{\"type\":\"event\",\"seq\":101,\"event\":\"delta.text_append\",\"payload\":{\"seq\":1,\"event_name\":\"message.assistant\",\"message_id\":\"reply\",\"parent_message_id\":\"note\",\"display_text\":null,\"content\":null,\"text\":\"Hello \"}}\n"
        "{\"type\":\"event\",\"seq\":102,\"event\":\"delta.text_append\",\"payload\":{\"seq\":1,\"event_name\":\"message.assistant\",\"type\":\"text\",\"message_id\":\"reply\",\"text\":\"world\"}}\n"
        "{\"type\":\"event\",\"seq\":103,\"event\":\"delta.message_done\",\"payload\":{\"seq\":1,\"event_name\":\"message.assistant\",\"message_id\":\"reply\"}}\n";
    bytewise(events); assert(s_pending_count==1 && !s_turn.replied);
    assert(!strcmp(s_pending[0].text,"Hello world"));
    final("reply","note","Hello world"); assert(s_pending_count==1);
    note_ack(); assert_replied("Hello world");
    final("reply","note","Hello world"); assert_replied("Hello world");
    char text[72]; assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_SENT);
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_REPLY);
    now+=20000000; pump(); assert(s_turn.phase==T_IDLE);
}
static void correlation(void) {
    begin(); release();
    for(int i=0;i<5;i++) { char id[10]; snprintf(id,sizeof(id),"other%d",i); final(id,"elsewhere","Other chat"); }
    assert(s_pending_count==2); /* bounded provisional candidates, no fatal flag */
    final("reply","note","Early reply"); note_ack(); assert_replied("Early reply");
    for(int i=0;i<5;i++) { char id[10]; snprintf(id,sizeof(id),"other%d",i); final(id,"elsewhere","Other chat"); }
    assert(!s_pending_count); assert_replied("Early reply");
    final("second","parent","Second"); assert_replied("Early reply Second");
    final("unparented","","Live"); assert_replied("Early reply Second Live");
    muse_hatch_turn_cancel(); begin(); release();
    final("evicted","note","Too early"); final("other1","elsewhere","Other"); final("other2","elsewhere","Other");
    note_ack(); assert(!s_turn.replied && s_turn.phase==T_REPLY);
    now+=REPLY_TIMEOUT_US+1; pump();
    assert(s_turn.phase==T_IDLE && strstr(s_turn.error,"BUFFER LIMIT"));
    begin(); assert(!s_early_evicted); release(); note_ack();
    final("fresh","note","Recovered"); assert_replied("Recovered");
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    final("first","note","First"); final("second","note","Second"); final("third","note","Third");
    assert(s_pending_count==2 && !s_early_evicted);
    assert(!strcmp(s_pending[0].msg,"second") && !strcmp(s_pending[1].msg,"third"));
    assert_replied("Second Third"); /* newest two finals between voice-task polls */
}

static void delta(const char *event,const char *id,const char *parent,const char *text) {
    char line[2048];
    snprintf(line,sizeof(line),"{\"type\":\"event\",\"event\":\"delta.%s\",\"payload\":{\"message_id\":\"%s\",\"parent_message_id\":\"%s\",\"text\":\"%s\"}}\n",event,id,parent,text);
    sub(line);
}
static void rejected_deltas(void) {
    begin(); release(); note_ack();
    delta("message_start","other","elsewhere","");
    delta("text_append","other","","Wrong reply");
    delta("message_done","other","","");
    final("other","","Wrong final");
    pump(); assert(!s_pending_count && !s_turn.replied && s_turn.phase==T_REPLY);
    assert(!s_delta.text[0]);
    delta("message_start","reply","note","");
    delta("text_append","reply","","Our reply");
    delta("message_done","reply","","");
    assert_replied("Our reply");
}
static void rejected_before_ack(void) {
    begin(); release();
    delta("message_start","other","elsewhere","");
    note_ack();
    delta("text_append","other","","Wrong reply");
    delta("message_done","other","","");
    pump(); assert(!s_pending_count && !s_turn.replied);
    final("reply","note","Our reply"); assert_replied("Our reply");
    muse_hatch_turn_cancel(); begin(); release();
    final("other","elsewhere","Early wrong final"); note_ack();
    final("other","","Wrong final repeated");
    pump(); assert(!s_pending_count && !s_turn.replied);
}

static void bounded_rejections(void) {
    begin(); release(); note_ack();
    delta("message_start","reply","note","");
    char id[20];
    for(int i=0;i<9;i++) { /* exceed the eight rejected IDs retained per turn */
        snprintf(id,sizeof(id),"other%d",i);
        delta("message_start",id,"elsewhere","");
    }
    final("other0","","Wrong final"); final(id,"","Overflow final");
    pump(); assert(!s_pending_count && !s_turn.replied);
    delta("text_append","reply","","Our reply");
    delta("message_done","reply","","");
    assert_replied("Our reply");
    final("second","note","Second"); assert_replied("Our reply Second");
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    final("other0","","New turn"); assert_replied("New turn"); /* reset remembered IDs and overflow */
}
static void oversized(void) {
    begin(); release(); note_ack();
    bytewise("{\"type\":\"event\",\"seq\":1,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"reply\",\"parent_message_id\":\"note\",\"text\":\"Retained text\"}}\n");
    sub("{\"metadata\":{\"nested\":[{\"text\":\"");
    for(int i=0;i<5000;i++) sub("x");
    bytewise("\\\"escaped\\\\text\"}]},\"payload\":{\"message_id\":\"reply\"},\"type\":\"event\",\"seq\":2,\"event\":\"delta.message_done\"}\n");
    assert(largest_reallocation<=ROW_MAX); assert_replied("Retained text");
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"long\",\"display_text\":\"");
    for(int i=0;i<5000;i++) sub("x");
    sub("\",\"reply_to_message_id\":\"note\"}}\n");
    pump(); assert(s_turn.replied && strlen(s_turn.text)==TEXT_MAX-1);
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    for(int i=0;i<ROW_MAX+1;i++) sub("x");
    assert(s_skipped_big && s_rx[RX_SUB].overflow && largest_reallocation<=ROW_MAX);
    sub("\n{\"type\":\"subscribed\"}\r\n");
    assert(!s_rx[RX_SUB].body && !s_rx[RX_SUB].overflow);
    final("after","note","After oversized line"); assert_replied("After oversized line");
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    fail_allocation=1; sub("{\"type\":"); sub("\"event\"}\n");
    assert(s_skipped_big && !s_rx[RX_SUB].body);
    final("oom","note","After allocation failure"); assert_replied("After allocation failure");
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    bytewise("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"last\",\"display_text\":\"Terminal line\"}}");
    feed(RX_SUB,200,NULL,0,true); assert_replied("Terminal line");
}
static void unicode_and_fields(void) {
    begin(); release(); note_ack();
    bytewise("{\"type\":\"event\",\"event\":\"message.assistant\",\"message_id\":\"envelope\",\"payload\":{\"type\":\"ignored\",\"message_id\":\"reply\",\"id\":\"fallback\",\"reply_to_message_id\":\"note\",\"parent_message_id\":\"elsewhere\",\"display_text\":\"Hi \\uD83D\\uDE00 café \\\"yes\\\"\\nnext\",\"content\":\"wrong\",\"text\":\"wrong\",\"metadata\":{\"display_text\":\"also wrong\"}},\"message_id\":\"late-envelope\"}\n");
    assert_replied("Hi 😀 café \"yes\"\nnext");
    assert(!strcmp(s_turn.seen[0],"reply"));
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    sub("{\"type\":\"event\",\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"long\",\"text\":\"");
    for(int i=0;i<TEXT_MAX-3;i++) sub("a");
    sub("\"}}\n");
    bytewise("{\"type\":\"event\",\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"long\",\"text\":\"😀tail\"}}\n");
    sub("{\"type\":\"event\",\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"long\"}}\n");
    pump(); assert(s_turn.replied && strlen(s_turn.text)==TEXT_MAX-3);
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    bytewise("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"bad\",\"text\":\"\\uD800oops\"}}\n");
    assert(!s_pending_count); final("good","note","Recovered"); assert_replied("Recovered");
}
static void retry_and_stale(void) {
    fail_allocation=1; muse_hatch_turn_begin(); assert(s_turn.phase==T_IDLE && strstr(s_turn.error,"MEMORY"));
    begin(); release();
    char big[ACK_MAX+1]; memset(big,'x',sizeof(big)); feed(RX_NOTE,200,big,sizeof(big),true);
    pump(); assert(s_turn.phase==T_IDLE && s_turn.error[0]);
    begin(); release();
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"text\":\"unfinished");
    frame_fn old=requests[RX_SUB].cb; void *old_ctx=requests[RX_SUB].ctx;
    muse_hatch_turn_cancel(); begin();
    old(old_ctx,403,NULL,0,true); pump(); assert(s_turn.phase==T_TALKING);
    fail_send=1; int16_t pcm[1024]={0}; muse_hatch_turn_audio(pcm,1024);
    assert(s_turn.phase==T_IDLE && strstr(s_turn.error,"KEEP UP"));
    begin(); release(); note_ack(); final("reply","note","Retry works"); assert_replied("Retry works");
}
static void denied_and_ack(void) {
    int statuses[]={403,401,404,-1,-2}; const char *errors[]={"ACCESS DENIED (403)","AUTH REQUIRED (401)","HTTP 404","LOST CONNECTION","REPLY TOO LONG"};
    for(unsigned i=0;i<5;i++) {
        begin(); release(); feed(RX_SUB,statuses[i],NULL,0,true); pump();
        assert(s_turn.phase==T_IDLE && strstr(s_turn.error,errors[i]));
    }
    begin(); release(); feed(RX_NOTE,-2,NULL,0,true); pump();
    assert(s_turn.phase==T_IDLE && strstr(s_turn.error,"REPLY TOO LONG"));
    begin(); release(); ack("{}"); assert(s_turn.phase==T_IDLE && s_turn.error[0]);
    begin(); release(); feed(RX_SUB,200,NULL,0,true); note_ack();
    assert(s_turn.phase==T_IDLE && strstr(s_turn.error,"LOST CONNECTION"));
    begin(); release(); note_ack(); now+=REPLY_TIMEOUT_US+1; pump();
    assert(s_turn.phase==T_IDLE && strstr(s_turn.error,"NO REPLY"));
    begin(); release(); note_ack(); final("retry","note","Recovered"); assert_replied("Recovered");
}
static void transcript_and_lines(void) {
    begin(); release();
    int before=allocation_attempts;
    sub("{\"type\":\"event\",\"event\":\"message.user\",\"payload\":{\"message_id\":\"note\",\"display_text\":\"Hello\\n[file:audio/wav note]\"}}\r\n"
        "{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"reply\",\"reply_to_message_id\":\"note\",\"display_text\":\"Hi\"}}\n");
    assert(allocation_attempts==before); /* complete lines parse in Link's buffer */
    note_ack(); assert_replied("Hi");
    char text[72]; assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_SENT);
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_HEARD && !strcmp(text,"Hello"));
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_REPLY);
}
static void numbered(int seq,const char *event,const char *id,const char *parent,const char *text) {
    char line[512];
    snprintf(line,sizeof(line),"{\"type\":\"event\",\"seq\":%d,\"event\":\"%s\",\"payload\":{\"message_id\":\"%s\",\"reply_to_message_id\":\"%s\",\"text\":\"%s\"}}\n",seq,event,id,parent,text);
    sub(line);
}
/* The user's row is numbered with the rows, far above the live events; Muse's row keeps the number
 * it took when it started, so a newer user row can come first. */
static void rows_and_live_events_numbered_apart(void) {
    begin(); release(); note_ack();
    numbered(977,"message.user","note","","What time is it?");
    numbered(5,"delta.message_start","reply","note","");
    numbered(6,"delta.text_append","reply","","Noon");
    numbered(6,"delta.text_append","reply","","Noon");   /* a repeated live event is still dropped */
    numbered(7,"delta.message_done","reply","","");
    assert_replied("Noon");
    char text[72]; assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_SENT);
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_HEARD && !strcmp(text,"What time is it?"));
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(980,"message.assistant","late","note","And later");
    assert_replied("Noon And later");
}
/* Another client's message is saved while this note waits, and Muse streams its answer: streamed pieces
 * name no request, so they aren't this note's reply. */
static void another_clients_reply(void) {
    begin(); release(); note_ack();
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(5,"delta.message_start","r","","");
    numbered(6,"delta.text_append","r","","Phone answer");
    numbered(7,"delta.message_done","r","","");
    pump();
    assert(!s_turn.replied);
}
/* The same before the ACK: the reply waits for it, and the ACK says the row before it wasn't this note's. */
static void another_clients_reply_before_the_ack(void) {
    begin(); release();
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(5,"delta.message_start","r","","");
    numbered(6,"delta.text_append","r","","Phone answer");
    numbered(7,"delta.message_done","r","","");
    note_ack();
    pump();
    assert(!s_turn.replied);
}
/* Two replies of another client's start before the ACK, then our row: the older one is still another's. */
static void two_foreign_starts_before_the_ack(void) {
    begin(); release();
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(5,"delta.message_start","a","","");
    numbered(6,"delta.message_start","b","","");
    numbered(982,"message.user","note","","What time is it?");
    note_ack();
    numbered(7,"delta.text_append","a","","Phone answer");
    numbered(8,"delta.message_done","a","","");
    pump();
    assert(!s_turn.replied);
}
/* The same, the older one finishing before the ACK too: still another's. */
static void a_replaced_foreign_stream_finished_before_the_ack(void) {
    begin(); release();
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(5,"delta.message_start","a","","");
    numbered(6,"delta.message_start","b","","");
    numbered(982,"message.user","note","","What time is it?");
    numbered(7,"delta.text_append","a","","Phone answer");
    numbered(8,"delta.message_done","a","","");
    note_ack();
    pump();
    assert(!s_turn.replied);
}
/* A stream naming another client's row, replaced by ours before the ACK: its later pieces naming none stay its own. */
static void a_replaced_stream_keeps_the_request_it_named(void) {
    begin(); release();
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(5,"delta.message_start","a","phone","");
    numbered(982,"message.user","note","","What time is it?");
    numbered(6,"delta.message_start","b","note","");
    note_ack();
    numbered(7,"delta.text_append","a","a","Phone answer");
    numbered(8,"delta.message_done","a","","");
    pump();
    assert(!s_turn.replied);
}
/* A reply shown for the note, another client's row, then that reply's row emptied naming no request: taken back. */
static void a_shown_reply_emptied_after_another_clients_row(void) {
    begin(); release(); note_ack();
    final("a","note","First"); pump(); final("b","note","Second"); assert_replied("First Second");
    numbered(983,"message.user","phone","","Sent from the app");
    final("a","",""); pump(); assert(!strcmp(s_turn.text,"Second"));
}
/* The same for a reply taken as ours naming no request. */
static void a_shown_parentless_reply_emptied_after_another_clients_row(void) {
    begin(); release(); note_ack();
    final("a","","First"); pump(); final("b","note","Second"); assert_replied("First Second");
    numbered(983,"message.user","phone","","Sent from the app");
    final("a","",""); pump(); assert(!strcmp(s_turn.text,"Second"));
}
/* After the ACK: another client's row, ours, a reply naming no request finished (taken for ours), then its row naming
 * the other client's message: the final queued for the voice task goes, and nothing is shown. */
static void a_finished_provisional_reply_named_anothers_later(void) {
    begin(); release(); note_ack();
    numbered(976,"message.user","phone","","Sent from the app");
    numbered(977,"message.user","note","","What time is it?");
    numbered(5,"delta.message_start","a","","");
    numbered(6,"delta.text_append","a","a","Phone answer");
    numbered(7,"delta.message_done","a","","");
    numbered(978,"message.assistant","a","phone","Phone answer");
    pump();
    assert(!s_turn.replied);
}
/* Before the ACK: another client's reply row with no text yet, then its done naming no request: still another's. */
static void a_foreign_row_then_its_parentless_done_before_the_ack(void) {
    begin(); release();
    numbered(976,"message.user","note","","What time is it?");
    sub("{\"type\":\"event\",\"seq\":978,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"m\",\"reply_to_message_id\":\"phone\",\"display_text_ready\":true}}\n");
    numbered(8,"delta.message_done","m","m","Phone answer");
    note_ack();
    pump();
    assert(!s_turn.replied);
}
/* Three replies shown, then another client's row: the oldest's withdrawal naming no request is still ours. */
static void a_third_shown_reply_emptied_after_another_clients_row(void) {
    begin(); release(); note_ack();
    final("a","","First"); pump(); final("b","","Second"); pump(); final("c","","Third"); pump();
    assert(!strcmp(s_turn.text,"First Second Third"));
    numbered(983,"message.user","phone","","Sent from the app");
    final("a","",""); pump(); assert(!strcmp(s_turn.text,"Second Third"));
}
/* Before the ACK: three of another client's reply rows with no text yet, then the first one's done naming no
 * request: still another's. */
static void three_foreign_rows_then_the_first_ones_done_before_the_ack(void) {
    begin(); release();
    numbered(976,"message.user","note","","What time is it?");
    sub("{\"type\":\"event\",\"seq\":978,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"m\",\"reply_to_message_id\":\"phone\",\"display_text_ready\":true}}\n");
    sub("{\"type\":\"event\",\"seq\":979,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"n\",\"reply_to_message_id\":\"phone\",\"display_text_ready\":true}}\n");
    sub("{\"type\":\"event\",\"seq\":980,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"o\",\"reply_to_message_id\":\"phone\",\"display_text_ready\":true}}\n");
    numbered(8,"delta.message_done","m","","Phone answer");
    note_ack();
    pump();
    assert(!s_turn.replied);
}
/* Our own row and a reply naming no request before the ACK: ours once the ACK names the note. */
static void own_row_and_reply_before_the_ack(void) {
    begin(); release();
    numbered(977,"message.user","note","","What time is it?");
    numbered(5,"delta.message_start","r","","");
    numbered(6,"delta.text_append","r","","Noon");
    numbered(7,"delta.message_done","r","","");
    note_ack();
    assert_replied("Noon");
}
/* After another client's row, a reply whose start names this note: its pieces naming nothing are its own. */
static void a_named_reply_after_another_clients_row(void) {
    begin(); release(); note_ack();
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(5,"delta.message_start","r","note","");
    numbered(6,"delta.text_append","r","","Noon");
    numbered(7,"delta.message_done","r","","");
    assert_replied("Noon");
}
/* How Muse answers on the main chat: text pieces name the reply itself (linux/tests/test_send_and_wait.py). */
static void pieces_naming_their_own_reply(void) {
    begin(); release(); note_ack();
    numbered(977,"message.user","note","","What time is it?");
    numbered(5,"delta.message_start","r","","");
    numbered(6,"delta.text_append","r","r","Noon");
    numbered(7,"delta.message_done","r","","");
    numbered(978,"message.assistant","r","note","Noon");
    assert_replied("Noon");
}
/* A reply declined after another client's row is still ours when its finished row names the note. */
static void a_declined_reply_named_ours_later(void) {
    begin(); release(); note_ack();
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(5,"delta.message_start","r","","");
    numbered(6,"delta.text_append","r","","Noon");
    numbered(980,"message.assistant","r","note","Noon");
    assert_replied("Noon");
}
/* A reply declined after another client's row stays declined when our row comes next. */
static void a_declined_reply_stays_declined_after_our_row(void) {
    begin(); release(); note_ack();
    numbered(981,"message.user","phone","","Sent from the app");
    numbered(5,"delta.message_start","r","","");
    numbered(6,"delta.message_start","q","","");
    numbered(982,"message.user","note","","What time is it?");
    numbered(7,"delta.text_append","r","","Phone answer");
    numbered(8,"delta.message_done","r","","");
    numbered(9,"delta.text_append","q","","Another");
    numbered(10,"delta.message_done","q","","");
    pump(); assert(!s_turn.replied && !s_pending_count);
}
/* Muse's reply row keeps 980, the number it took when it started, so another message at 981 can come
 * before its final row: emptied on purpose, that row still takes back what streamed, queued or shown. */
static void a_late_emptied_row_after_a_newer_user_row(void) {
    for (int shown=0; shown<2; shown++) {
        if (shown) muse_hatch_turn_cancel();
        begin(); release(); note_ack();
        numbered(977,"message.user","note","","What time is it?");
        numbered(5,"delta.message_start","reply","note","");
        numbered(6,"delta.text_append","reply","","Draft answer");
        numbered(7,"delta.message_done","reply","","");
        if (shown) assert_replied("Draft answer");
        numbered(981,"message.user","phone","","Sent from the app");
        sub("{\"type\":\"event\",\"seq\":980,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"reply\",\"reply_to_message_id\":\"note\",\"display_text\":\"\"}}\n");
        pump(); assert(!s_pending_count && !s_turn.text[0] && !s_turn.shown[0]);
        numbered(8,"delta.text_append","reply",""," more");
        numbered(9,"delta.message_done","reply","","");
        pump(); assert(!s_pending_count && !s_turn.text[0] && !s_turn.shown[0]);
    }
}
static void text_modality(void) {
    char body[MUSE_NOTE_HEAD_MAX+sizeof(MUSE_HATCH_NOTE_TAIL)];
    size_t n=muse_note_head(body,sizeof(body),muse_chat_node_id());
    assert(n);
    memcpy(body+n,MUSE_HATCH_NOTE_TAIL,sizeof(MUSE_HATCH_NOTE_TAIL));
    cJSON *text=cJSON_Parse(body);
    assert(text);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(text,"output_modality")),"text"));
    /* the gadget's node at the top level, never chat_context */
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(text,"node_id")),"gadget-0a1b2c"));
    assert(!cJSON_GetObjectItem(text,"chat_context")&&!cJSON_GetObjectItem(text,"session_id")&&!cJSON_GetObjectItem(text,"thread_id"));
    const char *device=cJSON_GetStringValue(cJSON_GetObjectItem(text,"device"));
    assert(device && !strcmp(device,"mcu-wearable"));
    cJSON_Delete(text);
    /* the recording goes in as one WAV item */
    n=muse_note_head(body,sizeof(body),muse_chat_node_id());
    memcpy(body+n,"UklGRg==" MUSE_HATCH_NOTE_TAIL,sizeof("UklGRg==" MUSE_HATCH_NOTE_TAIL));
    text=cJSON_Parse(body);
    assert(text);
    cJSON *item=cJSON_GetArrayItem(cJSON_GetObjectItem(text,"items"),0);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(item,"mime_type")),"audio/wav"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(item,"data_base64")),"UklGRg=="));
    cJSON_Delete(text);
    /* a node id keeps only its own characters, so JSON's specials can't break the body */
    n=muse_note_head(body,sizeof(body),"bad\"node\\\n");
    assert(n);
    memcpy(body+n,MUSE_HATCH_NOTE_TAIL,sizeof(MUSE_HATCH_NOTE_TAIL));
    text=cJSON_Parse(body);
    assert(text && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(text,"node_id")),"badnode"));
    cJSON_Delete(text);
    /* a buffer too small for the head is refused */
    assert(muse_note_head(body,40,muse_chat_node_id())==0);
    /* no node (none the credentials are for), or none left of one: no note goes under none */
    assert(muse_note_head(body,sizeof(body),"")==0 && muse_note_head(body,sizeof(body),NULL)==0);
    assert(muse_note_head(body,sizeof(body),"\"\\\n")==0);
}
/* A row with an empty display_text empties its message on purpose: nothing of what streamed shows, whether its done
 * event is still waiting or comes after the row. A later message still does. */
static void emptied_row_shows_nothing_streamed(void) {
    begin(); release(); note_ack();
    delta("message_start","reply","note","");
    delta("text_append","reply","","Draft answer");
    delta("message_done","reply","","");
    final("reply","note","");
    pump(); assert(!s_pending_count && !s_turn.replied);
    muse_hatch_turn_cancel(); begin(); release(); note_ack();
    delta("message_start","reply","note","");
    delta("text_append","reply","","Draft answer");
    final("reply","note","");
    delta("message_done","reply","","");
    pump(); assert(!s_pending_count && !s_turn.replied);
    final("next","note","Real answer"); assert_replied("Real answer");
    /* Already shown: the row takes its text back, leaving the rest, or nothing. */
    final("draft","note","Draft answer"); assert_replied("Real answer Draft answer");
    final("draft","note",""); pump(); assert(!strcmp(s_turn.text,"Real answer") && !strcmp(s_turn.shown,"Real answer"));
    final("next","note",""); pump(); assert(!s_turn.text[0] && s_turn.replied);
    char text[72]; int ev, last=MUSE_HATCH_EV_NONE;
    while((ev=muse_hatch_turn_event(text,sizeof(text)))!=MUSE_HATCH_EV_NONE) last=ev;
    assert(last==MUSE_HATCH_EV_REPLY && !text[0]);
    now+=SETTLE_US+1; pump(); assert(s_turn.phase==T_IDLE);
}
/* A shown reply emptied by its row: taken back whatever order its rows come in (a persisted row numbers its own
 * sequence), once for two rows, and a piece streamed after the row doesn't bring it back. */
static void emptied_row_takes_back_a_shown_reply(void) {
    begin(); release(); note_ack();
    final("a","note","First"); pump(); final("b","note","Second"); assert_replied("First Second");
    final("a","note",""); pump(); assert(!strcmp(s_turn.text,"Second"));
    final("c","note","Third"); assert_replied("Second Third");
    final("c","note",""); final("c","note",""); pump(); assert(!strcmp(s_turn.text,"Second"));
    sub("{\"type\":\"event\",\"seq\":1149,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"d\",\"reply_to_message_id\":\"note\",\"text\":\"Fourth\"}}\n");
    sub("{\"type\":\"event\",\"seq\":1150,\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"d\"}}\n");
    assert_replied("Second Fourth");
    sub("{\"type\":\"event\",\"seq\":977,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"d\",\"reply_to_message_id\":\"note\",\"display_text\":\"\"}}\n");
    pump(); assert(!strcmp(s_turn.text,"Second"));
    delta("message_start","e","note","");
    delta("text_append","e","","Fifth");
    final("e","note","");
    delta("text_append","e",""," more");
    delta("message_done","e","","");
    pump(); assert(!strcmp(s_turn.text,"Second"));
}
/* A shown message's row again (as after its done event) doesn't stop the one shown after it being taken back. */
static void emptied_row_after_a_repeated_row(void) {
    begin(); release(); note_ack();
    final("a","note","First"); pump(); final("b","note","Second"); pump();
    final("a","note","First"); pump(); final("c","note","Third"); assert_replied("First Second Third");
    final("b","note",""); pump(); assert(!strcmp(s_turn.text,"First Third"));
}
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
/* A reply none of which fit the caption, its live done and then its row: it's kept for review once. */
static void unshown_reply_and_its_row_are_reviewed_once(void) {
    begin(); release(); note_ack();
    static char full[TEXT_MAX]; memset(full,'a',TEXT_MAX-1); full[TEXT_MAX-1]='\0';
    final("a","note",full); pump();
    sub("{\"type\":\"event\",\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"b\",\"reply_to_message_id\":\"note\","
        "\"display_text\":\"Second\"}}\n");
    pump(); final("b","note","Second"); pump();
    assert(nkept==2 && !strcmp(kept[0],"a") && !strcmp(kept[1],"b"));
}
/* A reply none of which fit the caption is still kept for review: its emptied row takes it back from there too. */
static void unshown_reply_emptied_leaves_the_review(void) {
    begin(); release(); note_ack();
    static char full[TEXT_MAX]; memset(full,'a',TEXT_MAX-1); full[TEXT_MAX-1]='\0';
    final("a","note",full); pump(); final("b","note","Second"); pump();
    assert(nkept==2);
    final("b","note",""); pump();
    assert(nkept==1 && !strcmp(kept[0],"a"));
}
/* Taking back the first of two shown replies takes it, not the other, from the review copy. */
static void emptied_row_leaves_the_other_reviewed(void) {
    begin(); release(); note_ack();
    final("a","note","First"); pump(); final("b","note","Second"); assert_replied("First Second");
    assert(nkept==2);
    final("a","note",""); pump(); assert(!strcmp(s_turn.text,"Second"));
    assert(nkept==1 && !strcmp(kept[0],"b"));
}
#endif
/* A message emptied by its row before it streamed: what streams of it after never shows. */
static void emptied_before_it_streamed(void) {
    begin(); release(); note_ack();
    final("a","note","");
    delta("message_start","a","note","");
    delta("text_append","a","","Draft answer");
    delta("message_done","a","","");
    pump(); assert(!s_pending_count && !s_turn.replied && !s_turn.text[0]);
}
/* A reply taken back, given text again, then taken back again after another shows: it goes each time. */
static void emptied_again_after_its_text_came_back(void) {
    begin(); release(); note_ack();
    final("a","note","First"); pump(); final("b","note","Second"); assert_replied("First Second");
    final("a","note",""); pump(); assert(!strcmp(s_turn.text,"Second"));
    final("a","note","First again"); pump(); assert(!strcmp(s_turn.text,"Second First again"));
    final("c","note","Third"); pump(); assert(!strcmp(s_turn.text,"Second First again Third"));
    final("a","note",""); pump(); assert(!strcmp(s_turn.text,"Second Third"));
}
/* A shown reply's emptied row and then its corrected row, both before the voice task looks: the correction shows. */
static void emptied_then_corrected_before_a_poll(void) {
    begin(); release(); note_ack();
    final("a","note","Draft answer"); assert_replied("Draft answer");
    final("a","note",""); final("a","note","Corrected answer"); pump();
    assert(!strcmp(s_turn.text,"Corrected answer"));
}
/* Persisted rows, the user's own included, number their own sequence apart from live events. */
static void user_row_with_a_lower_persisted_sequence(void) {
    begin(); release(); note_ack();
    sub("{\"type\":\"event\",\"seq\":1150,\"event\":\"delta.message_start\",\"payload\":{\"message_id\":\"r\",\"reply_to_message_id\":\"note\"}}\n");
    sub("{\"type\":\"event\",\"seq\":977,\"event\":\"message.user\",\"payload\":{\"message_id\":\"note\",\"display_text\":\"Hello\"}}\n");
    pump(); assert(s_turn.heard);
}
/* The only reply shown, taken back: the caption lookup shows nothing (should the empty reply event be lost). */
static void caption_lookup_after_a_take_back(void) {
    begin(); release(); note_ack();
    final("a","note","Draft answer"); assert_replied("Draft answer");
    final("a","note",""); pump();
    char page[64] = "stale";
    assert(muse_hatch_turn_caption(0,page,sizeof(page)) && !page[0]);
}
/* A shown persisted row, then the message's live done (what streamed before): the row's text stays. */
static void live_done_after_the_shown_row(void) {
    begin(); release(); note_ack();
    delta("message_start","a","note","");
    delta("text_append","a","","Draft answer");
    final("a","note","Final answer"); assert_replied("Final answer");
    delta("message_done","a","",""); pump();
    assert(!strcmp(s_turn.text,"Final answer"));
}
/* A shown reply's take-back and two other finals before the voice task looks: the take-back isn't the one dropped. */
static void take_back_kept_under_queue_pressure(void) {
    begin(); release(); note_ack();
    final("a","note","Draft answer"); assert_replied("Draft answer");
    final("a","note",""); final("b","note","Second"); final("c","note","Third"); pump();
    assert(!strstr(s_turn.text,"Draft") && strstr(s_turn.text,"Third"));
}
/* Both shown replies emptied, then another final, all before the voice task looks: both are taken back. */
static void two_take_backs_and_a_final_before_a_poll(void) {
    begin(); release(); note_ack();
    final("a","note","First"); pump(); final("b","note","Second"); assert_replied("First Second");
    final("a","note",""); final("b","note",""); final("c","note","Third"); pump();
    assert(!strcmp(s_turn.text,"Third"));
}
/* A shown row's text, then a row of the message with no text of its own: what streamed doesn't replace the text. */
static void row_without_text_after_the_shown_row(void) {
    begin(); release(); note_ack();
    delta("message_start","a","note","");
    delta("text_append","a","","Draft answer");
    final("a","note","Final answer"); assert_replied("Final answer");
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"a\",\"reply_to_message_id\":\"note\"}}\n");
    pump(); assert(!strcmp(s_turn.text,"Final answer"));
}
/* One case of protocols/test-vectors/reply-text-v1.json, its events one a line on stdin, the voice task looking after
 * each: prints the reply's text. */
static void reply_text_vector(void) {
    begin(); release(); note_ack();
    static char line[16384];
    while (fgets(line,sizeof(line),stdin)) { sub(line); pump(); }
    cJSON *text=cJSON_CreateString(s_turn.text);
    char *json=cJSON_PrintUnformatted(text);
    printf("REPLY %s\n",json);   /* one line whatever the reply holds */
    cJSON_free(json); cJSON_Delete(text);
}
/* A shown reply's row with other text (rows are upserted by id) shows it in the reply where the first text was. */
static void corrected_row_keeps_its_place(void) {
    begin(); release(); note_ack();
    final("a","note","one"); pump(); final("b","note","two"); assert_replied("one two");
    final("a","note","ONE"); pump(); assert(!strcmp(s_turn.text,"ONE two"));
}
/* The reply holds only text it can take back: past the messages it tracks, the oldest leaves with its text. */
static void reply_holds_only_text_it_can_take_back(void) {
    begin(); release(); note_ack();
    char id[4], text[8];
    for (int i = 1; i <= LINK_IDS + 1; i++) {
        snprintf(id,sizeof(id),"m%d",i); snprintf(text,sizeof(text),"T%d",i);
        final(id,"note",text); pump();
    }
    assert(!strcmp(s_turn.text,"T2 T3 T4 T5 T6 T7 T8 T9"));
    final("m2","note",""); pump(); assert(!strcmp(s_turn.text,"T3 T4 T5 T6 T7 T8 T9"));
    muse_hatch_turn_cancel();
    /* A message none of which fit a full reply isn't held: what's held after it still comes back right. */
    begin(); release(); note_ack();
    static char full[TEXT_MAX]; memset(full,'a',TEXT_MAX-1); full[TEXT_MAX-1]='\0';
    final("a","note",full); pump(); final("b","note","x"); pump(); assert(!strcmp(s_turn.text,full));
    final("a","note",""); pump(); final("c","note","two"); pump(); final("b","note","one"); pump();
    assert(!strcmp(s_turn.text,"two one"));
    final("c","note",""); pump(); assert(!strcmp(s_turn.text,"one"));
}
/* Any of the latest eight replies shown can be taken back, also after an earlier take-back made room for another. */
static void each_of_eight_shown_replies_can_be_taken_back(void) {
    begin(); release(); note_ack();
    char id[4], text[8];
    for (int i = 0; i < LINK_IDS; i++) {
        snprintf(id,sizeof(id),"%c",'A'+i); snprintf(text,sizeof(text),"T%c",'A'+i);
        final(id,"note",text); pump();
    }
    final("H","note",""); pump(); final("I","note","TI"); pump();
    assert(!strcmp(s_turn.text,"TA TB TC TD TE TF TG TI"));
    final("A","note",""); pump(); assert(!strcmp(s_turn.text,"TB TC TD TE TF TG TI"));
}
/* Eight replies shown, a ninth's final and its take-back before the voice task looks: the first can still be taken
 * back. */
static void take_back_after_an_unshown_ninth(void) {
    begin(); release(); note_ack();
    char id[4], text[8];
    for (int i = 0; i < LINK_IDS; i++) {
        snprintf(id,sizeof(id),"%c",'A'+i); snprintf(text,sizeof(text),"T%c",'A'+i);
        final(id,"note",text); pump();
    }
    final("I","note","TI"); final("I","note",""); pump();
    assert(!strcmp(s_turn.text,"TA TB TC TD TE TF TG TH"));
    final("A","note",""); pump(); assert(!strcmp(s_turn.text,"TB TC TD TE TF TG TH"));
}
/* Eight replies shown, then three more finals and take-backs of two of them and of the first, before the voice task
 * looks: the first is taken back. */
static void take_back_of_the_first_under_queue_pressure(void) {
    begin(); release(); note_ack();
    char id[4], text[8];
    for (int i = 0; i < LINK_IDS; i++) {
        snprintf(id,sizeof(id),"%c",'A'+i); snprintf(text,sizeof(text),"T%c",'A'+i);
        final(id,"note",text); pump();
    }
    final("I","note","TI"); final("J","note","TJ"); final("K","note","TK");
    final("J","note",""); final("K","note",""); final("A","note",""); pump();
    assert(!strstr(s_turn.text,"TA") && strstr(s_turn.text,"TB"));
}
/* What streamed, its done with a transcript string, then its row with no text of its own, before the voice task
 * looks: the done's text shows. */
static void textless_row_keeps_the_dones_text(void) {
    begin(); release(); note_ack();
    delta("message_start","a","note","");
    delta("text_append","a","","Draft");
    sub("{\"type\":\"event\",\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"a\",\"transcript\":\"Final\"}}\n");
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"a\",\"reply_to_message_id\":\"note\",\"content\":\"\"}}\n");
    assert_replied("Final");
}
/* Eight replies shown, then all eight taken back and a ninth queued and taken back, before the voice task looks: all
 * eight go. */
static void eight_take_backs_and_an_unshown_one(void) {
    begin(); release(); note_ack();
    char id[4], text[8];
    for (int i = 0; i < LINK_IDS; i++) {
        snprintf(id,sizeof(id),"%c",'A'+i); snprintf(text,sizeof(text),"T%c",'A'+i);
        final(id,"note",text); pump();
    }
    for (int i = 0; i < LINK_IDS; i++) { snprintf(id,sizeof(id),"%c",'A'+i); final(id,"note",""); }
    final("I","note","TI"); final("I","note",""); pump();
    assert(!s_turn.text[0]);
}
/* A piece naming only its own message, its parentless done, then its canonical row answering another request, before
 * the voice task looks: nothing of it shows. */
static void self_named_piece_of_another_requests_reply(void) {
    begin(); release(); note_ack();
    delta("text_append","r0","r0","Old");
    sub("{\"type\":\"event\",\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"r0\"}}\n");
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"id\":\"assistant-msg-r0\","
        "\"reply_to_message_id\":\"elsewhere\",\"display_text\":\"Old\"}}\n");
    pump(); assert(!s_turn.replied && !s_turn.text[0]);
}
/* Nine replies shown (the first's text gone with the ninth), then the other eight and the first taken back before the
 * voice task looks: all of them go. */
static void take_backs_after_the_ninth(void) {
    begin(); release(); note_ack();
    char id[4], text[8];
    for (int i = 0; i <= LINK_IDS; i++) {
        snprintf(id,sizeof(id),"%c",'A'+i); snprintf(text,sizeof(text),"T%c",'A'+i);
        final(id,"note",text); pump();
    }
    for (int i = 1; i <= LINK_IDS; i++) { snprintf(id,sizeof(id),"%c",'A'+i); final(id,"note",""); }
    final("A","note",""); pump();
    assert(!s_turn.text[0]);
}
/* Eight replies shown, then a ninth and a correction of the first before the voice task looks (the ninth evicts the
 * first, the correction shows it again): the first's take-back still counts. */
static void take_back_of_a_reply_shown_again_after_the_ninth(void) {
    begin(); release(); note_ack();
    char id[4], text[8];
    for (int i = 0; i < LINK_IDS; i++) {
        snprintf(id,sizeof(id),"%c",'A'+i); snprintf(text,sizeof(text),"T%c",'A'+i);
        final(id,"note",text); pump();
    }
    final("I","note","TI"); final("A","note","ONE"); pump();
    assert(strstr(s_turn.text,"ONE"));
    final("A","note",""); pump(); assert(!strstr(s_turn.text,"ONE"));
}
/* A late piece of a reply already shown, while the next streams: the next one's text is kept. */
static void late_piece_of_a_shown_reply_keeps_the_next(void) {
    begin(); release(); note_ack();
    final("a","note","First"); pump();
    delta("message_start","b","note","");
    delta("text_append","b","","Second");
    delta("text_append","a","a"," again");
    delta("message_done","b","","");
    assert_replied("First Second");
}
/* A shown reply corrected after reading passed it is read again, from the correction. */
static void correction_behind_the_reading_is_read_again(void) {
    begin(); release(); note_ack();
    static char second[601]; memset(second,'b',600); second[600]='\0';
    final("a","note","One"); pump(); final("b","note",second); pump();
    now+=30000000; pump(); assert(read_at(now)>4);
    final("a","note","ONE"); pump();
    assert(!strncmp(s_turn.text,"ONE ",4) && read_at(now)==0);
}
/* A reply taken back before what's being read leaves reading on the same text. */
static void take_back_before_the_reading_keeps_its_place(void) {
    begin(); release(); note_ack();
    static char second[601]; memset(second,'b',600); second[600]='\0';
    final("a","note","One"); pump(); final("b","note",second); pump();
    now+=30000000; pump();
    size_t at=read_at(now);
    final("a","note",""); pump();
    assert(read_at(now)==at-4);
}
/* A reply whose pieces name itself as their parent, then its canonical row answering the note: it shows. */
static void self_parented_pieces_and_canonical_row(void) {
    begin(); release(); note_ack();
    delta("message_start","r1","","");
    delta("text_append","r1","r1","Fo");
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"id\":\"assistant-msg-r1\","
        "\"reply_to_message_id\":\"note\",\"display_text\":\"Four.\"}}\n");
    assert_replied("Four.");
}
/* A transcript reply longer than the caption keeps whole characters at its end. */
static void transcript_reply_cut_on_a_whole_character(void) {
    begin(); release(); note_ack();
    static char line[4096], first[TEXT_MAX];
    memset(first,'a',TEXT_MAX-3); first[TEXT_MAX-3]='\0';   /* then a two-byte character fills the caption */
    snprintf(line,sizeof(line),"{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"r\","
             "\"reply_to_message_id\":\"note\",\"transcript\":{\"messages\":[{\"id\":\"assistant-msg-r\",\"role\":\"assistant\","
             "\"content\":[{\"type\":\"text\",\"text\":\"%s\\u00e9\"},{\"type\":\"text\",\"text\":\"x\"}]}]}}}\n",first);
    sub(line); pump();
    size_t n=strlen(s_turn.text);
    assert(n==TEXT_MAX-1 && !strncmp(s_turn.text,first,TEXT_MAX-3) && !strcmp(s_turn.text+TEXT_MAX-3,"\xc3\xa9"));
}
/* A long id named by its canonical row (the id's prefixed form longer than the reply's id buffer) is the same
 * message: its row empties the reply. */
static void long_id_canonical_row_empties_its_reply(void) {
    begin(); release(); note_ack();
    char id[71], line[512];
    memset(id,'m',70); id[70]='\0';
    final(id,"note","One"); assert_replied("One");
    snprintf(line,sizeof(line),"{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"id\":\"assistant-msg-%s\","
             "\"reply_to_message_id\":\"note\",\"display_text\":\"\"}}\n",id);
    sub(line); pump(); assert(!s_turn.text[0]);
}
/* With the reply text full, a message that added nothing takes nothing back of the one before. */
static void emptied_row_at_a_full_reply(void) {
    begin(); release(); note_ack();
    static char full[TEXT_MAX]; memset(full,'a',TEXT_MAX-1); full[TEXT_MAX-1]='\0';
    final("a","note",full); pump(); assert(strlen(s_turn.text)==TEXT_MAX-1);
    final("b","note","Second"); pump(); assert(strlen(s_turn.text)==TEXT_MAX-1);
    final("b","note",""); pump(); assert(!strcmp(s_turn.text,full));
}
static void widget_references(void) {
    char text[128];
    /* 1. Mixed text and complete widget reference (synthetic id): keeps surrounding text, no "[[". */
    begin(); release(); note_ack();
    final("w1","note","Here is your summary. [[hatch_widget:widget-00000000-0000-4000-8000-000000000000]]");
    assert_replied("Here is your summary.");
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_SENT);
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_REPLY);
    assert(!strcmp(text,"Here is your summary.") && !strstr(text,"[["));
    now+=20000000; pump(); assert(s_turn.phase==T_IDLE);

    /* 2. Unclosed marker and follow-up row with "]]": truncates cleanly, never swallows the next row. */
    begin(); release(); note_ack();
    final("w2a","note","Keep this. [[hatch_widget:clipped-id");
    assert_replied("Keep this.");
    final("w2b","note","And this]] stays.");
    assert_replied("Keep this. And this]] stays.");
    now+=20000000; pump(); assert(s_turn.phase==T_IDLE);

    /* 3. Row clipped at TEXT_MAX=1024 (1,023 B decoded-text cap): post-opening, mid-opening,
     * and delta-append mid-opening clips all truncate cleanly with no partial opener leaked. */
    begin(); release(); note_ack();
    char clipped[1200];
    memset(clipped,'a',1000);
    strcpy(clipped+1000," [[hatch_widget:widget-00000000-0000-4000-8000-000000000000]]");
    final("w3a","note",clipped);
    pump(); assert(s_turn.phase==T_REPLY && s_turn.replied && strlen(s_turn.text)==1000 && !strstr(s_turn.text,"["));
    now+=100000000; pump(); assert(s_turn.phase==T_IDLE);

    begin(); release(); note_ack();
    memset(clipped,'b',1018);
    strcpy(clipped+1018," [[hatch_widget:widget-00000000-0000-4000-8000-000000000000]]");
    final("w3b","note",clipped);
    pump(); assert(s_turn.phase==T_REPLY && s_turn.replied && strlen(s_turn.text)==1018 && !strchr(s_turn.text,'['));
    now+=100000000; pump(); assert(s_turn.phase==T_IDLE);

    begin(); release(); note_ack();
    char head_chunk[1020];
    memset(head_chunk,'c',1017); head_chunk[1017]=0;
    delta("text_append","w3c","note",head_chunk);
    delta("text_append","w3c","note"," [[hatch_widget:w]]");
    delta("text_append","w3c","note","TAIL_MUST_NOT_APPEND");
    delta("message_done","w3c","note","");
    pump(); assert(s_turn.phase==T_REPLY && s_turn.replied && strlen(s_turn.text)==1017 && !strchr(s_turn.text,'[') && !strstr(s_turn.text,"TAIL"));
    now+=100000000; pump(); assert(s_turn.phase==T_IDLE);

    /* 4. Separators, glued marker reconstitution, clipped partial openers, and unrelated brackets. */
    struct { const char *in, *want; bool clipped, changed; } cases[] = {
        { "one [[hatch_widget:w]]two", "one two", false, true },
        { "one[[hatch_widget:w]] two", "one two", false, true },
        { "Options:\n[[hatch_widget:x]] Pick one", "Options:\nPick one", false, true },
        { "Line 1\n\n[[hatch_widget:x]]\nLine 2", "Line 1\nLine 2", false, true },
        { "[[hatch_widget:w1]]   hello", "hello", false, true },
        { "a [[hatch_widget:w1]] [[hatch_widget:w2]] b", "a b", false, true },
        { "a[[hatch_widget:w]]b", "ab", false, true },
        { "Just [[not a widget]] here", "Just [[not a widget]] here", false, false },
        { "Literal trailing [", "Literal trailing [", false, false },
        { "Clipped trailing [[hatch_wid", "Clipped trailing", true, true },
        { "Clipped one bracket [", "Clipped one bracket", true, true },
        { "[[hatch_[[hatch_widget:a]]widget:b]]", "", false, true },
        { "hello [[hatch_[[hatch_widget:a]]widget:b]]", "hello", false, true },
        { "hello [[hatch_[[hatch_widget:a]]widget:b", "hello", false, true },
        { "[[hatch_[[hatch_[[hatch_widget:a]]widget:b]]widget:c]]", "", false, true },
        { "ok [[hatch_[[hatch_widget:a]]wid", "ok", true, true },
        { "ok [[hatch_widget:[[hatch_widget:[[hatch_widget:", "ok", false, true },
    };
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        char buf[128];
        strcpy(buf, cases[i].in);
        assert(muse_text_strip_widgets(buf, cases[i].clipped) == cases[i].changed);
        assert(!strcmp(buf, cases[i].want));
    }

    /* 5. Split marker across delta.text_append chunks strips cleanly at s_delta fallback. */
    begin(); release(); note_ack();
    delta("message_start","w5","note","");
    delta("text_append","w5","","Hello [[hatch_");
    delta("text_append","w5","","widget:split-id]] world");
    delta("message_done","w5","","");
    assert_replied("Hello world");
    now+=20000000; pump(); assert(s_turn.phase==T_IDLE);

    /* 6. Standalone widget-only reply settles quietly at ~SETTLE_US (3 s) with EV_DONE,
     * no caption, and no NO REPLY FROM MUSE; truly empty "" still fails at 60 s. */
    now = 1000000;
    begin(); release(); note_ack();
    final("w6","note","[[hatch_widget:only-1]]");
    pump();
    assert(s_turn.phase==T_REPLY && s_turn.replied && s_turn.quiet && !s_turn.text[0]);
    now += 4000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0] && !s_turn.text[0]);
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_SENT);
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_DONE);
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_NONE);

    now = 1000000;
    begin(); release(); note_ack();
    final("e6","note","");
    pump();
    now = s_turn.t_end + REPLY_TIMEOUT_US + 1;
    pump();
    assert(s_turn.phase==T_IDLE && !strcmp(s_turn.error, "NO REPLY FROM MUSE"));
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_SENT);
    assert(muse_hatch_turn_event(text,sizeof(text))==MUSE_HATCH_EV_ERROR);

    /* 7. Repro 1: a question followed by a widget-only delta.message_done keeps the question
     * and settles normally (raw display_text is non-empty, not emptied on purpose). */
    now = 1000000;
    begin(); release(); note_ack();
    delta("message_start","q1","note","");
    delta("text_append","q1","","Which color?");
    delta("message_done","q1","note","[[hatch_widget:q1-w]]");
    assert_replied("Which color?");
    now += 20000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0]);

    /* 8. Repro 2: a question already on screen whose persisted row arrives widget-only
     * stays on screen (not retracted to blank) and settles cleanly. */
    now = 1000000;
    begin(); release(); note_ack();
    delta("message_done","q2","note","Which size?");
    assert_replied("Which size?");
    now += 500000;
    final("q2","note","[[hatch_widget:q2-w]]");
    pump();
    assert(s_turn.phase==T_REPLY && !strcmp(s_turn.text, "Which size?"));
    now += 20000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0]);

    /* 9. Cross-client correlation: a pre-ACK foreign widget-only row queues so on_ack's
     * related() records its parent in s_rejected, rejecting a later parentless "Wrong answer". */
    now = 1000000;
    begin(); release();
    final("f1","other","[[hatch_widget:foreign-w]]");
    note_ack();
    final("f1","","Wrong answer");
    pump();
    assert(s_turn.phase==T_REPLY && !s_turn.replied && !s_turn.text[0]);
    muse_hatch_turn_cancel();

    /* 10. Pre-ACK foreign widget-only row followed by a pre-ACK parentless done for the same
     * message: the persisted widget row outranks the live done so its foreign parent stays and
     * "Wrong answer" is rejected at ACK. */
    now = 1000000;
    begin(); release();
    final("p1","other","[[hatch_widget:foreign-p1]]");
    delta("message_done","p1","","Wrong answer");
    note_ack();
    pump();
    assert(s_turn.phase==T_REPLY && !s_turn.replied && !s_turn.text[0]);
    muse_hatch_turn_cancel();

    /* 11. Question arriving as a live done, then its persisted widget-only row before pump():
     * coalescing preserves the waiting question text instead of overwriting it with empty. */
    now = 1000000;
    begin(); release(); note_ack();
    delta("message_done","p2","note","Keep waiting question?");
    final("p2","note","[[hatch_widget:p2-w]]");
    assert_replied("Keep waiting question?");
    now += 20000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0]);

    /* 12. Reply emptied with "", then a widget-only done for the same message: s_gone clears
     * widgets too, so the turn stays waiting and fails with NO REPLY FROM MUSE at 60 s. */
    now = 1000000;
    begin(); release(); note_ack();
    final("p3","note","");
    delta("message_done","p3","note","[[hatch_widget:p3-w]]");
    pump();
    assert(s_turn.phase==T_REPLY && !s_turn.replied && !s_turn.quiet && !s_turn.text[0]);
    now = s_turn.t_end + REPLY_TIMEOUT_US + 1;
    pump();
    assert(s_turn.phase==T_IDLE && !strcmp(s_turn.error, "NO REPLY FROM MUSE"));

    /* 13. Pre-ACK foreign live done followed by its parentless widget-only row: coalescing
     * preserves the waiting foreign parent so "Wrong answer" is rejected at ACK. */
    now = 1000000;
    begin(); release();
    delta("message_done","q3","other","Wrong answer");
    final("q3","","[[hatch_widget:q3-w]]");
    note_ack();
    pump();
    assert(s_turn.phase==T_REPLY && !s_turn.replied && !s_turn.text[0]);
    muse_hatch_turn_cancel();

    /* 14. Draft streamed, Final shown, then widget-only persisted row for the same message:
     * keeps "Final" instead of reviving the older streamed "Draft" from s_delta. */
    now = 1000000;
    begin(); release(); note_ack();
    delta("message_start","q4","note","");
    delta("text_append","q4","","Draft");
    final("q4","note","Final");
    assert_replied("Final");
    now += 500000;
    final("q4","note","[[hatch_widget:q4-w]]");
    pump();
    assert(s_turn.phase==T_REPLY && !strcmp(s_turn.text, "Final"));
    now += 20000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0]);

    /* 15. Persisted widget-only row followed by its live done "Hello" before pump():
     * coalescing promotes the live done's text so "Hello" shows instead of ending silently. */
    now = 1000000;
    begin(); release(); note_ack();
    final("q5","note","[[hatch_widget:q5-w]]");
    delta("message_done","q5","note","Hello");
    assert_replied("Hello");
    now += 20000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0]);

    /* 16. Transcript-backed reply without display_text strips widget references too (both mixed
     * text and widget-only transcript settling quietly at ~3 s). */
    now = 1000000;
    begin(); release(); note_ack();
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"t1\",\"reply_to_message_id\":\"note\",\"transcript\":{\"messages\":[{\"id\":\"t1\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"From transcript [[hatch_widget:tr1]]\"}]}]}}}\n");
    assert_replied("From transcript");
    now += 20000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0]);

    now = 1000000;
    begin(); release(); note_ack();
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"t2\",\"reply_to_message_id\":\"note\",\"transcript\":{\"messages\":[{\"id\":\"t2\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"[[hatch_widget:tr2]]\"}]}]}}}\n");
    pump();
    assert(s_turn.phase==T_REPLY && s_turn.replied && s_turn.quiet && !s_turn.text[0]);
    now += 4000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0] && !s_turn.text[0]);
}
typedef struct {
    int phase; bool replied; int64_t t_show, t_reply; char text[128];
    int evs[8]; char ev_txt[8][64]; int nev;
} parity_snap_t;
static void parity_drain_evs(parity_snap_t *s) {
    s->nev = 0;
    while (s->nev < 8) {
        int e = muse_hatch_turn_event(s->ev_txt[s->nev], sizeof(s->ev_txt[0]));
        if (e == MUSE_HATCH_EV_NONE) break;
        s->evs[s->nev++] = e;
    }
}
static void parity_assert_same(const parity_snap_t *a, const parity_snap_t *b) {
    assert(a->phase == b->phase && a->replied == b->replied &&
           a->t_show == b->t_show && a->t_reply == b->t_reply &&
           !strcmp(a->text, b->text) && a->nev == b->nev);
    for (int i = 0; i < a->nev; i++) {
        assert(a->evs[i] == b->evs[i] && !strcmp(a->ev_txt[i], b->ev_txt[i]));
    }
}
/* Parity & widget-only settlement: rows with visible text plus widget references match
 * already-stripped rows, while widget-only rows count as non-empty replies (emptied decided
 * on raw display_text) that settle quietly after SETTLE_US without retracting shown text. */
/* After the ACK, a widget-only final naming no request, then (before the voice task looks) its row naming another
 * request, or its emptied row: that final goes, and the turn waits for its answer. */
static void a_widget_only_final_named_anothers_or_emptied_goes(void) {
    for (int emptied = 0; emptied < 2; emptied++) {
        now = 1000000;
        begin(); release(); note_ack();
        delta("message_done","a","","[[hatch_widget:w]]");
        if (emptied) final("a","",""); else final("a","other","[[hatch_widget:w]]");
        pump(); now += 4000000; pump();
        assert(s_turn.phase==T_REPLY && !s_turn.replied);
        final("b","note","Noon"); assert_replied("Noon");
        muse_hatch_turn_cancel();
    }
}
/* A widget-only final, then our next reply streaming: a late piece of the first doesn't take the stream's place. */
static void a_late_piece_of_a_widget_only_final_leaves_the_next_reply(void) {
    now = 1000000;
    begin(); release(); note_ack();
    final("a","note","[[hatch_widget:w]]"); pump();
    delta("message_start","b","note",""); delta("text_append","b","note","Second");
    delta("text_append","a","","late");
    delta("message_done","b","note","");
    assert_replied("Second");
}
/* After the ACK, a widget-only row, then before a poll a stale live done of it with an empty display_text: the reply
 * still counts, and the turn ends quietly. */
static void a_stale_emptied_done_after_a_widget_only_row_leaves_it(void) {
    now = 1000000;
    begin(); release(); note_ack();
    final("a","note","[[hatch_widget:w]]");
    sub("{\"type\":\"event\",\"event\":\"delta.message_done\",\"payload\":{\"message_id\":\"a\",\"parent_message_id\":\"note\",\"display_text\":\"\"}}\n");
    pump(); assert(s_turn.phase==T_REPLY && s_turn.replied && !s_turn.text[0]);
    now += 4000000; pump();
    assert(s_turn.phase==T_IDLE && !s_turn.error[0]);
}
/* A widget-only done, then its message's row naming itself as the parent, with text: the text shows. */
static void a_self_parented_row_after_a_widget_only_done_shows(void) {
    begin(); release(); note_ack();
    delta("message_done","a","note","[[hatch_widget:w]]");
    sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"a\",\"parent_message_id\":\"a\",\"display_text\":\"Four.\"}}\n");
    assert_replied("Four.");
}
static void widget_references_match_stripped_rows(void) {
    parity_snap_t plain, wid;

    /* 1. Mixed-widget rows [r1, r2] before pump() match pre-stripped [r1, r2]. */
    for (int pass = 0; pass < 2; pass++) {
        now = 2000000;
        begin(); release(); note_ack();
        final("r1","note", pass ? "Beta [[hatch_widget:b1]]" : "Beta");
        final("r2","note", pass ? "Gamma [[hatch_widget:g1]]" : "Gamma");
        pump();
        parity_snap_t *s = pass ? &wid : &plain;
        s->t_show = s_turn.t_show; s->t_reply = s_turn.t_reply;
        strlcpy(s->text, s_turn.text, sizeof(s->text));
        now += 20000000; pump();
        s->phase = s_turn.phase; s->replied = s_turn.replied;
        parity_drain_evs(s);
    }
    parity_assert_same(&plain, &wid);
    assert(!strcmp(wid.text, "Beta Gamma") && wid.phase == T_IDLE);

    /* 2. Two shown replies + widget-only w + widget-only a vs explicit "" take-back of a:
     * w does not evict a from seen[2], widget-only a keeps "Alpha Beta", explicit "" retracts a. */
    now = 3000000;
    begin(); release(); note_ack();
    final("a","note","Alpha [[hatch_widget:a1]]"); pump();
    final("b","note","Beta [[hatch_widget:b1]]"); pump();
    now += 500000;
    final("w","note","[[hatch_widget:w2]]"); pump();
    assert(s_turn.t_reply == 3500000 && !strcmp(s_turn.text, "Alpha Beta"));
    now += 500000;
    final("a","note","[[hatch_widget:a2]]"); pump();
    assert(!strcmp(s_turn.text, "Alpha Beta"));
    final("a","note",""); pump();
    assert(!strcmp(s_turn.text, "Beta"));
    now += 20000000; pump();
    assert(s_turn.phase == T_IDLE);

    /* 3. Widget-only content row for a, then live done text for a (t_show starts at first visible text). */
    for (int pass = 0; pass < 2; pass++) {
        now = 4000000;
        begin(); release(); note_ack();
        if (pass) {
            sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"a\",\"reply_to_message_id\":\"note\",\"content\":\"[[hatch_widget:c1]]\"}}\n");
        } else {
            sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"a\",\"reply_to_message_id\":\"note\",\"content\":\"\"}}\n");
        }
        pump();
        now += 400000;
        delta("message_done","a","note", pass ? "Hello [[hatch_widget:c2]]" : "Hello");
        pump();
        parity_snap_t *s = pass ? &wid : &plain;
        s->t_show = s_turn.t_show; s->t_reply = s_turn.t_reply;
        strlcpy(s->text, s_turn.text, sizeof(s->text));
        now += 20000000; pump();
        s->phase = s_turn.phase; s->replied = s_turn.replied;
        parity_drain_evs(s);
    }
    parity_assert_same(&plain, &wid);
    assert(!strcmp(wid.text, "Hello") && wid.t_show == 4400000 && wid.nev == 3 && wid.evs[1] == MUSE_HATCH_EV_REPLY && !strcmp(wid.ev_txt[1], "Hello"));

    /* 4a. Envelope display_text + payload widget-only content: payload content is rank 2 (never retracts). */
    for (int pass = 0; pass < 2; pass++) {
        now = 5000000;
        begin(); release(); note_ack();
        final("a","note","Kept reply"); pump();
        now += 400000;
        if (pass) {
            sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"display_text\":\"Hello\",\"payload\":{\"message_id\":\"a\",\"reply_to_message_id\":\"note\",\"content\":\"[[hatch_widget:e1]]\"}}\n");
        } else {
            sub("{\"type\":\"event\",\"event\":\"message.assistant\",\"display_text\":\"Hello\",\"payload\":{\"message_id\":\"a\",\"reply_to_message_id\":\"note\",\"content\":\"\"}}\n");
        }
        pump();
        parity_snap_t *s = pass ? &wid : &plain;
        s->t_show = s_turn.t_show; s->t_reply = s_turn.t_reply;
        strlcpy(s->text, s_turn.text, sizeof(s->text));
        now += 20000000; pump();
        s->phase = s_turn.phase; s->replied = s_turn.replied;
        parity_drain_evs(s);
    }
    parity_assert_same(&plain, &wid);
    assert(!strcmp(wid.text, "Kept reply"));

    /* 4b. Envelope widget-only display_text on delta.message_done (raw non-empty -> not emptied) vs
     * explicit "" display_text (emptied wins and suppresses payload text). */
    now = 6000000;
    begin(); release(); note_ack();
    sub("{\"type\":\"event\",\"event\":\"delta.message_done\",\"display_text\":\"[[hatch_widget:e2]]\",\"payload\":{\"message_id\":\"a\",\"reply_to_message_id\":\"note\",\"text\":\"Hello\"}}\n");
    pump();
    assert(s_turn.phase == T_REPLY && s_turn.replied && !strcmp(s_turn.text, "Hello"));
    muse_hatch_turn_cancel();

    now = 6000000;
    begin(); release(); note_ack();
    sub("{\"type\":\"event\",\"event\":\"delta.message_done\",\"display_text\":\"\",\"payload\":{\"message_id\":\"a\",\"reply_to_message_id\":\"note\",\"text\":\"Hello\"}}\n");
    pump();
    assert(!s_turn.text[0] && !s_turn.replied);
    muse_hatch_turn_cancel();

    /* 5. Widget-only reply settles quietly at ~3 s (SETTLE_US); follow-up text arriving before
     * SETTLE_US starts the reading clock (t_show) at the first visible text. */
    now = 7000000;
    begin(); release(); note_ack();
    final("a","note","[[hatch_widget:first]]"); pump();
    assert(s_turn.phase == T_REPLY && s_turn.replied && s_turn.quiet && !s_turn.text[0]);
    now += 4000000; pump();
    assert(s_turn.phase == T_IDLE && !s_turn.error[0] && !s_turn.text[0]);
    parity_drain_evs(&wid);
    assert(wid.nev == 2 && wid.evs[0] == MUSE_HATCH_EV_SENT && wid.evs[1] == MUSE_HATCH_EV_DONE);

    now = 7000000;
    begin(); release(); note_ack();
    final("a","note","[[hatch_widget:first]]"); pump();
    now += 1500000;
    final("b","note","Late [[hatch_widget:second]] answer"); pump();
    assert(s_turn.t_show == 8500000 && !s_turn.quiet && !strcmp(s_turn.text, "Late answer"));
    now += 20000000; pump();
    assert(s_turn.phase == T_IDLE && !s_turn.error[0]);
}
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
static void widget_retraction_matches_stripped_review(void) {
    /* Widget-only update on an already-shown message does NOT retract it or drop it from review;
     * an explicit empty display_text "" still retracts a and leaves only b in review. */
    now = 8000000;
    begin(); release(); note_ack();
    final("a","note","First [[hatch_widget:r1]]"); pump();
    final("b","note","Second [[hatch_widget:r2]]"); pump();
    final("w","note","[[hatch_widget:r3]]"); pump();
    final("a","note","[[hatch_widget:r4]]"); pump();
    assert(!strcmp(s_turn.text, "First Second") && nkept == 2 && !strcmp(kept[0], "a") && !strcmp(kept[1], "b"));
    final("a","note",""); pump();
    assert(!strcmp(s_turn.text, "Second") && nkept == 1 && !strcmp(kept[0], "b"));
    muse_hatch_turn_cancel();
}
#endif
int main(int argc,char **argv) {
    assert(argc==2); muse_hatch_start();
    switch(atoi(argv[1])) {
    case 0: streaming(); break;
    case 1: correlation(); break;
    case 2: oversized(); break;
    case 3: unicode_and_fields(); break;
    case 4: retry_and_stale(); break;
    case 5: denied_and_ack(); break;
    case 6: text_modality(); break;
    case 7: transcript_and_lines(); break;
    case 8: rejected_deltas(); break;
    case 9: rejected_before_ack(); break;
    case 10: bounded_rejections(); break;
    case 11: emptied_row_shows_nothing_streamed(); break;
    case 12: emptied_row_takes_back_a_shown_reply(); break;
    case 13: emptied_row_at_a_full_reply(); break;
    case 14: emptied_row_after_a_repeated_row(); break;
    case 16: emptied_before_it_streamed(); break;
    case 17: emptied_again_after_its_text_came_back(); break;
    case 18: emptied_then_corrected_before_a_poll(); break;
    case 19: user_row_with_a_lower_persisted_sequence(); break;
    case 20: caption_lookup_after_a_take_back(); break;
    case 40: reply_text_vector(); break;
    case 41: corrected_row_keeps_its_place(); break;
    case 42: reply_holds_only_text_it_can_take_back(); break;
    case 43: transcript_reply_cut_on_a_whole_character(); break;
    case 44: long_id_canonical_row_empties_its_reply(); break;
    case 45: each_of_eight_shown_replies_can_be_taken_back(); break;
    case 46: correction_behind_the_reading_is_read_again(); break;
    case 47: take_back_before_the_reading_keeps_its_place(); break;
    case 48: self_parented_pieces_and_canonical_row(); break;
    case 49: take_back_after_an_unshown_ninth(); break;
    case 50: take_back_of_the_first_under_queue_pressure(); break;
    case 52: textless_row_keeps_the_dones_text(); break;
    case 53: eight_take_backs_and_an_unshown_one(); break;
    case 54: self_named_piece_of_another_requests_reply(); break;
    case 55: take_backs_after_the_ninth(); break;
    case 56: take_back_of_a_reply_shown_again_after_the_ninth(); break;
    case 58: late_piece_of_a_shown_reply_keeps_the_next(); break;
    case 21: live_done_after_the_shown_row(); break;
    case 22: take_back_kept_under_queue_pressure(); break;
    case 23: two_take_backs_and_a_final_before_a_poll(); break;
    case 24: row_without_text_after_the_shown_row(); break;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    case 51: unshown_reply_emptied_leaves_the_review(); break;
    case 57: unshown_reply_and_its_row_are_reviewed_once(); break;
    case 15: emptied_row_leaves_the_other_reviewed(); break;
    case 64: widget_retraction_matches_stripped_review(); break;
#endif
    case 25: rows_and_live_events_numbered_apart(); break;
    case 26: another_clients_reply(); break;
    case 27: another_clients_reply_before_the_ack(); break;
    case 28: own_row_and_reply_before_the_ack(); break;
    case 29: a_named_reply_after_another_clients_row(); break;
    case 30: pieces_naming_their_own_reply(); break;
    case 31: a_declined_reply_named_ours_later(); break;
    case 34: a_declined_reply_stays_declined_after_our_row(); break;
    case 35: a_late_emptied_row_after_a_newer_user_row(); break;
    case 36: two_foreign_starts_before_the_ack(); break;
    case 37: a_replaced_foreign_stream_finished_before_the_ack(); break;
    case 38: a_replaced_stream_keeps_the_request_it_named(); break;
    case 39: a_shown_reply_emptied_after_another_clients_row(); break;
    case 59: a_shown_parentless_reply_emptied_after_another_clients_row(); break;
    case 60: a_finished_provisional_reply_named_anothers_later(); break;
    case 61: a_foreign_row_then_its_parentless_done_before_the_ack(); break;
    case 62: a_third_shown_reply_emptied_after_another_clients_row(); break;
    case 63: three_foreign_rows_then_the_first_ones_done_before_the_ack(); break;
    case 68: widget_references(); break;
    case 69: widget_references_match_stripped_rows(); break;
    case 65: a_widget_only_final_named_anothers_or_emptied_goes(); break;
    case 66: a_late_piece_of_a_widget_only_final_leaves_the_next_reply(); break;
    case 67: a_stale_emptied_done_after_a_widget_only_row_leaves_it(); break;
    case 70: a_self_parented_row_after_a_widget_only_done_shows(); break;
    default: return 2;
    }
    muse_hatch_turn_cancel();
    return 0;
}
'''
        c = Path(cls.tmp.name) / 'chat.c'
        c.write_text(code)
        cls.binary = c.with_suffix('')
        cls.watcher = Path(cls.tmp.name) / 'chat-watcher'   # with the Watcher's review copy
        cjson = cjson_dir()
        for binary, defines in ((cls.binary, []), (cls.watcher, ['-DCONFIG_MUSE_BOARD_SENSECAP_WATCHER=1'])):
            compiled = subprocess.run([
                os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', *defines,
                '-I', str(cjson), '-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
                '-include', str(ROOT / 'tests/host_compat.h'),
                str(c), str(ROOT / 'components/muse/muse_text.c'), *cjson_source(cjson), '-o', str(binary)
            ], capture_output=True, text=True)
            if compiled.returncode:
                raise RuntimeError(compiled.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, number, watcher=False):
        subprocess.run([str(self.watcher if watcher else self.binary), str(number)], check=True)

    def test_fragmented_early_reply_ack_order_and_deduplication(self):
        self.run_case(0)

    def test_unrelated_events_do_not_fill_reply_queue(self):
        self.run_case(1)

    def test_large_final_metadata_and_caption_use_bounded_receive_memory(self):
        self.run_case(2)

    def test_field_precedence_escaping_and_utf8_boundaries(self):
        self.run_case(3)

    def test_retry_after_oom_overflow_send_failure_and_cancelled_frames(self):
        self.run_case(4)

    def test_authorization_failures_closed_stream_and_timeout_recover(self):
        self.run_case(5)

    def test_shared_voice_note_format_requests_text_replies(self):
        # Also: the WAV item, a node id with JSON's specials, a buffer too small for the head.
        self.run_case(6)

    def test_transcript_and_multiple_complete_lines_need_no_receive_allocation(self):
        self.run_case(7)

    def test_rejected_message_deltas_do_not_complete_turn(self):
        self.run_case(8)

    def test_ack_rejection_remembers_pending_and_partial_message_ids(self):
        self.run_case(9)

    def test_rejection_capacity_preserves_correlation_and_resets(self):
        self.run_case(10)

    def test_an_emptied_row_shows_nothing_of_what_streamed(self):
        self.run_case(11)

    def test_an_emptied_row_takes_back_a_shown_reply(self):
        self.run_case(12)

    def test_an_emptied_row_takes_nothing_else_back_at_a_full_reply(self):
        self.run_case(13)

    def test_an_emptied_row_takes_back_a_reply_after_a_repeated_row(self):
        self.run_case(14)

    def test_an_emptied_row_leaves_the_other_reply_reviewed(self):
        self.run_case(15, watcher=True)

    def test_a_message_emptied_before_it_streamed_never_shows(self):
        self.run_case(16)

    def test_a_reply_emptied_again_after_its_text_came_back_goes(self):
        self.run_case(17)

    def test_an_emptied_then_corrected_reply_before_a_poll_shows_the_correction(self):
        self.run_case(18)

    def test_a_user_row_with_a_lower_persisted_sequence_is_heard(self):
        self.run_case(19)

    def test_the_caption_lookup_shows_nothing_after_a_take_back(self):
        self.run_case(20)

    def test_the_reply_shows_the_shared_reply_text_vectors(self):
        # protocols/test-vectors/reply-text-v1.json: the Linux client and the full chat replay the same cases; this
        # one caption shows their non-empty texts in order.
        cases = json.loads((ROOT.parent / 'protocols/test-vectors/reply-text-v1.json').read_text())['cases']
        for case in cases:
            with self.subTest(case['name']), tempfile.TemporaryFile('w+') as events:
                events.write(''.join(json.dumps({'type': 'event', **item}) + '\n' for item in case['events']))
                events.seek(0)
                result = subprocess.run([str(self.binary), '40'], stdin=events, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                line = [text for text in result.stdout.splitlines() if text.startswith('REPLY ')][-1]
                self.assertEqual(json.loads(line[len('REPLY '):]), ' '.join(text for text in case['replies'] if text))

    def test_a_corrected_row_shows_its_text_in_place(self):
        self.run_case(41)

    def test_the_reply_holds_only_text_it_can_take_back(self):
        self.run_case(42)

    def test_a_transcript_reply_cut_at_the_caption_keeps_whole_characters(self):
        self.run_case(43)

    def test_a_long_ids_canonical_row_empties_its_reply(self):
        self.run_case(44)

    def test_each_of_eight_shown_replies_can_be_taken_back(self):
        self.run_case(45)

    def test_a_correction_behind_the_reading_is_read_again(self):
        self.run_case(46)

    def test_a_take_back_before_the_reading_keeps_its_place(self):
        self.run_case(47)

    def test_self_parented_pieces_and_a_canonical_row_show_the_reply(self):
        self.run_case(48)

    def test_a_take_back_after_an_unshown_ninth_reply(self):
        self.run_case(49)

    def test_the_first_reply_is_taken_back_under_queue_pressure(self):
        self.run_case(50)

    def test_a_textless_row_keeps_the_dones_text(self):
        self.run_case(52)

    def test_eight_take_backs_and_an_unshown_one_all_go(self):
        self.run_case(53)

    def test_a_self_named_piece_of_another_requests_reply_never_shows(self):
        self.run_case(54)

    def test_take_backs_after_a_ninth_reply_all_go(self):
        self.run_case(55)

    def test_a_reply_shown_again_after_the_ninth_can_be_taken_back(self):
        self.run_case(56)

    def test_a_late_piece_of_a_shown_reply_keeps_the_next_ones_text(self):
        self.run_case(58)

    def test_an_unshown_reply_and_its_row_are_reviewed_once(self):
        self.run_case(57, watcher=True)

    def test_an_unshown_reply_emptied_leaves_the_review(self):
        self.run_case(51, watcher=True)

    def test_a_live_done_after_the_shown_row_keeps_the_rows_text(self):
        self.run_case(21)

    def test_a_take_back_is_kept_under_queue_pressure(self):
        self.run_case(22)

    def test_two_take_backs_and_a_final_before_a_poll_take_both_back(self):
        self.run_case(23)

    def test_a_row_without_text_after_the_shown_row_keeps_its_text(self):
        self.run_case(24)

    def test_rows_and_live_events_are_numbered_apart(self):
        self.run_case(25)

    def test_another_clients_reply_while_the_note_waits_is_not_its_reply(self):
        self.run_case(26)

    def test_another_clients_reply_before_the_ack_is_not_its_reply(self):
        self.run_case(27)

    def test_own_row_and_reply_before_the_ack_are_its_reply(self):
        self.run_case(28)

    def test_a_named_reply_after_another_clients_row_keeps_its_pieces(self):
        self.run_case(29)

    def test_pieces_naming_their_own_reply_are_its_text(self):
        self.run_case(30)

    def test_a_declined_reply_named_ours_later_is_the_reply(self):
        self.run_case(31)

    def test_a_declined_reply_stays_declined_after_our_row(self):
        self.run_case(34)

    def test_a_late_emptied_row_after_a_newer_user_row_takes_back_the_reply(self):
        self.run_case(35)

    def test_two_foreign_starts_before_the_ack_stay_anothers(self):
        self.run_case(36)

    def test_a_replaced_foreign_stream_finished_before_the_ack_stays_anothers(self):
        self.run_case(37)

    def test_a_replaced_stream_keeps_the_request_it_named(self):
        self.run_case(38)

    def test_a_shown_reply_emptied_after_another_clients_row_is_taken_back(self):
        self.run_case(39)

    def test_a_shown_parentless_reply_emptied_after_another_clients_row_is_taken_back(self):
        self.run_case(59)

    def test_a_finished_provisional_reply_named_anothers_later_isnt_shown(self):
        self.run_case(60)

    def test_a_foreign_row_then_its_parentless_done_before_the_ack_isnt_shown(self):
        self.run_case(61)

    def test_a_third_shown_reply_emptied_after_another_clients_row_is_taken_back(self):
        self.run_case(62)

    def test_three_foreign_rows_then_the_first_ones_done_before_the_ack_isnt_shown(self):
        self.run_case(63)

    def test_widget_references_are_stripped_from_reply_captions(self):
        self.run_case(68)

    def test_widget_references_match_the_same_rows_without_them(self):
        self.run_case(69)
        self.run_case(64, watcher=True)

    def test_a_widget_only_final_named_anothers_or_emptied_before_a_poll_goes(self):
        self.run_case(65)

    def test_a_late_piece_of_a_widget_only_final_leaves_the_next_reply(self):
        self.run_case(66)

    def test_a_stale_emptied_done_after_a_widget_only_row_leaves_it(self):
        self.run_case(67)

    def test_a_self_parented_row_after_a_widget_only_done_shows(self):
        self.run_case(70)
