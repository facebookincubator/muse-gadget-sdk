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

/* A port that leaves a gate's hook out is refused (mg_proto_init, mg_smp_check), so a second port can't ship an
 * open gadget by leaving one unset. test_mg_ble builds this with the BLE core's host port
 * (xplat/mg_ble_core/tests/host), with MG_SMP_TRUSTED_CFG off and on. */
#include <stdio.h>
#include <string.h>

#include "mg_proto.h"
#include "mg_smp.h"

static int fails;
#define CHECK(c)                                                       \
    do {                                                               \
        if (!(c)) {                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
            fails++;                                                   \
        }                                                              \
    } while (0)

static int notified;
static bool f_notify(void *c, mg_ch_t ch, const uint8_t *d, size_t n) { (void)c; (void)ch; (void)d; (void)n; notified++; return true; }
static bool f_key(void *c, uint8_t k[MG_TOKEN_PROOF_KEY_LEN]) { (void)c; memset(k, 7, MG_TOKEN_PROOF_KEY_LEN); return true; }
static bool f_set_up(void *c) { (void)c; return true; }
static void f_clear(void *c) { (void)c; }
static bool f_random(void *c, uint8_t *out, size_t n) { (void)c; memset(out, 3, n); return true; }
static uint32_t f_now(void *c) { (void)c; return 1000; }
static int64_t f_mono(void *c) { (void)c; return 1000; }

static mg_proto_t p;

/* Inits p, connects, and asks one setting: whether the instance answered anything. */
static bool answers(const mg_proto_config_t *cfg, const mg_proto_ops_t *ops, bool *inited)
{
    *inited = mg_proto_init(&p, cfg, ops, NULL);
    notified = 0;
    mg_proto_connect(&p);
    mg_proto_set_mtu(&p, 247);
    mg_proto_subscribe(&p, MG_CH_CONTROL, true);
    const uint8_t get_one[] = { 0x3f, 0x07 };   /* get_settings: one parameter */
    mg_proto_write(&p, MG_CH_CONTROL, get_one, sizeof(get_one));
    for (int i = 0; i < 4; i++) {
        mg_proto_tick(&p);
    }
    mg_proto_disconnect(&p);
    return notified > 0;
}

/* The SMP core's mandatory hooks, never called here. */
static int b_begin(void *c, uint32_t n, uint32_t *off) { (void)c; (void)n; *off = 0; return 0; }
static int b_write(void *c, uint32_t off, const uint8_t *b, uint32_t n) { (void)c; (void)off; (void)b; (void)n; return 0; }
static int b_finish(void *c) { (void)c; return 0; }
static int b_commit(void *c, bool perm) { (void)c; (void)perm; return 0; }
static void b_abort(void *c) { (void)c; }
static int s_send(void *c, const uint8_t *b, uint16_t n) { (void)c; (void)b; (void)n; return 0; }
static int s_rget(void *c, uint8_t k, void *b, uint16_t cap, uint16_t *len) { (void)c; (void)k; (void)b; (void)cap; *len = 0; return 0; }
static int s_rput(void *c, uint8_t k, const void *b, uint16_t len) { (void)c; (void)k; (void)b; (void)len; return 0; }
static void s_running(void *c, mg_smp_image_id_t *out) { (void)c; memset(out, 0, sizeof(*out)); }
static void s_reset(void *c) { (void)c; }
static void *s_mem_get(void *c, uint8_t kind, uint32_t size) { (void)c; (void)kind; (void)size; return NULL; }
static void s_mem_put(void *c, uint8_t kind, void *b) { (void)c; (void)kind; (void)b; }
static bool s_may_change(void *c, uint8_t op) { (void)c; (void)op; return false; }

int main(void)
{
    mg_proto_config_t cfg = { 0 };
    mg_proto_ops_t ops = { .notify = f_notify };
    bool inited;

    /* A zeroed config: refused, inert (no answer to a client), and every gate it exports says no, where a zeroed
     * config's own would be open (no proof hooks reads as not set up; output_proof off). */
    bool ans = answers(&cfg, &ops, &inited);
    CHECK(!inited);
    CHECK(!ans);
    CHECK(!mg_proto_owner_ok(&p));
    CHECK(!mg_proto_output_ok(&p));
    CHECK(!mg_proto_capture_visible(&p));
    mg_proto_press(&p, MG_PRESS_SRC_KEY);   /* a physical press: no window on a refused instance either */
    CHECK(!mg_proto_press_window(&p));
    CHECK(!strcmp(mg_proto_output_state(&p), "refused"));
    const char *gap = mg_proto_config_gap(&cfg, &ops);
    CHECK(gap && strstr(gap, "proof_key"));

    /* Every token proof hook set: taken. */
    mg_proto_ops_t full = ops;
    full.proof_key = f_key;
    full.set_up = f_set_up;
    full.proof_clear = f_clear;
    full.random = f_random;
    full.now_ms = f_now;
    ans = answers(&cfg, &full, &inited);
    CHECK(inited && ans);
    CHECK(!mg_proto_config_gap(&cfg, &full));

    /* Any one of them missing: refused, and owner-only commands closed, though the gadget would read as not set up
     * without them. */
    for (int i = 0; i < 4; i++) {
        mg_proto_ops_t o = full;
        if (i == 0) o.proof_key = NULL;
        if (i == 1) o.set_up = NULL;
        if (i == 2) o.proof_clear = NULL;
        if (i == 3) o.random = NULL;
        CHECK(!mg_proto_init(&p, &cfg, &o, NULL));
        CHECK(!mg_proto_owner_ok(&p));
    }

    /* press_gate on needs mono_ms (the 32-bit now_ms wraps); off, it doesn't. */
    mg_proto_config_t gated = cfg;
    gated.press_gate = true;
    CHECK(!mg_proto_init(&p, &gated, &full, NULL));
    gap = mg_proto_config_gap(&gated, &full);
    CHECK(gap && strstr(gap, "mono_ms"));
    mg_proto_ops_t clocked = full;
    clocked.mono_ms = f_mono;
    CHECK(mg_proto_init(&p, &gated, &clocked, NULL));

    /* The SMP core: may_change left out fails the env check, a trusted config's too. */
    static const mg_smp_config_t scfg = { .slot_size = 1024, .rx_slots = 1 };
    static const mg_smp_backend_t be = {
        .begin = b_begin, .write = b_write, .finish = b_finish, .commit = b_commit, .abort = b_abort,
    };
    mg_smp_platform_t pf = {
        .send = s_send, .record_get = s_rget, .record_put = s_rput, .running_id = s_running, .reset = s_reset,
        .mem_get = s_mem_get, .mem_put = s_mem_put,
    };
    mg_smp_env_t env = { &scfg, &pf, &be };
    CHECK(mg_smp_check(&env) == MG_SMP_EINVAL);
    pf.may_change = s_may_change;
    CHECK(mg_smp_check(&env) == MG_SMP_EOK);

    if (fails) {
        printf("%d failed\n", fails);
        return 1;
    }
    printf("PASS gates%s\n", MG_SMP_TRUSTED_CFG ? " (trusted SMP config)" : "");
    return 0;
}
