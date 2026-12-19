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
 * test_bk: the board's Wi-Fi task (mg_wifi_bk.c, included whole) over a simulated station and flash: Link setup's
 * joins and their kind lookups, a re-setup's trial from its commit through its links, ticks and Muse answers (a start
 * in the tick it began, a failed save, an answer queued before the adopt, an owed revert at boot), a first setup over
 * a trial, and the link a Muse answer is credited to. The task isn't started: each round pops its queue, takes Link
 * setup's request and ticks, as task() does. `test_bk boot` runs the boot case in a fresh process. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../mg_wifi_bk.c"

static int fails, checks;
#define CHECK(c, what)                                                        \
	do {                                                                  \
		checks++;                                                     \
		if (!(c)) {                                                   \
			fails++;                                              \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                             \
	} while (0)

void host_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (getenv("V")) {
		vprintf(fmt, ap);
	}
	va_end(ap);
}

/* ---- one task: the OS layer, a queue of messages and a clock the test sets ---- */
struct host_mutex {
	int held;
};
struct host_queue {
	msg_t m[64];
	int head, n;
};
static uint32_t T = 1000;

bk_err_t rtos_init_mutex(beken_mutex_t *m)
{
	*m = calloc(1, sizeof(**m));
	return *m ? BK_OK : BK_FAIL;
}

bk_err_t rtos_lock_mutex(beken_mutex_t *m)
{
	CHECK(!(*m)->held++, "the record's lock isn't taken twice");
	return BK_OK;
}

bk_err_t rtos_unlock_mutex(beken_mutex_t *m)
{
	(*m)->held--;
	return BK_OK;
}

bk_err_t rtos_init_queue(beken_queue_t *q, const char *name, uint32_t size, int n)
{
	(void)name, (void)size, (void)n;
	*q = calloc(1, sizeof(**q));
	return *q ? BK_OK : BK_FAIL;
}

bk_err_t rtos_push_to_queue(beken_queue_t *q, void *msg, uint32_t ms)
{
	(void)ms;
	if ((*q)->n == 64) {
		return BK_FAIL;
	}
	memcpy(&(*q)->m[((*q)->head + (*q)->n++) % 64], msg, sizeof(msg_t));
	return BK_OK;
}

bk_err_t rtos_pop_from_queue(beken_queue_t *q, void *msg, uint32_t ms)
{
	(void)ms;
	if (!(*q)->n) {
		return BK_FAIL;
	}
	memcpy(msg, &(*q)->m[(*q)->head], sizeof(msg_t));
	(*q)->head = ((*q)->head + 1) % 64;
	(*q)->n--;
	return BK_OK;
}

bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg)
{
	(void)t, (void)prio, (void)name, (void)fn, (void)stack, (void)arg;
	return BK_FAIL;
}

void rtos_delay_milliseconds(uint32_t ms)
{
	T += ms;
}

uint32_t rtos_get_time(void)
{
	return T;
}

/* ---- the station: the last config, what it's linked to, and a scan's access points ---- */
static int owner_held;
static struct {
	wifi_sta_config_t cfg;
	bool started;
	wifi_link_status_t link;
	bool ip;
	wifi_scan_ap_info_t aps[8];
	int naps;
	bool scan_refused;
	int joins;
} R;

bk_err_t bk_event_register_cb(event_module_t m, int id, event_cb_t cb, void *arg)
{
	(void)m, (void)id, (void)cb, (void)arg;
	return BK_ERR_EVENT_CB_EXIST;   /* the drain's barrier: in */
}

bk_err_t bk_wifi_sta_set_config(const wifi_sta_config_t *c)
{
	R.cfg = *c;
	return BK_OK;
}

bk_err_t bk_wifi_sta_start(void)
{
	CHECK(!owner_held, "no radio start under owner lock");
	R.started = true;
	R.joins++;
	memset(&R.link, 0, sizeof(R.link));
	R.ip = false;
	return BK_OK;
}

bk_err_t bk_wifi_sta_stop(void)
{
	CHECK(!owner_held, "no radio stop under owner lock");
	R.started = false;
	memset(&R.link, 0, sizeof(R.link));
	R.ip = false;
	return BK_OK;
}

bool wifi_sta_is_started(void)
{
	return R.started;
}

int host_wlan_add_netif(uint8_t *mac)
{
	(void)mac;
	return 0;
}

bk_err_t bk_wifi_sta_get_link_status(wifi_link_status_t *ls)
{
	*ls = R.link;
	return BK_OK;
}

bk_err_t bk_wifi_sta_get_mac(uint8_t *mac)
{
	memset(mac, 0, 6);
	return BK_OK;
}

bk_err_t bk_netif_get_ip4_config(netif_if_t ifx, netif_ip4_config_t *config)
{
	(void)ifx;
	memset(config, 0, sizeof(*config));
	if (R.ip) {
		snprintf(config->ip, sizeof(config->ip), "192.0.2.10");
	}
	return BK_OK;
}

bk_err_t bk_wifi_scan_start(const void *config)
{
	(void)config;
	return R.scan_refused ? BK_FAIL : BK_OK;
}

bk_err_t bk_wifi_scan_get_result(wifi_scan_result_t *r)
{
	r->ap_num = R.naps;
	r->aps = R.aps;
	return BK_OK;
}

void bk_wifi_scan_free_result(wifi_scan_result_t *r)
{
	(void)r;
}

/* ---- the rest of mg_wifi, as calls only ---- */
static int muse_calls;

void mg_wifi_muse_auto(void)
{
	muse_calls++;
}

int mg_wifi_muse_init(void)
{
	return 0;
}

int mg_wifi_link_start(void)
{
	return 0;
}

/* ---- the record's flash: two sectors, a write that fails on demand ---- */
static uint8_t flash[2][4096];
static bool flash_fails;
static int silent_erase;   /* a bit per copy whose erase reports success and erases nothing */
static struct {
	int skip, n;   /* after skip of them, the next n of a copy's erases (silent) or reads (read_fault) */
} silent_next[2], read_fault[2];

static bool counted(int *skip, int *n)
{
	if (*skip) {
		(*skip)--;
		return false;
	}
	if (*n) {
		(*n)--;
		return true;
	}
	return false;
}

static int f_erase(void *ctx, uint32_t addr)
{
	(void)ctx;
	bool silent = counted(&silent_next[addr].skip, &silent_next[addr].n);
	if (!(silent_erase & (1 << addr)) && !silent) {
		memset(flash[addr], 0xff, sizeof(flash[addr]));
	}
	return 0;
}

static int flash_writes;

static int f_write(void *ctx, uint32_t addr, const void *data, uint32_t len)
{
	(void)ctx;
	flash_writes++;
	if (flash_fails) {
		return -1;
	}
	for (uint32_t i = 0; i < len; i++) {
		flash[addr][i] &= ((const uint8_t *)data)[i];   /* NOR: a program only clears bits */
	}
	return 0;
}

static int read_fails;   /* a bit per copy whose reads fail */

static int f_read(void *ctx, uint32_t addr, void *data, uint32_t len)
{
	(void)ctx;
	if ((read_fails & (1 << addr)) || counted(&read_fault[addr].skip, &read_fault[addr].n)) {
		return -1;
	}
	memcpy(data, flash[addr], len);
	return 0;
}

static int results[16], nresults;

static void on_result(uint8_t token, int result)
{
	(void)token;
	if (nresults < 16) {
		results[nresults++] = result;
	}
}

static bool stub_setup_unknown;
static bool on_setup_unknown(void)
{
	CHECK(owner_held > 0, "setup_unknown checked under owner lock");
	return stub_setup_unknown;
}

static void on_owner_lock(void)
{
	CHECK(!s_mtx || !s_mtx->held, "owner lock taken outside record mutex");
	owner_held++;
}

static void on_owner_unlock(void)
{
	CHECK(owner_held > 0, "owner unlock balanced");
	owner_held--;
}

static mg_wifi_ops_t ops = {
	.flash = {.addr = {0, 1}, .erase = f_erase, .write = f_write, .read = f_read},
	.setup_result = on_result,
	.setup_unknown = on_setup_unknown,
	.owner_lock = on_owner_lock,
	.owner_unlock = on_owner_unlock,
};

/* A record with networks saved (the first is joined at boot), written straight to flash. */
static void flash_record(const mgw_rec_t *r)
{
	mgw_store_t st;
	mgw_rec_t none;
	memset(flash, 0xff, sizeof(flash));
	(void)mgw_store_load(&st, &ops.flash, &none);
	CHECK(mgw_store_save(&st, r) == 0, "a record in flash");
}

static void start(void)
{
	CHECK(mg_wifi_load(&ops) == 0 && rtos_init_queue(&s_q, "q", sizeof(msg_t), 16) == BK_OK, "loaded");
	s_started = true;
}

/* One round of the task: its messages, Link setup's request, the tick. */
static void round_(void)
{
	msg_t m;
	while (rtos_pop_from_queue(&s_q, &m, 0) == BK_OK) {
		handle(&m);
	}
	take_request();
	tick();
}

/* The station links to the network it was configured with, at a security, and gets an address. */
static void link_up(wifi_security_t sec)
{
	R.link.state = WIFI_LINKSTATE_STA_GOT_IP;
	snprintf(R.link.ssid, sizeof(R.link.ssid), "%s", R.cfg.ssid);
	R.link.security = sec;
	R.ip = true;
	on_wifi_event(NULL, EVENT_MOD_WIFI, EVENT_WIFI_STA_CONNECTED, NULL);
	netif_event_got_ip4_t e = {.netif_if = NETIF_IF_STA};
	on_netif_event(NULL, EVENT_MOD_NETIF, EVENT_NETIF_GOT_IP4, &e);
	round_();
}

static void scan_done(void)
{
	on_wifi_event(NULL, EVENT_MOD_WIFI, EVENT_WIFI_SCAN_DONE, NULL);
	round_();
}

static void heard(int i, const char *ssid, wifi_security_t sec)
{
	snprintf(R.aps[i].ssid, sizeof(R.aps[i].ssid), "%s", ssid);
	R.aps[i].security = sec;
	R.aps[i].rssi = -50;
	R.naps = i + 1;
}

static mgw_rec_t office(void)
{
	mgw_rec_t r;
	memset(&r, 0, sizeof(r));
	CHECK(mgw_known_remember(&r, "office", "pass-of-office", 0, MGW_AUTH_PSK), "office saved");
	return r;
}

static bool cfg_is(const char *ssid)
{
	return !strcmp(R.cfg.ssid, ssid);
}

/* Link setup's joins: an explicit join cancels a kind lookup still waiting for its scan; a kindless join that replaces
 * an earlier one takes the radio off it; a link to a network that isn't the one to be on isn't taken as a saved one. */
static void test_setup_joins(void)
{
	mgw_rec_t r = office();
	flash_record(&r);
	start();
	round_();   /* the boot's retarget is the test's: */
	retarget();
	link_up(WIFI_SECURITY_WPA2_AES);
	CHECK(s_st.state == MG_WIFI_UP && cfg_is("office"), "on the saved network");
	/* a kindless join waits for its scan; an explicit join comes before the scan ends: the scan decides nothing */
	CHECK(mg_wifi_setup_join(1, "cafe", "", MGW_AUTH_UNKNOWN) == 0, "a kindless join asked");
	round_();
	CHECK(s_kind_on && s_scan_token == SCAN_KIND, "it waits for its scan");
	CHECK(mg_wifi_setup_join(2, "home", "password1", MGW_AUTH_PSK) == 0, "an explicit join asked");
	round_();
	CHECK(!s_kind_on && s_trial_on && cfg_is("home"), "the explicit join on air, the kind lookup gone");
	heard(0, "cafe", WIFI_SECURITY_NONE);
	scan_done();
	CHECK(s_trial_on && !strcmp(s_trial.ssid, "home") && cfg_is("home"), "the scan's end joins nothing else");
	/* a kindless join replacing that one: the radio leaves "home" for the stored network while the lookup runs */
	CHECK(mg_wifi_setup_join(3, "cafe", "", MGW_AUTH_UNKNOWN) == 0, "a kindless join replacing it");
	round_();
	CHECK(s_kind_on && !s_trial_on && cfg_is("office"), "while its scan runs, the radio is off the replaced join");
	scan_done();
	CHECK(s_trial_on && !strcmp(s_trial.ssid, "cafe") && cfg_is("cafe"), "cafe heard open: joined as open");
	R.scan_refused = true;   /* no scan now: the lookup decides from what was heard */
	CHECK(mg_wifi_setup_join(4, "nowhere", "", MGW_AUTH_UNKNOWN) == 0, "a kindless join for a name not heard");
	nresults = 0;
	round_();
	CHECK(!s_trial_on && nresults == 1 && results[0] == MG_WIFI_SETUP_NOT_FOUND && cfg_is("office"),
	      "not found, and the radio back on the stored network, off the replaced join");
	R.scan_refused = false;
	/* the radio up on a network that isn't the one to be on (a replaced join's link): back to the stored one, the
	 * record as it was, no Muse call over it */
	link_up(WIFI_SECURITY_WPA2_AES);
	snprintf(s_radio.ssid, sizeof(s_radio.ssid), "cafe");
	snprintf(s_radio.pass, sizeof(s_radio.pass), "%s", "");
	s_radio.auth = MGW_AUTH_OPEN;
	snprintf(R.cfg.ssid, sizeof(R.cfg.ssid), "cafe");
	s_st.state = MG_WIFI_JOINING;
	int calls = muse_calls;
	link_up(WIFI_SECURITY_NONE);
	CHECK(cfg_is("office") && muse_calls == calls && mgw_known_count(&s_rec) == 1 && !strcmp(s_rec.ssid, "office"),
	      "up on a network not the target: back to the stored one, nothing saved, no Muse call");
}

/* A re-setup's trial through the task: adopted and linked in one tick, kept by a Muse answer over its link, a keep
 * whose save fails held past 2 minutes, an old trial's answer queued before the next adopt, back at 2 minutes. */
static void test_trial(void)
{
	/* on the saved network; a re-setup joins "home" and commits it, adopted at an even tick */
	link_up(WIFI_SECURITY_WPA2_AES);
	CHECK(mg_wifi_setup_join(5, "home", "password1", MGW_AUTH_PSK) == 0, "a re-setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mg_wifi_save_t sv = {.ssid = "home", .pass = "password1", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv) == 0 && s_rec.trial && !strcmp(s_rec.trial_ssid, "home"), "committed on trial");
	T = 200000;   /* even */
	mg_wifi_setup_end(true);
	round_();
	round_();
	CHECK(s_rec.trial && cfg_is("home") && s_trt.up, "adopted and linked in this tick: not reverted at once");
	uint32_t link = mgw_link_now();
	CHECK(link && link == s_trt.links[0], "the link answers are credited to");
	/* a Muse answer at 1:59 whose save fails: held, not reverted at 2:00, kept at its retry */
	T = 200000 + 119000;
	flash_fails = true;
	mgw_muse_answered(link);
	round_();
	CHECK(s_rec.trial && s_trt.pending && s_trt.pending_keep, "the keep's save failed: pending");
	flash_fails = false;
	T = 200000 + 120000;
	round_();
	CHECK(s_rec.trial && cfg_is("home"), "2:00 passes: the pending keep isn't reverted");
	T = 200000 + 119000 + MGW_TRIAL_RETRY_MS;
	round_();
	CHECK(!s_rec.trial && !strcmp(s_rec.ssid, "home") && cfg_is("home"), "kept at its retry");
	/* another re-setup ("attic") saved while an answer over home's link is still queued: it decides nothing */
	CHECK(mg_wifi_setup_join(6, "attic", "password2", MGW_AUTH_PSK) == 0, "a re-setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mgw_muse_answered(link);   /* an answer over home's link, before the commit */
	mg_wifi_save_t sv2 = {.ssid = "attic", .pass = "password2", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv2) == 0 && s_rec.trial && !strcmp(s_rec.trial_ssid, "attic"), "committed on trial");
	mg_wifi_setup_end(true);
	round_();   /* the answer first, then the adopt */
	CHECK(s_rec.trial && !strcmp(s_rec.trial_ssid, "attic"), "the old answer didn't keep the new trial");
	/* 2 minutes on it, no answer: the networks before it come back */
	T += MGW_TRIAL_MS;
	round_();
	CHECK(!s_rec.trial && !s_rec.trial_owed && !strcmp(s_rec.ssid, "home") && mgw_known_find(&s_rec, "attic") < 0 &&
	      cfg_is("home"), "reverted at 2 minutes, on home again");
	/* a Muse answer over a dropped link isn't credited: no station link, link 0 */
	R.link.state = WIFI_LINKSTATE_STA_IDLE;
	s_st.state = MG_WIFI_WAITING;
	CHECK(mgw_link_now() == 0, "no station link: no link to credit");
	int queued = s_q->n;
	mgw_muse_answered(0);
	CHECK(s_q->n == queued, "an answer with no link posts nothing");
}

/* A first setup over an undecided trial: its network kept, no trial left to drop it. */
static void test_first_setup(void)
{
	link_up(WIFI_SECURITY_WPA2_AES);
	mg_wifi_save_t sv = {.ssid = "loft", .pass = "password3", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv) == 0 && s_rec.trial, "a re-setup's trial, undecided");
	mg_wifi_save_t first = {.ssid = "barn", .pass = "password4", .auth = MGW_AUTH_PSK, .trial = false};
	CHECK(mg_wifi_save(&first) == 0 && !s_rec.trial && !s_rec.trial_owed && !strcmp(s_rec.ssid, "barn"),
	      "a first setup: kept, no trial");
}

/* A commit's adoption isn't lost to a later session's end: Link setup's request slot keeps only the latest request,
 * so a commit's end(adopt) can be replaced by the next session's end(false), or by its join. The trial is adopted
 * all the same: its link tracked, its answers counted, its 2 minutes run. */
static void test_adopt_replaced(void)
{
	retarget();
	link_up(WIFI_SECURITY_WPA2_AES);
	CHECK(cfg_is("barn") && !s_rec.trial, "on barn, no trial");
	/* a re-setup's join of "yard", committed; its end(true) replaced by a new session's end(false) before the task
	 * takes it */
	CHECK(mg_wifi_setup_join(7, "yard", "password5", MGW_AUTH_PSK) == 0, "a re-setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mg_wifi_save_t sv = {.ssid = "yard", .pass = "password5", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv) == 0 && s_rec.trial && !strcmp(s_rec.trial_ssid, "yard"), "committed on trial");
	mg_wifi_setup_end(true);
	mg_wifi_setup_end(false);   /* the next session, abandoned */
	round_();
	CHECK(cfg_is("yard") && s_trt.gen == s_rec_gen && s_trt.up && s_trt.links[0] &&
	      s_trt.links[0] == mgw_link_now(), "adopted all the same: on it, its link tracked");
	mgw_muse_answered(mgw_link_now());
	round_();
	CHECK(!s_rec.trial && !strcmp(s_rec.ssid, "yard"), "a Muse answer over it keeps it");
	/* a re-setup of "pond" committed; its end replaced by the next session's join of "lake", then that session ends
	 * without a commit: back to pond, tracked as its trial, reverted at 2 minutes */
	CHECK(mg_wifi_setup_join(8, "pond", "password6", MGW_AUTH_PSK) == 0, "a re-setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mg_wifi_save_t sv2 = {.ssid = "pond", .pass = "password6", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv2) == 0 && s_rec.trial && !strcmp(s_rec.trial_ssid, "pond"), "committed on trial");
	mg_wifi_setup_end(true);
	CHECK(mg_wifi_setup_join(9, "lake", "password7", MGW_AUTH_PSK) == 0, "the next session's join");
	round_();
	CHECK(s_trial_on && cfg_is("lake"), "the next session's join on air");
	mg_wifi_setup_end(false);
	round_();
	CHECK(!s_trial_on && cfg_is("pond"), "that session gone: back to pond");
	link_up(WIFI_SECURITY_WPA2_AES);
	CHECK(s_trt.gen == s_rec_gen && s_trt.up, "pond's link tracked as its trial");
	T += MGW_TRIAL_MS;
	round_();
	CHECK(!s_rec.trial && !strcmp(s_rec.ssid, "yard") && mgw_known_find(&s_rec, "pond") < 0 && cfg_is("yard"),
	      "reverted at 2 minutes: yard again");
}

/* A Muse answer for a trial that comes while a later setup's join runs: kept for that trial, and decided once the
 * setup is over: it keeps the trial if the setup committed nothing (or was taken back), and nothing if another trial
 * committed. */
static void test_answer_during_setup(void)
{
	/* on yard; a re-setup of "moor" committed and adopted */
	CHECK(mg_wifi_setup_join(10, "moor", "password8", MGW_AUTH_PSK) == 0, "a re-setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mg_wifi_save_t sv = {.ssid = "moor", .pass = "password8", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv) == 0 && s_rec.trial, "committed on trial");
	uint32_t t0 = T;
	mg_wifi_setup_end(true);
	round_();
	uint32_t moor_link = mgw_link_now();
	CHECK(s_trt.up && moor_link, "moor's link tracked");
	/* at 1:59 another setup's join of "attic" runs; moor's answer comes in then */
	T = t0 + 119000;
	CHECK(mg_wifi_setup_join(11, "attic", "password9", MGW_AUTH_PSK) == 0, "another setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mgw_muse_answered(moor_link);
	round_();
	CHECK(s_trial_on && s_rec.trial && !strcmp(s_rec.trial_ssid, "moor"),
	      "nothing decided during the setup's join");
	/* the attic setup cancelled: moor's answer keeps moor */
	mg_wifi_setup_end(false);
	round_();
	CHECK(!s_rec.trial && !strcmp(s_rec.ssid, "moor") && cfg_is("moor"), "the cancelled setup over: moor kept");
	/* again with fen on trial, but the attic setup commits its own trial: fen's answer decides nothing for attic */
	CHECK(mg_wifi_setup_join(12, "fen", "password0", MGW_AUTH_PSK) == 0, "a re-setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mg_wifi_save_t sv2 = {.ssid = "fen", .pass = "password0", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv2) == 0, "fen committed on trial");
	mg_wifi_setup_end(true);
	round_();
	uint32_t fen_link = mgw_link_now();
	CHECK(mg_wifi_setup_join(13, "attic", "password9", MGW_AUTH_PSK) == 0, "another setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mgw_muse_answered(fen_link);
	round_();
	mg_wifi_save_t sv3 = {.ssid = "attic", .pass = "password9", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv3) == 0 && !strcmp(s_rec.trial_ssid, "attic"), "attic committed on trial");
	mg_wifi_setup_end(true);
	round_();
	CHECK(s_rec.trial && !strcmp(s_rec.trial_ssid, "attic"), "fen's answer didn't keep attic");
}

/* A trial's links and state across another setup: a setup join's link has a number of its own (an answer over it
 * isn't credited to the trial before it); a decision that finds its trial replaced leaves that trial's run-time state
 * alone. */
static void test_trial_links(void)
{
	/* attic is on trial (test_answer_during_setup); a setup join of "dune" runs, an answer comes over its link */
	uint32_t trial_link = s_trt.links[0];
	CHECK(s_rec.trial && trial_link, "a trial with its link");
	CHECK(mg_wifi_setup_join(14, "dune", "password12", MGW_AUTH_PSK) == 0, "a setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	uint32_t join_link = mgw_link_now();
	CHECK(join_link && join_link != trial_link, "the setup join's link: a number of its own");
	mgw_muse_answered(join_link);
	round_();
	mg_wifi_setup_end(false);
	round_();
	CHECK(s_rec.trial, "an answer over the setup join's link didn't keep the trial");
	/* a decision for a trial the record no longer holds: its run-time state left as it is */
	mgw_trial_rt_t before = s_trt;
	owner_lock();
	(void)trial_apply_locked(MGW_TRIAL_KEEP, s_trt.gen + 1000, "a replaced trial");
	owner_unlock();
	CHECK(!memcmp(&before, &s_trt, sizeof(before)) && s_rec.trial, "nothing decided, the state intact");
}

/* A re-setup of ssid committed and adopted, on it at T: its link. */
static uint32_t trial_on(uint8_t token, const char *ssid, const char *pass)
{
	CHECK(mg_wifi_setup_join(token, ssid, pass, MGW_AUTH_PSK) == 0, "a re-setup's join");
	round_();
	link_up(WIFI_SECURITY_WPA2_AES);
	mg_wifi_save_t sv = {.ssid = ssid, .pass = pass, .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv) == 0 && s_rec.trial && !strcmp(s_rec.trial_ssid, ssid), "committed on trial");
	mg_wifi_setup_end(true);
	round_();
	CHECK(s_trt.up && mgw_link_now() && mgw_link_now() == s_trt.links[0], "its link tracked");
	return mgw_link_now();
}

/* A keep a trial earns while a later setup's join runs (a Muse answer over one of its links at 1:59) is latched for
 * that trial, and applied wherever the join stops, before the trial's time or joins can run on: a wrong password, the
 * join's time out, a kindless setup replacing it, a cancel after an answer over another link. */
static void test_earned_keep(void)
{
	static const struct {
		const char *ssid, *what;
	} cases[] = {
		{"cape", "a wrong password"},
		{"dell", "the join's time out"},
		{"glen", "a kindless setup replacing the join"},
		{"holm", "an answer over the join's own link, then a cancel"},
	};
	for (int i = 0; i < 4; i++) {
		uint32_t link = trial_on((uint8_t)(20 + i), cases[i].ssid, "password20");
		T += 119000;
		CHECK(mg_wifi_setup_join((uint8_t)(30 + i), "attic", "password9", MGW_AUTH_PSK) == 0,
		      "another setup's join");
		round_();
		if (i == 3) {
			link_up(WIFI_SECURITY_WPA2_AES);   /* the join on air: its own link */
		}
		mgw_muse_answered(link);
		round_();
		CHECK(s_trial_on && s_rec.trial && s_earned_gen == s_rec_gen, "the answer latched for the trial");
		switch (i) {
		case 0:
			attempt_failed(WIFI_REASON_WRONG_PASSWORD);
			break;
		case 1:
			T += TRIAL_MS + 1;
			round_();
			break;
		case 2:
			CHECK(mg_wifi_setup_join(40, "cove", "password21", MGW_AUTH_UNKNOWN) == 0, "a kindless join");
			round_();
			break;
		default:
			mgw_muse_answered(mgw_link_now());   /* over the join's link: not the trial's */
			round_();
			CHECK(s_earned_gen == s_rec_gen, "the latch kept");
			mg_wifi_setup_end(false);
			round_();
			break;
		}
		CHECK(!s_trial_on && !s_rec.trial && !strcmp(s_rec.ssid, cases[i].ssid), cases[i].what);
		if (i == 2) {
			scan_done();   /* the kind lookup's scan: cove not heard */
			mg_wifi_setup_end(false);
			round_();
		}
		link_up(WIFI_SECURITY_WPA2_AES);
		T += 5000;
		round_();
		CHECK(!s_rec.trial && !strcmp(s_rec.ssid, cases[i].ssid) && cfg_is(cases[i].ssid), "and it stays");
	}
}

/* A node scan's move decided on that scan's own evidence: a psk network heard WPA3 alone before, and now heard
 * with a weak WPA2 access point beside a stronger WPA3 one, moves to the stronger one as psk (held to WPA2 or
 * better), not held to WPA3, and isn't saved as sae. */
static void test_node_scan_rise(void)
{
	mg_wifi_save_t sv = {.ssid = "mesh", .pass = "password11", .auth = MGW_AUTH_PSK, .trial = false};
	CHECK(mg_wifi_save(&sv) == 0 && !s_rec.trial && mgw_known_auth(&s_rec, 0) == MGW_AUTH_PSK, "mesh saved as psk");
	retarget();
	link_up(WIFI_SECURITY_WPA2_AES);
	CHECK(cfg_is("mesh") && R.cfg.security == WIFI_SECURITY_WPA3_WPA2_MIXED, "on mesh, held to WPA2 or better");
	/* a scan hears mesh as WPA3 alone */
	R.naps = 0;
	heard(0, "mesh", WIFI_SECURITY_WPA3_SAE);
	scan_start(-1);
	scan_done();
	CHECK(mgw_heard_sae_only(mgw_heard_kinds(&s_heard, "mesh")), "heard WPA3 alone so far");
	/* the node scan: a weak WPA2 access point and a stronger WPA3 one, the link at -80 dBm on a third */
	R.link.rssi = -80;
	memset(R.link.bssid, 0xc0, sizeof(R.link.bssid));
	R.naps = 0;
	heard(0, "mesh", WIFI_SECURITY_WPA2_AES);
	R.aps[0].rssi = -85;
	memset(R.aps[0].bssid, 0xa0, sizeof(R.aps[0].bssid));
	heard(1, "mesh", WIFI_SECURITY_WPA3_SAE);
	R.aps[1].rssi = -50;
	memset(R.aps[1].bssid, 0xb0, sizeof(R.aps[1].bssid));
	int joins = R.joins;
	scan_start(SCAN_NODE);
	scan_done();
	CHECK(R.joins == joins + 1 && R.cfg.bssid[0] == 0xb0, "moved to the stronger access point");
	CHECK(!s_rising && R.cfg.security == WIFI_SECURITY_WPA3_WPA2_MIXED,
	      "a WPA2 access point in this scan: the move isn't held to WPA3");
	link_up(WIFI_SECURITY_WPA3_SAE);
	CHECK(mgw_known_auth(&s_rec, 0) == MGW_AUTH_PSK, "still saved as psk");
	R.link.rssi = 0;
	memset(R.link.bssid, 0, sizeof(R.link.bssid));
	R.naps = 0;
}

/* An unpair's forget (mg_wifi_forget): every saved network and a trial's records go, and the station leaves the one
 * it is on and joins none, rounds later too. A save that doesn't take drops them from what it joins all the same (the
 * caller saves again; the board keeps Wi-Fi off at a boot until it has). Once none is saved, a forget writes
 * nothing. */
static void test_forget_all(void)
{
	mg_wifi_save_t first = {.ssid = "yard", .pass = "password12", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
	mg_wifi_save_t sv = {.ssid = "porch", .pass = "password13", .auth = MGW_AUTH_PSK, .trial = true,
			     .node_id = "gadget-n"};
	CHECK(mg_wifi_save(&first) == 0 && mg_wifi_save(&sv) == 0 && s_rec.trial && mgw_known_count(&s_rec) >= 2,
	      "two saved, the newer on trial");
	retarget();
	link_up(WIFI_SECURITY_WPA2_AES);
	CHECK(R.started && cfg_is("porch"), "on the network on trial");
	flash_fails = true;
	CHECK(mg_wifi_forget() != 0, "the forget's save doesn't take");
	round_();
	CHECK(mgw_known_count(&s_rec) == 0 && !s_rec.trial && !s_rec.before_n && !R.started &&
	      s_st.state == MG_WIFI_NO_NETWORK, "none left to join all the same, the trial gone, off the network");
	int joins = R.joins;
	for (int i = 0; i < 4; i++) {
		T += 60000;
		round_();
	}
	CHECK(R.joins == joins && !R.started, "none joined later");
	flash_fails = false;
	CHECK(mg_wifi_forget() == 0, "the next save takes");
	mgw_store_t st;
	mgw_rec_t back;
	CHECK(mgw_store_load(&st, &ops.flash, &back) == 0 && mgw_known_count(&back) == 0 && !back.trial &&
	      !strcmp(back.node_id, "gadget-n"), "on flash: no network, no trial, the node id kept for the set");
	round_();
	CHECK(R.joins == joins && !R.started, "still none joined");
	int writes = flash_writes;
	CHECK(mg_wifi_forget() == 0 && flash_writes == writes, "a forget with none saved writes nothing (an unpair's resume)");
}

/* An unpair's forget, then its endpoints, over a copy whose erase reports success and does nothing (either one; one
 * holds the networks, the other the endpoints): the record's erase reads both back and zeros what's left, so no copy
 * loads. With the zeros failing too, the endpoints' forget reports it (the unpair keeps its step), and a retry once
 * they take is done. */
static void test_forget_silent(void)
{
	for (int c = 0; c < 2; c++) {
		mg_wifi_save_t sv = {.ssid = "loft", .pass = "password16", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
		mg_wifi_save_t sv2 = {.ssid = "shed", .pass = "password17", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
		CHECK(mg_wifi_save(&sv) == 0 && mg_wifi_save(&sv2) == 0, "two saves: both copies hold networks");
		CHECK(mg_wifi_forget() == 0 && flash[0][0] != 0xFF && flash[1][0] != 0xFF,
		      "the networks forgotten in one copy, the other still holding them");
		silent_erase = 1 << c;
		mgw_store_t st;
		mgw_rec_t back;
		if (c == 0) {
			CHECK(mg_wifi_forget_endpoints() == 0 && mgw_store_load(&st, &ops.flash, &back) == 1 &&
				      flash[c][0] == 0,
			      "the endpoints: the first copy's erase does nothing: zeroed, no copy loads");
		} else {
			flash_fails = true;
			CHECK(mg_wifi_forget_endpoints() != 0 && mgw_store_load(&st, &ops.flash, &back) == 0,
			      "the second copy's erase does nothing and its zeros fail: reported, a record still there");
			flash_fails = false;
			CHECK(mg_wifi_forget_endpoints() == 0 && mgw_store_load(&st, &ops.flash, &back) == 1 &&
				      flash[c][0] == 0,
			      "the zeros take: done, no copy loads");
		}
		silent_erase = 0;
		retarget();
	}
}

/* A setup's save taken back (mg_wifi_save_undo): the flash decides. With the copy before it unreadable when the
 * take-back reads again, the earlier record can't be confirmed: not taken back (the commit keeps its journal). Once
 * it reads, a take-back saves the earlier record again. */
static void test_undo_confirmed(void)
{
	mg_wifi_save_t a = {.ssid = "garden", .pass = "password20", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
	mg_wifi_save_t b = {.ssid = "garage", .pass = "password21", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
	CHECK(mg_wifi_save(&a) == 0 && mg_wifi_save(&b) == 0, "a record, then a setup's save");
	read_fails = 1 << !s_store.cur;
	CHECK(mg_wifi_save_undo() != 0, "the copy before it unreadable: not taken back");
	read_fails = 0;
	mgw_store_t st;
	mgw_rec_t back;
	CHECK(mg_wifi_save_undo() == 0 && mgw_store_load(&st, &ops.flash, &back) == 0 && !strcmp(back.ssid, "garden"),
	      "it reads: taken back, the earlier record current");
}

/* A save in between a setup's save and its take-back that failed but stayed on flash (its program done, its read-back
 * failing, its cleanup erase doing nothing), numbered above the setup's: the take-back's fresh read picks it, and it
 * isn't the record the setup replaced, so the take-back fails (the commit keeps its journal), the replaced record
 * kept, the record in RAM what the flash holds with its trial numbered afresh, nothing to adopt. The save in between
 * is on_up's (a join of the network on trial counted), then a trial's decision (trial_apply, an answer keeping it). */
static void test_undo_intervening(void)
{
	for (int path = 0; path < 2; path++) {
		uint32_t link = 0;
		if (path == 0) {
			mg_wifi_save_t a = {.ssid = "meadow", .pass = "password22", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
			mg_wifi_save_t b = {.ssid = "orchard", .pass = "password23", .auth = MGW_AUTH_PSK, .trial = true,
					    .node_id = "gadget-n"};
			CHECK(mg_wifi_save(&a) == 0 && mg_wifi_save(&b) == 0 && s_rec.trial, "a record, then a setup's on trial");
		} else {
			CHECK(mg_wifi_setup_join(7, "grove", "password24", MGW_AUTH_PSK) == 0, "a re-setup's join");
			round_();
			link_up(WIFI_SECURITY_WPA2_AES);
			mg_wifi_save_t a = {.ssid = "grove", .pass = "password24", .auth = MGW_AUTH_PSK, .trial = true,
					    .node_id = "gadget-n"};
			CHECK(mg_wifi_save(&a) == 0, "committed on trial");
			T += 2000 - T % 2000;   /* even */
			mg_wifi_setup_end(true);
			round_();
			round_();
			link = mgw_link_now();
			CHECK(s_rec.trial && link, "adopted and linked");
			mg_wifi_save_t b = {.node_id = "gadget-n", .preferred_vm_id = "vm-other"};
			CHECK(mg_wifi_save(&b) == 0 && s_rec.trial, "a setup's save that skips Wi-Fi, the trial kept");
		}
		mgw_rec_t replaced = s_undo;
		int x = !s_store.cur, writes = flash_writes;
		silent_next[x].skip = 1;   /* the save in between: its erase takes, its cleanup erase does nothing */
		silent_next[x].n = 1;
		read_fault[x].n = 1;       /* and its read-back fails */
		if (path == 0) {
			retarget();
			link_up(WIFI_SECURITY_WPA2_AES);
		} else {
			mgw_muse_answered(link);
			round_();
		}
		mgw_store_t st;
		mgw_rec_t back;
		CHECK(flash_writes > writes && mgw_store_load(&st, &ops.flash, &back) == 0 && st.cur == x,
		      path == 0 ? "on_up's save failed, its record on flash, the newest" : "the keep's save: the same");
		CHECK(mg_wifi_save_undo() != 0 && !memcmp(&s_undo, &replaced, sizeof(replaced)) &&
			      !memcmp(&s_rec, &back, sizeof(back)) && (s_rec.trial ? s_rec_gen != 0 : s_rec_gen == 0) &&
			      s_adopt_gen == 0,
		      "the take-back: not taken back, the replaced record kept, the flash's in RAM, numbered afresh");
		memset(silent_next, 0, sizeof(silent_next));
		memset(read_fault, 0, sizeof(read_fault));
		mg_wifi_setup_end(false);
		round_();
	}
}

/* A record a setup's save replaced (s_undo, with its passwords) doesn't outlive what can take it back: a save that
 * fails drops it, and the unpair's clear wipes it. */
static void test_undo_wiped(void)
{
	static const mgw_rec_t zero;
	mg_wifi_save_t a = {.ssid = "lane", .pass = "password25", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
	CHECK(mg_wifi_save(&a) == 0 && mg_wifi_save(&a) == 0 && memcmp(&s_undo, &zero, sizeof(zero)) && s_undo_seq,
	      "a setup's save: the record it replaced kept");
	flash_fails = true;
	CHECK(mg_wifi_save(&a) != 0 && !memcmp(&s_undo, &zero, sizeof(zero)) && !s_undo_seq, "a save that fails drops it");
	flash_fails = false;
	CHECK(mg_wifi_save(&a) == 0 && memcmp(&s_undo, &zero, sizeof(zero)), "kept again");
	CHECK(mg_wifi_clear_record() == 0 && !memcmp(&s_undo, &zero, sizeof(zero)) && !s_undo_seq,
	      "the unpair's clear wipes it");
}

/* A copy's record bytes all erased or all zeros: nothing of a record left in it. */
static bool rec_clean(int c)
{
	bool ff = true, zero = true;
	for (size_t i = 0; i < sizeof(mgw_flash_t); i++) {
		ff = ff && flash[c][i] == 0xFF;
		zero = zero && flash[c][i] == 0;
	}
	return ff || zero;
}

/* An unpair resumed over a torn record: the newer copy erased, the older one's zeros cut after its header (the rest,
 * names and passwords, still there), so a boot's load finds no valid record and the forgets write nothing. The
 * record's clear reads both copies back whatever the load found, so nothing of the torn copy stays; with that copy's
 * erase doing nothing, its zeros clear it. */
static void test_clear_torn(void)
{
	for (int silent = 0; silent < 2; silent++) {
		mg_wifi_save_t sv = {.ssid = "cellar", .pass = "password18", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
		CHECK(mg_wifi_save(&sv) == 0 && mg_wifi_save(&sv) == 0, "both copies hold the record");
		int older = !s_store.cur;
		memset(flash[!older], 0xff, sizeof(flash[0]));
		memset(flash[older], 0, 64);   /* its zeros cut after the header */
		CHECK(!rec_clean(older), "the torn copy still holds names and passwords");
		CHECK(mgw_store_load(&s_store, &ops.flash, &s_rec) == 1 && !s_store.partial, "a boot: no valid record");
		int writes = flash_writes;
		CHECK(mg_wifi_forget() == 0 && mg_wifi_forget_endpoints() == 0 && flash_writes == writes,
		      "the forgets: nothing to write");
		silent_erase = silent << older;
		CHECK(mg_wifi_clear_record() == 0 && rec_clean(0) && rec_clean(1),
		      silent ? "the clear: its erase does nothing, the zeros clear it" : "the clear: both copies clean");
		silent_erase = 0;
	}
}

/* An unpair's forget whose save lands in a copy that won't erase (NOR: the program only clears bits, so the read-back
 * differs) fails every time; the record's clear zeroes that copy, so the unpair can finish (forget_networks falls back
 * to it). */
static void test_forget_stuck(void)
{
	mg_wifi_save_t sv = {.ssid = "porch3", .pass = "password19", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
	CHECK(mg_wifi_save(&sv) == 0 && mg_wifi_save(&sv) == 0, "both copies hold the record");
	silent_erase = 1 << !s_store.cur;   /* the copy the forget's save lands in */
	CHECK(mg_wifi_forget() != 0 && mg_wifi_forget() != 0, "the forget fails, again and again");
	mgw_store_t st;
	mgw_rec_t back;
	CHECK(mg_wifi_clear_record() == 0 && rec_clean(0) && rec_clean(1) && mgw_store_load(&st, &ops.flash, &back) == 1,
	      "the record's clear: both copies clean, no copy loads");
	silent_erase = 0;
	CHECK(mg_wifi_forget() == 0, "the forget after it: nothing owed");
}

/* An unpair under way (mg_wifi_hold): the station leaves the network it is on and joins nothing through retries, its
 * networks still saved and on flash untouched; a setup join ends too. Released, it looks again. */
static void test_hold(void)
{
	mg_wifi_save_t sv = {.ssid = "attic", .pass = "password14", .auth = MGW_AUTH_PSK, .node_id = "gadget-n"};
	CHECK(mg_wifi_save(&sv) == 0 && mgw_known_count(&s_rec) >= 1, "attic saved");
	retarget();
	link_up(WIFI_SECURITY_WPA2_AES);
	CHECK(R.started && cfg_is("attic"), "on attic");
	int writes = flash_writes;
	mg_wifi_hold(true);
	round_();
	CHECK(!R.started && s_st.state == MG_WIFI_NO_NETWORK && mgw_known_count(&s_rec) >= 1 && flash_writes == writes,
	      "held: off the network, joining none, the networks still saved, nothing written");
	int joins = R.joins;
	for (int i = 0; i < 4; i++) {
		T += 60000;
		round_();
	}
	CHECK(R.joins == joins && !R.started, "none joined over four minutes");
	mg_wifi_hold(false);
	round_();
	CHECK(R.started && cfg_is("attic"), "released: it looks again");
	link_up(WIFI_SECURITY_WPA2_AES);
	/* a setup join under way when the hold comes: it ends */
	CHECK(mg_wifi_setup_join(9, "porch2", "password15", MGW_AUTH_PSK) == 0, "a setup join");
	round_();
	CHECK(R.started && cfg_is("porch2"), "joining the setup's network");
	mg_wifi_hold(true);
	round_();
	CHECK(!R.started && !s_trial_on, "held: the setup join ends, nothing joined");
	mg_wifi_hold(false);
	round_();
}

/* While the setup state can't be read (ops.setup_unknown), a Wi-Fi trial decides nothing: joining doesn't count a
 * trial join, 2+ minutes on it doesn't revert, an answer doesn't keep, and an owed revert waits; once setup reads,
 * tracking resumes cleanly without counting the unreadable time. */
static void test_trial_setup_unknown(void)
{
	mg_wifi_save_t sv = {.ssid = "porch3", .pass = "password16", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv) == 0 && s_rec.trial && !strcmp(s_rec.trial_ssid, "porch3"), "a trial saved");
	s_rec.trial_joins = MGW_TRIAL_JOINS;
	stub_setup_unknown = true;
	retarget();
	link_up(WIFI_SECURITY_WPA2_AES);
	CHECK(cfg_is("porch3") && s_rec.trial && s_rec.trial_joins == MGW_TRIAL_JOINS && !s_trt.up,
	      "unknown setup: join on trial neither bumps trial_joins nor starts the timer");
	T += MGW_TRIAL_MS * 2;
	round_();
	CHECK(s_rec.trial && !s_rec.trial_owed && cfg_is("porch3"),
	      "unknown setup: 4 minutes on trial doesn't revert");
	mgw_muse_answered(mgw_link_now());
	round_();
	CHECK(s_rec.trial, "unknown setup: an answer doesn't keep it either");
	stub_setup_unknown = false;
	round_();
	CHECK(s_rec.trial && s_trt.up && mgw_trial_rt_on_ms(&s_trt, T) == 0,
	      "setup reads: trial resumes cleanly with no unreadable time counted");
	mgw_muse_answered(mgw_link_now());
	round_();
	CHECK(!s_rec.trial && !strcmp(s_rec.ssid, "porch3"), "answer after recovery keeps the trial");

	/* an owed revert waits while setup is unknown, then reverts once it reads */
	mg_wifi_save_t sv2 = {.ssid = "porch4", .pass = "password17", .auth = MGW_AUTH_PSK, .trial = true};
	CHECK(mg_wifi_save(&sv2) == 0 && s_rec.trial, "another trial saved");
	s_rec.trial_owed = 1;
	stub_setup_unknown = true;
	round_();
	CHECK(s_rec.trial && s_rec.trial_owed && !strcmp(s_rec.trial_ssid, "porch4"),
	      "unknown setup: owed revert held untouched");
	stub_setup_unknown = false;
	round_();
	CHECK(!s_rec.trial && !s_rec.trial_owed && !strcmp(s_rec.ssid, "porch3") && !owner_held,
	      "setup reads: owed revert runs");
}

/* Boot with a revert owed (the power went between its two saves): it comes before any join, and no answer keeps
 * it. */
static void test_boot_owed(void)
{
	mgw_rec_t old = office(), r = office();
	CHECK(mgw_known_remember(&r, "home", "password1", 0, MGW_AUTH_PSK) && mgw_trial_begin(&r, &old), "a trial");
	r.trial_owed = 1;
	flash_record(&r);
	start();
	CHECK(s_rec.trial && s_rec.trial_owed && s_rec_gen, "loaded: a trial, its revert owed");
	flash_fails = true;   /* the first try fails: still owed; the gadget may join the trial network meanwhile, but
			       * no answer keeps it, and the revert comes at its retry */
	trial_check(0);
	CHECK(s_rec.trial && s_trt.pending && !s_trt.pending_keep, "the revert pending");
	flash_fails = false;
	retarget();
	link_up(WIFI_SECURITY_WPA2_AES);   /* on home, the trial network, its first link */
	mgw_muse_answered(mgw_link_now());
	round_();
	CHECK(s_rec.trial && s_rec.trial_owed, "an answer doesn't keep an owed trial");
	T += MGW_TRIAL_RETRY_MS;
	round_();
	CHECK(!s_rec.trial && !s_rec.trial_owed && !strcmp(s_rec.ssid, "office") &&
	      mgw_known_find(&s_rec, "home") < 0 && cfg_is("office"), "reverted at its retry, back on office");
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "boot")) {
		test_boot_owed();
	} else {
		test_setup_joins();
		test_trial();
		test_first_setup();
		test_adopt_replaced();
		test_answer_during_setup();
		test_trial_links();
		test_earned_keep();
		test_node_scan_rise();
		test_forget_all();
		test_forget_silent();
		test_clear_torn();
		test_undo_confirmed();
		test_undo_intervening();
		test_undo_wiped();
		test_forget_stuck();
		test_hold();
		test_trial_setup_unknown();
	}
	printf("%s the board's Wi-Fi task%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS",
	       argc > 1 ? " (boot)" : "", checks, fails);
	return fails ? 1 : 0;
}
