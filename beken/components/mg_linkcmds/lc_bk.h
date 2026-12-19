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

/* The BK7258 side of the Home Link commands (components/mg_linkcmds, docs/linkcmds.md): shared helpers. */
#ifndef LC_BK_H
#define LC_BK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "mg_bk_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Answers a call from the core's result ({"ok":true,"payload":...} or {"ok":false,"error":{code,message}}): the
 * payload (PSRAM) or the error's message to Muse, a log line either way. Frees result. */
void lc_answer(uint32_t call, const char *name, cJSON *result, uint32_t ms);
/* An error result of the ESP32 Home Link's shape. */
cJSON *lc_error(const char *code, const char *message);
/* mg_bk_cmd_register with a log line on failure; counts what this component registered. */
int lc_register(const mg_bk_cmd_t *cmd);

/* A copy of params as JSON text (for another task), or NULL with *oom when there were params and no memory. */
char *lc_params_copy(const cJSON *params, bool *oom);

/* The component's command task: one job at a time, in order (ble.*, voice.configure). From the mg worker (never
 * waits): fn(name, params) runs there and its result answers call (call 0: no answer, a NULL result is fine).
 * A call still queued once its time is up (mg_bk_cmd_left_ms: the invoke's own timeout_ms, else the command's) isn't
 * run, nor is one of Muse's or a Nordic UART line's (a cmd call, or a console word's call-0 job) whose setup owner
 * changed since it came (a wired console's runs). A full queue answers busy. True when queued. */
typedef cJSON *(*lc_job_fn)(const char *name, const cJSON *params);
bool lc_job_submit(uint32_t call, const char *name, const cJSON *params, lc_job_fn fn);
/* On the command task: the ms the running job has left: 0 once its time is up or, for Muse's or a Nordic UART line's,
 * its owner changed; else UINT32_MAX for a console word's job, which nobody waits on. */
uint32_t lc_job_left_ms(void);

/* lc_ble_bk.c */
void lc_ble_bk_start(void);
/* On the command task: the connections Muse opened close (why: for the log). */
void lc_ble_bk_close(const char *why);
size_t lc_ble_bk_status(char *out, size_t cap);
bool lc_ble_console(const char *line);

/* lc_net_bk.c: device.discover, and the network's state */
void lc_net_bk_start(void);
bool lc_net_up(uint32_t *ip, uint32_t *netmask, uint32_t *gw);
size_t lc_net_bk_status(char *out, size_t cap);
bool lc_net_console(const char *line);

/* lc_eyes_bk.c: display.* */
void lc_eyes_bk_start(void);
size_t lc_eyes_bk_status(char *out, size_t cap);
const char *lc_eyes_bk_last(void);
bool lc_eyes_console(const char *line);

/* lc_fetch_bk.c: a picture's bytes. A URL over the gadget's Wi-Fi (http, https), or a file on Muse's VM over the
 * device session (GET /fs/raw in ranges). */
typedef struct lc_fetch lc_fetch_t;
/* The caller's stop (a dismissal): asked at every read and in every wait, at least every half second; true ends the
 * download at once, with a "cancelled" reason. */
typedef bool (*lc_fetch_stop_fn)(void *arg);
/* NULL with *code / *message set when it can't start. */
lc_fetch_t *lc_fetch_url(const char *url, uint32_t deadline_ms, lc_fetch_stop_fn stop, void *arg, const char **code,
			 const char **message);
/* A VM file for call (0: a console word): its ranges go only while the call waits and the gadget's owner is the one it
 * came under (mg_bk_cmd_call_request); else it ends "cancelled". */
lc_fetch_t *lc_fetch_vm(const char *path, uint32_t call, uint32_t deadline_ms, lc_fetch_stop_fn stop, void *arg,
			const char **code, const char **message);
/* lc_img_read_fn: up to len, all of them unless the body ends; < 0 failed (also past the deadline, or stopped: len 0
 * asks only that). */
int lc_fetch_read(void *f, uint8_t *buf, size_t len);
/* Why it failed (NULL if it didn't; never a server's words: it goes in the log), whether another try may do (the
 * connection's fault), the bytes it brought, and the end. */
const char *lc_fetch_error(lc_fetch_t *f, const char **code);
/* What the server's error page said ("" if nothing): printable ASCII for the call's answer, never for a log (a page
 * may echo what its URL carried). */
const char *lc_fetch_said(lc_fetch_t *f);
bool lc_fetch_retryable(lc_fetch_t *f);
size_t lc_fetch_bytes(lc_fetch_t *f);
void lc_fetch_close(lc_fetch_t *f);

#ifdef __cplusplus
}
#endif

#endif
