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
 * The portable pieces of the gadget's Wi-Fi (no SDK headers; the host tests build them too): the record that holds
 * the saved networks and the Muse endpoints, its two-copy flash store, the saved networks (the ESP32 Home Link's
 * wifi_known.c: most recently joined first, best RSSI join), the reconnect backoff and the scan list.
 */
#ifndef MG_WIFI_CORE_H
#define MG_WIFI_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGW_SSID_MAX 32
#define MGW_PASS_MAX 64   /* a 63-char passphrase or a 64-hex-digit PSK */
#define MGW_USER_MAX 95
#define MGW_URL_MAX 255
#define MGW_NODE_MAX 32   /* MGLS_ID_MAX: the longest node id a set names */
#define MGW_VM_ID_MAX 64  /* provision_v2's preferred_vm_id: the shared Link setup core takes 1 to 64 bytes, and the
			   * ESP32 keeps its setup VM in setup_vm_id[65] */
#define MGW_VM_SESSION_ID_MAX 127   /* the id a VM session names: the ESP32 connects with vm_id[128] (app.c's
				     * connect_vm_target, vm_connect_params refusing a longer one, never cutting it) */

#define MGW_F_NETWORK 0x01u   /* ssid/pass hold a network to join */

/* The Muse endpoints when none is stored (the ESP32 SDK's defaults). */
#define MGW_DEFAULT_API_URL "https://api.muse.ai"
#define MGW_DEFAULT_NOISE_HOST "hatch.metaaivm.com"
#define MGW_KNOWN_MAX 8       /* saved networks (WIFI_KNOWN_MAX): the first (ssid/pass) and 7 others */

typedef struct {
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	uint8_t hidden;   /* joined by name; doesn't show in scans */
} mgw_net_t;

/* What a network asks of a join, saved with it (the ESP32's wifi_known_auth.h; provision_v2's "auth": "open",
 * "owe", "psk", "sae"). A network saved without one (UNKNOWN) takes it from its password: empty is open, else the
 * radio finds out. */
enum { MGW_AUTH_UNKNOWN = 0, MGW_AUTH_OPEN, MGW_AUTH_OWE, MGW_AUTH_PSK, MGW_AUTH_SAE, MGW_AUTH_UNSUPPORTED };
/* "open" ... "sae" -> MGW_AUTH_*; NULL is UNKNOWN, a name it doesn't know UNSUPPORTED. */
int mgw_auth_from_name(const char *name);
/* Whether a join of this kind can use this password: none for open or OWE, one for PSK or SAE, either for
 * UNKNOWN; UNSUPPORTED never. */
bool mgw_auth_fits(int auth, const char *pass);
/* What a join of a network saved with this kind and password asks of the access point: a password with no kind is
 * WPA2-Personal or better (PSK), never open; otherwise the kind (UNKNOWN with no password: whatever is open). */
int mgw_auth_floor(int auth, const char *pass);

/* ---- what scans heard of each name (protocols/README.md: a kind from the scans) ---- */
enum {
	MGW_HEARD_OPEN = 0x01,   /* an access point asking for nothing */
	MGW_HEARD_OWE = 0x02,
	MGW_HEARD_PSK = 0x04,    /* one asking for a password, not with WPA3 alone (WPA2, WPA2/WPA3, WPA, WEP ...) */
	MGW_HEARD_SAE = 0x08,    /* one asking for a password with WPA3 alone */
};
#define MGW_HEARD_MAX 32
typedef struct {
	struct {
		uint32_t crc;      /* the name's CRC-32; 0 with kinds 0: free */
		uint8_t kinds;     /* MGW_HEARD_* of every access point heard under it */
		uint32_t used;
	} e[MGW_HEARD_MAX];
	uint32_t clock;
} mgw_heard_t;
/* One access point heard under ssid (a hidden one, "", is left out): its kind joins the name's, which becomes the
 * most recent; beyond MGW_HEARD_MAX names the least recent goes. */
void mgw_heard_add(mgw_heard_t *h, const char *ssid, uint8_t kind);
/* The kinds heard under ssid (0: not heard). */
uint8_t mgw_heard_kinds(const mgw_heard_t *h, const char *ssid);
/* Whether every access point heard under the name asking for a password speaks WPA3 alone (at least one). */
bool mgw_heard_sae_only(uint8_t kinds);
/* Access point i of a scan for mgw_heard_scan(): its name and MGW_HEARD_* kind; false: none. */
typedef bool (*mgw_heard_get_fn)(void *ctx, int i, const char **ssid, uint8_t *kind);
#define MGW_HEARD_KEEP 12
#define MGW_HEARD_SCAN_MAX 256   /* names past these in one scan aren't added, but a kept name's kinds count them all */
/* A whole scan of n access points into the table. Each name's kinds over the scan are merged before it goes in, so
 * the table never keeps part of one scan's evidence for a name; the names in keep[] (up to MGW_HEARD_KEEP: the
 * saved networks, a setup's network) go in last, with every access point of theirs in the scan and what the table
 * held of them before, so a scan of more names than it holds evicts others first and never their evidence. */
void mgw_heard_scan(mgw_heard_t *h, mgw_heard_get_fn get, void *ctx, int n, const char *const *keep, int nkeep);
struct mgw_ap;
/* The setup list's secure flags (aps, n: a tidied scan list): a listed name is secure when any of the scan's
 * access points under it (all total of them, not only the listed ones) or the table's history asks for a password. */
void mgw_scan_secure(struct mgw_ap *aps, int n, const mgw_heard_t *h, mgw_heard_get_fn get, void *ctx, int total);

/* The kind a setup join takes when the app named none (protocols/README.md): saved, the kind the network is saved
 * with (MGW_AUTH_UNKNOWN: not saved, or saved without one); pass, the setup's password; heard, mgw_heard_kinds() of
 * its name. A password: PSK or SAE as saved, else SAE when the scans heard it WPA3 alone, else PSK (WPA2 or better,
 * never open). None: OWE as saved; refused when it is saved as secured or an access point under the name isn't open
 * (asks for a password, or is OWE: this gadget doesn't offer OWE) (MGW_KIND_SECURED), or nothing under it was heard
 * (MGW_KIND_NOT_HEARD); else OPEN. */
#define MGW_KIND_SECURED (-1)
#define MGW_KIND_NOT_HEARD (-2)
int mgw_kind_for(int saved, const char *pass, uint8_t heard);

/* What the gadget remembers. Strings are NUL-terminated; an empty one is absent. The first saved network is
 * ssid/pass (as in version 1, so code that knows one network still finds it); the rest, most recently joined
 * first, are others[]. */
typedef struct {
	uint8_t flags;
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	char username[MGW_USER_MAX + 1];
	char api_url[MGW_URL_MAX + 1];
	char api_url_v2[MGW_URL_MAX + 1];
	char noise_host[MGW_URL_MAX + 1];
	uint8_t bssid[6];   /* the access point last joined (a hint; zero: none) */
	uint8_t channel;
	/* version 2 */
	uint8_t hidden;     /* the first network's */
	uint8_t others_n;
	mgw_net_t others[MGW_KNOWN_MAX - 1];
	/* version 3 */
	uint8_t auth[MGW_KNOWN_MAX];   /* each saved network's MGW_AUTH_*: [0] the first's, [i] others[i - 1]'s */
	/* version 4 (version 6: one byte longer) */
	char node_id[MGW_NODE_MAX + 1];   /* the node id the setup's set names, its tokens' device_id ("": not recorded) */
	/* version 5 */
	char preferred_vm[MGW_VM_ID_MAX + 1];   /* the VM the phone was on at setup (preferred_vm_id; "": none) */
	/* version 7: a re-setup's network on trial (mgw_trial_begin) */
	uint8_t trial;                          /* 1: trial_ssid is on trial */
	uint8_t trial_joins;                    /* its joins without a Muse answer, across restarts */
	char trial_ssid[MGW_SSID_MAX + 1];
	uint8_t before_n;                       /* the saved networks before it, before[0] first */
	mgw_net_t before[MGW_KNOWN_MAX];
	uint8_t before_auth[MGW_KNOWN_MAX];
	/* version 8 */
	uint8_t trial_owed;                     /* 1: its revert is decided and owed (a power cut can't undo it) */
} mgw_rec_t;

/* The record in flash: newer valid copy wins (serial arithmetic on seq). Older copies still load: version 1's record
 * (one network) is this one's up to channel, version 2's up to auth, version 3's up to node_id, version 4's up to
 * preferred_vm with a node id one byte shorter, version 5's is version 4's with preferred_vm after, version 6's is
 * this one's up to trial, and version 7's up to trial_owed; the fields an older copy lacks are zero, and the next save
 * writes version 8. */
#define MGW_MAGIC 0x3157474Du   /* "MGW1" */
#define MGW_VERSION 8
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;       /* sizeof(mgw_flash_t) */
	uint16_t version;
	mgw_rec_t rec;
	uint32_t crc;       /* CRC-32 (IEEE) of everything above */
} mgw_flash_t;

/* Flash access for the two copies, one 4 KiB sector each. */
typedef struct {
	void *ctx;
	uint32_t addr[2];
	int (*erase)(void *ctx, uint32_t addr);   /* the sector at addr */
	int (*write)(void *ctx, uint32_t addr, const void *data, uint32_t len);
	int (*read)(void *ctx, uint32_t addr, void *data, uint32_t len);
} mgw_flash_ops_t;

typedef struct {
	const mgw_flash_ops_t *f;
	int8_t cur;    /* the copy with the newest valid record, -1 none */
	int8_t prev;   /* the copy current before the last save (mgw_store_undo), -1 none */
	bool partial;  /* a copy couldn't be read at the last scan (it may hold the newest record): saves read both again
			* first, and wait until they read */
	uint32_t seq;
} mgw_store_t;

uint32_t mgw_crc32(const void *data, size_t len);

/* Finds the newest valid copy and copies its record to out (zeroed when none). 0 found, 1 none, < 0 read
 * error (as none). st->partial: a copy couldn't be read. */
int mgw_store_load(mgw_store_t *st, const mgw_flash_ops_t *f, mgw_rec_t *out);
/* Writes r to the copy that isn't current and reads it back; the current one stays untouched, so a failed or torn
 * write leaves the old record. 0 once it reads back; < 0 too while a copy can't be read (st->partial). */
int mgw_store_save(mgw_store_t *st, const mgw_rec_t *r);
/* Takes the last save back (a Link setup commit that failed after it): clears the copy it wrote, read back and zeroed
 * as mgw_store_erase clears one, so the copy before it is the newest again. 0, or < 0 if the copy didn't read back
 * clean (the saved record may stay, and stays current). */
int mgw_store_undo(mgw_store_t *st);
/* Erases both copies, each read back (an erase's result isn't taken: the Beken SDK's reports success unchecked) and
 * programmed to zeros when anything of a record is left. 0 only once both read back clean (erased or zeroed), the
 * store empty; < 0 otherwise, a copy possibly still holding its record, and the store as the copies left read (a later
 * save numbers above any survivor). */
int mgw_store_erase(mgw_store_t *st);

/* A network name and passphrase the radio can take: 1-32 bytes; empty (open) or 8-63 chars or 64 hex digits. */
bool mgw_ssid_ok(const char *ssid);
bool mgw_pass_ok(const char *pass);
/* ...for a network of this kind: SAE takes any 1-64 characters (WPA3 has no WPA2 passphrase rule; the SAE-only patch
 * passes it as it is, and the ESP32 takes them too); any other kind, a password with no kind included (PSK), as
 * mgw_pass_ok. */
bool mgw_pass_ok_for(int auth, const char *pass);

/* ---- the saved networks (wifi_known.c) ---- */
struct mgw_ap;
int mgw_known_count(const mgw_rec_t *r);
/* Network i (0: the first, most recently joined); false past the end. */
bool mgw_known_get(const mgw_rec_t *r, int i, mgw_net_t *out);
/* Network i's MGW_AUTH_* (UNKNOWN past the end). */
int mgw_known_auth(const mgw_rec_t *r, int i);
/* Its index, or -1. */
int mgw_known_find(const mgw_rec_t *r, const char *ssid);
/* The kind a saved network asks of a join: its saved kind with mgw_auth_floor() on its saved password (a record
 * from before kinds, or a console join, saved with a password is PSK); MGW_AUTH_UNKNOWN when it isn't saved. */
int mgw_known_kind(const mgw_rec_t *r, const char *ssid);
/* Puts a network first, adding it or moving it up (with this password), and drops the oldest beyond
 * MGW_KNOWN_MAX. hidden: 1 or 0 sets the flag, -1 keeps the saved one (0 for a new network); auth: an MGW_AUTH_*
 * sets it, -1 keeps the saved one (UNKNOWN for a new network). The access point hint (bssid, channel) belonged to
 * the old first and is cleared whenever another network becomes first. false: the name, the password or the kind
 * isn't one the radio takes, or the password doesn't fit the kind (nothing changed). */
bool mgw_known_remember(mgw_rec_t *r, const char *ssid, const char *pass, int hidden, int auth);
/* Forgets one network; if it was first, the next takes its place; a trial of it ends (nothing comes back), unless its
 * revert is owed (that still comes). false: not saved. */
bool mgw_known_forget(mgw_rec_t *r, const char *ssid);
void mgw_known_forget_all(mgw_rec_t *r);   /* a trial ends with them */
/* The join's choice (the ESP32 app.c join_saved_networks): among the access points of a tidied scan, the strongest that is a
 * saved network not yet tried (tried[k] by saved index; NULL: none tried). Its saved index, or -1. */
int mgw_known_best(const mgw_rec_t *r, const struct mgw_ap *aps, int n, const bool *tried);
/* The next one to try by name when no scan shows a saved network: the first hidden one not tried, else -1. */
int mgw_known_next_hidden(const mgw_rec_t *r, const bool *tried);

/* A "psk" network's join rises to "sae" (held to WPA3, saved as "sae" once that join is up) where the scans heard
 * every access point asking for a password under its name speak WPA3 alone (protocols/README.md): kind is its
 * mgw_auth_floor(), heard its mgw_heard_kinds(). */
bool mgw_rise_to_sae(int kind, uint8_t heard);

/* ---- a re-setup's trial (protocols/README.md) ----
 * The network a re-setup saves is on trial: kept once Muse answers over it, else, after 2 minutes on it without an
 * answer (added up since the gadget started) or more than 5 joins of it without one (counted across restarts), the
 * networks saved before it come back. Until the gadget has been on it, nothing is decided. */
#define MGW_TRIAL_MS 120000u
#define MGW_TRIAL_JOINS 5
/* r, the record a re-setup's commit is about to save (its network first), goes on trial against old, the record it
 * replaces: old's saved networks are the ones to come back to (old itself on trial: the ones before that trial).
 * false, no trial: none were saved, or the first network is old's first as it was. */
bool mgw_trial_begin(mgw_rec_t *r, const mgw_rec_t *old);
/* Muse answered over it: kept, the trial over. */
void mgw_trial_keep(mgw_rec_t *r);
/* The networks saved before it come back, the trial over and nothing owed (the endpoints, node id and preferred VM
 * stay). */
void mgw_trial_revert(mgw_rec_t *r);
/* A setup's commit's networks into r (the record now, about to be saved): an owed revert first (the networks before
 * that trial back), then its network first among the saved ones (mgw_known_remember's hidden and auth), then, for a
 * re-setup, on trial against what that left (mgw_trial_begin; *began), and for a first setup, no trial at all and
 * nothing owed: its network is kept. false: the network doesn't fit (nothing but the owed revert done). */
bool mgw_setup_networks(mgw_rec_t *r, const char *ssid, const char *pass, int hidden, int auth, bool resetup,
			bool *began);
/* Whether a trial is due to go back: on_ms on it since the gadget started, joins of it so far. */
bool mgw_trial_due(uint32_t on_ms, uint8_t joins);

/* ---- a re-setup's trial at run time (the Wi-Fi task's) ----
 * What the record doesn't keep: the time on the trial network since the gadget started, the links on it whose Muse
 * answers keep it, and a decision whose save failed. Times are a raw millisecond clock (0 is a time like any other). */
#define MGW_TRIAL_LINKS 4
#define MGW_TRIAL_RETRY_MS 60000u
typedef struct {
	uint32_t gen;                       /* the trial it tracks (the board's number for a record's trial; 0: none) */
	bool up;                            /* on the trial network since up_at */
	uint32_t up_at;
	uint32_t on_ms;                     /* on it before that */
	uint32_t links[MGW_TRIAL_LINKS];    /* the last links on it, newest first (0: none) */
	bool pending;                       /* a decision whose save failed: tried again at retry_at */
	bool pending_keep;
	uint32_t retry_at;
} mgw_trial_rt_t;
enum { MGW_TRIAL_NONE = 0, MGW_TRIAL_KEEP, MGW_TRIAL_REVERT };
/* The trial the record holds now is gen (0: none): when cur tracks another, it is set aside in prev (its time
 * stopped) and cur starts afresh for gen, or takes prev back when prev is gen's (a re-setup that saved a new trial
 * and was taken back: the earlier trial's links, time and pending decision, not the new one's). So nothing tracked
 * for one trial (its links' answers, a pending decision) ever decides another. */
void mgw_trial_rt_sync(mgw_trial_rt_t *cur, mgw_trial_rt_t *prev, uint32_t gen, uint32_t now);
/* A link came up (link: its number, never 0), on the trial network or not. */
void mgw_trial_rt_link(mgw_trial_rt_t *t, uint32_t link, bool on_trial, uint32_t now);
/* The link went down. */
void mgw_trial_rt_down(mgw_trial_rt_t *t, uint32_t now);
/* Its time on the trial network so far. */
uint32_t mgw_trial_rt_on_ms(const mgw_trial_rt_t *t, uint32_t now);
/* What to do now: answer, the link a Muse answer came over (0: none, a tick or a join); joins and owed, the record's.
 * REVERT at once when its revert is owed (no answer keeps it), else KEEP once Muse answered over a link to it,
 * REVERT once it is due (mgw_trial_due), else NONE. A decision whose save failed holds: the same one again at its
 * deadline, nothing else before it (no answer keeps a revert, no expiry reverts a keep). */
int mgw_trial_rt_decide(mgw_trial_rt_t *t, uint32_t now, uint8_t joins, bool owed, uint32_t answer);
/* Whether link is one of its links (a Muse answer over it keeps the trial). */
bool mgw_trial_rt_has_link(const mgw_trial_rt_t *t, uint32_t link);
/* As mgw_trial_rt_decide for a Muse answer already matched to one of its links (a keep it earned while a setup join
 * ran): REVERT when its revert is owed, a pending decision as it stands, else KEEP. */
int mgw_trial_rt_earned(mgw_trial_rt_t *t, uint32_t now, bool owed);
/* A decision's save: done (saved: the trial is over, everything reset) or failed (tried again a minute later). */
void mgw_trial_rt_done(mgw_trial_rt_t *t, int decision, bool saved, uint32_t now);

/* The wait before reconnect attempt n+1 after n failures in a row (n >= 1): 1, 2, 4 ... 32 s, then 60 s. */
uint32_t mgw_backoff_ms(uint32_t failures);

/* One access point from a scan. */
typedef struct mgw_ap {
	char ssid[MGW_SSID_MAX + 1];
	int8_t rssi;
	bool secure;   /* asks for a password (an OWE one doesn't) */
} mgw_ap_t;

/* A scan's list tidied in place: one entry per name (its strongest access point's RSSI, secure when any of them
 * asks for a password), hidden names dropped, strongest first. Returns how many are left. */
int mgw_scan_tidy(mgw_ap_t *aps, int n);

#ifdef __cplusplus
}
#endif

#endif
