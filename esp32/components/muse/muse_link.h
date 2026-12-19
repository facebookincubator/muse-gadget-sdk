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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"   /* the ops table's layout depends on it: the same in every file */
#endif

#include "muse_press_order.h"
#include "muse_wifi.h"

typedef struct network_proxy_config network_proxy_config_t;

/*
 * Muse runs inside Home Link, which owns the radios, the setup credentials and
 * the Muse account. Link registers these operations at boot
 * (main/muse_glue.c); Muse's Wi-Fi status, scans, saved networks, BLE and Muse
 * VM lookups all go through them. Every call is safe from any task.
 */

typedef enum {
    MUSE_LINK_BOOT,
    MUSE_LINK_UNPAIRED,       /* advertising for the Muse app */
    MUSE_LINK_PAIRING,        /* the app is connected */
    MUSE_LINK_CONFIRM,        /* waiting for a button press to confirm pairing */
    MUSE_LINK_CONNECTING,     /* joining Wi-Fi / reaching the VM */
    MUSE_LINK_ONLINE,
    MUSE_LINK_OFFLINE,
    MUSE_LINK_ERROR,
} muse_link_state_t;

/* A reply frame of a request on Link's session: see noise_ctrl_req_cb in main/noise_control.h.
 * MUSE_LINK_REQ_TOO_LARGE in place of -1: a reply frame too big for this board's
 * buffers ended the session (NOISE_CTRL_REQ_TOO_LARGE). */
#define MUSE_LINK_REQ_TOO_LARGE (-2)
typedef void (*muse_link_req_cb)(void *ctx, int status, const uint8_t *data, size_t len, bool end);

/* Whether requests on Link's session go to the VM's Gadget API (paths under
 * /api/gadget/, muse_link_req_open_gadget_api()) for the routes that have one.
 * A gadget on its own network does. The device session over BLE
 * (CONFIG_MUSE_GADGET_BLE_SESSION) keeps the daemon's routes: the phone's
 * relay passes on requests to the daemon only. */
#if CONFIG_MUSE_GADGET_BLE_SESSION
#define MUSE_LINK_GADGET_API false
#else
#define MUSE_LINK_GADGET_API true
#endif

/* How a Muse session on the paired VM must authenticate. */
typedef enum {
    MUSE_DEVICE_AUTH_KEYLESS = 0,  /* no device key: the keyless handshake */
    MUSE_DEVICE_AUTH_KEYED,        /* the device-key handshake, never the keyless one */
    MUSE_DEVICE_AUTH_UNUSABLE,     /* keyed, but the stored key is unusable: connect nowhere */
} muse_device_auth_mode_t;

typedef struct {
    muse_device_auth_mode_t mode;
    bool attested;                 /* the bound VM must attest: check its attestation */
    uint8_t key[32];               /* KEYED only; never log it, wipe it when done */
    uint8_t key_id[16];
} muse_device_auth_t;

/* Longest host name the device's control session may use (its buffer is 256). */
#define MUSE_DEVICE_HOST_MAX 255

typedef struct {
    void (*wifi_status)(muse_wifi_status_t *out);
    void (*wifi_apply)(void);                     /* on/off or credentials changed */
    void (*wifi_get)(char *ssid, char *pass);     /* MUSE_SSID_MAX+1 / MUSE_PASS_MAX+1; pass may be NULL */
    void (*wifi_set)(const char *ssid, const char *pass);
    esp_err_t (*wifi_scan)(void);
    bool (*wifi_scanning)(void);
    int (*wifi_scan_results)(muse_wifi_ap_t *out, int max, uint32_t *gen);
    void (*ble_apply)(void);                      /* BLE phone setup setting changed */
    bool (*ble_started)(void);
    bool (*vm_linked)(void);                   /* paired to a Muse account */
    bool (*token_stored)(void);                   /* a device token is stored (set up), read fresh */
    /* Set up, read fresh and failing closed (Link setup's marker or device token, or either unreadable): what
     * Muse's phone setup gates its Wi-Fi and account writes on. */
    bool (*set_up_or_unreadable)(void);
    /* The app's setup-operation gate (Link setup, Reset pairing and the joins take it): waits up to wait_ms. */
    bool (*setup_gate_take)(int wait_ms);
    void (*setup_gate_give)(void);
    const char *(*sdk_token)(void);               /* the maker's SDK token, or NULL */
    bool (*sdk_token_set)(const char *token);     /* stores it and restarts; false if invalid */
    bool (*sdk_token_changed)(void);              /* paired with another token: pair again to use this one */
    /* What may show of it: its length and the first 4 bytes of its SHA-256 as
     * hex (main/token_fp.h); false without a token. */
    bool (*sdk_token_fp)(unsigned *len, char hex[9]);
    /* Fills the VM whose id is want_vm (empty: the device's preferred VM). *vm_token is heap.
     * host gets the server the device's control session dials, the only one that
     * may receive device credentials; false when it does not fit host_cap.
     * *auth says how to authenticate there; it is set even when this fails. */
    bool (*vm_credentials)(const char *want_vm, char *vm_id, size_t id_cap, char *vm_name, size_t name_cap,
                     char **vm_token, char *host, size_t host_cap, muse_device_auth_t *auth);
    /* A press whose control was seen up while Link's prompt arming confirm_seq
     * (confirm_seq() as read then) was the one armed. true: Link used it (a
     * pairing waits for a press, which confirms it if that arming is still the
     * current one). talk_key: the talk key's press, which never confirms a
     * re-setup outside setup mode (it dismisses the prompt); else a confirm key
     * or the prompt's on-screen Confirm. */
    bool (*talk_press)(uint32_t confirm_seq, bool talk_key);
    /* Link's prompt armings, counted (link_pairing_confirm_seq): any task, no lock. */
    uint32_t (*confirm_seq)(void);
    /* The setup session waiting now has been confirmed by a press (link_pairing_session_confirmed). */
    bool (*session_confirmed)(void);
    /* Not now: the back gesture (a swipe, Escape) ends the pairing prompt, a
     * first setup's or a re-setup's (the phone can start it again). A tap
     * elsewhere on the screen does nothing. confirm_seq: Link's arming the
     * showing it was seen under follows (as talk_press's), so it ends only
     * that prompt, never one a takeover armed since. true if it ended it. */
    bool (*confirm_dismiss)(uint32_t confirm_seq);
    void (*reset_setup)(void);                    /* forget Link setup and reboot */
    /* Requests to the VM on Link's own Noise session, for boards without PSRAM for their own. */
    bool (*req_ready)(void);                      /* the session is up */
    int64_t (*req_open)(const char *verb, const char *path, const char *const *headers, bool end_body,
                        muse_link_req_cb cb, void *ctx);
    /* The same on the VM's Gadget API (noise_ctrl_req_open_gadget_api); send and cancel are shared. */
    int64_t (*req_open_gadget_api)(const char *verb, const char *path, const char *const *headers, bool end_body,
                                   muse_link_req_cb cb, void *ctx);
    bool (*req_send)(int64_t id, const void *data, size_t len, bool end_body, int wait_ms);
    void (*req_cancel)(int64_t id);
#if CONFIG_MUSE_WASM_APPS
    size_t (*req_max_body)(void);                 /* the largest reply one frame can carry */
#endif
    void (*power_save)(bool on);                  /* screen off: the session polls less */
    void (*wifi_nap)(bool nap);                   /* screen off a while: leave Wi-Fi until false */
    void (*ble_quiet)(bool quiet);                /* a Wi-Fi video stream: no BLE advertising until false */
    int (*wifi_saved)(muse_wifi_saved_t *out, int max);   /* most recently joined first */
    int (*wifi_proxy_get)(const char *ssid, network_proxy_config_t *out);
    bool (*wifi_proxy_set)(const char *ssid, const network_proxy_config_t *proxy);
    void (*wifi_forget)(const char *ssid);        /* one saved network; empty forgets them all */
    /* Developer > Tests > Ask Muse for an image (main/session_image.h); NULL
     * where the gadget has no such test. From the LVGL task. */
    bool (*image_ask)(char *why, size_t why_cap); /* false with the reason */
    bool (*image_status)(char *out, size_t cap);  /* the test's line; true while a run is under way */
    /* The avatar face (main/mg_face.h): Settings > Watch face's face
     * picker and the avatar face's Size; NULL where the gadget has
     * none. From the LVGL task. */
    void (*face_label)(char *out, size_t cap);    /* the Muse's own name, "My Muse" until known */
    bool (*face_avatar_picked)(void);
    void (*face_pick)(bool avatar);               /* the avatar face, or Pixel Muse */
    bool (*face_size_small)(void);                /* the avatar face's Size: Small, or Large */
    void (*face_size_set)(bool small);
} muse_link_ops_t;

/* Pauses BLE advertising (setup's, or the companion's) while a Wi-Fi video
 * stream plays: the radio's scheduler gives an advertising BLE half of every
 * beacon period, and the stream's packets wait out that half. Connections
 * stay up. Calls nest; false releases one. */
void muse_link_ble_quiet(bool quiet);

void muse_link_register(const muse_link_ops_t *ops);

/* Link's status, mirrored from its LED state. */
void muse_link_set_state(muse_link_state_t state);
muse_link_state_t muse_link_state(void);
const char *muse_link_state_name(muse_link_state_t state);

bool muse_link_vm_linked(void);
/* A device token is stored: the gadget has been set up with the Muse app
 * (cached, refreshed at most every 2 s; else the home says "Not set up"). */
bool muse_link_token_stored(void);
/* Set up, for an ownership gate: read fresh, and a store that can't be read
 * counts as set up (no Link: set up). */
bool muse_link_set_up_or_unreadable(void);
/* The app's setup-operation gate, from a task that may wait (never the
 * NimBLE host): true once held, for up to wait_ms; with no Link, nothing to
 * take. Each take that returned true is given back. */
bool muse_link_setup_gate_take(int wait_ms);
void muse_link_setup_gate_give(void);
const char *muse_link_sdk_token(void);
bool muse_link_sdk_token_set(const char *token);
bool muse_link_sdk_token_changed(void);
/* Whether there's an SDK token, and what a screen may show of it: its length
 * and the start of its SHA-256 as 8 hex digits ("" if unknown). Never any of
 * its characters: screenshots end up in transcripts. */
#define MUSE_LINK_FP_HEX 9
bool muse_link_sdk_token_fp(unsigned *len, char hex[MUSE_LINK_FP_HEX]);
bool muse_link_vm_credentials(const char *want_vm, char *vm_id, size_t id_cap, char *vm_name, size_t name_cap,
                        char **vm_token, char *host, size_t host_cap, muse_device_auth_t *auth);
/* A talk-key press; true: Link used it. up_seq is the prompt's showing
 * (muse_link_prompt_seq) read before the press's key or touch was last seen up
 * (its last up sample before the press): one press confirms a first setup only
 * if that showing is the one armed now, so a press already down, debouncing or
 * reported late when the prompt armed confirms nothing. On a set-up gadget the
 * talk key never confirms a re-setup outside setup mode: its press dismisses
 * the prompt (no talk turn). With a prompt up, a press on a sleeping screen
 * (any of these) only wakes it. While Muse's state is off its prompt
 * (MUSE_LINK_CONFIRM) no press of any kind confirms a pairing Link still
 * waits on: nothing orders it after a showing. */
bool muse_link_confirm_press(uint32_t up_seq);
bool muse_link_talk_press(uint32_t up_seq);
/* muse_link_prompt_seq(), the pairing prompt's showings, counted: bumped as
 * each prompt arms, when it first shows on the screen (a UI that draws it:
 * muse_link_prompt_shown), else as the state becomes MUSE_LINK_CONFIRM, and
 * again whenever Link arms a new prompt under it (a takeover's) or another
 * prompt takes the screen (muse_link_showing_new). A press source reads it
 * before each sample of its key; a press counts only if its key was seen up
 * after the showing now armed (ordering, not time). Declared in
 * muse_press_order.h, for the key drivers. */
/* The prompt now up is armed (on show, and the keys read under its showing). */
bool muse_link_prompt_armed(void);
/* From muse_input.c: the keys have been read under showing seq (muse_input_prompt_armed); an arming of that showing or
 * an earlier one under way takes the keys' presses from now on. The touch's read under it does the same for the
 * touch's presses (muse_link_prompt_touch_read: muse_input_touch_sample, a showing with no touch panel), so a touch
 * panel that fails or sleeps never holds a key's press back, and a poll of the keys under way never holds a tap. */
void muse_link_prompt_read(uint32_t seq);
void muse_link_prompt_touch_read(uint32_t seq);
/* Once, before any prompt: a screen draws the prompt (muse_ui.c, the e-paper UI); each prompt
 * then arms at its first showing, which the UI reports once the frame that shows it is on the
 * panel. */
void muse_link_set_prompt_ui(void);
void muse_link_prompt_shown(void);
/* Another prompt (the update's card, muse_ui.c) is on show as of the showing this returns: it counts showings with
 * this prompt's, so a press seen up only before it is older, and this prompt, which it replaces on the screen, arms
 * again at its own next showing. */
uint32_t muse_link_showing_new(void);
/* Another prompt with no screen of its own comes on show beside this one (the e-paper UI's update prompt,
 * muse_local_press_set_showing): a new showing for it, the keys read under it before this returns; this prompt stays
 * armed (a key seen up after the new showing was seen up after its own too). */
uint32_t muse_link_showing_add(void);
/* The prompt is armed (or its arming's reads are under way) and still the one Link waits on (a takeover's new prompt
 * disarms it, to arm at its own showing): false asks the UI for a frame to show it. */
bool muse_link_prompt_current(void);
/* The prompt is up but not on show (the passkey replaced it on its card,
 * another view covers it, the screen went dark): disarmed, so no press
 * confirms it until it shows again, and a press that went down while it was
 * hidden never does (it arms again with a new showing). */
void muse_link_prompt_hidden(void);
/* A confirm key's press (Enter, a second key): confirms a first setup or a
 * re-setup, if up_seq (as for muse_link_confirm_press) is the showing armed
 * now. */
bool muse_link_confirm_key_press(uint32_t up_seq);
/* A touch's press, as muse_link_confirm_key_press (a tap on the prompt's Confirm, the e-paper UI's whole screen) or,
 * with talk_key, as muse_link_confirm_press (a touch talk press). up_seq is the showing read before the touch's last
 * read with no finger (muse_input_touch_press_seq): it counts once the touch has been read under the showing armed
 * now, never waiting for the keys' read. */
bool muse_link_touch_press(bool talk_key, uint32_t up_seq);
/* A back key's press (Escape on a keyboard) with the showing read before its key was last seen up (up_seq, as for
 * muse_link_confirm_key_press): true if a pairing prompt was up and takes it. It dismisses the prompt (*dismissed)
 * only if its key was seen up after the prompt now up was on show; one from before, or on a dark screen (woken),
 * does nothing else. */
bool muse_link_confirm_dismiss_key(uint32_t up_seq, bool *dismissed);
/* The back gesture (a swipe) on a touch board, as muse_link_confirm_dismiss_key with the showing read before its
 * touch was last read with no finger (muse_input_touch_press_seq): it dismisses only once the touch has been read under
 * the prompt now up and its finger went down after that. */
bool muse_link_confirm_dismiss_touch(uint32_t up_seq, bool *dismissed);
/* The bench's confirmation (>pair.confirm, the auto-confirm): a press, as
 * the talk key's. True if Link took it; *confirmed (may be NULL): it
 * confirmed the setup, not only took the press (the prompt not on show yet,
 * a dark screen it woke, a re-setup it dismissed). */
bool muse_link_bench_confirm(bool *confirmed);
void muse_link_reset_setup(void);
/* The first saved network, owned by Link. Return false when Link hasn't registered. */
bool muse_link_wifi_get(char *ssid, char *pass);
bool muse_link_wifi_set(const char *ssid, const char *pass);
bool muse_link_ble_started(void);
/* Requests on Link's session (noise_ctrl_req_* in main/noise_control.h); open returns 0 if down. */
bool muse_link_req_ready(void);
/* The avatar face's picker and Size (muse_link_ops_t's face_*): false where there's none. */
bool muse_link_face_available(void);
void muse_link_face_label(char *out, size_t cap);
bool muse_link_face_avatar_picked(void);
void muse_link_face_pick(bool avatar);
bool muse_link_face_size_small(void);
void muse_link_face_size_set(bool small);
/* The Ask Muse for an image test (muse_link_ops_t's image_ask, image_status). */
bool muse_link_image_test(void);
bool muse_link_image_ask(char *why, size_t why_cap);
bool muse_link_image_status(char *out, size_t cap);
int64_t muse_link_req_open(const char *verb, const char *path, const char *const *headers, bool end_body,
                           muse_link_req_cb cb, void *ctx);
/* muse_link_req_open() on the VM's Gadget API (MUSE_LINK_GADGET_API); 0 if down. */
int64_t muse_link_req_open_gadget_api(const char *verb, const char *path, const char *const *headers,
                                      bool end_body, muse_link_req_cb cb, void *ctx);
bool muse_link_req_send(int64_t id, const void *data, size_t len, bool end_body, int wait_ms);
void muse_link_req_cancel(int64_t id);
#if CONFIG_MUSE_WASM_APPS
/* The largest reply body one frame of Link's session can carry; bound a reply that
 * could be larger, e.g. with Range (noise_ctrl_req_max_body). */
size_t muse_link_req_max_body(void);
#endif
void muse_link_ble_apply(void);

/* Proxy state: 0 saved, 1 saving, -1 unknown network, -2 last save failed.
 * Set queues a write on Link's internal-stack keeper; get polls its result. */
int muse_link_wifi_proxy_get(const char *ssid, network_proxy_config_t *out);
bool muse_link_wifi_proxy_set(const char *ssid, const network_proxy_config_t *proxy);
