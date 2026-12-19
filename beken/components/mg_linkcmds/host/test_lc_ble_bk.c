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
 * test_lc_ble_bk: lc_ble_bk.c's read operation setup and immediate-failure cleanup, on the SDK's Bluetooth types.
 * When op_run fails at once, s_op.buf/cap/len are cleared under s_mtx; the next read sets kind, handle, buf, cap and
 * len in one lock hold, so a late handle-0 read event arriving between op_begin and the read's setup leaves the old
 * buffer untouched and the next read waits for its own answer. The file under test is included whole. V=1 shows logs.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../lc_ble_bk.c"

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
	if (getenv("V")) {
		va_list ap;
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
}

/* ---- fake RTOS + callback injector ---- */

static int mtx_held, sem_count;
static uint32_t now_ms = 1000;
static bool in_cb, read_char_called, inject_late_on_lock;
static int late_delivered, waited_for_own, half_armed;
static ble_err_t read_char_rc = BK_OK;
static uint16_t active_conn = 7, next_handle = 0x0020;
static uint8_t *next_buf;
static const uint8_t late_val[] = "LATE-STALE-DATA";
static const uint8_t real_val[] = "OWN-ANSWER";

static void deliver_read_evt(uint16_t conn, uint16_t handle, const uint8_t *val, uint16_t len)
{
	uint8_t copy[64];
	memcpy(copy, val, len);
	bk_ble_gattc_cb_param_t ev = {0};
	ev.read.status = 0;
	ev.read.conn_id = conn;
	ev.read.handle = handle;
	ev.read.value = copy;
	ev.read.value_len = len;
	in_cb = true;
	gattc_cb(BK_GATTC_READ_CHAR_EVT, s_gattc_if, &ev);
	in_cb = false;
}

uint32_t rtos_get_time(void) { return now_ms; }
void rtos_delay_milliseconds(uint32_t ms) { now_ms += ms; }

bk_err_t rtos_init_mutex(beken_mutex_t *m)
{
	*m = (void *)1;
	return BK_OK;
}

bk_err_t rtos_lock_mutex(beken_mutex_t *m)
{
	if (inject_late_on_lock && !in_cb && !read_char_called) {
		late_delivered++;
		deliver_read_evt(active_conn, 0, late_val, (uint16_t)(sizeof(late_val) - 1));
	}
	CHECK(!mtx_held, "mutex not re-entered");
	mtx_held++;
	(void)m;
	return BK_OK;
}

bk_err_t rtos_unlock_mutex(beken_mutex_t *m)
{
	CHECK(mtx_held == 1, "mutex unlock balanced");
	if (inject_late_on_lock && !in_cb && !read_char_called && s_op.kind == OP_READ &&
	    (s_op.handle != next_handle || s_op.buf != next_buf)) {
		half_armed++;
	}
	mtx_held--;
	(void)m;
	return BK_OK;
}

bk_err_t rtos_init_semaphore(beken_semaphore_t *s, int max)
{
	(void)max;
	*s = (void *)1;
	sem_count = 0;
	return BK_OK;
}

bk_err_t rtos_set_semaphore(beken_semaphore_t *s)
{
	(void)s;
	sem_count = 1;
	return BK_OK;
}

bk_err_t rtos_get_semaphore(beken_semaphore_t *s, uint32_t ms)
{
	(void)s;
	if (sem_count > 0) {
		sem_count--;
		return BK_OK;
	}
	if (ms == 0) {
		return BK_FAIL;
	}
	if (read_char_called && !waited_for_own) {
		waited_for_own++;
		deliver_read_evt(active_conn, next_handle, real_val, (uint16_t)(sizeof(real_val) - 1));
		if (sem_count > 0) {
			sem_count--;
			return BK_OK;
		}
	}
	return BK_FAIL;
}

/* ---- board and SDK stubs ---- */

static const uint8_t s_addr[6] = {0xC5, 0x34, 0x12, 0x9F, 0x53, 0x83};
bool mg_bk_turn_streaming(void) { return false; }
bool mg_bk_connected(void) { return false; }
const uint8_t *mg_bk_bd_addr(void) { return s_addr; }
const char *mg_bk_name(void) { return "MuseGadget-AIT1-9F5383"; }
void mg_bk_ble_set_central(void (*gap)(int event, void *param)) { (void)gap; }
void mg_bk_ble_adv_state(bool *on, uint16_t *interval_ms) { *on = false; *interval_ms = 100; }
void mg_bk_ble_set_adv_interval(uint16_t interval_ms) { (void)interval_ms; }
int lc_register(const mg_bk_cmd_t *cmd) { (void)cmd; return 0; }
bool lc_job_submit(uint32_t call, const char *name, const cJSON *params, lc_job_fn fn)
{
	(void)call, (void)name, (void)params, (void)fn;
	return false;
}
uint32_t lc_job_left_ms(void) { return 10000; }

void ble_commands_init(const ble_commands_ops_t *ops) { (void)ops; }
cJSON *ble_commands_run(const char *name, const cJSON *params) { (void)name, (void)params; return NULL; }
void ble_commands_cleanup(void) {}

uint8_t bk_ble_get_max_conn_idx_count(void) { return 4; }
ble_err_t bk_ble_gattc_register_callback(bk_gattc_cb_t callback) { (void)callback; return BK_OK; }
ble_err_t bk_ble_gattc_app_register(uint16_t app_id) { (void)app_id; return BK_OK; }
ble_err_t bk_ble_gap_set_rand_addr(bk_bd_addr_t rand_addr) { (void)rand_addr; return BK_OK; }
ble_err_t bk_ble_gap_set_scan_params(const bk_ble_ext_scan_params_t *params) { (void)params; return BK_OK; }
ble_err_t bk_ble_gap_start_scan(uint32_t duration, uint16_t period) { (void)duration, (void)period; return BK_OK; }
ble_err_t bk_ble_gap_stop_scan(void) { return BK_OK; }
ble_err_t bk_ble_gap_connect(bk_gap_create_conn_params_t *param) { (void)param; return BK_OK; }
ble_err_t bk_ble_gap_cancel_connect(void) { return BK_OK; }
ble_err_t bk_ble_gap_disconnect(bk_bd_addr_t remote_device) { (void)remote_device; return BK_OK; }
ble_err_t bk_ble_gap_create_bond(bk_bd_addr_t bd_addr) { (void)bd_addr; return BK_OK; }
ble_err_t bk_ble_gattc_send_mtu_req(bk_gatt_if_t gattc_if, uint16_t conn_id) { (void)gattc_if, (void)conn_id; return BK_OK; }
ble_err_t bk_ble_gattc_discover(bk_gatt_if_t gattc_if, uint16_t conn_id, bk_gatt_auth_req_t auth_req)
{
	(void)gattc_if, (void)conn_id, (void)auth_req;
	return BK_OK;
}
ble_err_t bk_ble_gattc_read_char(bk_gatt_if_t gattc_if, uint16_t conn_id, uint16_t handle, bk_gatt_auth_req_t auth_req)
{
	(void)gattc_if, (void)conn_id, (void)handle, (void)auth_req;
	read_char_called = true;
	return read_char_rc;
}
ble_err_t bk_ble_gattc_write_char(bk_gatt_if_t gattc_if, uint16_t conn_id, uint16_t handle, uint16_t value_len,
				  uint8_t *value, bk_gatt_write_type_t write_type, bk_gatt_auth_req_t auth_req)
{
	(void)gattc_if, (void)conn_id, (void)handle, (void)value_len, (void)value, (void)write_type, (void)auth_req;
	return BK_OK;
}
ble_err_t bk_ble_gattc_write_char_descr(bk_gatt_if_t gattc_if, uint16_t conn_id, uint16_t handle, uint16_t value_len,
					uint8_t *value, bk_gatt_write_type_t write_type, bk_gatt_auth_req_t auth_req)
{
	(void)gattc_if, (void)conn_id, (void)handle, (void)value_len, (void)value, (void)write_type, (void)auth_req;
	return BK_OK;
}
ble_err_t bk_ble_gattc_prepare_write(bk_gatt_if_t gattc_if, uint16_t conn_id, uint16_t handle, uint16_t offset,
				     uint16_t value_len, uint8_t *value, bk_gatt_auth_req_t auth_req)
{
	(void)gattc_if, (void)conn_id, (void)handle, (void)offset, (void)value_len, (void)value, (void)auth_req;
	return BK_OK;
}
ble_err_t bk_ble_gattc_execute_write(bk_gatt_if_t gattc_if, uint16_t conn_id, bool is_execute)
{
	(void)gattc_if, (void)conn_id, (void)is_execute;
	return BK_OK;
}

/*
 * One read fails at once in op_run, then a late handle-0 read event arrives between op_begin and the next read's
 * setup: the first read's buffer stays untouched, s_op is never exposed half-armed, and the next read waits for its
 * own answer.
 */
static void test_read_immediate_fail_late_evt(void)
{
	lc_ble_bk_start();
	s_gattc_reg = true;
	s_gattc_if = 3;
	s_conns[0] = (slot_t){.used = true, .up = true, .conn = active_conn, .mtu = 247};

	uint8_t old_buf[BLE_CLIENT_MAX_VALUE], sentinel[BLE_CLIENT_MAX_VALUE];
	memset(old_buf, 0xA5, sizeof(old_buf));
	memset(sentinel, 0xA5, sizeof(sentinel));

	/* Read 1: op_run fails at once. */
	read_char_rc = BK_FAIL;
	read_char_called = false;
	size_t len1 = 99;
	int rc1 = ble_client_read(active_conn, 0x0010, old_buf, sizeof(old_buf), &len1);
	CHECK(rc1 == BLE_CLIENT_EBUSY && len1 == 0, "first read fails at once");
	CHECK(s_op.kind == OP_NONE && s_op.buf == NULL && s_op.cap == 0 && s_op.len == 0,
	      "immediate-failure path clears s_op.buf, cap and len");

	/* Read 2: deliver a late handle-0 read event on every lock acquisition before bk_ble_gattc_read_char. */
	uint8_t new_buf[BLE_CLIENT_MAX_VALUE];
	memset(new_buf, 0x5A, sizeof(new_buf));
	next_buf = new_buf;
	read_char_rc = BK_OK;
	read_char_called = false;
	waited_for_own = 0;
	late_delivered = 0;
	half_armed = 0;
	inject_late_on_lock = true;

	size_t len2 = 0;
	int rc2 = ble_client_read(active_conn, next_handle, new_buf, sizeof(new_buf), &len2);
	inject_late_on_lock = false;

	CHECK(late_delivered >= 1, "handle-0 late read event was delivered");
	CHECK(half_armed == 0, "OP_READ never published before handle and buffer are set");
	CHECK(memcmp(old_buf, sentinel, sizeof(old_buf)) == 0, "old buffer is untouched");
	CHECK(waited_for_own == 1, "next read waits for its own answer");
	CHECK(rc2 == 0 && len2 == sizeof(real_val) - 1 && memcmp(new_buf, real_val, len2) == 0,
	      "next read returns its own answer");
	CHECK(s_op.kind == OP_NONE && s_op.buf == NULL && s_op.cap == 0 && s_op.len == 0,
	      "completed read leaves s_op buffer state clear");
}

int main(void)
{
	test_read_immediate_fail_late_evt();
	printf("%s lc_ble_bk read op immediate failure and late handle-0 event: %d checks, %d failed\n",
	       fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
