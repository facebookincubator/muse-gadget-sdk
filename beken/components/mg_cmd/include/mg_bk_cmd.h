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
 * Muse commands on a Muse Gadget (the AI Toy, BK7258): how a component offers Muse a command, the way
 * the ESP32 boards' link.register / link.invoke do (esp32/AGENTS.md "Adding a command"), over the BLE
 * device session through the Muse app (components/mg_cmd, docs/camera.md).
 *
 *   static void my_read(uint32_t call, const cJSON *params, void *arg)
 *   {
 *       mg_bk_cmd_ok_copy(call, "{\"temperature\":{\"value\":21.5,\"unit\":\"C\",\"age_s\":3}}");
 *   }
 *   static const mg_bk_cmd_t MY_CMD = {
 *       .name = "sensors.read",
 *       .description = "Read the toy's sensors: ... Returns ...",
 *       .params = "{\"optional\":{\"which\":{\"type\":\"string\",\"description\":\"...\"}}}",
 *       .fn = my_read,
 *   };
 *   mg_bk_cmd_register(&MY_CMD);   // at start, from any task; kept by pointer (static storage)
 *
 * The handler runs on the mg worker with the protocol's lock held: it must not block or wait. It answers
 * exactly once, now or later from any task: mg_bk_cmd_ok / mg_bk_cmd_ok_copy / mg_bk_cmd_error. Slow
 * work (the camera, a slow sensor) copies what it needs from params, starts its own task and answers
 * from there; the call number is all it keeps. An answer after the call's time (the invoke's timeout_ms,
 * else the command's, else 30 s, plus 5 s) is dropped; so is one whose session ended more than 10 s
 * before it. Validate params yourself (presence, type, range): nothing checks them against .params.
 *
 * Only ok, payload and the error's message reach the Muse. Keep descriptions short and plain: the whole
 * registration must stay under 16 KB (MGC_REGISTER_MAX), and Muse decides from the description alone when to
 * call it.
 */
#ifndef MG_BK_CMD_H
#define MG_BK_CMD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "mgc_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef mgc_cmd_t mg_bk_cmd_t;   /* name, description, params, timeout_ms, fn, arg */

/* 0, -1 the table is full (MGC_CMDS_MAX), -2 invalid (no name/description/fn, params not a JSON object) or a
 * duplicate name. A command added after the gadget registered is registered again at the next chance. */
int mg_bk_cmd_register(const mg_bk_cmd_t *cmd);

/* The answer. payload_json is a JSON value's text (an object, normally); ok takes ownership of a buffer
 * from mg_bk_cmd_alloc() (PSRAM: big payloads such as a picture), ok_copy copies. NULL is {}. */
void mg_bk_cmd_ok(uint32_t call, char *payload_json);
void mg_bk_cmd_ok_copy(uint32_t call, const char *payload_json);
void mg_bk_cmd_error(uint32_t call, const char *message);
void *mg_bk_cmd_alloc(size_t n);
void mg_bk_cmd_free(void *p);

/* A Muse call's output (mic, camera, the owner's files) may go now: the session runs over the gadget's own
 * Wi-Fi (its device token opened it), or the connected central passed this connection's token proof. Check it
 * when the call comes and again right before the output goes. Output sent to the central itself (the Nordic
 * UART) checks mg_bk_cmd_central_ok() instead. */
bool mg_bk_cmd_output_ok(void);
/* The connected central passed this connection's token proof (bench builds: any central). */
bool mg_bk_cmd_central_ok(void);
/* A console invoke (`cmd <name> [json]`): its answer stays on the device (printed as a summary). A wired console's
 * call runs on across an owner change; a Nordic UART line's ends with the owner it came under, as Muse's calls do. */
bool mg_bk_cmd_local(uint32_t call);

/* A request of the device's own to the VM over the device session (mgc_request: e.g. POST /fs/upload of a
 * picture), from any task; done runs on the mg worker with the lock held: copy and signal, never block. */
int mg_bk_cmd_request(const char *verb, const char *path, const char *const *hdrs, int nh, const uint8_t *body, size_t len,
		      uint32_t wait_ms, mgc_req_fn done, void *arg);
void mg_bk_cmd_request_cancel(int id);
/* mg_bk_cmd_request for a call's output (camera.capture's upload): -6, no request, once that call is gone or the
 * gadget's owner changed since it came (the owner checked now, under the lock), so work started for a former owner
 * never reaches the new owner's VM. */
int mg_bk_cmd_call_request(uint32_t call, const char *verb, const char *path, const char *const *hdrs, int nh,
			   const uint8_t *body, size_t len, uint32_t wait_ms, mgc_req_fn done, void *arg);
/* The call is still waiting and the gadget's owner is still the one it came under (checked now). */
bool mg_bk_cmd_call_current(uint32_t call);
/* What a call has left of its time (ms): its invoke's own timeout_ms (else the command's) from when it came; 0 once
 * Muse has stopped waiting or the call is gone (answered, or ended by an owner change: Muse's calls and a Nordic UART
 * line's; the owner checked now). Work queued for a call starts nothing new once it is 0. */
uint32_t mg_bk_cmd_left_ms(uint32_t call);
/* A device session is open now (requests go at once). */
bool mg_bk_cmd_session_open(void);
/* The gadget's own VM session is up over Wi-Fi. */
bool mg_bk_cmd_wifi_session(void);

/* Daemon requests streamed both ways (mgc_req_open, the ESP32 Home Link's noise_ctrl_req_*: mgc_core.h has the
 * rules), from any task. cb and hdr_cb run on the mg worker with the lock held: copy and signal, never block.
 * mg_bk_req_send waits up to wait_ms for room in the request's queue (false if none came, or it's gone). */
int64_t mg_bk_req_open(const char *verb, const char *path, const char *const *headers, bool end_body, mgc_sreq_cb cb,
		       mgc_sreq_hdr_cb hdr_cb, void *ctx);
bool mg_bk_req_send(int64_t id, const void *data, size_t len, bool end_body, int wait_ms);
void mg_bk_req_cancel(int64_t id);
size_t mg_bk_req_max_body(void);
bool mg_bk_gadget_route_ok(void);

#ifdef __cplusplus
}
#endif

#endif
