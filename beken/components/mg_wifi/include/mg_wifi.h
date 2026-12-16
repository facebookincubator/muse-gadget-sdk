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
 * Wi-Fi for Muse Gadgets on the BK7258 (AIT1): the networks Link setup gives the gadget (or the console in an
 * automation build), with the Muse endpoints that came in the same setup, kept joined with backoff. Up to 8
 * networks are remembered, most recently joined first (the ESP32 Home Link's wifi_known.c), in two usr_config
 * sectors (mg_wifi_core.h); when the first can't be joined, the strongest other one a scan shows is (best RSSI),
 * then any hidden one by name. Then the gadget's own session to its Muse VM over that network (mg_wifi_link.c) and
 * the downloads its commands make (mg_wifi_https.c). Runs its own tasks; every call is safe from any task.
 */
#ifndef MG_WIFI_H
#define MG_WIFI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mg_wifi_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	MG_WIFI_OFF = 0,     /* not started (SAFE mode) */
	MG_WIFI_NO_NETWORK,  /* nothing to join */
	MG_WIFI_JOINING,     /* an attempt is running: association, then the address */
	MG_WIFI_WAITING,     /* the last attempt failed or the link dropped: the next one is scheduled */
	MG_WIFI_UP,          /* joined, with an address */
} mg_wifi_state_t;

typedef struct {
	mg_wifi_state_t state;
	bool trial;           /* a Link setup network is being tried (not yet stored) */
	bool stored;          /* a network is stored */
	uint8_t known;        /* networks stored (MGW_KNOWN_MAX at most) */
	bool endpoints;       /* Muse endpoints are stored */
	char ssid[MGW_SSID_MAX + 1];   /* the network joined or being joined */
	int rssi;             /* dBm, while up */
	uint8_t channel;
	char ip[16], gw[16], dns[16];
	uint32_t up_ms;       /* how long the link has been up */
	uint32_t next_ms;     /* WAITING: until the next attempt */
	uint32_t failures;    /* failed attempts in a row */
	uint32_t drops;       /* links lost since the boot */
	int last_reason;      /* the last disconnect's reason code (the SDK's wifi_err_reason_t), 0 none */
} mg_wifi_status_t;

/* What a Link setup join came to (mg_wifi_ops_t.setup_result): joined, or why not, for wifi_failed's reason, from
 * the last attempt's disconnect reason (FAILED when it doesn't say). */
enum {
	MG_WIFI_SETUP_JOINED = 1,
	MG_WIFI_SETUP_FAILED,                 /* the reason isn't known */
	MG_WIFI_SETUP_NOT_FOUND,              /* no access point with that name answered */
	MG_WIFI_SETUP_WRONG_PASSWORD,         /* the authentication or the four-way handshake failed */
	MG_WIFI_SETUP_NO_IP,                  /* joined, but DHCP gave no address */
	MG_WIFI_SETUP_TIMEOUT,                /* no outcome within the attempt's or the setup's time */
	MG_WIFI_SETUP_UNSUPPORTED_SECURITY,   /* the network's ciphers or key management aren't ones the radio takes */
};

typedef struct {
	/* Flash for the record: two sectors of the gadget store (usr_config 7 and 8). */
	mgw_flash_ops_t flash;
	/* The state or the link changed (from the Wi-Fi task; keep it short). */
	void (*changed)(const mg_wifi_status_t *st);
	/* A Link setup join's outcome for token, and a Link setup scan's networks array for token (from the Wi-Fi
	 * task). May be NULL. */
	void (*setup_result)(uint8_t token, int result);
	void (*scan_result)(uint8_t token, const mgw_ap_t *aps, int n);
	/* True while a voice turn streams: a background reconnect (and its scan) waits a little. May be NULL. */
	bool (*busy)(void);
	/* The gadget is set up (Link setup stored its tokens); its device access token into out (NUL-terminated),
	 * returning its length or < 0; secure random bytes (0 on success). */
	bool (*set_up)(void);
	/* The setup the gadget holds: a number that changes, under the store's lock, whenever a setup commits or the
	 * gadget is unpaired, and stays across token refreshes. The VM session is bound to the one it started under: a
	 * re-setup or a Forget ends it. May be NULL (the session then ends only when the gadget isn't set up). */
	uint32_t (*setup_gen)(void);
	int (*access_token)(char *out, size_t cap);
	int (*random)(uint8_t *out, size_t n);
	/* The device token refresh: the node id the stored set names (its length, or < 0 none: no refresh, and the VM
	 * session doesn't run; -2 when a set was read and names none, -1 when none can be read or proves itself; the
	 * refresh's device_id is the one saved with the setup's record, this only when none is saved), the stored pair
	 * (NUL-terminated; 0, or < 0 none), a new pair into the Link setup store with its access_expires_at (unix
	 * seconds, 0 not known) in place of the pair whose refresh token is replaces, in one step under the store's
	 * lock (0 stored, 1 the store holds another pair now: nothing stored, < 0 failed), the SDK token if one is
	 * stored (its length, 0 none). */
	int (*node_id)(char *out, size_t cap);
	int (*read_pair)(char *access, size_t acap, char *refresh, size_t rcap);
	int (*store_pair)(const char *access, const char *refresh, uint64_t expires_at, const char *replaces);
	int (*sdk_token)(char *out, size_t cap);
	/* The refresh endpoint refused the pair whose refresh token is refresh for good (HTTP 401 to the refresh a
	 * refusal asked for, sent with the node id saved with the setup, as the ESP32 treats it): unpair as Link setup's
	 * erase does (every saved network too; the eyes show the gadget isn't set up), only if the store still holds that
	 * pair, compared and erased in one step under the store's lock. 0 unpaired (or recorded: it finishes on its own), 1
	 * the store holds another pair now (nothing erased), 2 a Link setup session is open (nothing erased now: the
	 * refusal settles after it), < 0 failed. May be NULL (nothing is erased). */
	int (*revoke_pair)(const char *refresh);
	/* A Link setup session is open: Muse isn't asked with the stored pair (fetch_vms, the token refresh) until it
	 * ends, as a re-setup's app revokes that pair once it has the new one. May be NULL (none ever is). */
	bool (*setup_open)(void);
	/* The setup state couldn't be read (unknown: neither set up nor unset): no Wi-Fi trial verdict or accounting
	 * runs until it reads. May be NULL (always readable). */
	bool (*setup_unknown)(void);
	/* The setup owner lock (recursive; nests outside the Wi-Fi record mutex): held from a fresh setup_unknown()
	 * check through a trial verdict's or join count's record change and save, and released before any radio work.
	 * May be NULL. */
	void (*owner_lock)(void);
	void (*owner_unlock)(void);
	/* The gadget's clock (unix seconds, 0 not set), and a message for the command path's worker (wake it:
	 * components/mg_cmd runs the VM session over Wi-Fi). */
	uint64_t (*unix_now)(void);
	void (*kick)(void);
	/* The gadget runs in SAFE mode: no home-network tunnel. May be NULL. */
	bool (*safe)(void);
} mg_wifi_ops_t;

/* Loads the record, without the radio: from here on the record's calls work (mg_wifi_save, mg_wifi_save_undo, the
 * forgets, mg_wifi_known, mg_wifi_setup_node_id, mg_wifi_endpoints), in SAFE mode too. ops must stay valid. 0 on
 * success (again, nothing); -1 no memory; -2 neither copy could be read as a record (one unreadable may hold it):
 * not loaded, and a later call reads again. */
int mg_wifi_load(const mg_wifi_ops_t *ops);
/* Loads the record (mg_wifi_load) and joins the stored network. ops must stay valid. 0 on success. */
int mg_wifi_start(const mg_wifi_ops_t *ops);
bool mg_wifi_started(void);

/* Link setup's Wi-Fi step: try this network now (the stored ones stay stored); auth: MGW_AUTH_* (provision_v2's
 * "auth", mgw_auth_from_name()). Without one (UNKNOWN) the join scans first and takes the kind mgw_kind_for() gives
 * (a password: never below PSK; none: only a name the scans heard open), or fails (NOT_FOUND, UNSUPPORTED_SECURITY).
 * The outcome comes through ops->setup_result. 0: started. */
int mg_wifi_setup_join(uint8_t token, const char *ssid, const char *pass, int auth);
/* The setup session ended: adopt (its commit stored the network: keep it) or not (back to the stored ones). */
void mg_wifi_setup_end(bool adopt);
/* A scan for Link setup (token: its tidied list, strongest first, comes through ops->scan_result) or the console (token < 0: the
 * list is logged). 0: started. */
int mg_wifi_scan(int token);

/* Stores the record in Link setup's commit: a network first among the saved ones (ssid NULL: none), the Muse
 * endpoints (NULL or "": none; only the ones the Muse app sends, as the ESP32's muse_server_hosts.h checks: -3
 * otherwise), the VM the phone was on (NULL or "": the one saved before is erased) and the node id the committed set
 * names, the old record kept until this one reads back. Runs in the caller's context. 0 once durable. */
typedef struct {
	const char *ssid, *pass;
	int auth;   /* MGW_AUTH_* (UNKNOWN: the kind the setup's join took, else as that join would take it) */
	bool trial; /* a re-setup: its network on trial against the ones saved before (mgw_trial_begin) */
	const char *username, *api_url;   /* not kept: nothing reads them */
	const char *node_id;              /* the id the set this commit stores names (NULL: none), saved with the record */
	const char *api_url_v2, *noise_host;
	const char *preferred_vm_id;      /* provision_v2's: fetch_vms picks it while it lists it (mg_wifi_muse.c) */
} mg_wifi_save_t;
int mg_wifi_save(const mg_wifi_save_t *s);
/* Takes the last mg_wifi_save back (the Link setup commit after it failed): the record it replaced is current again,
 * even when another save came after it (then written again). 0 only once a fresh read of both copies picks a record
 * identical to the one replaced, none when there was none; < 0 otherwise (the commit keeps its journal), the record
 * replaced kept and the record in RAM what the flash holds. */
int mg_wifi_save_undo(void);
/* The console's `wifi join` (automation builds): a network first among the saved ones, joined now. The password is
 * never logged. 0 once stored. */
int mg_wifi_set_network(const char *ssid, const char *pass);
/* Forgets every saved network and a trial's records (the Muse endpoints and the setup's preferred VM stay, as on the
 * ESP32: they're the setup's) and leaves the network it is on, joining none: a save that doesn't take drops them from
 * what the task joins all the same (the caller saves again). 0 once stored. */
int mg_wifi_forget(void);
/* An unpair is under way (on, from its record until it's done; Link setup, mg_bk_setup.c): the station leaves the
 * network it is on, a setup join ends, and nothing is joined, whatever the record holds and whatever its saves do,
 * until it's released. Any task. */
void mg_wifi_hold(bool on);
/* Forgets one saved network (the next one takes the first's place). 0, 1 not saved, < 0 failed. */
int mg_wifi_forget_network(const char *ssid);
/* The saved networks' names, most recently joined first (no passwords): how many (at most max). hidden may be
 * NULL. */
int mg_wifi_known(char (*names)[MGW_SSID_MAX + 1], bool *hidden, int max);
/* How many networks the record saves; < 0 before mg_wifi_load. */
int mg_wifi_known_count(void);
/* Forgets the Muse endpoints, the setup's preferred VM and its node id, the networks as they are (Link setup's
 * unpaired event; an unpair's own steps clear the whole record, mg_wifi_clear_record). */
int mg_wifi_forget_endpoints(void);
/* An unpair's last step on the record, and its networks step's fallback when the forget's save doesn't take: both
 * copies cleared, each read back and zeroed where anything is left (mgw_store_erase), whatever the load found, a torn
 * copy too; the record in RAM, and the one a setup's save replaced, emptied either way. 0 once both read back clean,
 * < 0 not yet (the next mg_wifi_forget writes again). */
int mg_wifi_clear_record(void);
/* The node id the setup offered, saved with its record (mg_wifi_save): true with it in out; false when none is
 * recorded (a setup saved by an image that didn't keep it, or none). */
bool mg_wifi_setup_node_id(char *out, size_t cap);

void mg_wifi_status(mg_wifi_status_t *out);
/* The Muse endpoints in use (copies): a stored one only when it is one the Muse app sends (as the ESP32's
 * muse_server_hosts.h checks), else the default (api.muse.ai, hatch.metaaivm.com). */
void mg_wifi_endpoints(char *noise_host, size_t nh_cap, char *api_url_v2, size_t api_cap);
const char *mg_wifi_state_name(mg_wifi_state_t st);

/* ---- The Muse account API over this Wi-Fi (mg_wifi_muse.c) ---- */
enum { MG_MUSE_NOT_TRIED = 0, MG_MUSE_ASKING, MG_MUSE_OK, MG_MUSE_AUTH_REFUSED, MG_MUSE_FAILED, MG_MUSE_NO_SETUP,
       MG_MUSE_WAITING /* a Link setup session is open: not asked */ };
typedef struct {
	int state;            /* MG_MUSE_* */
	int http;             /* the last HTTP status, 0 none */
	int vms;              /* VMs in the account's list */
	char vm_name[48];     /* the VM picked: the setup's preferred one, else the default, else the first */
	char vm_id[MGW_VM_SESSION_ID_MAX + 1];
	bool vm_token;        /* its auth token came (kept for the session, never logged) */
	uint32_t at_ms;       /* when the state was set (rtos_get_time) */
	char note[64];
	/* the device token refresh */
	uint32_t refreshes, refresh_refused, refresh_failed;
	int refresh_last;     /* the last refresh's result (mg_wifi_refresh_result_name), -1 none */
	uint32_t refresh_ago_ms;
} mg_wifi_muse_t;
/* GET {api_url_v2}/fetch_vms with the device token now (its own task). 0: started. Also runs by itself once
 * Wi-Fi is up on a set-up gadget (at most once a minute). */
int mg_wifi_muse_check(void);
void mg_wifi_muse_status(mg_wifi_muse_t *out);
const char *mg_wifi_muse_state_name(int st);
/* Refreshes the device token pair now (its own task; at most once a minute). 0: started. */
int mg_wifi_muse_refresh(void);
const char *mg_wifi_refresh_result_name(int r);

/* ---- The gadget's own session to its Muse VM (mg_wifi_link.c) ---- */
typedef struct {
	bool enabled;         /* on unless `wifi link off` (this boot) */
	int phase;            /* enum mgl_phase: 0 idle, 1 upgrading, 2 handshaking, 3 up */
	char host[64];        /* the Noise host */
	char vm_name[48];
	uint32_t up_ms;       /* how long the Noise session has been up */
	uint32_t next_ms;     /* idle: until the next try */
	uint32_t attempts, sessions;   /* tries since the boot; sessions that came up */
	int last_result;      /* enum mgl_result of the last session, -1 none */
	char why[80];         /* how the last one ended, or what's wrong now */
	uint32_t msgs_in, msgs_out, pings, pongs;
} mg_wifi_link_t;
void mg_wifi_link_status(mg_wifi_link_t *out);
/* Starts the session task (mg_wifi_start does). */
int mg_wifi_link_start(void);
/* On (the default) or off for this boot; off ends a running session. */
void mg_wifi_link_enable(bool on);

/* The command path's Wi-Fi carrier (components/mg_cmd, mgc_carrier_t): the VM session's id while the Noise session
 * is up (0: none), whole messages each way (never blocking; a message longer than take's cap is dropped), and its end
 * from that side. */
#define MG_WIFI_VM_MAX_MESSAGE (9 * 1024)   /* MGN_RAW_MAX */
uint32_t mg_wifi_vm_session(void);
size_t mg_wifi_vm_room(void);
bool mg_wifi_vm_send(uint32_t sid, const uint8_t *msg, size_t len);
uint32_t mg_wifi_vm_next_len(uint32_t sid);
size_t mg_wifi_vm_take(uint32_t sid, uint8_t *out, size_t cap);
void mg_wifi_vm_end(uint32_t sid);
/* The command path's link.register took (no error, status "registered") on that session, or not: the tunnel may
 * open. */
void mg_wifi_vm_registered(uint32_t sid, bool acked);

/* ---- A streaming HTTPS GET (mg_wifi_https.c, bench builds): downloads from wherever a URL points (ota.url) ---- */
typedef struct {
	void *ctx;
	const char *user_agent;
	uint32_t timeout_ms;   /* each connect and read */
	bool allow_http;       /* CONFIG_MG_AUTOMATION builds only: take http:// URLs (and redirects to them) too */
	/* The final response's head: its status and Content-Length (-1 none). < 0 stops (returned as is). */
	int (*head)(void *ctx, int status, long length);
	/* Body bytes in order. < 0 stops (returned as is). */
	int (*body)(void *ctx, const uint8_t *data, size_t n);
	/* rtos_get_time() by which the final head must be in, every redirect's connect and head included (each wait
	 * takes at most what's left); 0 none. */
	uint32_t head_deadline;
	/* rtos_get_time() by which the whole GET ends, the body included: every connect, handshake, write and read on
	 * its connections ends by it, whatever bytes keep coming (0 none: each read waits timeout_ms). */
	uint32_t deadline;
} mg_wifi_get_t;
/* GET url (https, or http with allow_http) with the public roots, up to 3 redirects: 0 when the whole body came, a hook's
 * value when one stopped it, -1 otherwise (why says it; never the URL's query). Blocks: call it from a task. */
int mg_wifi_https_get(const char *url, const mg_wifi_get_t *g, char *why, size_t why_cap);

/* ---- A host's IPv4 address (mg_wifi_tls.c), for every connection the gadget makes by name ---- */
/* lwIP's resolver, asked without blocking and waited for a slice at a time while left(ctx) gives time (ms; 0: a
 * deadline passed or the caller stopped), so the lookup ends by the caller's deadline whatever lwIP's own retries; a
 * lookup given up on is retired (its late answer finds nothing to write). Any task, several at once. 0 with *ipv4 (in
 * network order), -1 the name has no address (or no DNS server is set), -2 out of time, -3 no memory. */
int mg_wifi_resolve(const char *host, uint32_t *ipv4, uint32_t (*left)(void *ctx), void *ctx);

/* ---- The home-network tunnel (mg_wifi_tunnel.c, link/mg_tunnel_core.c) ---- */
typedef struct {
	bool started;         /* the netif exists (after the first session; never in SAFE mode) */
	bool connected;       /* its stream is open on the session */
	uint32_t opens, downs, batches_in, batches_out, pings, pongs, timeouts;
	uint32_t rx_pkts, rx_bytes, tx_pkts, tx_bytes, tx_dropped, rx_dropped;
} mg_wifi_tunnel_t;
void mg_wifi_tunnel_status(mg_wifi_tunnel_t *out);
/* The setup's owner changed (setup_gen has moved on), under the owner's lock: returns once no tunnel batch is being
 * handed to the session, none queued for a former owner is left in the tunnel's queue, and the packet of an inbound
 * batch being handed into lwIP (ip4_input, NAPT's forward) is through. Never call it holding lwIP's core lock, or from
 * the tunnel's packet handler on the link task: it waits for that handoff. */
void mg_wifi_owner_changed(void);

#ifdef __cplusplus
}
#endif

#endif
