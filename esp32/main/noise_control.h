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

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cJSON cJSON;

typedef uint64_t noise_ctrl_session_generation_t;

static inline noise_ctrl_session_generation_t
noise_ctrl_next_session_generation(noise_ctrl_session_generation_t current) {
    current++;
    return current == 0 ? 1 : current;
}

static inline bool noise_ctrl_session_is_current(
    noise_ctrl_session_generation_t result_generation,
    noise_ctrl_session_generation_t current_generation) {
    return result_generation != 0 && result_generation == current_generation;
}

// 24 hours, in microseconds.
static const uint64_t NOISE_CTRL_HEARTBEAT_INTERVAL_US = 86400000000ULL;

// Traffic does not affect the heartbeat deadline; a new session starts unsent.
static inline bool noise_ctrl_heartbeat_due(
    bool registered, bool sent, uint64_t now_us, uint64_t last_sent_us) {
    return registered &&
           (!sent || now_us - last_sent_us >= NOISE_CTRL_HEARTBEAT_INTERVAL_US);
}

typedef void (*noise_ctrl_status_cb)(const char *status);

// Called on the session task when the edge couldn't reach the VM the session
// was connecting to (NOISE_UPGRADE_VM_UNREACHABLE; noise_ctrl_copy_vm_id()
// names it). Don't block: the session backs off and reconnects either way.
typedef void (*noise_ctrl_vm_unreachable_cb)(void);
void noise_ctrl_set_vm_unreachable_cb(noise_ctrl_vm_unreachable_cb cb);

typedef cJSON *(*noise_ctrl_command_cb)(const char *command, cJSON *params,
                                       const char *request_id,
                                       noise_ctrl_session_generation_t session_generation);

void noise_ctrl_init(const char *node_id, const char *display_name,
                     noise_ctrl_status_cb on_status);

void noise_ctrl_set_command_cb(noise_ctrl_command_cb cb);

// Called from the session task with the agent's name (GET /api/gadget/me) once per
// Noise session, shortly after the device registers.
typedef void (*noise_ctrl_agent_name_cb)(const char *name);

void noise_ctrl_set_agent_name_cb(noise_ctrl_agent_name_cb cb);

// Override the Noise host. NULL or empty restores the compiled default.
void noise_ctrl_set_host(const char *host);

// The node id link.register sends from the next registration on (both the
// Wi-Fi session and the one over BLE): a setup that gives the device a new id,
// such as one set up by earlier firmware, changes it without a restart.
void noise_ctrl_set_node_id(const char *node_id);

// Off (the default), the session checks for traffic every tick. On, once it
// has been quiet POWER_SAVE_QUIET_MS, every POWER_SAVE_POLL_MS instead, so the
// CPU can sleep between (Muse with its screen off); traffic goes back to every
// tick at once.
void noise_ctrl_set_power_save(bool on);

// Copies the host the control session dials (the provisioned noise_host, or
// the default). False when it does not fit `cap`.
bool noise_ctrl_get_host(char *out, size_t cap);

// Whether this build can bind to a VM that must attest: it has an attestation
// verifier (noise_device_key_attestation.h) and its control session can
// receive the largest msg2 (evidence included). Boards without PSRAM cannot.
bool noise_ctrl_attestation_supported(void);

bool noise_ctrl_connect(const char *vm_id, const char *auth_token,
                        const char *network_ssid);

void noise_ctrl_disconnect(void);

// A setup that stops BLE starts its VM session once BLE is down (app.c, shutdown_ble_task): the BLE stack and the
// session's TLS, WebSocket and Noise buffers don't fit in internal RAM together. After noise_ctrl_hold_start(),
// noise_ctrl_connect() only records the session (no task, stack or TLS yet); noise_ctrl_release_start() starts it,
// and a held start nobody lets go starts by itself NOISE_CTRL_START_HOLD_MAX_MS after its connect.
#define NOISE_CTRL_START_HOLD_MAX_MS 3000
void noise_ctrl_hold_start(void);
void noise_ctrl_release_start(void);

// noise_ctrl_disconnect(), and the session's VM and token are forgotten too:
// noise_ctrl_reconnect() then has nothing to start.
void noise_ctrl_forget(void);

// Starts the last session again, after noise_ctrl_disconnect(): the same VM
// and token, with network_ssid as in noise_ctrl_connect(). False if there was
// none, or it was forgotten, or it couldn't start.
bool noise_ctrl_reconnect(const char *network_ssid);

bool noise_ctrl_is_connected(void);
// The session open now and taking requests (a BLE one once its link.register is acknowledged), as a number that
// changes with every session (Wi-Fi or BLE); 0 when none is. A session closed and replaced between two calls reads
// as another one.
uint32_t noise_ctrl_session_live(void);
// Copy the VM bound to this session; never returns its token. May be unknown
// before the first connection after boot.
bool noise_ctrl_copy_vm_id(char *out, size_t capacity);

// From noise_ctrl_connect() until noise_ctrl_disconnect(), connected or not:
// the session reconnects by itself meanwhile.
bool noise_ctrl_is_running(void);

void noise_ctrl_send_command_result(
    noise_ctrl_session_generation_t session_generation,
    const char *request_id, cJSON *result);

// Builds the device.health payload object; the caller owns it. Also embedded in
// bug.report so a filed bug carries the connectivity history. The bug.report
// copy holds the full history but leaves out the SSID, like the rest of the
// report's explicit fields; device.health holds only the recent events.
cJSON *noise_ctrl_device_health_json(bool for_bug_report);

// ---- The device session over BLE (CONFIG_MUSE_GADGET_BLE_SESSION) ----
//
// A BLE-only gadget's VM session, carried by the phone over mg_command_session
// (protocols/mgcommands.h, Device session): the same link.register, commands,
// results and daemon requests as the session above, sent as
// ServiceRequestEnvelopes through mg_ble. Starts its task; the command and
// agent callbacks above apply. Instead of noise_ctrl_init() on such a build.
bool noise_ctrl_ble_start(const char *node_id, const char *display_name);
// The status callback on a build that starts with noise_ctrl_ble_start()
// (noise_ctrl_init() takes it otherwise): a server unpair (ws_unpaired)
// reaches the app over the phone's relay too. Set it before the start.
void noise_ctrl_set_status_cb(noise_ctrl_status_cb on_status);
// From mg_ble (mg_ble_platform_t's session_state and session_message): the
// client reported the VM session (mg_session_state_t), or a message from the
// VM waits. Don't block.
void noise_ctrl_ble_state(uint8_t state, uint16_t epoch);
void noise_ctrl_ble_message(void);
// session.ping (the console's >session.ping, the Nordic UART's !IN
// session.ping): one link.heartbeat on the open, registered device session,
// answered on mg.session ("sent", "no session", "not registered yet").
// Doesn't block: the session task sends it.
void noise_ctrl_ble_ping(void);
// Ask the client for a session now (open_request [1]) if none is open: a
// press that needs Muse (the picture test). Doesn't block. The device also
// asks by itself, with a backoff, after the client reports no_network or
// closed while none was open, while a task is active (below).
void noise_ctrl_ble_request_open(void);
// The pairing changed hands (a setup's commit, a reset, a Forget): requests
// and invoke results from before it are dropped, never carried into a session
// under the new pairing. Doesn't block.
void noise_ctrl_ble_pairing_changed(void);
// Whether the session carries the VM's Gadget API (noise_ctrl_req_open_gadget_api()
// and the rest on ServiceType::Gadget): always over Wi-Fi; over BLE, until the
// phone (or the VM) refuses the Gadget API's control stream on this connection
// (protocols/mgcommands.h, Device session, Control stream). A phone whose relay
// carries only the daemon's service refuses every Gadget API request the same
// way, so on such a connection a request the daemon also serves goes on its
// daemon route (noise_ctrl_req_open()). Any task.
bool noise_ctrl_gadget_api_relayed(void);

// ---- The active task ----
//
// A session carried through a phone relay (the device session above) opens
// and stays up only for an active task: a user action (about 2 min after
// it), traffic owed (requests queued or open, results to send, link.register
// unanswered), or a wait for something not yet received (at most 15 min).
// While one is active the gadget asks for a session (at once, then the
// reopen series, the next ask set when one goes even if the client
// stays silent) and keeps an open one awake with an empty /link-control frame
// every NOISE_CTRL_KEEPALIVE_MS; with none it sends nothing, lets the session
// close and doesn't ask again. An open session left with no task is closed
// by the gadget NOISE_CTRL_IDLE_CLOSE_MS after the last task (open_request
// [0], once). Owed traffic counts by itself; these hold the rest. A Wi-Fi gadget's own session (direct to the VM) is always open, as
// before: there they do nothing. Any task; never block.
typedef enum {
    NOISE_TASK_USER = 0,    // a user action (noise_ctrl_user_action)
    NOISE_TASK_WAIT_FACE,   // the avatar face: a look owed (mg_face.c)
    NOISE_TASK_WAIT_IMAGE,  // the picture test: Muse asked for a picture (session_image.c)
    NOISE_TASK_KINDS,
} noise_task_t;
#define NOISE_CTRL_USER_TASK_MS (2 * 60 * 1000)
#define NOISE_CTRL_WAIT_MAX_MS (15 * 60 * 1000)
#define NOISE_CTRL_KEEPALIVE_MS 15000   // <= 20 s: under iOS's ~30 s suspension
// An open session with no task left: the gadget closes it itself (open_request
// [0], the close both apps drain gracefully) this long after the last task
// ended, so back-to-back actions reuse it; a task meanwhile keeps it (a
// silent open session holds Android's VM socket
// and its 30 s pings, and keeps the VM awake).
#define NOISE_CTRL_IDLE_CLOSE_MS 20000
// Held for ms from now (at most NOISE_CTRL_WAIT_MAX_MS; never shortens a
// hold); 0 ends it.
void noise_ctrl_task_hold(noise_task_t kind, uint32_t ms);
// A user's talk press, key or tap on the gadget (not the screen lit alone):
// NOISE_TASK_USER for NOISE_CTRL_USER_TASK_MS.
void noise_ctrl_user_action(void);


// ---- Extra daemon requests on this session (CONFIG_HOMEHUB_DAEMON_REQUESTS) ----
//
// Any task can open an HTTP request to the VM daemon on its own stream of this
// session: Muse's voice notes and chat, or an app's own calls (the chat
// history, files on the user's VM). A refused or reset request never
// affects the control session. Up to 3 run at once; queued body bytes are
// capped (4 KB without PSRAM, 16 KB with it), and one send of more than 8 KB
// (4 KB on Muse boards without PSRAM and the CYD, 2 KB on the Cardputer ADV
// and v1.1 and AI Passport) can't be framed and ends that request. Each response frame
// has to fit the session's inbound buffer (12 KB, 17 KB on Muse boards without
// PSRAM and the CYD): a larger one ends the whole session, which reconnects,
// and the request with NOISE_CTRL_REQ_TOO_LARGE. Ask for responses that stay
// under it.
//
// The callback runs on the session task and must return quickly. status is the
// HTTP status on the response head (with any inline body), 0 on a later body
// chunk, and -1 once the stream is gone (reset, or the session ended); the
// stream is done after end or -1. NOISE_CTRL_REQ_TOO_LARGE in place of -1:
// the session ended because a frame was larger than this board's buffers.
#define NOISE_CTRL_REQ_TOO_LARGE (-2)
// The BLE-only gadgets' device session (mgcommands.h): a
// request made while the session isn't open (or its link.register not yet
// acknowledged) waits for it, in order, at most NOISE_CTRL_REQ_WAIT_OPEN_MS,
// and asks the client for it at once; it ends with this status if none came
// (an iOS app's sessions end at each Bluetooth wake, so a gap of a fraction of
// a second is normal). At most three wait at once.
#define NOISE_CTRL_REQ_NO_SESSION (-3)
#define NOISE_CTRL_REQ_WAIT_OPEN_MS 10000
typedef void (*noise_ctrl_req_cb)(void *ctx, int status, const uint8_t *data,
                                  size_t len, bool end);

// headers: name, value pairs ending with NULL (may be NULL). Returns the stream
// id, or 0 if the session is down (over Wi-Fi; over BLE it waits, above) or
// busy. Otherwise the callback always ends
// the request with end or -1, even if it could not be sent.
int64_t noise_ctrl_req_open(const char *verb, const char *path,
                            const char *const *headers, bool end_body,
                            noise_ctrl_req_cb cb, void *ctx);
// The same, and hdr_cb gets each header of the response head (name and value,
// not NUL-terminated, valid only during the call) on the session task, just
// before cb gets the head's status. For a reply's ETag, Content-Range and the
// like; no header is logged.
typedef void (*noise_ctrl_req_hdr_cb)(void *ctx, const char *name, size_t name_len,
                                      const char *value, size_t value_len);
int64_t noise_ctrl_req_open_hdr(const char *verb, const char *path,
                                const char *const *headers, bool end_body,
                                noise_ctrl_req_cb cb, noise_ctrl_req_hdr_cb hdr_cb,
                                void *ctx);
// noise_ctrl_req_open() on the VM's Gadget API (ServiceType::Gadget) instead of
// the daemon, for paths under /api/gadget/. Send, cancel and the bounds below
// are shared.
int64_t noise_ctrl_req_open_gadget_api(const char *verb, const char *path,
                                       const char *const *headers, bool end_body,
                                       noise_ctrl_req_cb cb, void *ctx);
// noise_ctrl_req_open_hdr() on the Gadget API: its response headers too.
int64_t noise_ctrl_req_open_gadget_api_hdr(const char *verb, const char *path,
                                           const char *const *headers, bool end_body,
                                           noise_ctrl_req_cb cb, noise_ctrl_req_hdr_cb hdr_cb,
                                           void *ctx);
// noise_ctrl_req_open_hdr() (gadget_api: on the Gadget API) bound to session (noise_ctrl_session_live()'s number):
// refused (0) unless that session is the one open and taking requests now (on BLE: its link.register
// acknowledged), it never waits for one or asks for one, it ends with that session (never re-sent after its
// unasked end; one still queued then fails: with NOISE_CTRL_REQ_NO_SESSION (-3) at a BLE session's close, -1 over
// Wi-Fi), and it's no task: it neither asks for a session nor keeps
// one from its idle close. A background fetch that must not keep a session or bring one back (the avatar's look).
int64_t noise_ctrl_req_open_bound_hdr(uint32_t session, bool gadget_api, const char *verb, const char *path,
                                      const char *const *headers, bool end_body,
                                      noise_ctrl_req_cb cb, noise_ctrl_req_hdr_cb hdr_cb, void *ctx);
// Queues body bytes (copied). Waits up to wait_ms for room; false if none.
bool noise_ctrl_req_send(int64_t id, const void *data, size_t len,
                         bool end_body, int wait_ms);
// Cancels the request. Until the session task gets to the cancel, the callback
// may still run, even with -1 if the session ends, so ctx must stay valid.
void noise_ctrl_req_cancel(int64_t id);
// The daemon may send a reply body in one frame, and a frame larger than this
// board's buffers ends the session (NOISE_CTRL_REQ_TOO_LARGE). A request whose
// reply could be larger should bound it to this many bytes, e.g. with Range.
size_t noise_ctrl_req_max_body(void);

#ifdef __cplusplus
}
#endif
