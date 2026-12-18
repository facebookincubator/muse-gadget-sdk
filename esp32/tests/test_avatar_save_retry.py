# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""A personal avatar whose save failed is saved from RAM on a later idle refresh.

Compiles avatar_sync.c's sync and cache functions with the real identity and
cache code (the slots in a temporary directory) and the network faked: the
first save finds the files unavailable, and a later refresh, whether it reads
the same revision, gets a 304 or downloads the same picture again, saves the
picture on screen, so a boot without the network shows it. The retries back
off, so a filesystem that stays unavailable gets a few attempts a day.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_cjson import cjson_dir, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    body = source.index("{", start)
    depth, end = 1, body + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


HARNESS = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "muse_avatar.h"
#include "avatar_identity.h"
#include "avatar_request.h"
#include "avatar_webp.h"
#include "avatar_cache.h"
#define portENTER_CRITICAL(guard) ((void)0)
#define portEXIT_CRITICAL(guard) ((void)0)
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#include <stdarg.h>
static void log_args(const char *fmt, ...) { (void)fmt; }   /* evaluated, not printed */
#define ESP_LOGI(tag, ...) ((void)(tag), log_args(__VA_ARGS__))
#define ESP_LOGW(tag, ...) ((void)(tag), log_args(__VA_ARGS__))
#define AVATAR_PEAK (1536 * 1024)
#define CACHE_A SLOTS "/a.dat"
#define CACHE_B SLOTS "/b.dat"
#define CACHE_META SLOTS "/metadata.dat"
#define CACHE_META_TMP SLOTS "/metadata.tmp"
#define mkdir(path, mode) ((void)0)
static atomic_uint s_source = MUSE_AVATAR_PERSONAL, s_generation = 1, s_content_epoch = 1, s_metadata_epoch;
static atomic_uint s_identity_reads, s_cache_writes, s_cache_loads;
static atomic_uint s_path_id, s_revision_id, s_cached_path_id, s_cached_revision_id;
static atomic_size_t s_last_peak;
static atomic_int s_last_ms;
static _Atomic(const char *) s_status = "";
static avatar_identity_t s_identity;
static uint8_t s_binding[32] = { 1, 2, 3 };
static uint32_t s_revision, s_cache_sequence, s_cache_newest;
static int s_cache_slot = -1;
/* The clock, the files, the VM. */
static int64_t now_us;
int64_t esp_timer_get_time(void) { return now_us; }
static bool files_ok;
static int mounts;   /* a save attempt reaches the files */
bool muse_avatar_files_mount(void) { mounts++; return files_ok; }
/* A write the device's own use stops part way (a call starting): busy once a slot is open for writing. */
static bool interrupting;
static long file_size(const char *path) { struct stat st; return stat(path, &st) ? -1 : (long)st.st_size; }
static bool busy(void) { return interrupting && (file_size(CACHE_A) == 0 || file_size(CACHE_B) == 0); }
static bool cancelled(unsigned generation) {
    return generation != atomic_load(&s_generation) || atomic_load(&s_source) != MUSE_AVATAR_PERSONAL;
}
static void motion_binding(const avatar_identity_t *identity) { (void)identity; }
static void *heap_caps_calloc(size_t n, size_t size, unsigned caps) { (void)caps; return calloc(n, size); }
static void heap_caps_free(void *p) { free(p); }
void *muse_webp_malloc(size_t n) { return malloc(n); }
void muse_webp_free(void *p) { free(p); }
size_t avatar_webp_peak_bytes(void) { return 0; }
static void *request_alloc(size_t n) { return malloc(n); }
#define AVATAR_WORKSPACE (16u * 1024u)
static size_t allocation_budget(size_t pending) { (void)pending; return AVATAR_PEAK; }
static char vm_revision[32] = "100";
static bool vm_304;
static uint16_t vm_pixel = 0x1234;
#define STILL "/api/gadget/identity/avatar?variant=base&media=image&appearance=light"
static avatar_response_t *get(const char *path, const char *const *headers, size_t cap, unsigned generation) {
    (void)headers, (void)cap, (void)generation;
    assert(!strcmp(path, AVATAR_IDENTITY_PATH));
    avatar_response_t *r = calloc(1, sizeof(*r));
    char *body = malloc(256);
    snprintf(body, 256, "{\"ok\":true,\"result\":{\"updated_ms\":%s,\"avatar\":{\"image\":{\"light\":\"" STILL "\"}}}}",
             vm_revision);
    r->body = (uint8_t *)body, r->len = strlen(body), r->status = 200;
    return r;
}
void avatar_request_release(avatar_response_t *r) { if (r) { free(r->body); free(r); } }
static uint8_t *fetch_webp(const char *path, const char *known, char etag[96], bool *unchanged, bool *pending,
                           unsigned *retry_after, unsigned generation, size_t *len, size_t *budget) {
    (void)path, (void)pending, (void)retry_after, (void)generation;
    *budget = AVATAR_PEAK;
    if (vm_304 && known[0]) { *unchanged = true; return NULL; }
    strcpy(etag, "\"still-1\"");
    *len = 16;
    return calloc(1, 16);
}
bool avatar_webp_decode(const uint8_t *bytes, size_t len, int max_edge, size_t budget, avatar_webp_result_t *out) {
    (void)bytes, (void)len, (void)max_edge, (void)budget;
    memset(out, 0, sizeof(*out));
    out->pixels = malloc(4 * 4 * 2), out->width = out->height = 4;
    for (int i = 0; i < 16; i++) out->pixels[i] = vm_pixel;
    return true;
}
'''

MAIN = r'''
#define MIN_US (60LL * 1000000)
static bool refresh(void) {
    bool pending = false;
    unsigned retry_after = 0;
    return sync_once(atomic_load(&s_generation), &pending, &retry_after);
}
static bool exists(const char *path) { FILE *f = fopen(path, "rb"); if (f) fclose(f); return f != NULL; }
/* A boot without the network: only what the slots hold. */
static void offline_boot(void) {
    publish(NULL);
    memset(&s_identity, 0, sizeof(s_identity));
    s_cache_slot = -1, s_cache_sequence = s_cache_newest = 0;
    s_save_retry_at = s_save_retry_wait = 0;
    assert(cache_load());
}
/* A slot an earlier boot left: its picture, revision and sequence. */
static void earlier_slot(const char *path, uint32_t sequence, uint16_t pixel, const char *revision) {
    uint16_t pixels[16];
    for (int i = 0; i < 16; i++) pixels[i] = pixel;
    avatar_identity_t id = { .path = STILL };
    strcpy(id.revision, revision);
    avatar_cache_header_t h;
    avatar_cache_header_init(&h, sequence, 4, 4, s_binding, &id, pixels);
    assert(avatar_cache_write(path, &h, pixels));
}
/* A slot whose header checks but whose pixels don't. */
static void spoil_pixels(const char *path) {
    FILE *f = fopen(path, "r+b");
    assert(f && fseek(f, (long)sizeof(avatar_cache_header_t) + 3, SEEK_SET) == 0 && fputc(0x5a, f) != EOF);
    fclose(f);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    const char *s = argv[1];
    bool earlier = !strcmp(s, "earlier_slots") || !strncmp(s, "spoiled_newer", 13) || !strcmp(s, "boot_spoiled_newer");
    if (!strcmp(s, "spoiled_newer_checkpoint") || !strcmp(s, "boot_spoiled_newer")) {
        vm_pixel = 0x1111;   /* the picture shown is the damaged slot's own */
    }
    if (!strcmp(s, "earlier_slots")) {
        /* This boot couldn't read them (the files unavailable at its load): its picture must still win. */
        earlier_slot(CACHE_A, 1, 0x1111, "10");
        earlier_slot(CACHE_B, 2, 0x2222, "20");
    } else if (earlier) {
        /* The newer one's pixels are damaged: a boot loads the older, intact B. */
        earlier_slot(CACHE_A, 2, 0x1111, "20");
        if (!strcmp(s, "spoiled_newer_checkpoint") || !strcmp(s, "boot_spoiled_newer")) {   /* and a checkpoint of it */
            uint16_t pixels[16];
            for (int i = 0; i < 16; i++) pixels[i] = 0x1111;
            avatar_identity_t id = { .path = STILL, .revision = "25" };
            avatar_cache_header_t h;
            avatar_cache_header_init(&h, 2, 4, 4, s_binding, &id, pixels);
            assert(avatar_cache_identity_write(CACHE_META, CACHE_META_TMP, &h));
        }
        spoil_pixels(CACHE_A);
        earlier_slot(CACHE_B, 1, 0x2222, "10");
    }
    if (!strcmp(s, "boot_spoiled_newer")) {
        /* This boot read the slots: it loaded the older, intact B. A new picture (the damaged slot's own
         * pixels) then goes after the damaged slot's sequence, never at it. */
        files_ok = true;
        assert(cache_load() && s_image->view.data.pixels[5] == 0x2222 && s_cache_slot == 1);
        assert(refresh() && s_image_saved && atomic_load(&s_cache_writes) == 1);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1111 && !strcmp(s_identity.revision, "100") && s_cache_sequence == 3);
        publish(NULL);
        return 0;
    }
    if (!strcmp(s, "unreadable_only_slot")) earlier_slot(CACHE_B, 42, 0x2222, "42");
    if (!strcmp(s, "unreadable_intact_beside_junk")) {
        earlier_slot(CACHE_A, 5, 0x2222, "5");
        FILE *f = fopen(CACHE_B, "wb");   /* a slot cut short */
        assert(f && fputs("MAVTR02", f) >= 0);
        fclose(f);
    }
    if (!strcmp(s, "other_slot_stays")) {
        FILE *f = fopen(CACHE_A, "wb");   /* junk */
        assert(f && fputs("junk", f) >= 0);
        fclose(f);
        earlier_slot(CACHE_B, 42, 0x2222, "42");
    }
    /* Downloaded and shown; the files unavailable, so not saved. */
    assert(refresh() && s_image && !s_image_saved && mounts == 1 && atomic_load(&s_cache_writes) == 0);
    assert(!strcmp(atomic_load(&s_status), "Up to date (not saved)") && exists(CACHE_A) ==
           (earlier || !strcmp(s, "unreadable_intact_beside_junk") || !strcmp(s, "other_slot_stays")));
    if (!strcmp(s, "unreadable_intact_beside_junk")) {
        /* The intact A can't be read just then (but can be written), B is junk, and the write stops part way:
         * the write goes to the junk slot, so A still loads. */
        files_ok = true;
        chmod(CACHE_A, 0200);
        interrupting = true;
        now_us = 16 * MIN_US;
        assert(refresh() && !s_image_saved);
        chmod(CACHE_A, 0644);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x2222 && !strcmp(s_identity.revision, "5"));
        publish(NULL);
        return 0;
    }
    if (!strcmp(s, "other_slot_stays")) {
        /* B couldn't be read just then and can't be removed after A is written: not saved yet, and the next
         * retry writes after B's sequence. */
        files_ok = true;
        chmod(CACHE_B, 0200);
        chmod(".", 0555);
        now_us = 16 * MIN_US;
        assert(refresh());
        if (geteuid() != 0) assert(!s_image_saved);   /* (root removes and reads it anyway) */
        chmod(".", 0755);
        chmod(CACHE_B, 0644);
        now_us = 46 * MIN_US;
        assert(refresh() && s_image_saved);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1234 && !strcmp(s_identity.revision, "100"));
        publish(NULL);
        return 0;
    }
    if (!strcmp(s, "unreadable_only_slot")) {
        /* The only slot can't be opened just as the retry runs (no file handle free, say): this picture
         * must still be the one the next boot loads, once that slot reads again. (As root the slot still
         * opens: the plain path, same outcome.) */
        files_ok = true;
        chmod(CACHE_B, 0);
        now_us = 16 * MIN_US;
        assert(refresh() && s_image_saved);
        chmod(CACHE_B, 0644);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1234 && !strcmp(s_identity.revision, "100"));
        publish(NULL);
        return 0;
    }
    files_ok = true;
    if (!strcmp(s, "same_revision")) {
        /* Refreshes before the retry is due write nothing (a reconnect, Settings' refresh). */
        for (int m = 1; m < 15; m++) {
            now_us = m * MIN_US;
            assert(refresh() && !s_image_saved);
        }
        assert(mounts == 1 && atomic_load(&s_cache_writes) == 0);
        now_us = 16 * MIN_US;   /* the next scheduled refresh: the same revision */
        assert(refresh() && s_image_saved && atomic_load(&s_cache_writes) == 1);
        assert(!strcmp(atomic_load(&s_status), "Up to date"));
        now_us = 31 * MIN_US;
        assert(refresh() && atomic_load(&s_cache_writes) == 1);   /* saved: nothing more */
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1234 && !strcmp(s_identity.revision, "100") &&
               !strcmp(s_identity.etag, "\"still-1\""));
    } else if (!strcmp(s, "not_modified")) {
        /* A 304 under a new revision: the picture on screen is saved whole, under it. */
        strcpy(vm_revision, "200"), vm_304 = true;
        now_us = 16 * MIN_US;
        assert(refresh() && s_image_saved && atomic_load(&s_cache_writes) == 1 && !exists(CACHE_META));
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1234 && !strcmp(s_identity.revision, "200") &&
               !strcmp(s_identity.etag, "\"still-1\""));
    } else if (!strcmp(s, "same_picture")) {
        /* The same picture downloaded again under a new revision: saved under it, no separate checkpoint. */
        strcpy(vm_revision, "300");
        now_us = 16 * MIN_US;
        assert(refresh() && s_image_saved && atomic_load(&s_cache_writes) == 1 && !exists(CACHE_META));
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1234 && !strcmp(s_identity.revision, "300"));
    } else if (!strcmp(s, "new_picture")) {
        /* A new picture saves at once, whatever the last one's wait. */
        strcpy(vm_revision, "400"), vm_pixel = 0x5678;
        now_us = 2 * MIN_US;
        assert(refresh() && s_image_saved && atomic_load(&s_cache_writes) == 1);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x5678 && !strcmp(s_identity.revision, "400"));
    } else if (!strcmp(s, "earlier_slots")) {
        now_us = 16 * MIN_US;
        assert(refresh() && s_image_saved && atomic_load(&s_cache_writes) == 1);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1234 && !strcmp(s_identity.revision, "100") && s_cache_sequence == 3);
    } else if (!strcmp(s, "spoiled_newer")) {
        /* The write goes over the damaged slot, never the intact one. */
        now_us = 16 * MIN_US;
        assert(refresh() && s_image_saved);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1234 && !strcmp(s_identity.revision, "100") && s_cache_slot == 0);
    } else if (!strcmp(s, "spoiled_newer_checkpoint")) {
        /* Written over the damaged slot with the same pixels: after its sequence, so its old checkpoint can't
         * bring back the older revision. */
        now_us = 16 * MIN_US;
        assert(refresh() && s_image_saved && !exists(CACHE_META));
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x1111 && !strcmp(s_identity.revision, "100") && s_cache_sequence == 3);
    } else if (!strcmp(s, "spoiled_newer_interrupted")) {
        /* A retry stopped part way leaves the picture a boot loaded before. */
        interrupting = true;
        now_us = 16 * MIN_US;
        assert(refresh() && !s_image_saved);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x2222 && !strcmp(s_identity.revision, "10"));
    } else if (!strcmp(s, "new_picture_retry")) {
        /* A new picture's retries start over at 15 min, whatever the last picture's had grown to. */
        files_ok = false;
        now_us = 15 * MIN_US;
        assert(refresh() && !s_image_saved && mounts == 2);   /* the first retry fails: the next would wait 30 min */
        strcpy(vm_revision, "500"), vm_pixel = 0x7777;
        now_us = 20 * MIN_US;
        assert(refresh() && !s_image_saved && mounts == 3);   /* a new picture: tried at once, fails */
        files_ok = true;
        now_us = 34 * MIN_US;
        assert(refresh() && !s_image_saved && mounts == 3);
        now_us = 35 * MIN_US;
        assert(refresh() && s_image_saved);
        offline_boot();
        assert(s_image->view.data.pixels[5] == 0x7777 && !strcmp(s_identity.revision, "500"));
    } else if (!strcmp(s, "bounded")) {
        /* Files that stay unavailable: a refresh every minute for a day, a few attempts. */
        files_ok = false;
        int64_t last = 0, gap = 0;
        for (int m = 1; m <= 24 * 60; m++) {
            now_us = m * MIN_US;
            int before = mounts;
            assert(refresh());
            if (mounts != before) {
                printf("attempt %d min\n", m);
                assert(now_us - last >= gap);   /* each wait at least the last, doubling up to the cap */
                gap = now_us - last, last = now_us;
            }
        }
        printf("attempts %d\n", mounts);
    } else {
        return 2;
    }
    publish(NULL);
    return 0;
}
'''


class AvatarSaveRetry(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / "main/avatar_sync.c").read_text()
        image_type = re.search(r"typedef struct \{ muse_avatar_image_t view;[^\n]+\} image_t;", source).group()
        retry = re.search(r"^#define SAVE_RETRY_MIN_US .*?^static int64_t s_save_retry_at, s_save_retry_wait;\n",
                          source, re.S | re.M).group()
        functions = "\n".join(function(source, signature) for signature in (
            "void muse_avatar_release(", "static void publish(", "static image_t *new_image(",
            "static int cache_loadable(", "static bool cache_load(", "static bool cache_proceed(",
            "static bool cache_there(", "static bool cache_opens(", "static void cached_identity(",
            "static bool cache_write(", "static bool cache_save(", "static bool cache_retry(",
            "static int decode_still(", "static bool sync_once("))
        cjson = require_cjson(cjson_dir()) / "cJSON.c"
        cls.tmp = tempfile.TemporaryDirectory()
        stage = Path(cls.tmp.name)
        (stage / "sdkconfig.h").write_text("")
        (stage / "retry.c").write_text(HARNESS + image_type + "\nstatic image_t *s_image;\nstatic bool s_image_saved;\n" +
                                       retry + functions + MAIN)
        cls.exe = str(stage / "retry")
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-function", "-Wno-deprecated-declarations", "-D_POSIX_C_SOURCE=200809L",
                        *sanitizer_flags(), '-DSLOTS="."', "-I", str(stage), "-I", str(ROOT / "main"),
                        "-I", str(ROOT / "components/muse"), "-I", str(cjson.parent), str(stage / "retry.c"),
                        str(ROOT / "main/avatar_identity.c"), str(ROOT / "main/avatar_cache.c"), str(cjson),
                        "-o", cls.exe], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_scenario(self, name):
        with tempfile.TemporaryDirectory() as slots:   # the slot files, relative to the cwd
            try:
                return subprocess.run([self.exe, name], check=True, capture_output=True, text=True, cwd=slots,
                                      env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1"}).stdout
            finally:   # a scenario that stopped part way may leave its permissions changed
                os.chmod(slots, 0o755)
                for f in os.listdir(slots):
                    os.chmod(os.path.join(slots, f), 0o644)

    def test_saved_on_a_later_refresh_of_the_same_revision(self):
        self.run_scenario("same_revision")

    def test_saved_on_a_304(self):
        self.run_scenario("not_modified")

    def test_saved_when_the_same_picture_comes_again(self):
        self.run_scenario("same_picture")

    def test_saved_after_slots_this_boot_could_not_read(self):
        self.run_scenario("earlier_slots")

    def test_a_damaged_newer_slot_is_the_one_written(self):
        self.run_scenario("spoiled_newer")

    def test_an_old_checkpoint_never_applies_to_the_new_slot(self):
        self.run_scenario("spoiled_newer_checkpoint")

    def test_after_a_boot_that_loaded_the_older_slot(self):
        self.run_scenario("boot_spoiled_newer")

    def test_a_slot_unreadable_just_then_never_outranks_the_save(self):
        self.run_scenario("unreadable_only_slot")

    def test_a_slot_unreadable_just_then_is_not_the_one_written(self):
        self.run_scenario("unreadable_intact_beside_junk")

    def test_not_saved_while_an_older_slot_could_outrank(self):
        self.run_scenario("other_slot_stays")

    def test_an_interrupted_retry_keeps_the_loadable_slot(self):
        self.run_scenario("spoiled_newer_interrupted")

    def test_a_new_picture_saves_at_once(self):
        self.run_scenario("new_picture")

    def test_a_new_picture_retries_from_15_min(self):
        self.run_scenario("new_picture_retry")

    def test_retries_back_off(self):
        out = self.run_scenario("bounded")
        attempts = [int(m) for m in re.findall(r"attempt (\d+) min", out)]
        # Backed off (a few a day, gaps never shrink), but never more than 4 h apart (docs/avatar-sources.md).
        gaps = [b - a for a, b in zip(attempts, attempts[1:])]
        self.assertGreater(len(gaps), 2)
        self.assertLess(len(attempts), 24)
        self.assertEqual(gaps, sorted(gaps))
        self.assertLessEqual(max(gaps), 4 * 60)


if __name__ == "__main__":
    unittest.main()
