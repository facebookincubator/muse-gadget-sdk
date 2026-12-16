"""Sound for apps (API 1.4): snd_play and snd_stop
(components/muse_apps/muse_apps_snd.c), compiled on the host against fakes of
the runtime and of Muse's voice task (muse_voice_play_sound), with the real
device registry for the speaker device."""

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_apps_dev import API, APPS, APPS_FAKES, DEV, compile_and_run  # noqa: E402

VOICE_FAKE = r'''#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef void (*muse_voice_sound_done_t)(void *ctx, bool played, int left);
int muse_voice_play_sound(const int16_t *pcm, size_t frames, muse_voice_sound_done_t done, void *ctx);
void muse_voice_stop_sound(void);
void muse_voice_stop_tone(void);
'''

HARNESS = r'''
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "muse_apps_priv.h"
#include "muse_voice.h"

/* ---- The runtime: budget and events ---- */
static size_t used;
static int fail_alloc, posts, ev_type[8], ev_a[8], ev_b[8];
void *muse_apps_alloc(size_t bytes)
{
    if (fail_alloc) return NULL;
    size_t *b = malloc(bytes + sizeof(size_t));
    *b = bytes;
    used += bytes;
    return b + 1;
}
void muse_apps_free(void *p)
{
    if (!p) return;
    size_t *b = (size_t *)p - 1;
    used -= *b;
    free(b);
}
static int queue_full, wakes;
static int undeclared;   /* 11: the app's manifest names no speaker */
bool muse_apps_device_allowed(const char *name)
{
    return !undeclared && !strcmp(name, "speaker");
}
bool muse_apps_post(int type, int a, int b)
{
    if (queue_full) return false;
    ev_type[posts] = type; ev_a[posts] = a; ev_b[posts] = b; posts++;
    return true;
}
void muse_apps_wake(void) { wakes++; }
/* The app task's turn: each EV_SOUND waiting, in order. */
static void drain(void)
{
    int a, b;
    while (muse_apps_snd_take(&a, &b)) {
        ev_type[posts] = GADGET_EV_SOUND; ev_a[posts] = a; ev_b[posts] = b; posts++;
    }
}

/* ---- Muse's voice task: two slots, as muse_voice.c keeps them ---- */
typedef struct { const int16_t *pcm; size_t frames; muse_voice_sound_done_t done; void *ctx; } slot_t;
static slot_t slots[2];
static int n_slots, taken;   /* taken: Muse has the speaker */
static void finish(bool played)
{
    slot_t s = slots[0];
    slots[0] = slots[1];
    n_slots--;
    s.done(s.ctx, played, n_slots);
}
static int finish_then_take, finish_first;   /* the voice task finishes the one playing as the next comes (then Muse takes the speaker) */
int muse_voice_play_sound(const int16_t *pcm, size_t frames, muse_voice_sound_done_t done, void *ctx)
{
    if (finish_then_take) { finish_then_take = 0; finish(true); taken = 1; }
    if (finish_first) { finish_first = 0; finish(true); }
    if (taken || n_slots == 2) return 0;
    slots[n_slots++] = (slot_t){pcm, frames, done, ctx};
    return n_slots;
}
void muse_voice_stop_sound(void) { while (n_slots) finish(false); }
static int tone_stops;
void muse_voice_stop_tone(void) { ++tone_stops; }

static const capability_field_t hz[] = {{"hz", "Hz", 100, 8000}};
static const capability_action_t tone[] = {{"tone", "", hz, 1, false}};
static const capability_t speaker = {.name = "speaker", .desc = "test", .actions = tone, .n_actions = 1};

int main(int argc, char **argv)
{
    assert(argc == 2);
    int test = atoi(argv[1]);
    static int16_t pcm[32768 + 2];
    for (int i = 0; i < 32770; i++) pcm[i] = (int16_t)(i * 7);
    if (test != 0) assert(capabilities_registry_register(&speaker));
    if (test == 0) {   /* no speaker */
        assert(gadget_snd_play(NULL, pcm, 64) == GADGET_ERR_UNSUPPORTED);
        assert(used == 0 && n_slots == 0);
    } else if (test == 1) {   /* what it takes */
        assert(gadget_snd_play(NULL, pcm, 0) == GADGET_ERR_ARG);
        assert(gadget_snd_play(NULL, pcm, 63) == GADGET_ERR_ARG);   /* not whole samples */
        assert(gadget_snd_play(NULL, pcm, 65538) == GADGET_ERR_ARG);   /* past sound_bytes */
        assert(used == 0 && n_slots == 0);
        assert(gadget_snd_play(NULL, (const char *)pcm + 1, 65536) == 1);   /* any alignment, up to the limit */
        assert(slots[0].frames == 32768 && used == 65536);
        assert(memcmp(slots[0].pcm, (const char *)pcm + 1, 65536) == 0);
    } else if (test == 2) {   /* a copy, two queued at most */
        assert(gadget_snd_play(NULL, pcm, 640) == 1);
        pcm[0] = 1234;   /* the app refills its buffer */
        assert(slots[0].pcm[0] == 0 && slots[0].frames == 320);
        assert(gadget_snd_play(NULL, pcm, 320) == 2);
        assert(slots[1].pcm[0] == 1234);
        assert(gadget_snd_play(NULL, pcm, 320) == GADGET_ERR_LIMIT);   /* sounds_queued */
        assert(used == 960 && n_slots == 2 && posts == 0);
    } else if (test == 3) {   /* each played buffer goes, with EV_SOUND */
        assert(gadget_snd_play(NULL, pcm, 640) == 1 && gadget_snd_play(NULL, pcm, 320) == 2);
        finish(true);
        drain();
        assert(posts == 1 && ev_type[0] == GADGET_EV_SOUND && ev_a[0] == 1 && ev_b[0] == 1 && used == 320);
        assert(gadget_snd_play(NULL, pcm, 100) == 2);
        finish(true);
        finish(true);
        drain();
        assert(posts == 3 && ev_a[2] == 0 && ev_b[2] == 1 && used == 0);
        assert(gadget_snd_play(NULL, pcm, 100) == 1);
    } else if (test == 4) {   /* past the budget */
        fail_alloc = 1;
        assert(gadget_snd_play(NULL, pcm, 640) == GADGET_ERR_NO_MEMORY);
        assert(n_slots == 0);
    } else if (test == 5) {   /* Muse has the speaker */
        taken = 1;
        assert(gadget_snd_play(NULL, pcm, 640) == GADGET_ERR_BUSY);
        assert(used == 0 && posts == 0);
        taken = 0;
        assert(gadget_snd_play(NULL, pcm, 640) == 1);   /* nothing left counted */
    } else if (test == 6) {   /* snd_stop: everything cut, each with EV_SOUND */
        assert(gadget_snd_play(NULL, pcm, 640) == 1 && gadget_snd_play(NULL, pcm, 320) == 2);
        assert(gadget_snd_stop(NULL) == 0);
        drain();
        assert(n_slots == 0 && used == 0 && posts == 2);
        assert(ev_a[0] == 1 && ev_b[0] == 0 && ev_a[1] == 0 && ev_b[1] == 0);
        assert(gadget_snd_stop(NULL) == 0);
        drain();
        assert(posts == 2);
    } else if (test == 7) {   /* the app stops: everything cut and freed, no events */
        assert(gadget_snd_play(NULL, pcm, 640) == 1 && gadget_snd_play(NULL, pcm, 320) == 2);
        muse_apps_snd_stop();
        drain();
        assert(n_slots == 0 && used == 0 && posts == 0 && tone_stops == 1);
        assert(gadget_snd_play(NULL, pcm, 640) == 1);   /* the next app starts afresh */
        finish(true);
        drain();
        assert(posts == 1 && ev_a[0] == 0);
    } else if (test == 8) {   /* each EV_SOUND waits for the app task, its input queue full or not */
        queue_full = 1;
        assert(gadget_snd_play(NULL, pcm, 640) == 1 && gadget_snd_play(NULL, pcm, 320) == 2);
        finish(true);
        finish(false);
        assert(gadget_snd_play(NULL, pcm, 320) == GADGET_ERR_LIMIT);   /* each counts until it's told */
        int a, b;
        assert(muse_apps_snd_take(&a, &b) && a == 1 && b == 1);
        assert(muse_apps_snd_take(&a, &b) && a == 0 && b == 0);
        assert(!muse_apps_snd_take(&a, &b) && wakes == 2 && used == 0);
        assert(gadget_snd_play(NULL, pcm, 320) == 1);
    } else if (test == 9) {   /* a buffer refused as the one playing ends isn't counted in that one's event */
        assert(gadget_snd_play(NULL, pcm, 640) == 1);
        finish_then_take = 1;
        assert(gadget_snd_play(NULL, pcm, 320) == GADGET_ERR_BUSY);
        drain();
        assert(posts == 1 && ev_a[0] == 0 && ev_b[0] == 1);
    } else if (test == 10) {   /* one queued as the one playing ends is all that's queued */
        assert(gadget_snd_play(NULL, pcm, 640) == 1);
        finish_first = 1;
        assert(gadget_snd_play(NULL, pcm, 320) == 1);
    } else if (test == 11) {   /* an app whose manifest names no speaker (or that has none): refused, as dev_find is */
        undeclared = 1;
        assert(gadget_snd_play(NULL, pcm, 640) == GADGET_ERR_DENIED);
        assert(used == 0 && n_slots == 0);
    }
    return 0;
}
'''


class SoundCalls(unittest.TestCase):
    def test_snd_calls(self):
        with tempfile.TemporaryDirectory() as tmp:
            fakes = dict(APPS_FAKES, **{"muse_voice.h": VOICE_FAKE})
            for name, text in fakes.items():
                (Path(tmp) / "fakes" / name).parent.mkdir(parents=True, exist_ok=True)
                (Path(tmp) / "fakes" / name).write_text(text)
            compile_and_run(self, tmp, "snd_calls",
                            [APPS / "muse_apps_snd.c", DEV / "capabilities_registry.c", ("harness.c", HARNESS)],
                            [Path(tmp) / "fakes", APPS, DEV / "include"], 12)

    def test_limit_matches_api_json(self):
        limits = {k: v for k, v, _ in API["limits"]}
        source = (APPS / "muse_apps_snd.c").read_text()
        self.assertRegex(source, r"#define SOUND_MAX \(%d \* 1024\)" % (limits["sound_bytes"] // 1024))
        self.assertRegex(source, r"#define SOUNDS_QUEUED %d\b" % limits["sounds_queued"])


if __name__ == "__main__":
    unittest.main()
