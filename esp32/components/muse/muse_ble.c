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

#include "muse_ble.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "secure_random.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "muse_ble_gate.h"
#include "muse_chat.h"
#include "muse_link.h"
#include "muse_mem.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_wifi.h"
#if CONFIG_MUSE_BOARD_WXM_WG1200
#include "wg1200_card_prompt.h"
#endif

static const char *TAG = "muse_ble";

#define CMD_MAX 600

void ble_store_config_init(void);

/* 4d757365-000X-4000-8000-6a6f6c6c7900, little-endian. */
#define MUSE_UUID(x) BLE_UUID128_INIT(0x00, 0x79, 0x6c, 0x6c, 0x6f, 0x6a, 0x00, 0x80, 0x00, 0x40, x, 0x00, 0x65, 0x73, 0x75, 0x4d)
static const ble_uuid128_t SVC_UUID = MUSE_UUID(0x01);
static const ble_uuid128_t CMD_UUID = MUSE_UUID(0x02);
static const ble_uuid128_t STATUS_UUID = MUSE_UUID(0x03);

static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_status_handle;
static volatile uint32_t s_passkey;
static volatile bool s_secure;
static volatile bool s_forget_pending;   /* muse_ble_forget_all() ran with the stack down */
static char s_name[32];   /* the whole "MuseGadget-XXXXXX", not a prefix of it */
static char s_last[64] = "ready";   /* "cmd: result"; the results are short enough to fit whole */

/* ---- commands ---- */

static const char *wifi_state_name(muse_wifi_state_t st)
{
    static const char *const names[] = { "off", "no_network", "connecting", "connected", "failed", "not_nearby" };
    return (unsigned)st < sizeof(names) / sizeof(names[0]) ? names[st] : "unknown";
}

/* Escapes only what can appear in SSIDs/hosts; fine for a status blob. */
static void json_str(char *out, size_t len, const char *s)
{
    size_t o = 0;
    for (; *s && o + 3 < len; s++) {
        if (*s == '"' || *s == '\\') {
            out[o++] = '\\';
        }
        out[o++] = (unsigned char)*s < 0x20 ? '?' : *s;
    }
    out[o] = '\0';
}

#if CONFIG_MUSE_BRIGHTNESS_FLOOR
/* Adds the device's own brightness floor to the n-byte status JSON in out, for the settings pages, when it fits: a
 * status that fits without it (a BLE read takes 512 bytes at most) never stops fitting. Returns the new length. */
static int status_add_floor(char *out, size_t len, int n, int floor)
{
    char tail[32];
    int t = snprintf(tail, sizeof(tail), ",\"brightness_min\":%d}", floor);
    if (n > 0 && (size_t)n < len && out[n - 1] == '}' && (size_t)(n - 1 + t) < len) {
        memcpy(out + n - 1, tail, (size_t)t + 1);
        n += t - 1;
    }
    return n;
}
#endif

static int build_status(char *out, size_t len)
{
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    muse_hatch_status_t h;
    muse_hatch_status(&h);
    muse_power_t p = muse_state_power();
    char host[MUSE_HOST_MAX + 1], vm[MUSE_VM_MAX + 1];
    muse_settings_hatch_host(host);
    muse_settings_hatch_vm(vm);

    char ssid_e[2 * MUSE_SSID_MAX + 1], host_e[2 * MUSE_HOST_MAX + 1], vm_e[2 * MUSE_VM_MAX + 1], last_e[128];
    json_str(ssid_e, sizeof(ssid_e), w.ssid);
    json_str(host_e, sizeof(host_e), host);
    json_str(vm_e, sizeof(vm_e), vm);
    json_str(last_e, sizeof(last_e), s_last);

    int n = snprintf(out, len,
                     "{\"name\":\"%s\",\"fw\":\"%s\",\"battery\":%d,"
                     "\"wifi\":{\"on\":%s,\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d},"
                     "\"hatch\":{\"host\":\"%s\",\"vm\":\"%s\",\"token\":%s,\"state\":\"%s\"},"
                     "\"link\":{\"paired\":%s,\"state\":\"%s\"},"
                     "\"volume\":%d,\"speaker\":%s,\"mic_gain\":%d,\"brightness\":%d,\"sleep\":%d,\"last\":\"%s\"}",
                     s_name, esp_app_get_description()->version, p.battery_pct,
                     muse_settings_wifi_on() ? "true" : "false", wifi_state_name(w.state), ssid_e, w.ip, w.rssi,
                     host_e, vm_e, muse_settings_hatch_token_len() ? "true" : "false", muse_hatch_state_name(h.state),
                     muse_link_hatch_linked() ? "true" : "false", muse_link_state_name(muse_link_state()),
                     muse_settings_volume(), muse_settings_speaker_on() ? "true" : "false",
                     muse_settings_mic_gain(), muse_settings_brightness(),
                     muse_settings_sleep_s(), last_e);
#if CONFIG_MUSE_BRIGHTNESS_FLOOR
    n = status_add_floor(out, len, n, muse_settings_brightness_min());
#endif
    return n;
}

static bool parse_int(const char *v, int lo, int hi, int *out)
{
    char *end;
    long n = strtol(v, &end, 10);
    if (!*v || *end || n < lo || n > hi) {
        return false;
    }
    *out = (int)n;
    return true;
}

/* The user's setup window: opened from Settings, RAM only. */
static volatile int64_t s_window_until_us;

void muse_ble_open_setup_window(void)
{
    s_window_until_us = esp_timer_get_time() + MUSE_BLE_SETUP_WINDOW_US;
    /* Phone setup turned off from another task (the Wi-Fi keeper) just before: its close may have come before this
     * open, so it closes again here. */
    if (!muse_settings_ble_on()) {
        s_window_until_us = 0;
        return;
    }
    ESP_LOGI(TAG, "phone setup: Wi-Fi and account writes open for 10 min");
}

bool muse_ble_setup_window_open(void)
{
    int64_t until = s_window_until_us;
    return until > 0 && esp_timer_get_time() < until;
}

void muse_ble_phone_setup(bool on)
{
    muse_settings_set_ble_on(on);   /* off closes the window (muse_ble_apply) */
    if (on) {
        muse_ble_open_setup_window();   /* the user's own action */
    }
}

/* Read fresh, failing closed: Link setup's marker or device token, or a Muse token set by hand (any of them
 * unreadable counts). */
static bool set_up(void)
{
    return muse_link_set_up_or_unreadable() || muse_settings_token_set_or_unreadable();
}

/* An account token taken over the air arrives in parts (hatch.token, then hatch.token+, then an empty hatch.token+
 * that says it's whole), on an unset gadget or in the setup window. The parts are kept in RAM (s_token_buf) and the
 * token is saved only at that empty part, so an interrupted send never leaves a cut-off token in place of a good
 * one. Any other command, the link dropping, another connection or origin, a busy or closed
 * setup gate, a part that doesn't fit or a write the link didn't take drops it, and a later hatch.token+ is refused
 * until a new hatch.token, so a broken sequence never leaves part of a token stored (which would read as set up and
 * lock the rest out). */
static bool s_token_parts;
static char *s_token_buf;   /* MUSE_TOKEN_MAX + 1 while a token is coming in parts */

/* Wi-Fi credentials arrive as two writes; they're applied on wifi.connect. A refused or busy write, or one dropped
 * or not taken by the link, forgets them, so wifi.connect never saves a network without the password sent for it. */
static char s_pending_ssid[MUSE_SSID_MAX + 1];
static char s_pending_pass[MUSE_PASS_MAX + 1];

static void forget_pending_wifi(void)
{
    mbedtls_platform_zeroize(s_pending_ssid, sizeof(s_pending_ssid));
    mbedtls_platform_zeroize(s_pending_pass, sizeof(s_pending_pass));
}

static void token_drop(void)
{
    if (s_token_buf) {
        mbedtls_platform_zeroize(s_token_buf, MUSE_TOKEN_MAX + 1);
        heap_caps_free(s_token_buf);
        s_token_buf = NULL;
    }
    s_token_parts = false;
}

/* The whole token, saved at once. */
static const char *token_save(void)
{
    const char *res = muse_settings_set_hatch_token(s_token_buf, false) == ESP_OK ? "ok: saved" : "error: token not saved";
    token_drop();
    return res;
}

/* What a connection that ends leaves behind: the pending Wi-Fi credentials and any unfinished token. */
static void forget_link_secrets(void)
{
    forget_pending_wifi();
    token_drop();
}

/* The line's result: the status characteristic's "last" and a notification. Never echoes a secret back. */
static void report(const char *cmd, const char *v, const char *res)
{
    bool secret = !strcmp(cmd, "wifi.pass") || !strncmp(cmd, "hatch.token", 11) ||
                  !strcmp(cmd, "sdk_token") || !strcmp(cmd, "wifi_proxy");
    snprintf(s_last, sizeof(s_last), "%s: %s", cmd, res);
    ESP_LOGI(TAG, "cmd %s%s%s -> %s", cmd, secret ? "" : "=", secret ? "" : v, res);
    muse_state_poke();

    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(s_last, strlen(s_last));
        if (om) {
            ble_gatts_notify_custom(s_conn, s_status_handle, om);
        }
    }
}

/* origin: where the line came from (muse_line_origin.h). Wi-Fi and account writes from a wireless origin (the GATT
 * write, which already needs the passkey bond) go through the setup gate; a wired console's line runs with no window
 * (the USB console is fully open: an automated run never waits on a person). */
static void run_command(char *cmd, muse_line_origin_t origin)
{
    char *v = strchr(cmd, '=');
    if (v) {
        *v++ = '\0';
    } else {
        v = "";
    }
    int n;
    const char *res = "ok";

    bool wireless = origin != MUSE_LINE_WIRED;   /* anything but the physical console port: fail closed */
    bool part = s_token_parts && s_token_buf && !strcmp(cmd, "hatch.token+");
    if (s_token_buf && !part) {
        token_drop();   /* another command came before the empty part: nothing is saved */
        report("hatch.token", "", "error: unfinished token not saved");   /* ble_setup.html knows it */
    }
    s_token_parts = false;   /* any other command ends a token's parts */
    bool was_set_up = set_up();
    if (wireless && !muse_ble_gate_allows(cmd, was_set_up, part, esp_timer_get_time(), s_window_until_us)) {
        /* Set up, so Wi-Fi and the account change over the air only from a window the user opens (Settings >
         * Bluetooth > Phone setup) or after Reset pairing; a token's later parts too, if it became set up since its
         * first. A hatch.token+ whose earlier parts are gone is always refused. The wired console skips it. */
        forget_link_secrets();
        res = was_set_up && !muse_ble_setup_window_open() ? "error: locked: use Phone setup or reset pairing"
                                                          : "error: token not saved: start from hatch.token";
    } else if (!strcmp(cmd, "wifi.ssid")) {
        forget_pending_wifi();
        strlcpy(s_pending_ssid, v, sizeof(s_pending_ssid));
    } else if (!strcmp(cmd, "wifi.pass")) {
        mbedtls_platform_zeroize(s_pending_pass, sizeof(s_pending_pass));
        strlcpy(s_pending_pass, v, sizeof(s_pending_pass));
    } else if (!strcmp(cmd, "wifi.connect")) {
        if (!s_pending_ssid[0]) {
            res = "error: send wifi.ssid first";
        } else {
            muse_settings_set_wifi_on(true);
            muse_settings_set_wifi(s_pending_ssid, s_pending_pass);
        }
        forget_pending_wifi();   /* applied or not: the next join sends them again */
    } else if (!strcmp(cmd, "wifi.forget")) {
        if (v[0]) {
            muse_wifi_forget(v);   /* just that one */
        } else {
            muse_settings_set_wifi("", "");   /* every saved network */
        }
    } else if (!strcmp(cmd, "hatch.host")) {
        if (!muse_settings_set_hatch_host(v)) {
            res = "error: server not allowed";
        }
    } else if (!strcmp(cmd, "hatch.vm")) {
        muse_settings_set_hatch_vm(v);
    } else if (part) {
        /* The next part of a token, kept in RAM; an empty one says it's whole. */
        size_t have = strlen(s_token_buf), add = strlen(v);
        if (!add) {
            res = token_save();
        } else if (have + add > MUSE_TOKEN_MAX) {
            token_drop();
            res = "error: token too long";
        } else {
            memcpy(s_token_buf + have, v, add + 1);
            s_token_parts = true;
            res = "ok: part kept";
        }
    } else if (!strcmp(cmd, "hatch.token") && wireless && v[0]) {
        /* A token over the air: nothing is stored until it's whole. */
        if (strlen(v) > MUSE_TOKEN_MAX) {
            res = "error: token too long";
        } else if (!(s_token_buf = heap_caps_calloc(1, MUSE_TOKEN_MAX + 1, MUSE_BIG_CAPS))) {
            res = "error: out of memory";
        } else {
            strcpy(s_token_buf, v);
            s_token_parts = true;   /* the next hatch.token+ is this token's */
            res = "ok: part kept";
        }
    } else if (!strcmp(cmd, "hatch.token") || !strcmp(cmd, "hatch.token+")) {
        esp_err_t err = muse_settings_set_hatch_token(v, cmd[11] == '+');
        if (err != ESP_OK) {
            res = err == ESP_ERR_INVALID_SIZE ? "error: token too long" : "error: token not saved";
        }
    } else if (!strcmp(cmd, "hatch.test")) {
        muse_hatch_test();
    } else if (!strcmp(cmd, "test.loopback")) {
        muse_voice_request_loopback();
    } else if (!strcmp(cmd, "volume") && parse_int(v, 0, 100, &n)) {
        muse_settings_set_volume_by(n, MUSE_VOL_BY_PHONE);   /* shown "Set by phone" */
    } else if (!strcmp(cmd, "speaker") && parse_int(v, 0, 1, &n)) {
        muse_settings_set_speaker_on_by(n, MUSE_VOL_BY_PHONE);
    } else if (!strcmp(cmd, "mic_gain") && parse_int(v, 0, MUSE_MIC_GAIN_MAX, &n)) {
        muse_settings_set_mic_gain(n);
    } else if (!strcmp(cmd, "brightness") && parse_int(v, muse_settings_brightness_min(), 100, &n)) {
        muse_settings_set_brightness(n);
    } else if (!strcmp(cmd, "sleep") && parse_int(v, 0, 3600, &n)) {
        muse_settings_set_sleep_s(n);
#if CONFIG_MUSE_BOARD_WXM_WG1200
    } else if (!wireless && wg1200_card_prompt_command(cmd, v, &res)) {
        /* card.prompt=, card.prompt+= and card.prompt?: the USB console only */
#endif
#if CONFIG_MUSE_MOTION_GESTURES
    } else if (!strcmp(cmd, "motion.lift") && parse_int(v, 0, 1, &n)) {
        muse_settings_set_lift_wake(n);
    } else if (!strcmp(cmd, "motion.quiet") && parse_int(v, 0, 1, &n)) {
        muse_settings_set_face_down_quiet(n);
#endif
    } else {
        res = "error: unknown command or bad value";
    }
    report(cmd, v, res);
}

/* Lines run one at a time, whichever task they come from (the phone's writes, the console, ESP-Iris). */
static SemaphoreHandle_t s_cmd_lock;
/* The phone connection the pending Wi-Fi credentials and a token's parts came on (its generation; 0: not a phone's
 * write). */
static unsigned s_secrets_from;

/* How long a wireless Wi-Fi or account write waits for the setup operation gate, which a Wi-Fi join (up to 20 s)
 * or the VM connect holds a while, before it answers busy. */
#define SETUP_GATE_WAIT_MS 30000

static bool link_current(unsigned from);

/* from: the generation of the phone connection the line came on, 0 for any other origin. lost: a write on that
 * connection before this one wasn't taken. A wireless Wi-Fi or account write holds the app's setup operation gate
 * while it runs, so none lands during or after Reset pairing's erase (which keeps the gate until the restart); the
 * link, its bond, the window and whether the gadget is set up are all read again once it's held. */
static void run_line(char *cmd, muse_line_origin_t origin, unsigned from, bool lost)
{
    size_t n = strcspn(cmd, "=");
    char c = cmd[n];
    cmd[n] = '\0';
    bool gated = origin != MUSE_LINE_WIRED && muse_ble_gate_is_provisioning(cmd);
    cmd[n] = c;
    bool held = gated && muse_link_setup_gate_take(SETUP_GATE_WAIT_MS);
    if (from && !link_current(from)) {
        ESP_LOGW(TAG, "write dropped: the link it came on has gone or lost its bond");
        /* The connection may still be up, pairing again over it: a token missing a part it accepted is never
         * saved, nor Wi-Fi details missing one. */
        if (s_cmd_lock) {
            xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
        }
        if (s_secrets_from == from) {
            forget_link_secrets();
        }
        if (s_cmd_lock) {
            xSemaphoreGive(s_cmd_lock);
        }
    } else {
        if (s_cmd_lock) {
            xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
        }
        if (s_secrets_from != from) {
            forget_link_secrets();   /* pending credentials and a token's parts never span connections or origins */
        }
        s_secrets_from = from;
        if (lost) {
            forget_link_secrets();   /* a token or Wi-Fi details missing a part are never saved */
        }
        if (gated && !held) {
            cmd[n] = '\0';
            forget_link_secrets();   /* a token or Wi-Fi details missing a part are never saved */
            report(cmd, "", "error: busy: another setup is running, try again");
        } else {
            run_command(cmd, origin);
        }
        if (s_cmd_lock) {
            xSemaphoreGive(s_cmd_lock);
        }
    }
    if (held) {
        muse_link_setup_gate_give();
    }
}

void muse_ble_command(char *cmd, muse_line_origin_t origin)
{
    run_line(cmd, origin, 0, false);
}

int muse_ble_status_json(char *out, size_t len)
{
    return build_status(out, len);
}

/* The bond's own record says how it was made: LE Secure Connections or legacy
 * pairing (the connection's security state doesn't). */
static bool bond_is_sc(const ble_addr_t *peer)
{
    struct ble_store_key_sec key;
    memset(&key, 0, sizeof(key));
    key.peer_addr = *peer;
    struct ble_store_value_sec v;
    bool sc = (ble_store_read_peer_sec(&key, &v) == 0 && v.sc) || (ble_store_read_our_sec(&key, &v) == 0 && v.sc);
    mbedtls_platform_zeroize(&v, sizeof(v));
    return sc;
}

static bool link_ok(uint16_t conn)
{
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(conn, &d) != 0) {
        return false;
    }
    return muse_ble_gate_link_ok(d.sec_state.encrypted, d.sec_state.authenticated, bond_is_sc(&d.peer_id_addr));
}

/* Each connection's generation, so a write queued on one never runs on a later one (0: none yet), and the last
 * one that ended: equal while no link is up. */
static atomic_uint s_conn_gen;
static atomic_uint s_ended_gen;

/* The connection a write came on is still the one up, with its bond. */
static bool link_current(unsigned from)
{
    uint16_t conn = s_conn;
    return from == atomic_load(&s_conn_gen) && conn != BLE_HS_CONN_HANDLE_NONE && link_ok(conn);
}

/* The phone's writes run in order on their own task, off the NimBLE host: a Wi-Fi or account write may wait there
 * for the setup operation gate. The task and its queue are made at a link's first write, with the host task's stack
 * (the lines ran there), and go once the link has ended and its writes have run. */
#ifndef CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE
#define CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE 4096
#endif
#define WRITES_MAX 16
typedef struct {
    char *cmd;   /* CMD_MAX + 1, heap: wiped and freed by the task; NULL: the link ended (a wake-up only) */
    unsigned from;
    bool lost;   /* a write before this one wasn't taken */
} write_t;
static QueueHandle_t s_writes;
static SemaphoreHandle_t s_writes_lock;   /* s_writes: made, sent to and deleted under it */
static bool s_write_lost;                 /* NimBLE host only: a write refused since the last one queued */

/* What a link that isn't the live one left behind (pending Wi-Fi credentials, an unfinished token) goes. Read from
 * the generations, not the queue, so a full queue can't lose it. */
static void forget_ended_link(void)
{
    if (s_cmd_lock) {
        xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
    }
    unsigned conn = atomic_load(&s_conn_gen);   /* before ended_gen: a link ending between the reads reads as ended */
    if (muse_ble_gate_secrets_stale(s_secrets_from, conn, atomic_load(&s_ended_gen))) {
        forget_link_secrets();
    }
    if (s_cmd_lock) {
        xSemaphoreGive(s_cmd_lock);
    }
}

static void write_task(void *arg)
{
    QueueHandle_t q = arg;
    for (;;) {
        write_t w;
        if (xQueueReceive(q, &w, portMAX_DELAY) == pdTRUE && w.cmd) {
            run_line(w.cmd, MUSE_LINE_WIRELESS, w.from, w.lost);   /* the BLE characteristic */
            mbedtls_platform_zeroize(w.cmd, CMD_MAX + 1);
            free(w.cmd);
        }
        forget_ended_link();
        xSemaphoreTake(s_writes_lock, portMAX_DELAY);
        if (!uxQueueMessagesWaiting(q) && atomic_load(&s_ended_gen) == atomic_load(&s_conn_gen)) {
            /* No link and nothing left to run: the next link's first write makes them again. */
            s_writes = NULL;
            xSemaphoreGive(s_writes_lock);
            vQueueDelete(q);
            forget_ended_link();   /* the link may have ended after the wipe above, its wake-up with nowhere to go */
            vTaskDelete(NULL);
        }
        xSemaphoreGive(s_writes_lock);
    }
}

/* On the NimBLE host: hands the line to the write task, which owns cmd once this returns true. */
static bool queue_write(uint16_t conn, char *cmd)
{
    if (conn != s_conn || !s_writes_lock) {
        return false;
    }
    bool ok = false;
    xSemaphoreTake(s_writes_lock, portMAX_DELAY);
    if (!s_writes) {
        s_writes = xQueueCreate(WRITES_MAX, sizeof(write_t));
        if (s_writes && xTaskCreate(write_task, "muse_ble_cmd", CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE, s_writes, 4,
                                    NULL) != pdPASS) {
            vQueueDelete(s_writes);
            s_writes = NULL;
        }
    }
    if (s_writes) {
        write_t w = { .cmd = cmd, .from = atomic_load(&s_conn_gen), .lost = s_write_lost };
        ok = xQueueSend(s_writes, &w, 0) == pdTRUE;
    }
    xSemaphoreGive(s_writes_lock);
    if (ok) {
        s_write_lost = false;
    }
    return ok;
}

/* On the NimBLE host: a write the link didn't take, so a token being sent in parts can't be saved without it. */
static int write_refused(int att_err)
{
    s_write_lost = true;
    return att_err;
}

static int on_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr;
    (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        char buf[512];
        int n = build_status(buf, sizeof(buf));
        n = n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1;
        return os_mbuf_append(ctxt->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        if (!link_ok(conn)) {
            ESP_LOGW(TAG, "write refused: the link isn't a Secure Connections bond made with the code");
            return write_refused(BLE_ATT_ERR_INSUFFICIENT_AUTHEN);
        }
        char *cmd = malloc(CMD_MAX + 1);
        if (!cmd) {
            return write_refused(BLE_ATT_ERR_INSUFFICIENT_RES);
        }
        uint16_t len = 0;
        int rc = ble_hs_mbuf_to_flat(ctxt->om, cmd, CMD_MAX, &len);
        if (rc != 0) {
            mbedtls_platform_zeroize(cmd, CMD_MAX + 1);
            free(cmd);
            return write_refused(BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
        }
        cmd[len] = '\0';
        while (len && (cmd[len - 1] == '\n' || cmd[len - 1] == '\r')) {
            cmd[--len] = '\0';
        }
        if (!queue_write(conn, cmd)) {
            mbedtls_platform_zeroize(cmd, CMD_MAX + 1);
            free(cmd);
            return write_refused(BLE_ATT_ERR_INSUFFICIENT_RES);
        }
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def SERVICES[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SVC_UUID.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &CMD_UUID.u,
                .access_cb = on_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
            },
            {
                .uuid = &STATUS_UUID.u,
                .access_cb = on_access,
                .val_handle = &s_status_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN |
                         BLE_GATT_CHR_F_NOTIFY,
            },
            { 0 },
        },
    },
    { 0 },
};

/* ---- Hooks for Link's BLE server ---- */

const struct ble_gatt_svc_def *muse_ble_services(void)
{
    return SERVICES;
}

void muse_ble_configure_host(void)
{
    if (!s_cmd_lock) {
        s_cmd_lock = xSemaphoreCreateMutex();
    }
    if (!s_writes_lock) {
        s_writes_lock = xSemaphoreCreateMutex();
    }
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
}

void muse_ble_set_name(const char *name)
{
    strlcpy(s_name, name, sizeof(s_name));
}

/*
 * Link's connection is shared with the Muse app, which doesn't pair, so this
 * never asks for security itself: a phone that touches the Muse service gets
 * "insufficient authentication" and pairs, and then the passkey shows up.
 */
int muse_ble_gap_event(struct ble_gap_event *ev)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            if (s_forget_pending) {
                /* A forget while the stack was starting may have missed the
                 * bonds it had already loaded: drop them before this link can
                 * encrypt with one. */
                s_forget_pending = false;
                ble_store_clear();
            }
            s_conn = ev->connect.conn_handle;
            s_secure = false;
            s_write_lost = false;
            atomic_fetch_add(&s_conn_gen, 1);   /* this connection's writes: from 1 */
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        s_passkey = 0;
        s_secure = false;
        /* The write task wipes what the link left (pending Wi-Fi credentials, an unfinished token) once it sees this
         * generation ended. The wake-up may not fit a full queue; the task then reads it after the writes it holds. */
        atomic_store(&s_ended_gen, atomic_load(&s_conn_gen));
        if (s_writes_lock) {
            xSemaphoreTake(s_writes_lock, portMAX_DELAY);
            if (s_writes) {
                write_t w = { .cmd = NULL };
                xQueueSend(s_writes, &w, 0);
            }
            xSemaphoreGive(s_writes_lock);
        }
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (ev->passkey.params.action == BLE_SM_IOACT_DISP) {
            /* The passkey authenticates the bond (LE Secure Connections passkey
             * entry): a security draw. Without a radio on it's refused and the
             * pairing with it (components/secure_random). */
            uint32_t r;
            if (!secure_random(&r, sizeof(r))) {
                ESP_LOGW(TAG, "pairing refused: no secure passkey");
                ble_gap_terminate(ev->passkey.conn_handle, BLE_ERR_AUTH_FAIL);
                break;
            }
            struct ble_sm_io io = { .action = BLE_SM_IOACT_DISP, .passkey = 100000 + r % 900000 };
            s_passkey = io.passkey;
            muse_state_poke();
            ESP_LOGI(TAG, "pairing: showing passkey");
            ble_sm_inject_io(ev->passkey.conn_handle, &io);
        }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE: {
        s_passkey = 0;
        struct ble_gap_conn_desc d;
        if (ev->enc_change.status == 0 && ble_gap_conn_find(ev->enc_change.conn_handle, &d) == 0) {
            s_secure = d.sec_state.encrypted && d.sec_state.authenticated;
        }
        ESP_LOGI(TAG, "encryption %s (%s)", ev->enc_change.status == 0 ? "on" : "failed",
                 s_secure ? "authenticated" : "not authenticated");
        break;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* The phone forgot us; drop the old bond and pair again. */
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) {
            ble_store_util_delete_peer(&d.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        break;
    }
    return 0;
}

void muse_ble_apply(void)
{
    if (!muse_settings_ble_on()) {
        s_window_until_us = 0;   /* Phone setup off, whatever turned it off (Settings, the keeper): the window closes */
        if (s_conn != BLE_HS_CONN_HANDLE_NONE && s_secure) {
            /* Drop a phone-setup session; the Muse app's unencrypted setup link stays. */
            ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    muse_link_ble_apply();
}

/* Link advertises while it is unpaired regardless of the setting. */
static bool link_advertising(void)
{
    muse_link_state_t st = muse_link_state();
    return !muse_link_hatch_linked() &&
           (st == MUSE_LINK_UNPAIRED || st == MUSE_LINK_PAIRING || st == MUSE_LINK_CONFIRM);
}

void muse_ble_status(muse_ble_status_t *out)
{
    out->passkey = s_passkey;
    out->secure = s_secure;
    strlcpy(out->name, s_name[0] ? s_name : "Muse", sizeof(out->name));
    if (!muse_link_ble_started() || !(muse_settings_ble_on() || link_advertising())) {
        out->state = s_conn != BLE_HS_CONN_HANDLE_NONE ? MUSE_BLE_CONNECTED : MUSE_BLE_OFF;
    } else if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        out->state = MUSE_BLE_CONNECTED;
    } else {
        out->state = MUSE_BLE_ADVERTISING;
    }
}

/* NimBLE's persisted store (CONFIG_BT_NIMBLE_NVS_PERSIST), which it loads
 * again whenever the stack starts. */
#define NIMBLE_BOND_NS "nimble_bond"

/* Everything NimBLE keeps in NVS: the bonds, and the address records
 * (rpa_rec_*: a phone's random address and its identity) ble_store_clear()
 * never matches (mg_gadget_ble's mg_hogp.c), so they'd outlive the bonds. */
static esp_err_t erase_bond_ns(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NIMBLE_BOND_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    return err;
}

/* The address records, through the store so they go from RAM too (a later
 * write would put RAM's back in NVS): read from NVS, since the store can't
 * list them (main/ble_server.c does the same for an owner change). */
static void forget_addr_records(void)
{
    ble_addr_t addrs[MYNEWT_VAL(BLE_STORE_MAX_BONDS) + 1];
    int n = 0;
    nvs_handle_t h;
    if (nvs_open(NIMBLE_BOND_NS, NVS_READONLY, &h) == ESP_OK) {
        for (int i = 0; i <= MYNEWT_VAL(BLE_STORE_MAX_BONDS) && n < (int)(sizeof(addrs) / sizeof(addrs[0])); i++) {
            char key[16];
            struct ble_store_value_rpa_rec v;
            size_t len = sizeof(v);
            snprintf(key, sizeof(key), "rpa_rec_%d", i);
            if (nvs_get_blob(h, key, &v, &len) == ESP_OK && len == sizeof(v)) addrs[n++] = v.peer_rpa_addr;
        }
        nvs_close(h);
    }
    for (int i = 0; i < n; i++) {
        union ble_store_key k;
        memset(&k, 0, sizeof(k));
        k.rpa_rec.peer_rpa_addr = addrs[i];
        (void)ble_store_delete(BLE_STORE_OBJ_TYPE_PEER_ADDR, &k);
    }
}

void muse_ble_forget_all(void)
{
    if (muse_link_ble_started()) {
        /* The store from RAM, its address records, then its namespace: NimBLE
         * drops a bond from RAM before its NVS delete. RAM is empty now, so the
         * two agree. */
        int rc = ble_store_clear();
        forget_addr_records();
        esp_err_t err = erase_bond_ns();
        if (rc == 0 && err == ESP_OK) {
            ESP_LOGI(TAG, "forgot all paired phones");
        } else {
            ESP_LOGE(TAG, "couldn't forget paired phones (rc=%d, %s)", rc, esp_err_to_name(err));
        }
        return;
    }
    /* Boards that start BLE on demand (the CrowPanel, the 1.75) may not have
     * the stack up yet, and the bonds would come back with it: clear them
     * where they're kept. That's everything ble_store_clear() deletes. A start
     * running now may already have loaded them, so the first connection
     * clears the store again (muse_ble_gap_event). */
    s_forget_pending = true;
    esp_err_t err = erase_bond_ns();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "forgot all paired phones (BLE off)");
    } else {
        ESP_LOGE(TAG, "couldn't forget paired phones: %s", esp_err_to_name(err));
    }
}
