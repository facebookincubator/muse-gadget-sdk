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

/*
 * The gadget's own VM session over the BLE device session (mgcommands.h, Device session): what a
 * Wi-Fi gadget runs over its Noise session (esp32/main/noise_control.cpp), here with the phone as the
 * network. When the client reports a session open the device opens POST /link-control on stream 1 and
 * registers its commands (link.register); Muse runs them with link.invoke and gets link.result back.
 * The session is kept only for an active task: a user action (2 min),
 * or traffic owed (a registration the VM hasn't acknowledged since the command list last changed, a
 * command still running, results to send).
 *
 * A second carrier, the gadget's own Noise session over Wi-Fi (mgc_carrier_t, components/mg_wifi), takes the
 * session whenever it has one up: the same envelopes go through it, the control stream on the VM's Gadget API there
 * (POST /api/gadget/control, as the ESP32's Home Link opens it), and the device session over BLE carries
 * credentials only meanwhile (as the ESP32's Wi-Fi gadgets' cfg.creds_session): nothing is asked of the phone, and
 * a session the phone opens is closed at once. When Wi-Fi's session goes, the BLE policy above takes over again.
 *
 * Plain C over cJSON; the board gives it the device session through mgc_ops_t. Not thread-safe: the
 * caller serializes every call (on the BK7258, mg_lock).
 */
#ifndef MGC_CORE_H
#define MGC_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MGC_CMDS_MAX 40
#define MGC_CALLS_MAX 8
#define MGC_RESULTS_MAX 16            /* results waiting to go, at most: an invoke past them is dropped unanswered */
#define MGC_RESULTS_RX 4              /* messages from the VM are taken only while fewer results than this wait */
#define MGC_ID_MAX 128                /* a link.invoke's id, at most (a longer one is refused: no result could name it) */
#define MGC_DEFAULT_TIMEOUT_MS 30000
#define MGC_RX_MAX (16 * 1024)        /* the device's max_message: one message from the VM */
#define MGC_CTRL_MAX (32 * 1024)      /* a control record from the VM, at most (larger ones are skipped) */
#define MGC_CHUNK_MAX 8192            /* data per BodyChunk (the ESP32's; the Android relay queues 16 parts a stream) */
#define MGC_REGISTER_MAX 16384        /* link.register, printed */
#define MGC_USER_TASK_MS 120000
#define MGC_WAKE_TASK_MS 20000
#define MGC_KEEPALIVE_MS 15000
#define MGC_IDLE_CLOSE_MS 20000
#define MGC_RESULT_WAIT_MS 10000      /* a result with no session open waits this long for one */
#define MGC_STABLE_MS 60000           /* a session open this long restarts the re-ask series at its end */
#define MGC_REGISTER_WAIT_MS 30000    /* link.register unanswered this long counts as refused */
#define MGC_HELLO_GRACE_MS 4000       /* after a hello the client opens on its own (Android): no ask before this */
#define MGC_SILENT_REASK_MS 5000      /* a client silent after an ask is asked again no sooner (it may be opening) */
#define MGC_REQS_MAX 2                /* requests of the device's own at once (POST /fs/upload ...) */
#define MGC_REQ_PATH_MAX 640          /* a path, NUL included: /fs/raw/ and 200 bytes, each percent-encoded */
#define MGC_REQ_RESP_MAX 8192         /* a request's response body kept, at most (the rest is dropped, flagged) */
#define MGC_REQ_TIMEOUT_MS 60000      /* a request with no whole response this long fails */
#define MGC_WIFI_HEARTBEAT_MS (24u * 3600u * 1000u)   /* link.heartbeat on a Wi-Fi session (noise_control.cpp) */
#define MGC_SREQS_MAX 4               /* streamed requests at once (REQ_MAX_STREAMS) */
#define MGC_SREQ_QUEUE_MAX 32768      /* a streamed request's body bytes queued, at most (a voice note's 8 KB parts) */
#define MGC_SREQ_HDRS_MAX 8           /* its headers (REQ_MAX_HEADERS) */
#define MGC_SREQ_HEAD_MAX 2048        /* its verb, path and headers, bytes at most (the head goes in one message) */
#define MGC_SREQ_WAIT_OPEN_MS 10000   /* one opened with no session waits this long for one (NOISE_CTRL_REQ_WAIT_OPEN_MS) */
#define MGC_SREQ_FRAME_OVERHEAD 2048  /* what a reply frame leaves for its body (REQ_FRAME_OVERHEAD) */

enum { MGC_TASK_USER = 0, MGC_TASK_WAKE, MGC_TASK_KINDS };

/* A command's handler: runs on the caller's task (the mg worker on the BK7258) under its lock, so it
 * must not block. It answers once with mgc_answer(call, ...), before returning or later from another
 * task (through the board's locking wrapper). params is NULL when the invoke carried none. */
typedef void (*mgc_fn)(uint32_t call, const cJSON *params, void *arg);

typedef struct {
	const char *name;          /* "camera.capture" */
	const char *description;   /* what Muse reads: what it does and what it returns */
	const char *params;        /* {"required":{...},"optional":{...}} (each {type, description}), or NULL */
	uint32_t timeout_ms;       /* 0: MGC_DEFAULT_TIMEOUT_MS */
	mgc_fn fn;
	void *arg;
} mgc_cmd_t;

typedef struct {
	void *ctx;
	uint32_t (*now_ms)(void *ctx);
	uint32_t (*session_id)(void *ctx);   /* the open device session (0: none) */
	uint32_t (*client_max)(void *ctx);   /* the largest message the client takes (0: no hello yet) */
	size_t (*room)(void *ctx);           /* bytes send() takes now */
	bool (*send)(void *ctx, uint32_t session, const uint8_t *msg, size_t len);
	uint32_t (*next_len)(void *ctx, uint32_t session);
	size_t (*take)(void *ctx, uint32_t session, uint8_t *out, size_t cap);
	void (*request)(void *ctx, bool open);   /* open_request */
	void (*marks)(void *ctx, uint32_t *hellos, uint32_t *saved);
	void (*log)(void *ctx, char level, const char *line);
	void *(*alloc)(size_t n);
	void (*release)(void *p);
	/* Nothing was part way in or out of the device session just before the client's latest state report (every
	 * report empties the device session's queues: mgble mg_session.c on_state). NULL: assume something was. */
	bool (*quiet)(void *ctx);
	/* The VM's link.unpaired / node.unpaired event on the running session: Muse unpaired the gadget, which clears
	 * its setup and every saved network as the ESP32 does. Called inside mgc_poll; may be NULL. */
	void (*unpaired)(void *ctx);
} mgc_ops_t;

typedef struct {
	const char *node_id;
	const char *display_name;
	const char *platform;
	const char *version;
	const char *device_family;   /* "gadget" */
	const char *model_id;        /* "muse-gadget-<board>" */
	const char *model_name;      /* metadata.model_name, or NULL */
	bool wakeup;                 /* is_wakeup_supported */
} mgc_identity_t;

/* The Wi-Fi carrier: its calls never block (the board queues both ways); session ids are its own (never 0). */
typedef struct {
	void *ctx;
	uint32_t (*session_id)(void *ctx);   /* the Wi-Fi session that's up (0: none) */
	uint32_t max_message;                /* the largest message it carries each way */
	size_t (*room)(void *ctx);           /* bytes send() takes now */
	bool (*send)(void *ctx, uint32_t session, const uint8_t *msg, size_t len);
	uint32_t (*next_len)(void *ctx, uint32_t session);
	size_t (*take)(void *ctx, uint32_t session, uint8_t *out, size_t cap);
	void (*end)(void *ctx, uint32_t session);   /* this side ends that session (the carrier reconnects) */
	/* The VM answered link.register on that session: registered (no error, and a res whose status is "registered")
	 * or not. The home-network tunnel opens only after that on the same session (the server authorizes the tunnel by
	 * it). May be NULL. */
	void (*registered)(void *ctx, uint32_t session, bool acked);
} mgc_carrier_t;

void mgc_init(const mgc_ops_t *ops);
/* Adds the Wi-Fi carrier (copied; NULL removes it). */
void mgc_set_wifi(const mgc_carrier_t *c);
/* The session running now goes over Wi-Fi. */
bool mgc_on_wifi(void);
/* Wi-Fi has a session up (the device session over BLE carries credentials only). */
bool mgc_wifi_up(void);
void mgc_set_identity(const mgc_identity_t *id);   /* kept by pointer, strings too */
/* Adds a command (kept by pointer: static storage). 0, -1 the table is full, -2 invalid or a duplicate.
 * A command added after a registration makes a new one owed. */
int mgc_register(const mgc_cmd_t *cmd);
int mgc_count(void);
const mgc_cmd_t *mgc_get(int i);

/* The client's session state reports (mg_session_state_t) and their epoch, every one. A report of open with the
 * epoch of the session already running is the same session (the Android relay answers an open_request that way):
 * it's kept as it is when nothing was in flight (ops.quiet), else closed and asked again so it starts clean. */
void mgc_state(uint8_t state, uint16_t epoch);
/* The BLE link came up or went. */
void mgc_link(bool up);
/* A task of the device's own: held for ms (never shortened; 0 ends it). */
void mgc_hold(int kind, uint32_t ms);
/* The gadget's owner changed (a re-setup or a Forget): the running session ends (over Wi-Fi through the carrier,
 * which connects again with the new owner's credentials) and the former owner's work with it: its results are
 * dropped, its running calls forgotten (their late answers dropped), its requests failed (-1, MGC_SREQ_FAILED).
 * Owner-bound local calls (mgc_invoke_local) go the same way, their done told so. Other local calls stay, but are no
 * longer current (mgc_call_current): their requests are refused. */
void mgc_owner_changed(void);
/* The worker's pass: follows the session, moves messages both ways, keeps the task policy. True when
 * there's more to do soon (the worker should come round in a few ms). */
bool mgc_poll(void);

/* A command's answer, once: ok with payload (a JSON value's text, owned: freed with ops.release; NULL is
 * {}), or not ok with error (a message for the Muse). An answer for a call no longer waiting is dropped. */
void mgc_answer(uint32_t call, bool ok, char *payload, const char *error);
/* The call's local flag: a console invoke (mgc_invoke_local), whose answer stays on the device. */
bool mgc_call_local(uint32_t call);
/* The call is still waiting and came under the current owner (no mgc_owner_changed since). */
bool mgc_call_current(uint32_t call);
/* What the call has left of its time (ms): the invoke's own timeout_ms, else the command's, else the default, from
 * when it came. 0 once that passed (Muse has stopped waiting) or the call is gone (answered, expired, or forgotten by
 * mgc_owner_changed). */
uint32_t mgc_call_left_ms(uint32_t call);

/* A console invoke: runs the command as link.invoke would, its answer to done (payload freed after). owner_bound: the
 * call ends with the owner it came under, as Muse's calls do (a line from a Bluetooth central); else it runs on across
 * an owner change (a wired console's). */
typedef void (*mgc_local_fn)(bool ok, const char *payload, const char *error, uint32_t ms, void *arg);
int mgc_invoke_local(const char *command, const char *params_json, bool owner_bound, mgc_local_fn done, void *arg);

/* A request of the device's own to the VM on its own stream (mgcommands.h: GET /fs/raw, POST /fs/upload ...):
 * verb, path (shorter than MGC_REQ_PATH_MAX) and headers (hdrs: name, value ...; nh pairs, copied), then the body
 * (len bytes, the caller's until done). It waits for an open session up to wait_ms (0: only one open now), then
 * goes: the Request frame, the body in MGC_CHUNK_MAX pieces, end_body. done(status, body, len) once: the HTTP
 * status, or < 0: -1 the session ended, the VM reset the stream or answered with no HTTP status (one outside 100 to
 * 999), -2 no session in time, -3 too many requests, -4 no answer in MGC_REQ_TIMEOUT_MS. The response body is kept up
 * to MGC_REQ_RESP_MAX. Returns the request's id (> 0) or < 0 (then no done). */
typedef void (*mgc_req_fn)(int status, const uint8_t *body, size_t len, void *arg);
int mgc_request(const char *verb, const char *path, const char *const *hdrs, int nh, const uint8_t *body, size_t len,
		uint32_t wait_ms, mgc_req_fn done, void *arg);
/* mgc_request on behalf of a call (its output, such as camera.capture's upload): refused with -6 (no done) unless
 * mgc_call_current(call), so work a former owner's call started never reaches the new owner's VM. */
int mgc_call_request(uint32_t call, const char *verb, const char *path, const char *const *hdrs, int nh,
		     const uint8_t *body, size_t len, uint32_t wait_ms, mgc_req_fn done, void *arg);
/* Forgets a request: no done, its stream left to the session's end. */
void mgc_request_cancel(int id);

/*
 * Daemon requests, streamed both ways (the ESP32 Home Link's noise_ctrl_req_*, noise_control.h): for chat, voice
 * notes, image reads with Range and the like.
 *   mgc_req_open   verb, path, headers (name, value ... NULL; at most MGC_SREQ_HDRS_MAX pairs, copied) and whether
 *                  the Open ends the body. A path that starts /api/gadget/ goes on SERVICE_GADGET (the VM's gadget
 *                  API), any other on SERVICE_DAEMON. Returns the request's id (> 0), or 0 (bad arguments, a head
 *                  over MGC_SREQ_HEAD_MAX, too many at once). With no session it waits for one (asked of the phone over BLE) at most
 *                  MGC_SREQ_WAIT_OPEN_MS. cb always ends the request once with end, or a status below 0.
 *   cb             ctx, status, data, len, end: the response head (its HTTP status and first body bytes), then body
 *                  chunks (status 0), the last with end; or a failure: MGC_SREQ_FAILED (the session ended, the
 *                  VM reset the stream or answered with no HTTP status: one outside 100 to 999),
 *                  MGC_SREQ_NO_SESSION (none came in time), MGC_SREQ_RESET (the gadget route isn't served on this
 *                  link: a Reset, a 403 is a status as any other). On the caller's worker, under its lock: it must
 *                  not block.
 *   hdr_cb         each header of the response head (name, value; not NUL-terminated), just before cb gets the
 *                  head (NULL: not wanted). No header is logged.
 *   mgc_req_send   body bytes (copied; at most MGC_SREQ_QUEUE_MAX queued): false when they don't fit now (try again
 *                  once some went) or the request is gone.
 *   mgc_req_cancel no cb after it; a started request's stream gets a Reset (cancelled).
 *   mgc_req_max_body  a reply frame larger than this link's messages ends the session: bound a reply (Range) to
 *                  this many body bytes.
 *   mgc_gadget_route_ok  the gadget route is served here: a session over Wi-Fi (never the phone's BLE relay)
 *                  where no gadget-route request was Reset or refused (403) this boot.
 */
#define MGC_SREQ_FAILED (-1)
#define MGC_SREQ_NO_SESSION (-3)
#define MGC_SREQ_RESET (-4)
typedef void (*mgc_sreq_cb)(void *ctx, int status, const uint8_t *data, size_t len, bool end);
typedef void (*mgc_sreq_hdr_cb)(void *ctx, const char *name, size_t name_len, const char *value, size_t value_len);
int64_t mgc_req_open(const char *verb, const char *path, const char *const *headers, bool end_body, mgc_sreq_cb cb,
		     mgc_sreq_hdr_cb hdr_cb, void *ctx);
bool mgc_req_send(int64_t id, const void *data, size_t len, bool end_body);
void mgc_req_cancel(int64_t id);
size_t mgc_req_max_body(void);
bool mgc_gadget_route_ok(void);
/* The streamed requests' line for vm?. */
size_t mgc_sreq_status(char *out, size_t cap);

/* A console's params: a JSON object as it is, or words name=value (numbers, true/false/null as JSON, the rest as
 * strings; "{a:1,b:x}" with its quotes eaten by a shell reads the same). 0, or -1 when they can't be read. */
int mgc_params_words(const char *in, char *out, size_t cap);

/* Bench: ask for a session now (as a user action), close it, send one link.heartbeat. */
void mgc_bench_open(void);
void mgc_bench_close(void);
void mgc_bench_ping(void);
size_t mgc_status(char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
