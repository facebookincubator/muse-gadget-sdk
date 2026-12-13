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
#include "avatar_request.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
enum { NORMAL, INLINE, REFUSED, OVERFLOW, RESET, NEGATIVE, CANCEL, TIMEOUT, ALLOC_FAIL, STOPPED, RANGE_EOF,
       TAGGED, TAGGED_304, TAGGED_LONG, TAGGED_EMPTY, PENDING };
static const char *retry_after;   /* PENDING's Retry-After, or NULL for none */
static int mode, tick, live, opens, cancels;
static int64_t clock_us;
static bool stop_now;
static avatar_request_cb callback,stale;
static avatar_request_hdr_cb header_cb;
static void *callback_ctx,*stale_ctx;
static void finish(int status,const char *text,bool end) {
    avatar_request_cb cb=callback;void *ctx=callback_ctx;
    assert(cb);
    /* Like the transport, only the end of the stream drops it. */
    if(end) {callback=NULL;callback_ctx=NULL;}
    cb(ctx,status,(const uint8_t *)text,text?strlen(text):0,end);
}
static int64_t open_request(const char *verb,const char *path,const char *const *headers,
                            bool end,avatar_request_cb cb,void *ctx) {
    (void)headers;assert(!strcmp(verb,"GET")&&!strcmp(path,"/identity")&&end);opens++;
    if(mode==REFUSED)return 0;
    callback=cb;callback_ctx=ctx;
    if(mode==INLINE)finish(200,"abcd",true);
    if(mode==RANGE_EOF)finish(416,NULL,true);
    return 42;
}
/* The transport's head: each header, then the status (noise_ctrl_req_open_gadget_api_hdr). */
static int64_t open_request_hdr(const char *verb,const char *path,const char *const *headers,
                                bool end,avatar_request_cb cb,avatar_request_hdr_cb hcb,void *ctx) {
    assert(hcb);header_cb=hcb;
    return open_request(verb,path,headers,end,cb,ctx);
}
static void head(const char *name,const char *value) {
    assert(header_cb&&callback_ctx);header_cb(callback_ctx,name,strlen(name),value,strlen(value));
}
static void cancel(int64_t id) {assert(id==42);cancels++;}
static void *allocate(size_t n) {if(mode==ALLOC_FAIL)return NULL;live++;return malloc(n);}
static void release(void *p) {assert(p&&live);live--;free(p);}
static int64_t now(void) {return clock_us;}
static bool stop(uintptr_t gen) {assert(gen==7);return stop_now;}
static void yield(void) {
    tick++;clock_us+=20000;
    if(stale) {avatar_request_cb cb=stale;stale=NULL;cb(stale_ctx,200,(const uint8_t *)"zz",2,true);}
    if(mode==TIMEOUT) {clock_us+=11000000;return;}
    if(mode==RESET) {finish(-1,NULL,true);return;}
    if(mode==NEGATIVE) {finish(-5,"ab",false);return;}
    if(mode==OVERFLOW) {finish(200,"too many bytes",true);return;}
    if(mode==PENDING) {
        head("ETag","\"x\"");
        if(retry_after) head("rEtRy-AfTeR",retry_after);
        finish(202,"made",true);
        return;
    }
    if(mode==TAGGED||mode==TAGGED_304||mode==TAGGED_LONG||mode==TAGGED_EMPTY) {
        static char long_tag[200];
        memset(long_tag,'a',sizeof(long_tag)-1);long_tag[0]='"';long_tag[sizeof(long_tag)-2]='"';
        head("Content-Type","image/webp");
        head("eTaG","\"3ec90-1\"");
        if(mode==TAGGED_LONG) head("ETag",long_tag);   /* a second, too long: none, not the first */
        if(mode==TAGGED_EMPTY) header_cb(callback_ctx,"ETag",4,NULL,0);   /* empty, as the codec passes it */
        head("X-Other","\"not-it\"");
        if(mode==TAGGED_304) finish(304,NULL,true); else finish(206,"abcd",true);
        return;
    }
    if(tick==1) {finish(200,"ab",false);if(mode==CANCEL)stop_now=true;}
    else finish(0,"cd",true);
}
static avatar_response_t *request(void) {
    /* ops lives on this stack; a late callback must not retain it. */
    avatar_request_ops_t ops={open_request,cancel,allocate,release,now,yield,stop,NULL};
    return avatar_request_get("/identity",NULL,4,7,&ops);
}
static void reset(int scenario) {
    assert(!live&&!callback);mode=scenario;tick=opens=cancels=0;clock_us=0;stop_now=false;header_cb=NULL;
}
static avatar_response_t *tagged_request(bool status) {
    avatar_request_ops_t ops={open_request,cancel,allocate,release,now,yield,stop,open_request_hdr};
    return status?avatar_request_get_status("/identity",NULL,4,7,&ops):avatar_request_get("/identity",NULL,4,7,&ops);
}
int main(void) {
    for(int scenario=NORMAL;scenario<=STOPPED;scenario++) {
        reset(scenario);if(scenario==STOPPED)stop_now=true;
        avatar_response_t *r=request();
        if(scenario==NORMAL||scenario==INLINE) {
            assert(r&&r->len==4&&r->status==200&&!memcmp(r->body,"abcd",4));
            assert(live==1);avatar_request_release(r);
        } else {
            assert(!r);
            if(scenario==CANCEL||scenario==TIMEOUT||scenario==NEGATIVE) {
                /* Freed at once; the transport may still deliver a frame
                 * before it gets to the cancel, which must be dropped. */
                assert(!live&&cancels==1&&callback);
                finish(scenario==CANCEL?-1:0,scenario==CANCEL?NULL:"cd",true);
            }
        }
        assert(!live&&!callback);
    }
    reset(NORMAL);
    avatar_request_ops_t ops={open_request,cancel,allocate,release,now,yield,stop,NULL};
    assert(!avatar_request_get("/identity",NULL,0,7,&ops));
    assert(!avatar_request_get("/identity",NULL,8193,7,&ops));
    assert(!opens&&!live);
    reset(RANGE_EOF);
    avatar_response_t *eof=avatar_request_get_status("/identity",NULL,4,7,&ops);
    assert(eof && eof->status==416 && !eof->len);avatar_request_release(eof);
    reset(RANGE_EOF);assert(!request() && !live);
    /* A late frame of a cancelled request can't reach the next one. */
    reset(CANCEL);assert(!request() && !live);
    stale=callback;stale_ctx=callback_ctx;callback=NULL;callback_ctx=NULL;
    reset(NORMAL);
    avatar_response_t *next=request();
    assert(!stale&&next&&next->len==4&&!memcmp(next->body,"abcd",4));avatar_request_release(next);
    assert(!live&&!callback);
    /* Without open_hdr there are no headers: the ETag stays empty. */
    reset(NORMAL);
    avatar_response_t *plain=request();
    assert(plain&&!plain->etag[0]);avatar_request_release(plain);
    /* With it, the reply keeps its ETag (any case of the name) and nothing else. */
    reset(TAGGED);
    avatar_response_t *tagged=tagged_request(false);
    assert(tagged&&tagged->status==206&&tagged->len==4&&!strcmp(tagged->etag,"\"3ec90-1\"")&&!tagged->retry_after_s);
    avatar_request_release(tagged);
    /* A 304 has no body; only the status call sees it, ETag and all. */
    reset(TAGGED_304);assert(!tagged_request(false)&&!live);
    reset(TAGGED_304);
    avatar_response_t *same=tagged_request(true);
    assert(same&&same->status==304&&!same->len&&!strcmp(same->etag,"\"3ec90-1\""));
    avatar_request_release(same);
    /* An ETag too long to keep is left out rather than cut, even over an earlier one. */
    reset(TAGGED_LONG);
    avatar_response_t *cut=tagged_request(false);
    assert(cut&&cut->status==206&&!cut->etag[0]);avatar_request_release(cut);
    /* So is an empty one, which arrives as a NULL pointer. */
    reset(TAGGED_EMPTY);
    avatar_response_t *empty=tagged_request(false);
    assert(empty&&empty->status==206&&!empty->etag[0]);avatar_request_release(empty);
    /* A 202 keeps its Retry-After in seconds (any case of the name), capped at an hour; another form, or
     * none, is 0. Only the status call sees it. */
    {
        const struct { const char *value; unsigned seconds; } cases[] = {
            {"5", 5}, {"0", 0}, {"120", 120}, {"3600", 3600}, {"3601", 3600}, {"99999999999999999999", 3600},
            {"Wed, 21 Oct 2026 07:28:00 GMT", 0}, {"5s", 0}, {" 5", 0}, {"-1", 0}, {"", 0}, {NULL, 0}};
        for(size_t i=0;i<sizeof(cases)/sizeof(cases[0]);i++) {
            reset(PENDING);retry_after=cases[i].value;
            avatar_response_t *made=tagged_request(true);
            assert(made&&made->status==202&&made->retry_after_s==cases[i].seconds&&!strcmp(made->etag,"\"x\""));
            avatar_request_release(made);
        }
        reset(PENDING);retry_after="5";assert(!tagged_request(false)&&!live);
    }
    /* A header arriving after the request was given up (cancelled) is dropped like a late frame. */
    reset(CANCEL);
    {
        avatar_request_ops_t ops={open_request,cancel,allocate,release,now,yield,stop,open_request_hdr};
        assert(!avatar_request_get("/identity",NULL,4,7,&ops)&&!live);
        head("ETag","\"late\"");
        finish(-1,NULL,true);
    }
    assert(!live&&!callback);
    puts("avatar requests: chunked/inline completion, refusal, overflow, reset, negative status, cancellation, timeout, late frames, allocation failure, ETag capture passed");
}
