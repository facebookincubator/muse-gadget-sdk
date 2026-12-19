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

#ifndef MG_LINK_SETUP_H_
#define MG_LINK_SETUP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mgls_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The device side of Muse Link setup v5 for BLE Muse Gadgets, per the Muse
 * Gadget setup contract v2: the setup service's RX/TX characteristics with
 * 0xFE chunk framing, community pairing v5 (P-256 ECDH, HKDF-SHA256,
 * AES-256-GCM records, policy confirm_press), get_device_info with
 * wifi "none" and mgcommands 1, the physical-press confirmation,
 * pairing_confirmed with sdk_token, and token-only provision_v2 committed
 * through the platform before auth_ok. A set-up gadget accepts a new
 * pairing_client_hello (re-provisioning, contract 7). With MGLS_ENABLE_WIFI
 * a board that joins Wi-Fi itself also takes a network (the Wi-Fi step:
 * mgls_config_t.wifi).
 *
 *   get_device_info -> device_info
 *   pairing_client_hello -> pairing_ready                (60 s for:)
 *   encrypted pairing_client_finished -> confirm_required (the prompt: until a press)
 *   press -> pairing_confirmed [+ sdk_token]             (120 s for:)
 *   provision_v2 -> commit(tokens, K, setup marker, Wi-Fi skipped) -> auth_ok
 *   with MGLS_ENABLE_WIFI, provision_v2 naming a network -> wifi_connecting, wifi_join() (120 s for its reports:)
 *     CONNECTED -> wifi_connected; READY -> commit(.., the network) -> auth_ok
 *     failed -> wifi_failed [+ reason] (another try within 120 s); AUTH_FAILED -> auth_failed, the session ends
 *
 * C99, no allocation, no threads, no OS calls. Every entry point runs to
 * completion on the caller's context; call them all from one context (the
 * main loop, or a task that serializes them). mgls_rx() only copies the
 * write into the workspace: decryption, ECDH and the commit run inside
 * mgls_poll(), so a GATT write callback stays short.
 *
 * A session provisions once: after auth_ok it is consumed, and a further
 * provision_v2 on it gets the encrypted error_pairing_confirm_required (a
 * new setup needs a new hello and press). A provision_v2 that failed
 * (nothing committed) doesn't consume it: a retry on the same session is
 * taken (within its window; error_storage also ends the connection 500 ms
 * later, as the reference firmware, unless a retry commits first or, with
 * MGLS_ENABLE_WIFI, starts the Wi-Fi step; one that can't go out, as any
 * record, ends the session at once).
 *
 * Memory: mgls_t (44 B on a 32-bit target: Arm Cortex-M, RV32, 48 B with MGLS_ENABLE_WIFI; 56 B on a 64-bit host)
 * is all the permanent RAM. Everything else, the session keys included, lives in a workspace the firmware lends through
 * borrow() only while the setup service is in use: from the first RX write
 * until the session can't continue (a plaintext-only exchange, a timeout or
 * error), the client disconnects, or the firmware calls mgls_abort(). After
 * auth_ok the consumed session keeps it (to answer as above) until one of
 * those. It comes back wiped through release(). A firmware can lend a media
 * buffer that is idle while setup runs and take it back with mgls_abort().
 */

/* ---- Protocol constants ------------------------------------------------ */

#define MGLS_SERVICE_UUID "7FDD3D1C-38EA-46CF-8B46-314ECF5F240C"
#define MGLS_RX_UUID      "4D593029-28A2-4A6E-A1F0-3C2D5E8F9B01" /* write, write w/o rsp */
#define MGLS_TX_UUID      "D75DC4CA-7B2B-4E9C-8F0A-1D2E3F4A5B6C" /* read, notify (CCCD) */
/* The same UUIDs as little-endian byte lists, as most BLE stacks take them. */
#define MGLS_SERVICE_UUID_LE                                                                       \
	0x0c, 0x24, 0x5f, 0xcf, 0x4e, 0x31, 0x46, 0x8b, 0xcf, 0x46, 0xea, 0x38, 0x1c, 0x3d, 0xdd, 0x7f
#define MGLS_RX_UUID_LE                                                                            \
	0x01, 0x9b, 0x8f, 0x5e, 0x2d, 0x3c, 0xf0, 0xa1, 0x6e, 0x4a, 0xa2, 0x28, 0x29, 0x30, 0x59, 0x4d
#define MGLS_TX_UUID_LE                                                                            \
	0x6c, 0x5b, 0x4a, 0x3f, 0x2e, 0x1d, 0x0a, 0x8f, 0x9c, 0x4e, 0x2b, 0x7b, 0xca, 0xc4, 0x5d, 0xd7

/* Phase timeouts (ms), as the reference firmware. The confirm prompt has none: it stays up until the press or
 * tap, a dismiss (mgls_dismiss()), the phone giving up (a disconnect, a new hello), or a notification the stack
 * holds back MGLS_PROVISIONING_MS (notify()). The transcript's confirm_timeout_seconds (60) is how long the phone
 * waits. A hello that takes the prompt over has MGLS_CLIENT_FINISHED_MS from it to arm the prompt again; another
 * hello before then keeps that deadline (none holds the prompt unarmed past it), and at it the prompt ends as a
 * dismissed one does. */
#define MGLS_CLIENT_FINISHED_MS (60u * 1000u)
#define MGLS_CONFIRMED_IDLE_MS  (120u * 1000u)
#define MGLS_PROVISIONING_MS    (120u * 1000u)
#if MGLS_ENABLE_WIFI
/* The Wi-Fi step's tries: each window (a join's MGLS_PROVISIONING_MS, or the next try's after a wifi_failed) ends at
 * the latest this long after the session's first provision_v2, however many tries, and a provision_v2 after that ends
 * the session as a timeout does. Only what a report already in sends (a wifi_failed, a failed commit's error_storage
 * too) that still waits for a buffer then gets its one more MGLS_PROVISIONING_MS; a wifi_failed that goes out then
 * ends the session at once. */
#define MGLS_WIFI_TRIES_MS (600u * 1000u)
#endif
/* An ended session's last messages held back by the stack (MGLS_AGAIN: a dismissed prompt's confirm_required, its
 * pairing_confirm_timeout) get this long to go out, then the link drops with the rest unsent. A message still held
 * back at its deadline is cut instead: the phone rejects a record that skips a counter, so no timeout can replace
 * it. */
#define MGLS_TIMEOUT_FLUSH_MS   1000u

/* Link setup advertisement manufacturer data: company 0xFFFF, one flags
 * byte (contract 2.1). */
#define MGLS_ADV_FLAG_SET_UP 0x01u
#define MGLS_ADV_FLAG_GADGET 0x02u

/* Return codes of the platform callbacks. */
#define MGLS_OK    0
#define MGLS_AGAIN 1 /* notify(): no buffer free right now; retried at the next poll */
#define MGLS_E_CONFIG (-2) /* mgls_init(): a required hook is missing (set_up; may_prompt in a release build), or no
                            * node id (neither node_id nor bd_addr), or a node_id empty, longer than MGLS_ID_MAX, or
                            * not printable ASCII without '"' or '\\' */

/* ---- Platform interface ------------------------------------------------ */

/* What provisioning hands to commit(). The token strings live in the
 * workspace and are valid only during the call; they are not
 * NUL-terminated. */
typedef struct mgls_credentials {
	const char *access_token;
	size_t access_len;
	const char *refresh_token;
	size_t refresh_len;
	const uint8_t *k; /* the token proof key K, 32 bytes */
	uint8_t flags;    /* MGLS_CRED_* */
#if MGLS_ENABLE_WIFI
	/* With wifi not MGLS_WIFI_NONE: the network (ssid NULL on a token-only
	 * provisioning; password "" for an open network), its kind
	 * (MGLS_WIFI_AUTH_*), and what a device that reaches Muse itself stores
	 * with the set. NUL-terminated, valid only during the call; NULL when
	 * absent or empty. ssid is 1 to 32 bytes and password at most 64 (a
	 * longer one is error_missing_credentials), any bytes but NUL: an
	 * 802.11 name is any 32 octets. username is as sent (any bytes but NUL,
	 * as long as the message allows). api_url and api_url_v2 are exactly
	 * "https://api.muse.ai" or "https://hatch-api.meta.ai", noise_host
	 * exactly "hatch.metaaivm.com": the device sends its credentials there,
	 * so anything else is error_invalid_host, before anything changes
	 * (MGLS_CUSTOM_SERVER_HOSTS takes any, for development). ota_url and
	 * ota_force come only with a network, never on a re-setup, and only to
	 * a board that sets wifi_ota; ota_url only as an https:// URL of under
	 * 1,024 bytes of 0x21-0x7E (anything else is left out);
	 * preferred_vm_id only if it is a VM id (1 to 64 bytes of 0x21-0x7E;
	 * anything else is ignored). */
	const char *ssid;
	const char *password;
	uint8_t auth;
	bool ota_force;
	const char *username;
	const char *api_url;
	const char *api_url_v2;
	const char *noise_host;
	const char *preferred_vm_id;
	const char *ota_url;
#endif
} mgls_credentials_t;

#define MGLS_CRED_SETUP_COMPLETE 0x01u
#define MGLS_CRED_WIFI_SKIPPED   0x02u /* token-only: setup_wifi=skipped */
/* The id K and the tokens are for, named with the set (the store keeps the flags): MGLS_CRED_GADGET_NODE, the id
 * derived from bd_addr with "gadget-"; MGLS_CRED_OWN_NODE, the board's own cfg node_id. Every set this core commits
 * has one. A set with neither, from a version before them (which derived "homelink-" or, later, "gadget-", or took
 * the board's id), names no id: mgls_stored_node_id() refuses it and the gadget is set up again. */
#define MGLS_CRED_GADGET_NODE    0x04u
#define MGLS_CRED_OWN_NODE       0x08u

#if MGLS_ENABLE_WIFI
/* mgls_config_t.wifi: what provision_v2 needs of Wi-Fi (device_info.wifi). */
#define MGLS_WIFI_NONE     0u /* "none" (as without the option): tokens only, a network refused */
#define MGLS_WIFI_OPTIONAL 1u /* "optional": a network, or none (token-only) */

/* A network's kind: provision_v2's auth, mgls_credentials_t.auth. */
enum mgls_wifi_auth {
	MGLS_WIFI_AUTH_UNKNOWN = 0, /* none named: the board's scan and saved networks decide */
	MGLS_WIFI_AUTH_OPEN,        /* "open": an empty password */
	MGLS_WIFI_AUTH_OWE,         /* "owe" (Enhanced Open): an empty password */
	MGLS_WIFI_AUTH_PSK,         /* "psk" (WPA2-Personal or better) */
	MGLS_WIFI_AUTH_SAE,         /* "sae" (WPA3-Personal only, with protected management frames) */
};
/* mgls_config_t.wifi_auth: the kinds the board joins, as a mask of these bits. */
#define MGLS_WIFI_AUTH_BIT(kind) (1u << (kind))

/* What the board reports from the Wi-Fi step (mgls_wifi_progress()). */
enum mgls_wifi_progress {
	MGLS_WIFI_CONNECTED = 1, /* joined: wifi_connected goes out */
	MGLS_WIFI_FAILED,        /* not joined, no reason known: wifi_failed; the session may try again */
	MGLS_WIFI_AUTH_FAILED,   /* joined, but Muse refused the tokens: auth_failed; the session ends */
	MGLS_WIFI_READY,         /* done: the commit, then auth_ok */
};

/* Why the step failed: wifi_failed's reason (mgls_wifi_failed()). */
enum mgls_wifi_reason {
	MGLS_WIFI_REASON_NONE = 0,       /* can't tell: no reason sent */
	MGLS_WIFI_NOT_FOUND,             /* "not_found": no network by that name in range */
	MGLS_WIFI_WRONG_PASSWORD,        /* "wrong_password": the network refused the password */
	MGLS_WIFI_UNSUPPORTED_SECURITY,  /* "unsupported_security": not with security this join can use */
	MGLS_WIFI_NO_IP,                 /* "no_ip": joined, but no address in time */
	MGLS_WIFI_TIMEOUT,               /* "timeout": nothing heard back in time */
	MGLS_WIFI_MUSE_UNREACHABLE,      /* "muse_unreachable": joined, but Muse didn't answer over it */
};
#endif

enum mgls_event {
	/* pairing_ready went out: a phone is pairing. */
	MGLS_EV_SESSION_STARTED = 1,
	/* confirm_required went out and the prompt is up (from the first
	 * mgls_poll() after it went out): show "Tap to pair" or "Press <key>
	 * to pair" (mgls_confirm_armed() is true until it ends). */
	MGLS_EV_CONFIRM_ARMED,
	/* The press confirmed: pairing_confirmed is going out. */
	MGLS_EV_CONFIRMED,
	/* pairing_confirmed goes out without sdk_token: the firmware holds none.
	 * Show or log that the gadget has no SDK token (contract 5). */
	MGLS_EV_NO_SDK_TOKEN,
	/* The prompt was dismissed (mgls_dismiss()), or no provision_v2 came
	 * within 120 s of the confirm. With the Wi-Fi step also: its join
	 * didn't report within 120 s, or no provision_v2 came within 120 s of
	 * a wifi_failed, or the tries reached MGLS_WIFI_TRIES_MS (or a
	 * provision_v2 came after that). */
	MGLS_EV_CONFIRM_TIMEOUT,
	/* commit() succeeded and auth_ok is going out. The old token set and K
	 * are gone: reset the token proof on every live mgcommands connection
	 * (mgtp_reset()) and advertise as set up (flags 0x03). Once mgls_idle()
	 * is true auth_ok has gone out, or was given up after 120 s with the
	 * link dropped, and mgls_abort() may take the lent workspace back (e.g.
	 * for media). */
	MGLS_EV_PROVISIONED,
	/* commit() failed: error_storage went out; the old set stays. */
	MGLS_EV_STORAGE_FAILED,
	/* An encrypted unpair erased the set (erase() succeeded). Reset the
	 * token proof (mgtp_reset()) and any device session (mgds_reset()) on
	 * every live mgcommands connection and advertise as not set up (flags
	 * 0x02). */
	MGLS_EV_UNPAIRED,
	/* A session ended without provisioning (timeout, error, a new hello,
	 * disconnect): drop any pairing prompt. */
	MGLS_EV_SESSION_ENDED,
};

typedef struct mgls_config {
	void *ctx; /* passed to every callback */

	/* Identity. bd_addr is the identity address, most significant byte
	 * first (as printed). Strings left NULL are derived from it the way the
	 * reference firmware does: mac "aa:bb:cc:dd:ee:ff" (lowercase),
	 * device_id "hatch-link:<mac>", node_id "gadget-" + the last three
	 * bytes in lowercase hex. Each string is at most MGLS_ID_MAX bytes. */
	const uint8_t *bd_addr;
	const char *node_id;
	const char *device_id;
	const char *mac;
	const char *firmware_version;
	/* device_info.mgcommands: 1 when the gadget serves the musegadgets
	 * service (MG_SERVICE_UUID), 0 to omit the field. wifi is "none": this
	 * core provisions tokens only, unless MGLS_ENABLE_WIFI and wifi (below)
	 * say otherwise. */
	uint8_t mgcommands;

	/* Lends the workspace: at least `need` (= sizeof(mgls_workspace_t))
	 * bytes, 4-byte aligned, or NULL if it can't now (the write is then
	 * dropped and the phone times out). Kept until release(), which gets it
	 * back already wiped. */
	void *(*borrow)(void *ctx, size_t need);
	void (*release)(void *ctx, void *ws);

	/* One notification on the TX characteristic. The callee must copy the
	 * bytes before returning. MGLS_OK: queued. MGLS_AGAIN: no buffer now
	 * (the core retries from the same chunk at the next mgls_poll()). < 0:
	 * failed (not connected or not subscribed): the message is dropped, and
	 * a record (anything under the session's keys) ends its session and
	 * the link drops: it spent a counter the phone never saw. A message
	 * still without a buffer MGLS_PROVISIONING_MS after it was queued, with
	 * no phase deadline left to end it (auth_ok, or while the prompt is
	 * up), is given up as failed: a record so, any other message only
	 * dropped; a timeout's or a dismiss's status gets MGLS_TIMEOUT_FLUSH_MS
	 * instead, then the link drops. */
	int (*notify)(void *ctx, const uint8_t *data, size_t len);
	/* Optional, for a board whose stack takes more than one connection at a time (mgls_conn_*()): as notify, to
	 * connection conn. Set, the core uses it for every notification (its followed connection's, mgls_conn(), and
	 * the busy answer to another) and doesn't call notify. */
	int (*notify_to)(void *ctx, uint16_t conn, const uint8_t *data, size_t len);
	/* Ends the current connection, mgls_conn() (the core then expects
	 * mgls_disconnected()). */
	void (*disconnect)(void *ctx);
	/* Cryptographically secure random bytes. 0 on success. Also feeds the
	 * builtin P-256 (key generation and Z randomization). */
	int (*random)(void *ctx, uint8_t *out, size_t len);

	/* Atomically replaces the stored set with this one: both tokens, K and
	 * the flags (the setup-complete and Wi-Fi-skipped markers, the id:
	 * MGLS_CRED_*); with the Wi-Fi step, also what the credentials carry for
	 * it. Return 0 only once it is durable; on any failure return nonzero
	 * and leave the previous set (if any) exactly as it was. mglss_commit()
	 * (mgls_store.h, two flash slots) stores the tokens, K and the flags
	 * only: a Wi-Fi board stores the rest in its own journal, atomically
	 * with the set (INTEGRATION.md section 10). */
	int (*commit)(void *ctx, const mgls_credentials_t *cred);
	/* Erases the stored set (encrypted unpair on a confirmed session). 0 on
	 * success. May be NULL: unpair then answers error_storage. */
	int (*erase)(void *ctx);
	/* The SDK token (mgst_...), or NULL / *len 0 without one. May be NULL. */
	const char *(*sdk_token)(void *ctx, size_t *len);

	/* UI and integration events (enum mgls_event). May be NULL. */
	void (*event)(void *ctx, enum mgls_event ev);
	/* Log lines: fmt is a printf format taking two longs (a, b), e.g.
	 * printf(fmt, a, b). Never carries a token or key. May be NULL. */
	void (*log)(void *ctx, const char *fmt, long a, long b);

	/* Required. The gadget holds a set (asked at each pairing_client_hello). True: the session is a re-setup (never
	 * confirmed by the talk key: mgls_press_key()), and provision_v2's ota_url is ignored. mgls_init() refuses a
	 * config without it (MGLS_E_CONFIG) and the core fails closed: it can't tell a set-up gadget from a new one, so
	 * every hello gets error_pairing_unavailable and nothing shows or confirms. A test build (MGLS_RELEASE 0) may
	 * pass MGLS_HOOK_TEST_DEFAULT(set_up): every setup a first setup. */
	bool (*set_up)(void *ctx);
	/* Asked at a valid pairing_client_hello of a set-up gadget (set_up() true) that would show a new prompt (none
	 * is up), before anything of it: since_ms is how long ago this connection's last re-setup prompt was dismissed
	 * (mgls_dismiss(), or the talk key through mgls_press_key(), at mgls_poll() times), MGLS_NO_PROMPT if none on
	 * this connection. False: the hello gets error_operation_in_progress in plaintext and shows nothing. A hello on
	 * the prompt's connection while it is up is never refused and never asks: it takes the prompt over (it stays on
	 * screen, the one press confirms the newest hello); one from another connection is busy (mgls_conn_rx()). A
	 * release build returns since_ms >= MGLS_RESETUP_PROMPT_MS, and requires it: mgls_init() refuses a config without
	 * it (MGLS_E_CONFIG, every hello refused). Test, bench and automation builds (MGLS_RELEASE 0) may leave it NULL
	 * or pass MGLS_HOOK_TEST_DEFAULT(may_prompt): every hello goes on. */
	bool (*may_prompt)(void *ctx, uint32_t since_ms);
	/* Set only by a board whose only key is its talk key: whether it is in setup mode now (booted with that key held,
	 * into its normal firmware; never SAFE). Setup mode ends at the confirmed re-setup (MGLS_EV_CONFIRMED) or 5 min
	 * after that boot; test and bench builds are always in it. Asked before may_prompt(), for a new re-setup prompt:
	 * false, the hello gets error_pairing_unavailable in plaintext and nothing shows. In setup mode that board
	 * reports its key as MGLS_KEY_OTHER (it isn't the talk key there). NULL (a board with another key or a touch
	 * screen): every re-setup hello goes on. */
	bool (*setup_mode)(void *ctx);
#if MGLS_ENABLE_WIFI
	/* The Wi-Fi step, for a board that joins Wi-Fi itself. wifi: MGLS_WIFI_NONE (0, as without the option) or
	 * MGLS_WIFI_OPTIONAL (any other value is none). Optional: a provision_v2 naming a network (an ssid of 1 to 32
	 * bytes and a password string of at most 64, "" for an open network) runs the step: wifi_connecting,
	 * wifi_join(), then wifi_connected, the commit (the network and the endpoints in the credentials) and auth_ok;
	 * or wifi_failed (the session may try again) or auth_failed (the session ends). One with ssid and password both
	 * absent or empty is token-only (its endpoints and username committed with the set); anything else is
	 * error_missing_credentials.
	 * wifi_auth: the kinds the board joins (MGLS_WIFI_AUTH_BIT()), listed in device_info.wifi_auth; provision_v2's
	 * auth is checked against them (a kind not listed, or a password that doesn't fit it: wifi_failed
	 * unsupported_security, no join); 0 (or no bit of a kind above) lists none and ignores auth
	 * (MGLS_WIFI_AUTH_UNKNOWN); a bit of no kind above is ignored. */
	uint8_t wifi;
	uint8_t wifi_auth;
	/* wifi_ota: 1 for a board that installs a firmware image over the network it just joined (provision_v2's ota_url
	 * and ota_force, as the ESP32 Wi-Fi boards' setup can): fetched over https only, installed only if its signature
	 * checks against the board's production key (never the public development key), and never below the board's
	 * anti-rollback floor, which ota_force doesn't lower (INTEGRATION.md section 10). 0 (the default, a board that
	 * updates over Bluetooth): neither reaches it. */
	uint8_t wifi_ota;
	/* Starts the step for the network in req (both tokens too; req->k NULL; req->flags the setup marker and the id the
	 * set will name, so mgls_stored_node_id(cfg, req->flags, ..) is the tokens' node id; its strings valid only during
	 * the call: copy what you keep). Report with this token through mgls_wifi_progress() / mgls_wifi_failed(), from
	 * the core's context (inside this call too), within MGLS_PROVISIONING_MS: CONNECTED once joined, then READY or
	 * AUTH_FAILED; a failure instead if it can't join. 0: started; else wifi_failed at once (NULL: every network
	 * fails). The network stays the setup's until a commit() carrying it succeeds: a failure the board reports, a
	 * failed commit() or MGLS_EV_SESSION_ENDED first puts the saved networks back as they were. Every join and scan
	 * gets a token of its own, never reused: a report with any other (an earlier join's or scan's, or one whose
	 * session ended) is ignored. */
	int (*wifi_join)(void *ctx, uint32_t token, const mgls_credentials_t *req);
	/* Starts a scan for a wifi_scan on a confirmed session; answer once with mgls_wifi_scan_result() and this token
	 * (inside this call too). A newer wifi_scan, the Wi-Fi step or the session's end makes the token stale. NULL, or
	 * nonzero with no answer from inside the call: an empty list at once. */
	int (*wifi_scan)(void *ctx, uint32_t token);
#endif
} mgls_config_t;

#define MGLS_NO_PROMPT         0xFFFFFFFFu /* may_prompt(): no dismissed re-setup prompt on this connection yet */
#define MGLS_RESETUP_PROMPT_MS 10000u      /* may_prompt(): a release build's least gap after a dismiss */

/* ---- Sizes -------------------------------------------------------------- */

#define MGLS__B64LEN(n) (((n) * 4 + 2) / 3)
#define MGLS__ALIGN4(n) (((n) + 3u) & ~3u)

/* RX: a pairing_encrypted envelope carrying the largest provision_v2, plus
 * room for the GCM tag after the ciphertext decoded in place and a NUL. */
#define MGLS_RX_CAP MGLS__ALIGN4(192 + MGLS__B64LEN(MGLS_PROVISION_MAX) + 16 + 1)

/* TX: pairing_ready with the longest identity strings, or an encrypted
 * status (with sdk_token) and its plaintext staged behind it; 3 bytes of
 * chunk header room in front. */
#if MGLS_ENABLE_WIFI
/* or a wifi_scan_result with the longest networks array */
#define MGLS__ENC_PT_CAP                                                                           \
	((62 + MGLS_SDK_TOKEN_MAX) > (48 + MGLS_WIFI_SCAN_MAX) ? (62 + MGLS_SDK_TOKEN_MAX)          \
							       : (48 + MGLS_WIFI_SCAN_MAX))
#else
#define MGLS__ENC_PT_CAP  (62 + MGLS_SDK_TOKEN_MAX)
#endif
#define MGLS__ENC_MAX     (137 + MGLS__B64LEN(MGLS__ENC_PT_CAP) + MGLS__ENC_PT_CAP + 16)
#define MGLS__READY_MAX   (440 + 4 * MGLS_ID_MAX)
#define MGLS__MAX(a, b)   ((a) > (b) ? (a) : (b))
#define MGLS_TX_CAP       MGLS__ALIGN4(3 + MGLS__MAX(MGLS__READY_MAX, MGLS__ENC_MAX))

/* One parsed JSON member: offsets into the parse buffer. Private. */
typedef struct mgls_jfield {
	uint16_t key; /* NUL-terminated key */
	uint16_t val; /* decoded NUL-terminated string, or the raw number text */
	uint16_t len; /* string length, or number text length */
	uint8_t type;
	uint8_t pad;
} mgls_jfield_t;

/*
 * The lent workspace. Its fields are private; only its size matters to the
 * firmware: lend sizeof(mgls_workspace_t) bytes (about 4.4 KB with the
 * default limits, about 6 KB with MGLS_ENABLE_WIFI).
 */
typedef struct mgls_workspace {
	/* session */
	uint8_t rx_key[32]; /* mobile -> device */
	uint8_t tx_key[32]; /* device -> mobile */
	char sid_b64[24];
	uint32_t rx_ctr, tx_ctr;
	/* reassembly */
	uint16_t rx_len;   /* bytes so far, or the complete message length */
	uint8_t rx_total;  /* chunks in the message being assembled */
	uint8_t rx_next;   /* next chunk index expected */
	uint8_t rx_state;  /* idle / assembling / complete / overflowed */
	/* transmission */
	uint8_t tx_kind;   /* none / chunked message / plaintext status */
	uint8_t tx_after;  /* what to do once it has all gone out */
	uint8_t tx_status; /* plaintext status index */
	uint16_t tx_len;   /* message length (at tx + 3) */
	uint16_t tx_usable;
	uint8_t tx_idx, tx_chunks;
	uint8_t nfields;
	uint8_t id_ready;
	uint32_t tx_at;    /* when the message going out was queued: its deadline (mgls_poll()) */
#if MGLS_ENABLE_WIFI
	uint16_t wifi_base;   /* the provision_v2 held for the Wi-Fi step: its text's offset in rx */
	uint16_t wifi_hold;   /* where in rx its fields are kept, right before its text; 0: nothing held */
	uint8_t wifi_pending; /* reported progress not yet handled */
	uint8_t wifi_reason;  /* wifi_failed's reason (enum mgls_wifi_reason) */
	uint32_t wifi_end;    /* when the session's Wi-Fi tries end (MGLS_WIFI_TRIES_MS after its first provision_v2) */
#endif
	/* identity strings derived from bd_addr */
	char id_node[16];
	char id_mac[18];
	char id_dev[30];
	mgls_jfield_t f[MGLS_JSON_MAX_FIELDS];
	uint8_t tx[MGLS_TX_CAP];
	uint8_t rx[MGLS_RX_CAP];
} mgls_workspace_t;

#define MGLS_WORKSPACE_SIZE (sizeof(mgls_workspace_t))

/* The permanent state. Private fields; allocate it statically. */
typedef struct mgls {
	const mgls_config_t *cfg;
	mgls_workspace_t *ws; /* NULL while not borrowed */
	uint32_t now;         /* the time of the last poll (ms) */
	uint32_t deadline;    /* the current phase's deadline */
	uint32_t disc_at;     /* a requested disconnect */
	uint16_t mtu;
	uint8_t phase;
	uint8_t flags;
	uint8_t gen;      /* changes with every phase and session reset */
	uint8_t disc_gen; /* the session a requested disconnect belongs to (0: any) */
	uint8_t last_status;
	uint8_t prompted;   /* prompt_at holds this connection's last dismissed re-setup prompt (may_prompt()) */
	uint8_t refused;    /* mgls_init() refused the config (MGLS_E_CONFIG): every hello gets error_pairing_unavailable */
	uint8_t lost;       /* a record couldn't go out: its drop is due, and nothing moves or cancels it */
#if MGLS_ENABLE_WIFI
	uint8_t wifi_op;    /* what wifi_tok names now (none, the Wi-Fi step's join or a scan), or auth_failed's drop due */
#endif
	uint8_t dismissed;  /* the deadline is a dismiss's (mgls_dismiss()), not a timeout */
	uint16_t conn;      /* the connection followed (mgls_conn_*(); 0 with the plain calls) */
	uint32_t prompt_at; /* when it was dismissed */
#if MGLS_ENABLE_WIFI
	uint32_t wifi_tok;  /* the last join's or scan's token (a counter: a token never comes back) */
#endif
	uint32_t showing;   /* the prompt's showings, counted (mgls_prompt_seq()); never 0 once one went up */
} mgls_t;

/* ---- API ---------------------------------------------------------------- */

/* The node id a stored set is for (K's HKDF info, the id its tokens were issued for), from the set's flags:
 * MGLS_CRED_GADGET_NODE, "gadget-" derived from bd_addr (even if cfg now gives a node_id); MGLS_CRED_OWN_NODE, cfg's
 * node_id (the board's own, which never changes under a set). The device session (mgds node_id()) and anything else
 * naming the gadget use it while it holds that set; a new setup offers, and commits, the id cfg names (or the derived
 * "gadget-"). The length, or -1: no id named (neither flag: a set from before them, whose id can't be known; once it
 * has loaded, erase it and set up again, never guess. A store that couldn't be read names none either, but erase
 * nothing then: the next load reads it again), the id it names unavailable (no bd_addr, no node_id), or one over
 * MGLS_ID_MAX. */
int mgls_stored_node_id(const mgls_config_t *cfg, uint8_t cred_flags, char out[MGLS_ID_MAX + 1]);

/* Once at boot. cfg must stay valid (const, in flash) for the lifetime. MGLS_OK, or MGLS_E_CONFIG when a required
 * hook is missing (set_up; may_prompt in a release build): the core then fails closed (every pairing_client_hello
 * gets error_pairing_unavailable in plaintext, nothing shows) and the board's self-test must stop on it. */
#if MGLS_ENABLE_WIFI
/* The option changes mgls_t and mgls_config_t: under its own name a Wi-Fi build's mgls_init() links only with
 * sources built with the option too. */
#define mgls_init mgls_init_wifi
#endif
int mgls_init(mgls_t *s, const mgls_config_t *cfg);

#if !MGLS_RELEASE
/* Test, bench and automation builds only: the hooks' hands-free defaults, named explicitly in the config
 * (.set_up = MGLS_HOOK_TEST_DEFAULT(set_up)). set_up: false (every setup a first setup); may_prompt: true (every
 * hello goes on). The names don't exist in a release build, so one can't ship them. */
bool mgls_test_default_set_up(void *ctx);
bool mgls_test_default_may_prompt(void *ctx, uint32_t since_ms);
#define MGLS_HOOK_TEST_DEFAULT(hook) mgls_test_default_##hook
#endif

/* Where the config is a compile-time constant: MGLS_STATIC_HOOKS(set_up_fn, may_prompt_fn) at file scope beside it
 * fails the build unless each is a function of its hook's shape (C can't test a function pointer's value
 * statically; NULL doesn't compile). */
#define MGLS__CAT2(a, b) a##b
#define MGLS__CAT(a, b)  MGLS__CAT2(a, b)
#define MGLS_STATIC_HOOKS(set_up_fn, may_prompt_fn)                                                          \
	typedef char MGLS__CAT(mgls_static_hooks_, __LINE__)[(sizeof((set_up_fn)((void *)0)) +               \
							       sizeof((may_prompt_fn)((void *)0, 0u))) > 0 ? 1 : -1]

/* A central connected / disconnected (any connection: the setup service is
 * registered all the time). now_ms is the platform's monotonic ms clock. */
void mgls_connected(mgls_t *s, uint32_t now_ms);
void mgls_disconnected(mgls_t *s);
/* A board whose stack takes more than one connection at a time names each (any id) and calls these instead of
 * mgls_connected(), mgls_disconnected(), mgls_mtu_changed() and mgls_rx() (which are connection 0), with
 * notify_to set. The core follows one connection, mgls_conn(): the first that connects, or another whose write
 * comes while no setup runs on the one followed. While one runs there (from its pairing_ready until its session
 * ends, a prompt included, and from a record that couldn't go out until its drop; with the Wi-Fi option also from
 * auth_failed until its drop), a write from another connection is answered error_operation_in_progress in plaintext
 * at a message's first write and changes nothing: only a hello on the prompt's own connection takes the prompt over.
 * disconnect() and mgls_read_status() are about mgls_conn(). */
void mgls_conn_connected(mgls_t *s, uint16_t conn, uint32_t now_ms);
void mgls_conn_disconnected(mgls_t *s, uint16_t conn);
void mgls_conn_mtu_changed(mgls_t *s, uint16_t conn, uint16_t att_mtu);
void mgls_conn_rx(mgls_t *s, uint16_t conn, const uint8_t *data, size_t len);
uint16_t mgls_conn(const mgls_t *s);
/* The connection's ATT MTU changed (23 until called). */
void mgls_mtu_changed(mgls_t *s, uint16_t att_mtu);

/* A write on the RX characteristic (with or without response). */
void mgls_rx(mgls_t *s, const uint8_t *data, size_t len);

/*
 * Drives everything else: a received message, the press, pending
 * notifications, timeouts and delayed disconnects. Call it from the main
 * loop at least every ~50 ms while mgls_idle() is false, and right after
 * mgls_rx() / mgls_press() / a TX-complete event if convenient.
 */
void mgls_poll(mgls_t *s, uint32_t now_ms);

/* True when nothing is pending (no message or notification to handle, no
 * timer, no press): polling may stop until the next connect, write or press.
 * The workspace may still be lent (a consumed session after auth_ok, or a
 * chunked message the phone hasn't finished). */
bool mgls_idle(const mgls_t *s);

enum mgls_press {
	MGLS_PRESS_NONE = 0,   /* no pairing waits: the press is the firmware's */
	MGLS_PRESS_IGNORED,    /* a pairing waits, but this press can't confirm it (its prompt isn't up yet, a
				* takeover's hello runs, it was dismissed, or its key wasn't seen up while the prompt
				* showed): swallow the press; the next one confirms */
	MGLS_PRESS_CONFIRMING, /* the prompt is up: the next mgls_poll() sends pairing_confirmed */
	MGLS_PRESS_DISMISSED,  /* the talk key on a re-setup prompt, its key seen up while the prompt showed (or
				* while a takeover's hello runs): it dismissed the prompt (no talk turn) */
};

/* Which key a press came from (mgls_press_key()). */
enum mgls_key {
	MGLS_KEY_TALK = 1,  /* the push-to-talk key (on a one-key gadget, its only key outside setup mode) */
	MGLS_KEY_OTHER = 2, /* any other key: a dedicated confirm key, or the only key while in setup mode */
};

/*
 * The showing a press can confirm now, or 0 while none can (no prompt up, a
 * hello that took it over still runs, or mgls_dismiss() ended it, from that
 * call on, before the next mgls_poll() takes it down). It changes each time
 * a prompt goes up, a takeover's included (a new hello's confirm_required on the prompt
 * that stays on screen); the count skips 0 and comes back to a value only
 * after 2^32 showings, which no gadget reaches. A press confirms only the
 * showing its key was last seen up in, so one
 * that began before the prompt went up confirms nothing, however late it is
 * reported.
 *
 * The board keeps its own copy, `shown`: mgls_prompt_seq(s) while its
 * prompt is visible (drawn on the panel, the LED cue lit), else 0. It is
 * set after each mgls_poll() and in the same step as every change of what
 * the screen shows: 0 before or as a cover (another card, video, the screen
 * off) shows, and the new value once the prompt's frame has landed (the
 * flush or refresh-done event, waking the loop for that step); a refresh
 * that fails or is replaced before it lands keeps 0, and the board draws
 * the prompt again and takes the value with the next frame that shows it.
 * While shown is 0 nothing is kept: every key's up_seq and every captured
 * edge or queued press value goes to 0. Each time shown takes a new nonzero
 * value it reads every key and the touch screen in that same step (the
 * baseline): a key gets up_seq = shown only if that read finds it up and,
 * where the board debounces it, its debounced state is up too (the touch
 * screen if the read finds no touch), so one press
 * after the prompt shows confirms, however long before the next sample. A
 * key read down keeps what it had (0, or an older showing's, which never
 * matches), debounced yet or not (held through a gap in the scans too), and
 * needs a release first; a key read up whose debounced state is still down
 * keeps what it had until its debouncer resolves (sampled at the debounce
 * cadence meanwhile), and the sample that resolves it up takes shown. A
 * press is its debounced edge and counts from the last sample that read the
 * key up: one that began before the baseline counts only if its contact
 * bounce opened it again at or after the baseline's read (within one
 * debounce interval plus contact bounce of it). After that, a scanned key
 * takes up_seq = shown at every sample that reads it up with its debounced
 * state up, a touch at every read that finds no touch, an
 * edge-interrupt key at the first down edge of a press (reading the
 * board's shown, not the core; the edges of its bounce keep that value
 * until a debounced release), a latched
 * edge or a FIFO from the read before the one that found the press (the
 * baseline read consumes what was pending then). A click reported only on
 * its release can't show when the press began: read the key's level if the
 * hardware has one; otherwise each click passes the value kept, and every
 * read that finds an event of the key keeps shown as it was at the read
 * before that one (the event latched after that read, and the next press
 * began after the event ended; a press may already be under way at the read
 * that finds it), so the first click after a showing confirms nothing and
 * the next one does.
 * Never take the value when the press is reported. INTEGRATION.md section 5.
 */
uint32_t mgls_prompt_seq(const mgls_t *s);

/*
 * A key was pressed; up_seq is the board's shown at the key's last up
 * evidence before it (mgls_prompt_seq()). While the prompt is up (from the first mgls_poll()
 * after confirm_required went out) one press confirms a first setup, any
 * key; a re-setup only from a key that isn't the talk key (MGLS_KEY_OTHER):
 * the talk key dismisses a re-setup prompt instead (MGLS_PRESS_DISMISSED).
 * No hold and no press time: the press confirms if its key was seen up
 * while this showing was visible (up_seq is the current mgls_prompt_seq()).
 * Before the prompt is up, while a hello that took it over runs, or with a
 * key not seen up since it went up, it's swallowed, not remembered: it
 * neither confirms nor dismisses, and the next press does; but the talk key
 * dismisses a re-setup prompt while a hello that took it over runs (no
 * showing armed, so no key has up evidence), whatever up_seq. While the result is not MGLS_PRESS_NONE the press must not
 * do anything else (push-to-talk, menus). A board whose only key is the
 * talk key re-sets up only in setup mode: it sets config setup_mode(), and
 * in setup mode reports that key as MGLS_KEY_OTHER.
 */
enum mgls_press mgls_press_key(mgls_t *s, enum mgls_key key, uint32_t up_seq);

/* mgls_press_key(s, MGLS_KEY_TALK, up_seq): a press of the talk key. A board with a dedicated confirm key reports it
 * with mgls_press_key(s, MGLS_KEY_OTHER, up_seq). */
enum mgls_press mgls_press(mgls_t *s, uint32_t up_seq);

/* The prompt dismissed, a first setup's or a re-setup's: pairing_confirm_timeout from the next mgls_poll() (after a
 * message the stack still holds back, which goes out first, within 1 s, else the link drops with it unsent), a drop,
 * MGLS_EV_CONFIRM_TIMEOUT; the stored set stays (the phone can start again). Only the back gesture (a swipe, or a
 * separate back key) or the phone cancelling calls it; on a re-setup the talk key dismisses too, through
 * mgls_press_key(). No tap ever dismisses: a tap on the Confirm disc (a generous hit area) confirms
 * (mgls_confirm_gesture()) and a tap elsewhere does nothing; every key press goes to mgls_press_key(). True if it
 * dismissed one; false with no prompt up or once it confirmed. From the call on mgls_prompt_seq() is 0 (the board's
 * shown goes to 0 in the same step) and no press or tap confirms, though mgls_confirm_armed() stays true until that
 * poll. */
bool mgls_dismiss(mgls_t *s);

/* A tap on the on-screen Confirm disc while mgls_confirm_armed(); up_seq is the board's shown at the last touch
 * sample with no touch before its touch-down (mgls_prompt_seq()). Confirms a first setup or a re-setup from the next
 * mgls_poll(). False: nothing to confirm (no prompt up, a hello that took it over still runs, or a touch that began
 * before this showing went up): the next tap confirms. */
bool mgls_confirm_gesture(mgls_t *s, uint32_t up_seq);

/* The prompt is up: confirm_required went out, and a press confirms (now, or, after a hello took the prompt over
 * without it leaving the screen, a press begun after that hello's own confirm_required went out). The UI shows the pairing prompt while
 * this is true: from MGLS_EV_CONFIRM_ARMED until MGLS_EV_CONFIRMED, MGLS_EV_CONFIRM_TIMEOUT or
 * MGLS_EV_SESSION_ENDED (a takeover sends none of these). */
bool mgls_confirm_armed(const mgls_t *s);

/* A pairing session is in progress (pairing_ready sent, not yet provisioned
 * or ended). */
bool mgls_session_active(const mgls_t *s);

/* What a read of the TX characteristic returns: the last plaintext status,
 * or "encrypted_status". The length (not NUL-terminated). */
size_t mgls_read_status(const mgls_t *s, char *out, size_t cap);

/* Ends any session at once and gives the workspace back (wiped): before a
 * media stream needs the lent RAM (after a setup, once mgls_idle()), or at a
 * factory reset. A notification still queued is dropped, and with it a drop
 * that was to follow it. A lost record's drop and auth_failed's still come,
 * whatever the connections do: mgls_idle() stays false until they have. A
 * drop already set for the connection (after a record that didn't open, or
 * an unpaired that went out) comes while that connection stays the one
 * followed: another connection's write that takes the core cancels it. One
 * that belongs to the session it ends (after error_storage, or a timeout's
 * or a dismiss's status) ends with that session. */
void mgls_abort(mgls_t *s);

/* Advertising (contract 2): the manufacturer flags byte, and a whole Link
 * setup advertisement (Flags 0x06, the complete 128-bit service UUID,
 * manufacturer data FF FF <flags>): 26 bytes. Returns the length, or 0 if
 * cap < 26. */
uint8_t mgls_adv_flags(bool set_up);
size_t mgls_adv_build(uint8_t *out, size_t cap, bool set_up);

/* "MuseGadget-<model>-XXXXXX" (MGLS_NAME_PREFIX, then the last three
 * address bytes in uppercase hex), e.g. "MuseGadget-XN54-1A2B3C" (22
 * chars). Returns the length, or 0 if it doesn't fit (cap includes the
 * NUL). In a legacy scan response (31 bytes) the Complete Local Name element
 * takes 2 + length bytes, so the name can be at most 29 chars (a model of up
 * to 11 chars) and a 22-char name leaves 7 bytes for other elements. */
size_t mgls_format_name(char *out, size_t cap, const char *model, const uint8_t bd_addr[6]);

#if MGLS_ENABLE_WIFI
/* The Wi-Fi step's progress, with wifi_join()'s token, from the core's context; it goes out from the next
 * mgls_poll(). A token that isn't the running step's (an earlier join's or a scan's, or the session ended) is
 * ignored. */
void mgls_wifi_progress(mgls_t *s, uint32_t token, enum mgls_wifi_progress p);
/* As mgls_wifi_progress(MGLS_WIFI_FAILED), with the reason wifi_failed carries (protocols/README.md). */
void mgls_wifi_failed(mgls_t *s, uint32_t token, enum mgls_wifi_reason reason);

/* One network a scan heard. ssid: its name's bytes as the beacon carries them (ssid_len of them, no NUL needed);
 * secure: it asks for a password (false for an open or OWE network). */
typedef struct mgls_wifi_ap {
	const char *ssid;
	uint8_t ssid_len;
	int8_t rssi; /* dBm */
	bool secure;
} mgls_wifi_ap_t;

/* mgls_wifi_scan_result()'s failures. */
#define MGLS_E_STALE (-1) /* not the live scan (a newer one, the Wi-Fi step or the session's end made the token stale,
			   * or it was answered already): nothing changes */
#define MGLS_E_SEAL  (-3) /* the live scan, its token now spent, but its list couldn't be sealed: the session ends */

/* A wifi_scan's answer, with wifi_scan()'s token: the n networks heard, strongest first. The core writes them,
 * names escaped as JSON strings, into {"type":"wifi_scan_result","networks":[{"ssid":"..","rssi":-50,"secure":true},
 * ...]}, sent encrypted: in this order while the array fits MGLS_WIFI_SCAN_MAX bytes, leaving out a name
 * provision_v2 couldn't send back (empty, over 32 bytes, not UTF-8, or with a NUL byte). aps NULL or n 0: an empty
 * list. MGLS_OK queued (the scan is answered: its token is spent; if it then can't go out, notify() < 0, the session
 * ends); MGLS_AGAIN a notification is still going out (call again after the next mgls_poll()); MGLS_E_STALE or
 * MGLS_E_SEAL (above). */
int mgls_wifi_scan_result(mgls_t *s, uint32_t token, const mgls_wifi_ap_t *aps, size_t n);
#endif

#if defined(MGLS_ENABLE_SIMULATED_PRESS)
/* Bench builds only (a console ">pair.confirm", sent once "@pair.pending" shows the prompt is up): as
 * mgls_press_key(s, MGLS_KEY_OTHER, mgls_prompt_seq(s)). */
enum mgls_press mgls_simulated_press(mgls_t *s);
#endif

#if defined(MGLS_TEST_HOOKS)
/* Host tests: the next hello uses this P-256 private scalar. */
void mgls_test_set_ephemeral(const uint8_t priv[32]);
#endif

#ifdef __cplusplus
}
#endif

#endif
