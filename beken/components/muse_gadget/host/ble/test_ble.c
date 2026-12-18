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
 * test_ble: mg_bk_ble.c's GATT writes, on the SDK's Bluetooth types with the worker's queue held by the test. A write
 * request is acknowledged only once the worker's queue holds it (Control, Data, Link setup, the Nordic UART, SMP, a
 * subscription), else refused, leaving nothing changed; Control writes are numbered as they arrive; a stop_mic written
 * while the queue is full still reaches the protocol, ahead of a start_mic written before it, and an earlier link's
 * stop never reaches the next link, nor a new link's stop the old one, however the host's events fall inside a worker
 * round; a sealed clear is answered with the erase's result; advertising runs again once a link is gone, whenever
 * its connection came, and a start the controller refuses or never answers is tried again. The file under test is
 * included whole (its state is static); the protocol core is a recorder here (what it does with the numbers is the
 * ESP32 harness's, esp32/tests/mg_proto_harness.c). V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../mg_bk_ble.c"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

void host_log(const char *fmt, ...)
{
	if (getenv("V")) {
		va_list ap;
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
}

/* ---- the worker's queue: room for q_cap events ---- */
static ev_t q[QUEUE_LEN];
static int q_head, q_n, q_cap = QUEUE_LEN;

int rtos_push_to_queue(beken_queue_t *qq, void *msg, uint32_t timeout_ms)
{
	(void)qq;
	(void)timeout_ms;
	if (q_n >= q_cap) {
		return -1;
	}
	memcpy(&q[(q_head + q_n++) % QUEUE_LEN], msg, sizeof(ev_t));
	return BK_OK;
}

int rtos_pop_from_queue(beken_queue_t *qq, void *msg, uint32_t timeout_ms)
{
	(void)qq;
	(void)timeout_ms;
	if (!q_n) {
		return -1;
	}
	memcpy(msg, &q[q_head], sizeof(ev_t));
	q_head = (q_head + 1) % QUEUE_LEN;
	q_n--;
	return BK_OK;
}

/* ---- what reaches the protocol, in order ---- */
typedef struct {
	char what;   /* 'w' a write, 'c' connect, 'd' disconnect */
	uint8_t ch, b0;
	uint32_t seq;
} rec_t;
static rec_t rec[256];
static int rec_n;
static uint32_t arrived_hi;

static void record(char what, uint8_t ch, uint8_t b0, uint32_t seq)
{
	if (rec_n < (int)(sizeof(rec) / sizeof(rec[0]))) {
		rec[rec_n++] = (rec_t){what, ch, b0, seq};
	}
}

void mg_proto_write_at(mg_proto_t *p, mg_ch_t ch, const uint8_t *data, size_t len, uint32_t seq)
{
	(void)p;
	record('w', (uint8_t)ch, len ? data[0] : 0xFF, seq);
}

void mg_proto_write(mg_proto_t *p, mg_ch_t ch, const uint8_t *data, size_t len)
{
	mg_proto_write_at(p, ch, data, len, 0);
}

void mg_proto_arrived(mg_proto_t *p, uint32_t seq)
{
	(void)p;
	arrived_hi = seq > arrived_hi ? seq : arrived_hi;
}

void mg_proto_connect(mg_proto_t *p)
{
	(void)p;
	record('c', 0, 0, 0);
}

void mg_proto_disconnect(mg_proto_t *p)
{
	(void)p;
	record('d', 0, 0, 0);
}

/* ---- the host's answers ---- */
static int rsp_n;
static bk_gatt_status_t rsp_st;
static uint8_t rsp_val[8];
static uint16_t rsp_len;

ble_err_t bk_ble_gatts_send_response(bk_gatt_if_t gatts_if, uint16_t conn_id, uint32_t trans_id,
				     bk_gatt_status_t status, bk_gatt_rsp_t *rsp)
{
	(void)gatts_if;
	(void)conn_id;
	(void)trans_id;
	rsp_n++;
	rsp_st = status;
	rsp_len = rsp->attr_value.len < sizeof(rsp_val) ? rsp->attr_value.len : sizeof(rsp_val);
	if (rsp_len) {
		memcpy(rsp_val, rsp->attr_value.value, rsp_len);
	}
	return 0;
}

/* ---- the rest of the gadget: nothing ---- */
ble_err_t bk_ble_gatts_send_indicate(bk_gatt_if_t gatts_if, uint16_t conn_id, uint16_t attr_handle, uint16_t value_len,
				     uint8_t *value, bool need_confirm)
{
	(void)gatts_if, (void)conn_id, (void)attr_handle, (void)value_len, (void)value, (void)need_confirm;
	return 0;
}
ble_err_t bk_ble_gap_register_callback(bk_ble_gap_cb_t callback) { (void)callback; return 0; }
ble_err_t bk_ble_gap_update_conn_params(bk_ble_conn_update_params_t *params) { (void)params; return 0; }
ble_err_t bk_ble_gap_set_device_name(const char *name) { (void)name; return 0; }
ble_err_t bk_ble_gap_disconnect(bk_bd_addr_t remote_device) { (void)remote_device; return 0; }
ble_err_t bk_ble_gap_set_adv_rand_addr(uint8_t instance, bk_bd_addr_t rand_addr)
{
	(void)instance, (void)rand_addr;
	return 0;
}
ble_err_t bk_ble_gap_set_adv_params(uint8_t instance, const bk_ble_gap_ext_adv_params_t *params)
{
	(void)instance, (void)params;
	return 0;
}
ble_err_t bk_ble_gap_set_adv_data_raw(uint8_t instance, uint16_t length, const uint8_t *data)
{
	(void)instance, (void)length, (void)data;
	return 0;
}
ble_err_t bk_ble_gap_set_scan_rsp_data_raw(uint8_t instance, uint16_t length, const uint8_t *scan_rsp_data)
{
	(void)instance, (void)length, (void)scan_rsp_data;
	return 0;
}
/* The controller's advertising: a start it takes begins it, a connection ends it (phone_connect). */
static bool ctl_adv;
static int adv_starts;
static bool adv_pending;                  /* a start the worker is about to wait on */
static bool adv_answered = true;          /* its completion comes */
static bk_bt_status_t adv_status;         /* and says this */
static void (*after_adv)(void);           /* the host task's work after it, before the worker runs again, once */
ble_err_t bk_ble_gap_adv_start(uint8_t num_adv, const bk_ble_gap_ext_adv_t *ext_adv)
{
	(void)num_adv, (void)ext_adv;
	adv_starts++;
	adv_pending = true;
	return 0;
}
ble_err_t bk_ble_gap_adv_stop(uint8_t num_adv, const uint8_t *ext_adv_inst)
{
	(void)num_adv, (void)ext_adv_inst;
	return 0;
}
ble_err_t bk_ble_gatts_register_callback(bk_gatts_cb_t callback) { (void)callback; return 0; }
static ble_err_t app_register_rc;
ble_err_t bk_ble_gatts_app_register(uint16_t app_id) { (void)app_id; return app_register_rc; }
ble_err_t bk_ble_gatts_create_attr_tab(const bk_gatts_attr_db_t *db, bk_gatt_if_t gatts_if, uint16_t count,
		uint32_t max_attr_count)
{
	(void)db, (void)gatts_if, (void)count, (void)max_attr_count;
	return 0;
}
ble_err_t bk_ble_gatts_start_service(uint16_t service_attr_handle) { (void)service_attr_handle; return 0; }
int rtos_init_queue(beken_queue_t *qq, const char *name, uint32_t size, uint32_t count)
{
	(void)qq, (void)name, (void)size, (void)count;
	return 0;
}
int rtos_init_recursive_mutex(beken_mutex_t *m) { (void)m; return 0; }
/* The host task's work while the worker waits for mg_lock, once (in_lock). */
static void (*in_lock)(void);
int rtos_lock_recursive_mutex(beken_mutex_t *m)
{
	(void)m;
	void (*f)(void) = in_lock;
	in_lock = NULL;
	if (f) {
		f();
	}
	return 0;
}
int rtos_unlock_recursive_mutex(beken_mutex_t *m) { (void)m; return 0; }
int rtos_init_semaphore(beken_semaphore_t *s, int max) { (void)s, (void)max; return 0; }
int rtos_set_semaphore(beken_semaphore_t *s) { (void)s; return 0; }
/* The worker's wait for a completion. An advertising start's comes inside it, from the host's task. */
int rtos_get_semaphore(beken_semaphore_t *s, uint32_t timeout_ms)
{
	(void)s, (void)timeout_ms;
	if (!adv_pending) {
		return 0;
	}
	adv_pending = false;
	if (!adv_answered) {
		return -1;
	}
	bk_ble_gap_cb_param_t p;
	memset(&p, 0, sizeof(p));
	p.adv_start.status = adv_status;
	ctl_adv = adv_status == BK_BT_STATUS_SUCCESS;
	gap_cb(BK_BLE_GAP_EXT_ADV_START_COMPLETE_EVT, &p);
	void (*f)(void) = after_adv;
	after_adv = NULL;
	if (f) {
		f();
	}
	return 0;
}
int rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn, uint32_t stack,
		void *arg)
{
	(void)t, (void)prio, (void)name, (void)fn, (void)stack, (void)arg;
	return 0;
}
void rtos_delay_milliseconds(uint32_t ms) { (void)ms; }
size_t rtos_get_psram_free_heap_size(void) { return 8u << 20; }
void bk_vprintf_ext(int level, const char *tag, const char *fmt, va_list ap)
{
	(void)level, (void)tag, (void)fmt, (void)ap;
}
int bk_get_mac(uint8_t *mac, int type) { (void)type; memset(mac, 0x11, 6); return 0; }
void bk_reboot(void) {}
static uint64_t aon_us = 1000000;
uint64_t bk_aon_rtc_get_us(void) { return aon_us; }
int bk_fill_rand(void *buf, size_t len) { memset(buf, 0x5A, len); return 0; }
void aitoy_haptics_link_drop(void) {}
void aitoy_motion_proto(mg_proto_config_t *cfg, mg_proto_ops_t *ops) { (void)cfg, (void)ops; }
void mg_bk_app_worker(void) {}
void mg_bk_audio_capture_request(bool start) { (void)start; }
void mg_bk_audio_mic_gain(uint8_t gain) { (void)gain; }
void mg_bk_audio_play_kick(void) {}
static int ptt_offs;
static bool ptt_press;   /* the audio glue's answer: a press's capture is open or held */
bool mg_bk_audio_ptt_off(void)
{
	ptt_offs++;
	return ptt_press;
}
void mg_bk_battery_init(void) {}
uint8_t mg_bk_battery_level(void) { return 100; }
bool mg_bk_battery_poll(void) { return false; }
bool mg_bk_battery_status(mg_battery_status_t *out) { (void)out; return false; }
void mg_bk_console_nus_line(const char *line, bool owner, uint32_t gen, void (*out)(const char *s, void *ctx),
		void *ctx)
{
	(void)line, (void)owner, (void)gen, (void)out, (void)ctx;
}
void mg_bk_set_speaker_volume(uint8_t volume, bool save) { (void)volume, (void)save; }
bool mg_bk_set_up(void) { return true; }
size_t mg_bk_setup_adv(uint8_t *out, size_t cap) { (void)out, (void)cap; return 0; }
static int clear_rc;   /* what the erase returns */
static int clear_answers, clear_erased;
int mg_bk_setup_clear(void) { return clear_rc; }
void mg_proto_clear_done(mg_proto_t *p, bool erased)
{
	(void)p;
	clear_answers++;
	clear_erased = erased;
}
void mg_bk_setup_connected(uint32_t now_ms) { (void)now_ms; }
void mg_bk_setup_disconnected(void) {}
bool mg_bk_setup_idle(void) { return true; }
void mg_bk_setup_init(const uint8_t bd_addr_msb[6]) { (void)bd_addr_msb; }
void mg_bk_setup_mtu(uint16_t mtu) { (void)mtu; }
uint32_t mg_bk_setup_owner_gen(void) { return 1; }
void mg_bk_setup_poll(uint32_t now_ms) { (void)now_ms; }
bool mg_bk_setup_proof_key(uint8_t k[32]) { (void)k; return false; }
size_t mg_bk_setup_read_status(char *out, size_t cap) { (void)out, (void)cap; return 0; }
void mg_bk_setup_rx(const uint8_t *data, size_t len) { (void)data, (void)len; }
int mg_bk_smp_check(void) { return 0; }
void mg_bk_smp_disconnected(void) {}
void mg_bk_smp_rx(const uint8_t *data, uint16_t len) { (void)data, (void)len; }
void mg_bk_smp_service(void) {}
uint32_t mg_bk_smp_wait_ms(void) { return 500; }
uint8_t mg_bk_speaker_volume(void) { return 50; }
void mg_bk_store_clock(int16_t *offset_min, uint8_t *flags) { *offset_min = 0; *flags = 0; }
void mg_bk_store_save_clock(int16_t offset_min, uint8_t flags) { (void)offset_min, (void)flags; }
void mg_bk_store_save_settings(const mg_settings_t *s) { (void)s; }
void mg_bk_store_poll(uint32_t now_ms) { (void)now_ms; }
void mg_bk_store_flush(void) {}
void mg_bk_store_settings(mg_settings_t *out) { memset(out, 0, sizeof(*out)); }
/* The eyes' assistant state and its Wi-Fi hold (mg_bk_board.c): what reached them. */
static int ui_states, ui_last = -1;
static bool ui_hold;
void mg_bk_ui_assistant_state(uint8_t state)
{
	ui_states++;
	ui_last = state;
	ui_hold = state == mg_assistant_state_responding;
}
void mg_bk_ui_assistant_unproven(void) { ui_hold = false; }
void mg_bk_ui_link_changed(void) {}
bool mg_bk_wifi_saved(void) { return false; }
void mg_cmd_before_write(void) {}
bool mg_cmd_busy(void) { return false; }
void mg_cmd_link(bool up) { (void)up; }
void mg_cmd_proto_setup(mg_proto_config_t *cfg, mg_proto_ops_t *ops) { (void)cfg, (void)ops; }
void mg_cmd_worker(void) {}
bool mg_link_fast_answer(mg_link_fast_t *f, bool refused, const mg_link_params_t *cur, mg_link_req_t *req)
{
	(void)f, (void)refused, (void)cur, (void)req;
	return false;
}
bool mg_link_fast_begin(mg_link_fast_t *f, const mg_link_params_t *cur, mg_link_req_t *req)
{
	(void)f, (void)cur, (void)req;
	return false;
}
bool mg_link_fast_end(mg_link_fast_t *f, const mg_link_params_t *cur, mg_link_req_t *req)
{
	(void)f, (void)cur, (void)req;
	return false;
}
bool mg_link_valid(const mg_link_params_t *p) { (void)p; return false; }
size_t mgls_format_name(char *out, size_t cap, const char *model, const uint8_t bd_addr[6])
{
	(void)bd_addr;
	return (size_t)snprintf(out, cap, "MuseGadget-%s", model);
}
bool mg_play_active(const mg_play_t *p) { (void)p; return false; }
void mg_play_init(mg_play_t *p, uint32_t buffer_bytes) { (void)p, (void)buffer_bytes; }
bool mg_proto_capture_pump(mg_proto_t *p) { (void)p; return false; }
int mg_proto_format_utterance(const mg_proto_t *p, char *out, size_t cap) { (void)p, (void)out, (void)cap; return 0; }
static mg_proto_ops_t inited_ops;   /* what mg_bk_ble_start gave the core */
void mg_proto_init(mg_proto_t *p, const mg_proto_config_t *cfg, const mg_proto_ops_t *ops,
		const mg_settings_t *settings)
{
	(void)p, (void)cfg, (void)settings;
	inited_ops = *ops;
}
bool mg_proto_output_waiting(const mg_proto_t *p) { (void)p; return false; }
static bool proven;   /* the connected client's token proof */
bool mg_proto_proof_matched(const mg_proto_t *p) { (void)p; return proven; }
bool mg_proto_pump(mg_proto_t *p) { (void)p; return false; }
bool mg_proto_ready(const mg_proto_t *p) { (void)p; return false; }
void mg_proto_report_battery(mg_proto_t *p) { (void)p; }
bool mg_proto_session_pump(mg_proto_t *p) { (void)p; return false; }
void mg_proto_set_mtu(mg_proto_t *p, uint16_t mtu) { (void)p, (void)mtu; }
const mg_settings_t *mg_proto_settings(const mg_proto_t *p) { (void)p; return NULL; }
void mg_proto_stream_tick(mg_proto_t *p) { (void)p; }
void mg_proto_subscribe(mg_proto_t *p, mg_ch_t ch, bool on) { (void)p, (void)ch, (void)on; }
void mg_proto_tick(mg_proto_t *p) { (void)p; }
bool mg_proto_transfer_active(const mg_proto_t *p) { (void)p; return false; }

/* ---- the phone ---- */
static void phone_connect(uint16_t conn)
{
	bk_ble_gatts_cb_param_t p;
	memset(&p, 0, sizeof(p));
	p.connect.conn_id = conn;
	p.connect.link_role = 1;   /* we're the peripheral */
	ctl_adv = false;           /* legacy connectable advertising stops at a connection */
	gatts_cb(BK_GATTS_CONNECT_EVT, 0, &p);
}

static void phone_disconnect(uint16_t conn)
{
	bk_ble_gatts_cb_param_t p;
	memset(&p, 0, sizeof(p));
	p.disconnect.conn_id = conn;
	p.disconnect.reason = 0x13;
	gatts_cb(BK_GATTS_DISCONNECT_EVT, 0, &p);
}

/* A write on handle index h; with need_rsp, the status it was answered with (-1: none). */
static int gatt_write(int h, const uint8_t *v, uint16_t len, bool need_rsp)
{
	bk_ble_gatts_cb_param_t p;
	memset(&p, 0, sizeof(p));
	p.write.conn_id = s_conn;
	p.write.trans_id = 7;
	p.write.handle = s_h[h];
	p.write.need_rsp = need_rsp;
	p.write.len = len;
	p.write.value = (uint8_t *)v;
	int before = rsp_n;
	gatts_cb(BK_GATTS_WRITE_EVT, 0, &p);
	return rsp_n != before ? (int)rsp_st : -1;
}

static uint16_t read_ccc(int h)
{
	bk_ble_gatts_cb_param_t p;
	memset(&p, 0, sizeof(p));
	p.read.conn_id = s_conn;
	p.read.handle = s_h[h];
	p.read.need_rsp = true;
	gatts_cb(BK_GATTS_READ_EVT, 0, &p);
	return rsp_len == 2 ? (uint16_t)(rsp_val[0] | rsp_val[1] << 8) : 0xFFFF;
}

static void worker_round(void)
{
	ev_t ev;
	link_sync();
	while (rtos_pop_from_queue(&s_events, &ev, 0) == BK_OK) {
		on_event(&ev);
	}
	clear_answer();
	assist_proof_round(mg_proto_proof_matched(&s_proto));
}

/* The writes the protocol was handed since rec_n was last cleared: the index of the first whose first byte is b0. */
static int find(uint8_t b0)
{
	for (int i = 0; i < rec_n; i++) {
		if (rec[i].what == 'w' && rec[i].ch == MG_CH_CONTROL && rec[i].b0 == b0) {
			return i;
		}
	}
	return -1;
}

static void fill_queue(void)
{
	static const uint8_t line[] = "mg\n";
	while (q_n < q_cap) {
		(void)gatt_write(H_NUS_RX, line, sizeof(line) - 1, false);
	}
}

/* A write request the queue can't take is refused, never acknowledged, and changes nothing; with room it's taken. */
static void scenario_refused_when_full(void)
{
	static const uint8_t status[] = {mg_command_request_status};
	static const uint8_t data[] = {0x00, 0x01, 0x02};
	static const uint8_t setup[] = "{\"op\":\"hello\"}";
	static const uint8_t line[] = "mg\n";
	static const uint8_t smp[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
	static const uint8_t on[] = {0x01, 0x00};
	struct {
		int h;
		const uint8_t *v;
		uint16_t len;
		const char *what;
	} w[] = {
		{H_MG_CTL, status, sizeof(status), "a Control write"},
		{H_MG_DATA, data, sizeof(data), "a Data write"},
		{H_LS_RX, setup, sizeof(setup) - 1, "a Link setup write"},
		{H_NUS_RX, line, sizeof(line) - 1, "a Nordic UART line"},
		{H_SMP_CHR, smp, sizeof(smp), "an SMP request"},
		{H_MG_CTL_CCC, on, sizeof(on), "the Control subscription"},
		{H_MG_DATA_CCC, on, sizeof(on), "the Data subscription"},
	};
	phone_connect(1);
	worker_round();
	for (size_t i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
		char what[96];
		fill_queue();
		int n = q_n;
		snprintf(what, sizeof(what), "%s the full queue can't take is refused", w[i].what);
		CHECK(gatt_write(w[i].h, w[i].v, w[i].len, true) == BK_GATT_INSUF_RESOURCE, what);
		CHECK(q_n == n, "nothing more is queued");
		if (w[i].h == H_MG_CTL_CCC || w[i].h == H_MG_DATA_CCC) {
			CHECK(read_ccc(w[i].h) == 0, "a refused subscription reads back as before");
		}
		worker_round();
		snprintf(what, sizeof(what), "%s with room is acknowledged", w[i].what);
		CHECK(gatt_write(w[i].h, w[i].v, w[i].len, true) == BK_GATT_OK, what);
		CHECK(q_n == 1, "and queued");
		if (w[i].h == H_MG_CTL_CCC || w[i].h == H_MG_DATA_CCC) {
			CHECK(read_ccc(w[i].h) == 1, "an acknowledged subscription reads back");
		}
		worker_round();
	}
	phone_disconnect(1);
	worker_round();
}

/* Control writes carry their arrival; a stop_mic written behind a full queue still reaches the protocol, ahead of the
 * start_mic written before it, which keeps its earlier number (mg_proto never starts it then). */
static void scenario_stop_mic_never_lost(void)
{
	static const uint8_t start[] = {mg_command_start_mic, 0x01};
	static const uint8_t stop[] = {mg_command_stop_mic};
	static const uint8_t status[] = {mg_command_request_status};
	static const uint8_t data[] = {0x00, 0x01};
	phone_connect(2);
	worker_round();
	rec_n = 0;
	(void)gatt_write(H_MG_CTL, status, sizeof(status), false);
	(void)gatt_write(H_MG_DATA, data, sizeof(data), false);
	(void)gatt_write(H_MG_CTL, start, sizeof(start), false);
	fill_queue();
	(void)gatt_write(H_MG_CTL, stop, sizeof(stop), false);
	worker_round();
	int st = find(mg_command_request_status), sm = find(mg_command_start_mic), sp = find(mg_command_stop_mic);
	CHECK(st >= 0 && sm >= 0, "the queued Control writes reach the protocol");
	CHECK(sp >= 0, "a stop_mic written while the queue is full reaches the protocol");
	if (st >= 0 && sm >= 0 && sp >= 0) {
		CHECK(rec[st].seq && rec[sm].seq == rec[st].seq + 1, "Control writes are numbered as they arrive");
		CHECK(sp < sm, "the stop_mic is applied before the start_mic still queued");
		CHECK(rec[sp].seq > rec[sm].seq, "and carries the later arrival");
		CHECK(arrived_hi >= rec[sp].seq, "the protocol knows the latest arrival before it runs the queued writes");
	}
	bool data_unnumbered = false;
	for (int i = 0; i < rec_n; i++) {
		data_unnumbered |= rec[i].what == 'w' && rec[i].ch == MG_CH_DATA && rec[i].seq == 0;
	}
	CHECK(data_unnumbered, "a Data write goes unnumbered");
	/* a write request for it is acknowledged however full the queue is: it's taken */
	fill_queue();
	rec_n = 0;
	CHECK(gatt_write(H_MG_CTL, stop, sizeof(stop), true) == BK_GATT_OK, "a stop_mic write request is acknowledged");
	worker_round();
	CHECK(find(mg_command_stop_mic) == 0, "and applied first");
	phone_disconnect(2);
	worker_round();
}

/* A stop_mic the worker hadn't applied when its link went is never applied to the next link. */
static void scenario_stop_stays_with_its_link(void)
{
	static const uint8_t stop[] = {mg_command_stop_mic};
	phone_connect(3);
	worker_round();
	(void)gatt_write(H_MG_CTL, stop, sizeof(stop), false);
	phone_disconnect(3);
	phone_connect(4);
	rec_n = 0;
	worker_round();
	CHECK(rec_n >= 2 && rec[0].what == 'd' && rec[1].what == 'c', "the old link goes, the new one comes");
	CHECK(find(mg_command_stop_mic) < 0, "the old link's stop_mic isn't applied to the new one");
	(void)gatt_write(H_MG_CTL, stop, sizeof(stop), false);
	worker_round();
	CHECK(find(mg_command_stop_mic) >= 0, "the new link's own is");
	phone_disconnect(4);
	worker_round();
}

/* The host task drops the link, connects a new one and takes its start_mic and stop_mic while the worker, inside one
 * round, waits for mg_lock (an MTU change it applies): the new link's stop goes to the new link, after its connect and
 * ahead of the start_mic still queued, never to the old one. */
static void reconnect_with_stop(void)
{
	static const uint8_t start[] = {mg_command_start_mic, 0x01};
	static const uint8_t stop[] = {mg_command_stop_mic};
	phone_disconnect(5);
	phone_connect(6);
	(void)gatt_write(H_MG_CTL, start, sizeof(start), false);
	(void)gatt_write(H_MG_CTL, stop, sizeof(stop), false);
}

static void scenario_stop_across_a_reconnect(void)
{
	bk_ble_gatts_cb_param_t p;
	phone_connect(5);
	worker_round();
	memset(&p, 0, sizeof(p));
	p.mtu.conn_id = 5;
	p.mtu.mtu = 185;
	gatts_cb(BK_GATTS_MTU_EVT, 0, &p);
	rec_n = 0;
	in_lock = reconnect_with_stop;
	worker_round();
	worker_round();
	int c = -1, sp = find(mg_command_stop_mic), sm = find(mg_command_start_mic);
	for (int i = 0; i < rec_n; i++) {
		if (rec[i].what == 'c') {
			c = i;
		}
	}
	CHECK(c >= 0 && sp > c, "the new link's stop_mic reaches the protocol after its connect");
	CHECK(sm < 0 || sp < sm, "and ahead of the start_mic written before it");
	phone_disconnect(6);
	worker_round();
}

/* A proven client's responding holds Wi-Fi back only while its proof stands: a new challenge (the core resets the
 * proof) ends the hold at the next round, and the unproven client's repeated thinking or responding then moves nothing
 * (no face timer, no hold); its idle still ends a turn. */
static void scenario_assistant_hold_bound_to_proof(void)
{
	proven = true;
	op_assistant_state(NULL, mg_assistant_state_responding);
	worker_round();
	CHECK(ui_states == 1 && ui_hold, "a proven client's responding holds Wi-Fi back");
	proven = false;   /* a new challenge: the core reset the proof */
	worker_round();
	CHECK(!ui_hold, "its proof ended: the hold ends at the next round");
	for (int i = 0; i < 3; i++) {
		op_assistant_state(NULL, mg_assistant_state_responding);
		op_assistant_state(NULL, mg_assistant_state_thinking);
		worker_round();
	}
	CHECK(ui_states == 1 && !ui_hold, "the unproven client's responding and thinking move nothing");
	op_assistant_state(NULL, mg_assistant_state_idle);
	CHECK(ui_states == 2 && ui_last == mg_assistant_state_idle, "its idle ends a turn");
}

/* A sealed clear is answered with what the erase did: failed when the owner's data or the set didn't go (refused, or
 * recorded and not done yet). */
static void scenario_sealed_clear_answer(void)
{
	clear_rc = -2;
	CHECK(op_proof_clear_async(NULL), "the sealed clear runs here and is answered later");
	worker_round();
	CHECK(clear_answers == 1 && !clear_erased, "an erase that didn't go is answered as failed");
	clear_rc = -1;   /* recorded, finishing on its own */
	CHECK(op_proof_clear_async(NULL), "again, one recorded and not done");
	worker_round();
	CHECK(clear_answers == 2 && !clear_erased, "answered as failed too");
	clear_rc = 0;
	CHECK(op_proof_clear_async(NULL), "again");
	worker_round();
	CHECK(clear_answers == 3 && clear_erased, "one that went, as erased");
	worker_round();
	CHECK(clear_answers == 3, "each answered once");
}

/* The ops mg_bk_ble_start gives the protocol core carry the 64-bit AON clock for the press window (mono_ms, as the
 * ESP32's op_mono): without it the core's window would read the 32-bit now_ms, and a press would come back into it
 * 49.7 days on (the window itself on such a clock: esp32/tests/mg_proto_harness.c, "a press 2^32 ms back is never
 * taken again"). The start stops at the GATT app's registration, right after the core's init. */
static void scenario_press_clock_wired(void)
{
	app_register_rc = -1;
	CHECK(mg_bk_ble_start() == -2 && inited_ops.mono_ms == op_mono, "the press window reads the 64-bit AON clock");
	app_register_rc = 0;
}

/* Link modes aren't implemented on this host, so the core is given none of their ops: without them it lists neither
 * setting 16 (link_mode) nor 17 (link_params) and refuses a read or a write of either (mg_proto.c's
 * link_modes_offered; esp32/tests/mg_proto_harness.c, "Without the ops neither setting exists"). After
 * scenario_press_clock_wired's start. */
static void scenario_no_link_modes(void)
{
	CHECK(!inited_ops.link_mode && !inited_ops.set_link_mode && !inited_ops.link_params,
	      "the core gets no link-mode ops: settings 16 and 17 aren't listed");
}

/* Push-to-talk switched off is told where the core changes it (ops.ptt_off) to the audio glue, whose answer (a press's
 * capture open or held: drop its output still queued) goes back to the core. */
static void scenario_ptt_off_wired(void)
{
	ptt_offs = 0;
	ptt_press = true;
	CHECK(inited_ops.ptt_off && inited_ops.ptt_off(inited_ops.ctx) && ptt_offs == 1,
	      "the core's ptt_off: the audio glue told, a press's capture cut");
	ptt_press = false;
	CHECK(!inited_ops.ptt_off(inited_ops.ctx) && ptt_offs == 2, "no press's capture: nothing cut");
}

/* The link the protocol speaks on: a new number with every connection the worker applies. */
static void scenario_link_gen(void)
{
	phone_connect(7);
	worker_round();
	uint32_t first = mg_bk_link_gen();
	phone_disconnect(8);
	worker_round();
	phone_connect(9);
	worker_round();
	CHECK(first != 0 && mg_bk_link_gen() != first, "each connection: its own link number");
	phone_disconnect(10);
	worker_round();
}

/* The protocol's clock latched for one hold: the reading taken, the protocol's clock stays there while the clock moves,
 * and it follows the clock again once released. */
static void scenario_clock_hold(void)
{
	aon_us = 5000000;
	uint32_t t = mg_bk_clock_hold();
	aon_us += 7000;
	CHECK(t == 5000 && op_now(NULL) == 5000, "held: the protocol's clock stays at the reading");
	mg_bk_clock_release();
	CHECK(op_now(NULL) == 5007, "released: it follows the clock again");
	aon_us = 1000000;
}

/* The worker's round with its advertising step, as worker() ends one. */
static void worker_adv_round(void)
{
	worker_round();
	adv_round();
}

static void connect_in_wait(void)
{
	phone_connect(21);
}

static void come_and_go_in_wait(void)
{
	phone_connect(22);
	phone_disconnect(22);
}

/* With no phone connected the gadget advertises: a connection ends the controller's advertising, and the worker starts
 * it again once that link is gone, also when the connection came inside the worker's wait for a start's completion
 * (the host's task ran ahead of it), and when it went there too. A start the controller refuses, or never answers,
 * isn't taken for advertising: it's tried again the next round. */
static void scenario_advertising_restarts(void)
{
	if (s_conn != 0xFFFF) {
		phone_disconnect(s_conn);   /* the scenario before left its link up */
	}
	worker_adv_round();
	worker_adv_round();
	CHECK(ctl_adv && adv_starts == 1, "no link: advertising, started once");
	phone_connect(20);
	worker_adv_round();
	phone_disconnect(20);
	worker_adv_round();
	CHECK(ctl_adv && adv_starts == 2, "a link came and went: advertising again");
	phone_connect(20);
	worker_adv_round();
	phone_disconnect(20);
	after_adv = connect_in_wait;
	worker_adv_round();
	CHECK(!ctl_adv && adv_starts == 3 && s_conn == 21, "a central connects inside the wait for a start's completion");
	worker_adv_round();
	phone_disconnect(21);
	worker_adv_round();
	CHECK(ctl_adv && adv_starts == 4, "and leaves: advertising again");
	phone_connect(20);
	worker_adv_round();
	phone_disconnect(20);
	after_adv = come_and_go_in_wait;
	worker_adv_round();
	worker_adv_round();
	CHECK(ctl_adv && adv_starts == 6, "one that came and went inside the wait: advertising again");
	phone_connect(20);
	worker_adv_round();
	phone_disconnect(20);
	adv_status = BK_BT_STATUS_COMMAND_DISALLOWED;
	worker_adv_round();
	adv_status = BK_BT_STATUS_SUCCESS;
	adv_answered = false;
	worker_adv_round();
	CHECK(!ctl_adv && adv_starts == 8, "a start the controller refuses, then one it never answers: each tried again");
	adv_answered = true;
	worker_adv_round();
	worker_adv_round();
	bool on;
	uint16_t interval_ms;
	mg_bk_ble_adv_state(&on, &interval_ms);
	CHECK(ctl_adv && adv_starts == 9 && on, "until one starts: advertising, and not started again");
}

int main(void)
{
	for (int i = 0; i < H_COUNT; i++) {
		s_h[i] = (uint16_t)(0x100 + i);
	}
	s_events = (beken_queue_t)q;
	static int lock_token;
	s_lock = (beken_mutex_t)&lock_token;   /* mg_lock goes through the stub above */
	scenario_refused_when_full();
	scenario_stop_mic_never_lost();
	scenario_stop_stays_with_its_link();
	scenario_stop_across_a_reconnect();
	scenario_sealed_clear_answer();
	scenario_press_clock_wired();
	scenario_no_link_modes();
	scenario_assistant_hold_bound_to_proof();
	scenario_ptt_off_wired();
	scenario_link_gen();
	scenario_clock_hold();
	scenario_advertising_restarts();
	if (fails) {
		printf("FAIL ble glue writes: %d of %d checks\n", fails, checks);
		return 1;
	}
	printf("PASS ble glue writes (%d checks)\n", checks);
	return 0;
}
