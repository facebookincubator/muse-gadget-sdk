/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* A gadget whose only account is a Muse token set by hand (Settings, the console or
 * phone setup; tests/test_mg_hand_token_owner.py): set up, so a central that hasn't
 * passed the token proof can't power it off, erase its offline queue or store a
 * setting; once the token is cleared it's open again, as a gadget never set up is.
 * The real mg_proto runs over the real settings and glue (mg_hand_token_glue.c);
 * mg_ble_setup_changed and mg_ble_set_up_refresh read set up the way mg_ble.c's do.
 * A stored token resets the proof (a new owner's); a cleared one only refreshes set up,
 * so a proven connection keeps its proof. */
#include <stdio.h>
#include <string.h>

#include "mg_proto.h"
#include "mg_queue.h"
#include "mgcommands.h"

bool glue_set_up(void);
bool glue_settings_start(void);
void glue_token_observer(void);
bool glue_token_set(const char *token);
bool glue_token_part(const char *part);
bool glue_forget_owner(void);
void glue_token_unreadable(bool on);
void glue_token_stored(const char *token);

static int failures;
#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            failures++;                                                           \
        }                                                                         \
    } while (0)

/* ---- the BLE side ---- */
static uint8_t last[32];
static size_t last_n;
static int nnotes, power_offs, settings_saves;
static bool f_notify(void *ctx, mg_ch_t ch, const uint8_t *d, size_t n)
{
    (void)ctx;
    if (ch == MG_CH_CONTROL && n <= sizeof(last)) {
        memcpy(last, d, n);
        last_n = n;
        nnotes++;
    }
    return true;
}
static void f_disconnect(void *ctx) { (void)ctx; }
static void f_capture(void *ctx, bool start, const mg_audio_format_t *fmt) { (void)ctx; (void)start; (void)fmt; }
static void f_mic_gain(void *ctx, uint8_t g) { (void)ctx; (void)g; }
static void f_settings(void *ctx) { (void)ctx; settings_saves++; }
static uint32_t f_now(void *ctx) { (void)ctx; return 1000; }
static void f_power_off(void *ctx) { (void)ctx; power_offs++; }
/* Link's proof key: none until the last case (Link never set the gadget up). */
static bool have_key;
static uint8_t proof_k[MG_TOKEN_PROOF_KEY_LEN];
bool harness_proof_key(uint8_t k[MG_TOKEN_PROOF_KEY_LEN])
{
    memcpy(k, proof_k, MG_TOKEN_PROOF_KEY_LEN);
    return have_key;
}
static bool f_proof_key(void *ctx, uint8_t k[MG_TOKEN_PROOF_KEY_LEN]) { (void)ctx; return harness_proof_key(k); }
static void f_proof_clear(void *ctx) { (void)ctx; }
static bool f_random(void *ctx, uint8_t *out, size_t n) { (void)ctx; memset(out, 0x5a, n); return true; }

/* mg_ble.c's cached view and its two refreshes, which the glue's token observer calls: a stored token
 * (mg_ble_setup_changed, the proof reset) or a cleared one (mg_ble_set_up_refresh, set up only). */
static mg_proto_t s_proto;
static bool s_set_up;
static int setup_changes, set_up_refreshes;
void mg_ble_setup_changed(void)
{
    uint8_t k[MG_TOKEN_PROOF_KEY_LEN];
    s_set_up = f_proof_key(NULL, k) || glue_set_up();
    mg_proto_proof_reset(&s_proto);
    setup_changes++;
}
void mg_ble_set_up_refresh(void)
{
    uint8_t k[MG_TOKEN_PROOF_KEY_LEN];
    s_set_up = f_proof_key(NULL, k) || glue_set_up();
    set_up_refreshes++;
}
static bool op_set_up(void *ctx) { (void)ctx; return s_set_up; }

/* ---- RAM flash for the offline queue ---- */
#define FLASH_SIZE (64 * 1024)
#define SECTOR 4096
static uint8_t flash[FLASH_SIZE];
static bool fl_read(void *ctx, uint32_t off, void *buf, size_t n)
{
    (void)ctx;
    if (off + n > FLASH_SIZE) return false;
    memcpy(buf, flash + off, n);
    return true;
}
static bool fl_write(void *ctx, uint32_t off, const void *buf, size_t n)
{
    (void)ctx;
    if (off + n > FLASH_SIZE) return false;
    const uint8_t *b = buf;
    for (size_t i = 0; i < n; i++) flash[off + i] &= b[i];
    return true;
}
static bool fl_erase(void *ctx, uint32_t off, size_t n)
{
    (void)ctx;
    if (off % SECTOR || n % SECTOR || off + n > FLASH_SIZE) return false;
    memset(flash + off, 0xFF, n);
    return true;
}
static const mg_store_t store = {
    .ctx = NULL, .size = FLASH_SIZE, .sector = SECTOR, .read = fl_read, .write = fl_write, .erase = fl_erase,
};
static mg_queue_t q;

static uint32_t seq;
static void control(const char *h)
{
    uint8_t b[32];
    size_t n = 0;
    while (h[0] && h[1]) {
        unsigned v;
        sscanf(h, "%2x", &v);
        b[n++] = (uint8_t)v;
        h += 2;
        while (*h == ' ') h++;
    }
    nnotes = 0;
    mg_proto_write_at(&s_proto, MG_CH_CONTROL, b, n, ++seq);
}
static bool answered(const char *cmd)   /* proof_required (mg_command_error 0x19, status 6) to cmd */
{
    uint8_t want[5] = { 0x19, 0, 0x01, 0x06, 0x00 };
    unsigned v;
    sscanf(cmd, "%2x", &v);
    want[1] = (uint8_t)v;
    return nnotes == 1 && last_n == sizeof(want) && !memcmp(last, want, sizeof(want));
}

/* A new central, not bonded and without the token proof. */
static bool linked;
static void central(void)
{
    if (linked) mg_proto_disconnect(&s_proto);
    linked = true;
    mg_proto_connect(&s_proto);
    mg_proto_set_mtu(&s_proto, MG_MIN_ATT_MTU);
    mg_proto_subscribe(&s_proto, MG_CH_CONTROL, true);
    mg_proto_subscribe(&s_proto, MG_CH_DATA, true);
    CHECK(!mg_proto_proof_matched(&s_proto));
}

/* The token proof (mgcommands.h, token_proof): challenge, the device's answer, the client's confirm. */
static void prove(void)
{
    uint8_t cn[MG_TOKEN_PROOF_NONCE_LEN], dn[MG_TOKEN_PROOF_NONCE_LEN], b[2 + MG_TOKEN_PROOF_MAC_LEN];
    memset(cn, 0x21, sizeof(cn));
    memset(dn, 0x5a, sizeof(dn));   /* f_random */
    mg_proto_set_mtu(&s_proto, 100);   /* the answer goes whole */
    b[0] = mg_command_token_proof;
    b[1] = mg_token_proof_challenge;
    memcpy(b + 2, cn, sizeof(cn));
    mg_proto_write_at(&s_proto, MG_CH_CONTROL, b, 2 + sizeof(cn), ++seq);
    b[1] = mg_token_proof_confirm;
    CHECK(mg_token_proof_mac(proof_k, false, cn, dn, b + 2));
    mg_proto_write_at(&s_proto, MG_CH_CONTROL, b, sizeof(b), ++seq);
    CHECK(mg_proto_proof_matched(&s_proto));
}

static void queue_clip(void)
{
    static uint8_t clip[300];
    if (q.count == 0) CHECK(mg_queue_append(&q, mg_data_type_audio_sbc, 1, clip, sizeof(clip)) && q.count == 1);
}

/* Power off (1e 0a), the queue's erase (4c 03) and a stored setting (41 08, the offline queue's switch): refused with
 * proof_required and nothing done, or all three done. */
static void owner_commands(bool refused, const char *when)
{
    const mg_settings_t *s = mg_proto_settings(&s_proto);
    central();
    queue_clip();
    int offs = power_offs, saves = settings_saves;
    bool queue_on = s->queue_enabled;
    control("4c 03");
    CHECK(refused ? answered("4c") && q.count == 1 : q.count == 0);
    control(queue_on ? "41 08 00" : "41 08 01");
    CHECK(refused ? answered("41") && s->queue_enabled == queue_on && settings_saves == saves
                  : s->queue_enabled != queue_on && settings_saves == saves + 1);
    control("1e 0a");
    CHECK(refused ? answered("1e") && power_offs == offs : power_offs == offs + 1);
    if (!failures) printf("%s: %s\n", when, refused ? "refused" : "allowed");
}

int main(void)
{
    memset(flash, 0xFF, sizeof(flash));
    CHECK(mg_queue_mount(&q, &store));
    mg_proto_config_t cfg = { .queue = &q };
    mg_proto_ops_t ops = {
        .notify = f_notify, .disconnect = f_disconnect, .capture = f_capture, .mic_gain = f_mic_gain,
        .settings_changed = f_settings, .now_ms = f_now, .power_off = f_power_off, .random = f_random,
        .proof_key = f_proof_key, .set_up = op_set_up, .proof_clear = f_proof_clear,
    };
    mg_proto_init(&s_proto, &cfg, &ops, NULL);

    /* SAFE never loads the settings: a hand-set token already in the store is set up, and so is one it can't read. */
    glue_token_stored("tok-safe");
    CHECK(glue_set_up());
    glue_token_stored("");
    CHECK(!glue_set_up());
    glue_token_unreadable(true);
    CHECK(glue_set_up());
    glue_token_unreadable(false);

    /* mg_glue_start: the settings, then mg_ble_init's first read, then the token observer. */
    CHECK(glue_settings_start());
    mg_ble_setup_changed();
    glue_token_observer();
    CHECK(!s_set_up);
    owner_commands(false, "never set up");

    /* A token set by hand (Settings, the console, phone setup's whole token): set up at once. */
    int changes = setup_changes;
    CHECK(glue_token_set("tok-hand") && setup_changes == changes + 1 && s_set_up);
    owner_commands(true, "hand-set token");
    /* Replaced, and sent in parts: still set up. */
    CHECK(glue_token_set("tok") && glue_token_part("-2") && s_set_up && setup_changes == changes + 3);
    owner_commands(true, "hand-set token replaced");
    /* Cleared from Settings or the console (an empty token): open again, set up read again with no proof reset. */
    int refreshes = set_up_refreshes;
    changes = setup_changes;
    CHECK(glue_token_set("") && !s_set_up && set_up_refreshes == refreshes + 1 && setup_changes == changes);
    owner_commands(false, "hand-set token cleared");
    /* Set again, then a reset, an unpair or a first Link setup forgets it (owner_data's erase, then
     * muse_settings_forget_owner). */
    CHECK(glue_token_set("tok-3") && s_set_up);
    owner_commands(true, "hand-set token again");
    CHECK(glue_forget_owner() && !s_set_up);
    owner_commands(false, "hand-set token forgotten by a reset");
    /* A token the store can't read counts as one (fail closed). */
    glue_token_unreadable(true);
    mg_ble_setup_changed();
    CHECK(s_set_up);
    owner_commands(true, "hand-set token unreadable");
    glue_token_unreadable(false);

    /* A client proven with Link's key, then a sealed clear: the key goes (the board's clear) and the reset forgets
     * the hand-set token (owner_data's erase, then muse_settings_forget_owner). Set up reads unset, and the connection keeps its proof
     * (and the nonces its sealed answer uses): mg_proto_proof_reset, the only way here to the session's reset,
     * isn't called. */
    memset(proof_k, 0x33, sizeof(proof_k));
    have_key = true;
    mg_ble_setup_changed();   /* Link stored the key */
    CHECK(glue_token_set("tok-4") && s_set_up);
    central();
    prove();
    have_key = false;
    refreshes = set_up_refreshes;
    changes = setup_changes;
    CHECK(glue_forget_owner());
    CHECK(set_up_refreshes == refreshes + 1 && setup_changes == changes && !s_set_up && !glue_set_up());
    CHECK(mg_proto_proof_matched(&s_proto));
    uint8_t cn[MG_TOKEN_PROOF_NONCE_LEN], dn[MG_TOKEN_PROOF_NONCE_LEN];
    CHECK(mg_proto_proof_take_nonces(&s_proto, cn, dn) && cn[0] == 0x21 && dn[0] == 0x5a);
    if (!failures) printf("proven client, hand-set token forgotten by a reset: proof kept, set up unset\n");
    mg_proto_disconnect(&s_proto);
    if (failures) {
        fprintf(stderr, "%d failed\n", failures);
        return 1;
    }
    printf("PASS hand-set token: owner commands need the proof while it's there\n");
    return 0;
}
