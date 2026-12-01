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
static bool stop(void *ctx) { return --*(int *)ctx > 0; }
int main(int argc, char **argv) {
    assert(argc == 2);
    avatar_identity_t id = {0};
#define STILL "/api/gadget/identity/avatar?variant=base&media=image&appearance="
    /* GET /api/gadget/identity: the still's light URL, and updated_ms as the revision. */
    const char *valid = "{\"ok\":true,\"result\":{\"name\":\"fixture\",\"updated_ms\":1795625000123,\"avatar\":{\"image\":{\"light\":\"" STILL "light\",\"dark\":\"" STILL "dark\"},\"future_field\":[1,2]}}}";
    assert(parse(valid, &id) == 1 && !strcmp(id.path, STILL "light") && !strcmp(id.revision,"1795625000123"));
    avatar_identity_t original = id;
    /* Not an avatar URL from the Gadget API: refused, and the last good stays. */
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"/fs/raw/x.webp\"}}}}", &id) == -1);
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":\"" STILL "a b\"}}}}", &id) == -1);
    assert(parse("{\"ok\":true,\"result\":{\"avatar\":{\"image\":{\"light\":42}}}}", &id) == -1);
    assert(!memcmp(&id, &original, sizeof(id)));
    /* A bad light URL falls back to a good dark one; a negative updated_ms
     * leaves the revision empty, and the largest exact one is kept whole. */
    assert(parse("{\"ok\":true,\"result\":{\"updated_ms\":-5,\"avatar\":{\"image\":{\"light\":\"/fs/raw/x\",\"dark\":\"" STILL "dark\"}}}}", &id) == 1 &&
           !strcmp(id.path, STILL "dark") && !id.revision[0]);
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
    assert(!*avatar_identity_known_etag(&shown, true, STILL "dark"));                /* another still */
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

    char *url = vm_file_request_path("/avatars/a b?x#y.webp");
    assert(!strcmp(url,"/fs/raw/avatars/a%20b%3Fx%23y.webp")); free(url);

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
    puts("avatar model: schema, bounded JSON, URL encoding, ETag validators and piece replies, cache integrity, pairing isolation, interrupted writes passed");
}
