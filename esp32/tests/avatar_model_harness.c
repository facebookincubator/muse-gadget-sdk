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
#include "avatar_identity.h"
#include "avatar_cache.h"
#include "vm_file_path.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int parse(const char *json, avatar_identity_t *id) { return avatar_identity_parse(json, strlen(json), id); }
/* Structural nodes as the parser's pre-scan counts them (these documents have no escapes). */
static unsigned nodes(const char *json) {
    unsigned n = 0;
    bool quoted = false;
    for (; *json; json++) {
        if (*json == '"') quoted = !quoted;
        else if (!quoted && strchr("{[,:", *json)) n++;
    }
    return n;
}
/* An identity listing renditions, with a pad array of pad numbers and a name of name_len bytes. */
static size_t budget_doc(char *doc, size_t cap, unsigned pad, size_t name_len) {
    size_t n = (size_t)snprintf(doc, cap, "{\"ok\":true,\"result\":{\"name\":\"");
    for (size_t i = 0; i < name_len && n + 1 < cap; i++) doc[n++] = 'a';
    n += (size_t)snprintf(doc + n, cap - n, "\",\"pad\":[0");
    for (unsigned i = 1; i < pad; i++) n += (size_t)snprintf(doc + n, cap - n, ",0");
    n += (size_t)snprintf(doc + n, cap - n, "],\"updated_ms\":7,\"avatar\":{\"image\":{\"light\":\""
                          "/api/gadget/identity/avatar?variant=base&media=image&appearance=light\"},"
                          "\"still_renditions\":{\"sizes\":[128,256,512],\"formats\":[\"webp\",\"jpeg\"]}}}}");
    assert(n < cap);
    return n;
}
static bool stop(void *ctx) { return --*(int *)ctx > 0; }
int main(int argc, char **argv) {
    assert(argc == 2);
    avatar_identity_t id = {0};
#define STILL "/api/gadget/identity/avatar?variant=base&media=image&appearance="
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
/* With the white matte the light still first: its white background becomes transparent. */
#define FIRST "light"
#define THEN "dark"
#else
#define FIRST "dark"
#define THEN "light"
#endif
    /* GET /api/gadget/identity: the still's dark URL when there is one (the avatar on black, as the screen around
     * it), and updated_ms as the revision. */
    const char *valid = "{\"ok\":true,\"result\":{\"name\":\"fixture\",\"updated_ms\":1795625000123,\"avatar\":{\"image\":{\"light\":\"" STILL "light\",\"dark\":\"" STILL "dark\"},\"future_field\":[1,2]}}}";
    assert(parse(valid, &id) == 1 && !strcmp(id.path, STILL FIRST) && !strcmp(id.revision,"1795625000123"));
    avatar_identity_t original = id;
    /* Not an avatar URL from the Gadget API: refused, and the last good stays. */
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"/fs/raw/x.webp\"}}}}", &id) == -1);
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"" STILL "a b\"}}}}", &id) == -1);
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":42}}}}", &id) == -1);
    assert(!memcmp(&id, &original, sizeof(id)));
    /* A bad first URL falls back to a good other one; a negative updated_ms
     * leaves the revision empty, and the largest exact one is kept whole. */
    assert(parse("{\"ok\":true,\"result\":{\"updated_ms\":-5,\"avatar\":{\"image\":{\"" FIRST "\":\"/fs/raw/x\",\"" THEN "\":\"" STILL THEN "\"}}}}", &id) == 1 &&
           !strcmp(id.path, STILL THEN) && !id.revision[0]);
    /* Only a light still: that one. */
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"" STILL "light\"}}}}", &id) == 1 &&
           !strcmp(id.path, STILL "light"));
    /* Neither a usable dark nor a usable light URL: refused. */
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"/fs/raw/x\",\"dark\":\"/fs/raw/y\"}}}}", &id) == -1);
    assert(parse("{\"ok\":true,\"result\":{\"updated_ms\":9007199254740991,\"avatar\":{\"image\":{\"light\":\"" STILL "light\"}}}}", &id) == 1 &&
           !strcmp(id.revision, "9007199254740991"));
    assert(parse("{\"ok\":true,\"result\":{\"updated_ms\":0,\"avatar\":{\"image\":{\"light\":\"" STILL "light\"}}}}", &id) == 1 &&
           !strcmp(id.revision, "0"));
    /* Only a dark still; no updated_ms leaves the revision empty. */
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"dark\":\"" STILL "dark\"}}}}", &id) == 1 &&
           !strcmp(id.path, STILL "dark") && !id.revision[0]);
    assert(parse("{\"ok\":false,\"result\":{}}",&id) == -1);
    assert(parse("{\"ok\":true,\"result\":{\"updated_ms\":\"soon\"}}",&id) == -1);
    /* No avatar yet, or no still yet: absent, not invalid. */
    assert(parse("{\"ok\":true,\"result\":{\"name\":\"fixture\"}}",&id) == 0 && !id.path[0]);
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"video_variants\":{}}}}",&id) == 0 && !id.path[0]);
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"a\\u0000b\"}}}}",&id) == -1);
    assert(parse("{} trailing",&id) == -1);
    assert(avatar_identity_parse(valid, 8193, &id) == -1);
    char many[1024]; memset(many, '[', 13); memset(many+13, ']', 13); many[26]=0;
    assert(parse(many,&id) == -1);
    assert(parse(valid,&id) == 1 && !id.etag[0]);   /* the identity names no ETag: the still's reply does */
    /* A VM that lists still renditions serves a WebP copy at a listed size: avatar sync asks for the smallest
     * that covers its 466 px decode, else the largest below it. A VM without the list gets the URL as given. */
    assert(parse(valid, &id) == 1 && !strcmp(id.path, STILL FIRST));
#define RENDITIONS(sizes, formats) "{\"ok\":true,\"result\":{\"updated_ms\":7,\"avatar\":{\"image\":{\"light\":\"" STILL "light\"}," \
    "\"still_renditions\":{\"sizes\":" sizes ",\"formats\":" formats "}}}}"
    assert(parse(RENDITIONS("[128,256,512]", "[\"webp\",\"jpeg\"]"), &id) == 1 &&
           !strcmp(id.path, STILL "light&size=512&format=webp") && !strcmp(id.revision, "7") && !id.etag[0]);
    assert(avatar_identity_url_ok(id.path, sizeof(id.path)));
    assert(avatar_identity_source_len(id.path) == strlen(STILL "light"));   /* the still's own URL */
    assert(parse(RENDITIONS("[512,256,128]", "[\"jpeg\",\"webp\"]"), &id) == 1 && !strcmp(id.path, STILL "light&size=512&format=webp"));
    assert(parse(RENDITIONS("[128,256]", "[\"webp\"]"), &id) == 1 && !strcmp(id.path, STILL "light&size=256&format=webp"));
    assert(parse(RENDITIONS("[128,2048,1024,768]", "[\"webp\"]"), &id) == 1 && !strcmp(id.path, STILL "light&size=768&format=webp"));
    assert(parse(RENDITIONS("[466,4096]", "[\"webp\"]"), &id) == 1 && !strcmp(id.path, STILL "light&size=466&format=webp"));
    const char *as_given[] = {
        RENDITIONS("[128,256,512]", "[\"jpeg\"]"),   /* every avatar sync build has a WebP decoder, and only that */
        RENDITIONS("[4096,0,-512,512.5,\"512\",null]", "[\"webp\"]"),
        RENDITIONS("[]", "[\"webp\"]"), RENDITIONS("[512]", "[]"), RENDITIONS("[512]", "\"webp\""),
        RENDITIONS("{\"512\":1}", "[\"webp\"]"), RENDITIONS("[512]", "[\"WEBP\",1]"),
        "{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"" STILL "light\"},\"still_renditions\":null}}}",
        "{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"" STILL "light\"},\"still_renditions\":\"512\"}}}",
    };
    for (size_t i = 0; i < sizeof(as_given) / sizeof(as_given[0]); i++)
        assert(parse(as_given[i], &id) == 1 && !strcmp(id.path, STILL "light"));
    /* The copy's URL has to fit: one byte over, and it's the URL as given. */
    {
        char base[sizeof(id.path)], doc[1024];
        size_t fits = sizeof(id.path) - 1 - strlen("&size=512&format=webp");
        for (int over = 0; over <= 1; over++) {
            snprintf(base, sizeof(base), "%s", STILL "light&pad=");
            while (strlen(base) < fits + (size_t)over) strcat(base, "a");
            snprintf(doc, sizeof(doc), "{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"%s\"},"
                     "\"still_renditions\":{\"sizes\":[512],\"formats\":[\"webp\"]}}}}", base);
            assert(parse(doc, &id) == 1 && !strncmp(id.path, base, strlen(base)));
            assert(over ? !strcmp(id.path, base) : strlen(id.path) == sizeof(id.path) - 1 && !strcmp(id.path + strlen(base), "&size=512&format=webp"));
        }
    }
    /* Only the size and format parse adds come off; anything else is the URL itself. */
    assert(avatar_identity_source_len(STILL "light") == strlen(STILL "light") && avatar_identity_source_len(NULL) == 0);
    assert(avatar_identity_source_len("&size=1&format=webp") == 0);
    const char *kept[] = {STILL "light&format=webp", STILL "light&size=&format=webp", STILL "light&size=12345&format=webp",
                          STILL "light&size=1a2&format=webp", STILL "light&size=512&format=jpeg", STILL "light?size=512&format=webp",
                          STILL "light&size=512&format=webpx"};
    for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) assert(avatar_identity_source_len(kept[i]) == strlen(kept[i]));
    /* The renditions add about ten nodes: the 8 KiB and 256-node bounds still hold, inclusive. */
    {
        static char doc[9000];
        budget_doc(doc, sizeof(doc), 1, 0);
        unsigned pad = 256 - nodes(doc) + 1;
        size_t len = budget_doc(doc, sizeof(doc), pad, 0);
        len = budget_doc(doc, sizeof(doc), pad, 8192 - len);
        assert(len == 8192 && nodes(doc) == 256);
        assert(avatar_identity_parse(doc, len, &id) == 1 && !strcmp(id.path, STILL "light&size=512&format=webp"));
        len = budget_doc(doc, sizeof(doc), pad, 8193 - budget_doc(doc, sizeof(doc), pad, 0));
        assert(len == 8193 && avatar_identity_parse(doc, len, &id) == -1);
        len = budget_doc(doc, sizeof(doc), pad + 1, 0);
        assert(nodes(doc) == 257 && avatar_identity_parse(doc, len, &id) == -1);
    }
    assert(parse(valid, &id) == 1);
    /* The still's ETag: a quoted strong validator of visible ASCII, short enough to keep. A weak
     * one can't tell two pictures apart byte for byte. */
    assert(avatar_identity_etag_ok("\"3ec90-18c2f\""));
    assert(!avatar_identity_etag_ok("W/\"3ec90-18c2f-zstd\""));
    assert(!avatar_identity_etag_ok("") && !avatar_identity_etag_ok(NULL) && !avatar_identity_etag_ok("3ec90"));
    assert(!avatar_identity_etag_ok("\"a\r\nX-Evil: 1\"") && !avatar_identity_etag_ok("\"a\"b\"") && !avatar_identity_etag_ok("\"a b\""));
    assert(!avatar_identity_etag_ok("\"open") && !avatar_identity_etag_ok("\"a\\b\""));
    char edge[sizeof(id.etag) + 1];
    memset(edge, 'a', sizeof(edge)); edge[0] = '"';
    edge[sizeof(id.etag) - 2] = '"'; edge[sizeof(id.etag) - 1] = 0;   /* 95 characters: the most it keeps */
    assert(strlen(edge) == sizeof(id.etag) - 1 && avatar_identity_etag_ok(edge));
    edge[sizeof(id.etag) - 2] = 'a'; edge[sizeof(id.etag) - 1] = '"'; edge[sizeof(id.etag)] = 0;   /* 96: too long */
    assert(!avatar_identity_etag_ok(edge));
    /* Which ETag revalidates: the shown image's, from the same URL. */
    avatar_identity_t shown = id; strcpy(shown.etag, "\"shown\"");
    assert(!strcmp(avatar_identity_known_etag(&shown, true, shown.path), "\"shown\""));
    assert(!*avatar_identity_known_etag(&shown, false, shown.path));                 /* nothing on screen */
    assert(!*avatar_identity_known_etag(&shown, true, STILL THEN));                  /* another still */
    strcpy(shown.etag, "W/\"shown\""); assert(!*avatar_identity_known_etag(&shown, true, shown.path));
    shown.etag[0] = 0; assert(!*avatar_identity_known_etag(&shown, true, shown.path));
    /* Each piece's headers: Range always; only the first asks If-None-Match, with a good ETag. */
    const char *hdr[5];
    avatar_identity_piece_headers("bytes=0-4095", 0, "\"shown\"", hdr);
    assert(!strcmp(hdr[0], "Range") && !strcmp(hdr[1], "bytes=0-4095") && !strcmp(hdr[2], "If-None-Match") &&
           !strcmp(hdr[3], "\"shown\"") && !hdr[4]);
    avatar_identity_piece_headers("bytes=4096-8191", 4096, "\"shown\"", hdr);
    assert(!strcmp(hdr[0], "Range") && !hdr[2]);   /* no If-Range: a miss would send the whole file */
    avatar_identity_piece_headers("bytes=0-4095", 0, "", hdr);
    assert(!hdr[2]);
    avatar_identity_piece_headers("bytes=0-4095", 0, "\"bad\r\n\"", hdr);
    assert(!hdr[2]);
    /* What each reply means. */
    assert(avatar_identity_piece_reply(206, 0, true, "", "\"a\"") == AVATAR_PIECE_TAKE);
    assert(avatar_identity_piece_reply(200, 0, false, "", "") == AVATAR_PIECE_TAKE);
    assert(avatar_identity_piece_reply(304, 0, true, "", "\"a\"") == AVATAR_PIECE_UNCHANGED);
    assert(avatar_identity_piece_reply(304, 0, false, "", "") == AVATAR_PIECE_FAIL);         /* never asked */
    assert(avatar_identity_piece_reply(206, 4096, false, "\"a\"", "\"a\"") == AVATAR_PIECE_TAKE);
    assert(avatar_identity_piece_reply(206, 4096, false, "\"a\"", "\"b\"") == AVATAR_PIECE_FAIL);  /* replaced mid-download */
    assert(avatar_identity_piece_reply(206, 4096, false, "\"a\"", "") == AVATAR_PIECE_FAIL);
    assert(avatar_identity_piece_reply(206, 4096, false, "", "") == AVATAR_PIECE_TAKE);        /* no ETags at all: as before */
    assert(avatar_identity_piece_reply(206, 4096, false, "W/\"a\"", "W/\"a\"") == AVATAR_PIECE_TAKE);  /* compared as sent */
    assert(avatar_identity_piece_reply(200, 4096, false, "\"a\"", "\"a\"") == AVATAR_PIECE_FAIL);
    assert(avatar_identity_piece_reply(304, 4096, true, "\"a\"", "\"a\"") == AVATAR_PIECE_FAIL);
    assert(avatar_identity_piece_reply(416, 0, false, "", "") == AVATAR_PIECE_FAIL && avatar_identity_piece_reply(404, 0, true, "", "") == AVATAR_PIECE_FAIL);
    /* A 202 to the first piece: the copy is still being made. Later pieces have to be 206. */
    assert(avatar_identity_piece_reply(202, 0, false, "", "") == AVATAR_PIECE_PENDING);
    assert(avatar_identity_piece_reply(202, 0, true, "", "") == AVATAR_PIECE_PENDING);
    assert(avatar_identity_piece_reply(202, 4096, false, "\"a\"", "\"a\"") == AVATAR_PIECE_FAIL);
    /* After a 202: its Retry-After, clamped, three times in a row; then the regular backoff (0)
     * while the 202s go on. Only another outcome starts over. */
    {
        unsigned streak = 0;
        assert(avatar_identity_pending_wait(&streak, true, 5) == 5);
        assert(avatar_identity_pending_wait(&streak, true, 0) == 5);      /* none given */
        assert(avatar_identity_pending_wait(&streak, true, 1) == 2);      /* never sooner than 2 s */
        assert(avatar_identity_pending_wait(&streak, true, 5) == 0 && avatar_identity_pending_wait(&streak, true, 5) == 0);
        assert(avatar_identity_pending_wait(&streak, false, 0) == 0 && !streak);   /* a failure or success in between */
        assert(avatar_identity_pending_wait(&streak, true, 3600) == 60);  /* never later than 60 s */
        assert(avatar_identity_pending_wait(&streak, true, 10) == 10 && avatar_identity_pending_wait(&streak, true, 5) == 5);
        assert(avatar_identity_pending_wait(&streak, true, 5) == 0);
    }

    char *url = vm_file_request_path("/avatars/a b?x#y.webp");
    assert(!strcmp(url,"/api/gadget/files?path=avatars/a%20b%3Fx%23y.webp")); free(url);

    char path[2048], candidate[2048];
    snprintf(path,sizeof(path),"%s/a.dat",argv[1]);
    snprintf(candidate,sizeof(candidate),"%s/b.dat",argv[1]);
    uint8_t binding[32] = {1}, other[32] = {2};
    uint16_t pixels[256]; for (unsigned i=0;i<256;i++) pixels[i]=i*123;
    avatar_cache_header_t h, read;
    strcpy(id.etag, "\"3ec90-18c2f\"");
    avatar_cache_header_init(&h,1,16,16,binding,&id,pixels);
    assert(!memcmp(h.magic, "MAVTR02", 8));   /* the ETag changed the layout */
    assert(avatar_cache_crc("123456789",9) == 0xcbf43926u);
    assert(avatar_cache_header_valid(&h,binding));
    assert(!avatar_cache_header_valid(&h,other));
    assert(avatar_cache_write(path,&h,pixels));
    uint16_t out[256];
    assert(avatar_cache_read(path,binding,&read,out,sizeof(out)) && !memcmp(out,pixels,sizeof(out)));
    assert(!strcmp(read.identity.etag, "\"3ec90-18c2f\""));   /* kept across a reboot */
    /* A cache written before the ETag (MAVTR01) or with a bad one isn't read. */
    avatar_cache_header_t old = h; memcpy(old.magic, "MAVTR01", 8);
    old.header_crc = avatar_cache_crc(&old, offsetof(avatar_cache_header_t, header_crc));
    assert(!avatar_cache_header_valid(&old, binding));
    /* But a slot written in that layout still reads, without an ETag: an upgraded board keeps its avatar. */
    {
        struct v1_header { uint8_t magic[8]; uint32_t sequence, width, height, bytes, pixels_crc; uint8_t binding[32];
                           char path[512]; char revision[128]; uint32_t header_crc; } v1;
        _Static_assert(sizeof(v1) == 704, "MAVTR01");
        memset(&v1, 0, sizeof(v1)); memcpy(v1.magic, "MAVTR01", 8);
        v1.sequence = 3; v1.width = 16; v1.height = 16; v1.bytes = 512; v1.pixels_crc = h.pixels_crc;
        memcpy(v1.binding, binding, 32); strcpy(v1.path, id.path); strcpy(v1.revision, "r1");
        v1.header_crc = avatar_cache_crc(&v1, offsetof(struct v1_header, header_crc));
        char legacy[2048]; snprintf(legacy, sizeof(legacy), "%s/v1.dat", argv[1]);
        FILE *lf = fopen(legacy, "wb"); assert(lf);
        assert(fwrite(&v1, 1, sizeof(v1), lf) == sizeof(v1) && fwrite(pixels, 1, 512, lf) == 512); fclose(lf);
        assert(avatar_cache_read(legacy, binding, &read, NULL, 0));
        assert(avatar_cache_read(legacy, binding, &read, out, sizeof(out)) && !memcmp(out, pixels, sizeof(out)));
        assert(read.sequence == 3 && !strcmp(read.identity.revision, "r1") && !read.identity.etag[0] &&
               !memcmp(read.magic, "MAVTR02", 8));
        assert(!avatar_cache_read(legacy, other, &read, out, sizeof(out)));
        /* Its checkpoint (a rename that kept the pixels) still applies, so the newer revision
         * survives the upgrade and the animation pack bound to it still matches. */
        char legacy_meta[2048]; snprintf(legacy_meta, sizeof(legacy_meta), "%s/v1meta.dat", argv[1]);
        struct v1_header meta1 = v1; strcpy(meta1.revision, "r2");
        meta1.header_crc = avatar_cache_crc(&meta1, offsetof(struct v1_header, header_crc));
        lf = fopen(legacy_meta, "wb"); assert(lf);
        assert(fwrite(&meta1, 1, sizeof(meta1), lf) == sizeof(meta1)); fclose(lf);
        assert(avatar_cache_read(legacy, binding, &read, out, sizeof(out)));
        assert(avatar_cache_identity_read(legacy_meta, &read) && !strcmp(read.identity.revision, "r2") &&
               !read.identity.etag[0] && !memcmp(read.magic, "MAVTR02", 8) && read.sequence == 3);
        meta1.sequence = 4; meta1.header_crc = avatar_cache_crc(&meta1, offsetof(struct v1_header, header_crc));
        lf = fopen(legacy_meta, "wb"); assert(lf);
        assert(fwrite(&meta1, 1, sizeof(meta1), lf) == sizeof(meta1)); fclose(lf);
        assert(avatar_cache_read(legacy, binding, &read, out, sizeof(out)));
        assert(!avatar_cache_identity_read(legacy_meta, &read) && !strcmp(read.identity.revision, "r1"));   /* another image's */
        v1.header_crc ^= 1; lf = fopen(legacy, "r+b"); assert(lf);
        assert(fwrite(&v1, 1, sizeof(v1), lf) == sizeof(v1)); fclose(lf);
        assert(!avatar_cache_read(legacy, binding, &read, out, sizeof(out)));
    }
    avatar_cache_header_t tagged = h; strcpy(tagged.identity.etag, "\"a\r\n\"");
    tagged.header_crc = avatar_cache_crc(&tagged, offsetof(avatar_cache_header_t, header_crc));
    assert(!avatar_cache_header_valid(&tagged, binding));
    tagged = h; tagged.identity.etag[0] = 0;   /* no ETag (the server sent none) is fine */
    tagged.header_crc = avatar_cache_crc(&tagged, offsetof(avatar_cache_header_t, header_crc));
    assert(avatar_cache_header_valid(&tagged, binding));
    assert(!avatar_cache_read(path,other,&read,out,sizeof(out)));
    assert(!avatar_cache_read(path,binding,&read,out,2));
    FILE *f=fopen(path,"r+b"); assert(f); assert(!fseek(f,sizeof(h)+4,SEEK_SET)); fputc(0xff,f); fclose(f);
    assert(!avatar_cache_read(path,binding,&read,out,sizeof(out)));
    assert(avatar_cache_write(path,&h,pixels));
    avatar_cache_header_t broken=h; broken.width=9999;
    assert(!avatar_cache_header_valid(&broken,binding));
    uint16_t *big=calloc(128*128,sizeof(uint16_t));assert(big);
    avatar_cache_header_t big_header;
    avatar_cache_header_init(&big_header,2,128,128,binding,&id,big);
    int remaining=3; /* header and first block succeed; stop before the second */
    assert(!avatar_cache_write_while(candidate,&big_header,big,stop,&remaining));
    free(big);
    assert(access(candidate,F_OK) != 0);
    assert(avatar_cache_read(path,binding,&read,out,sizeof(out)));
    char metadata[2048],temporary[2048];
    snprintf(metadata,sizeof(metadata),"%s/metadata.dat",argv[1]);
    snprintf(temporary,sizeof(temporary),"%s/metadata.tmp",argv[1]);
    avatar_identity_t updated=id;strcpy(updated.revision,"r2");   /* a 304: new revision, same image and ETag */
    avatar_cache_header_t update;
    avatar_cache_header_init(&update,1,16,16,binding,&updated,pixels);
    assert(avatar_cache_identity_write(metadata,temporary,&update));
    read=h;
    assert(avatar_cache_identity_read(metadata,&read) && !strcmp(read.identity.revision,"r2") &&
           !strcmp(read.identity.etag, "\"3ec90-18c2f\""));
    avatar_cache_header_init(&read,2,16,16,binding,&id,pixels);
    assert(!avatar_cache_identity_read(metadata,&read));
    assert(!strcmp(read.identity.revision,"1795625000123"));
    assert(truncate(metadata,8)==0);
    read=h;assert(!avatar_cache_identity_read(metadata,&read));
    assert(!strcmp(read.identity.revision,"1795625000123") && avatar_cache_read(path,binding,&read,out,sizeof(out)));
    assert(avatar_cache_write(candidate,&h,pixels));
    assert(truncate(candidate,sizeof(h)+8)==0);
    assert(!avatar_cache_read(candidate,binding,&read,out,sizeof(out)));
    assert(avatar_cache_read(path,binding,&read,out,sizeof(out)));
    puts("avatar model: schema, bounded JSON, still renditions, URL encoding, ETag validators, piece replies and 202 waits, cache integrity, pairing isolation, interrupted writes passed");
}
