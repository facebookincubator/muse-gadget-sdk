# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BLE_SERVER_C = ROOT / "main" / "ble_server.c"


def _function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[brace + 1 : i]
    raise AssertionError(f"could not find end of {signature}")


class LinkBleLifecycleContractTest(unittest.TestCase):

    def test_forgetting_phones_leaves_nothing_of_them(self) -> None:
        # Settings' "Forget paired phones": with the stack up, NimBLE's store and then its NVS namespace, which holds
        # the address records (rpa_rec_*) ble_store_clear() never matches and any bond a failed delete left there.
        # With the stack still down (the lazy-BLE boards), the namespace, and the first connection clears a store a
        # racing start had already loaded.
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        source = (ROOT / "components" / "muse" / "muse_ble.c").read_text()
        fns = ""
        if "static void forget_addr_records(void)" in source:
            fns += "static void forget_addr_records(void)\n{" + _function_body(source, "static void forget_addr_records(void)") + "}\n"
        if "static esp_err_t erase_bond_ns(void)" in source:
            fns += "static esp_err_t erase_bond_ns(void)\n{" + _function_body(source, "static esp_err_t erase_bond_ns(void)") + "}\n"
        fns += "void muse_ble_forget_all(void)\n{" + _function_body(source, "void muse_ble_forget_all(void)") + "}\n"
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef int esp_err_t;
typedef unsigned nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define MYNEWT_VAL(x) 4
#define BLE_STORE_OBJ_TYPE_PEER_ADDR 7
typedef struct { unsigned char type, val[6]; } ble_addr_t;
struct ble_store_value_rpa_rec { ble_addr_t peer_rpa_addr, peer_addr; };
union ble_store_key { struct { ble_addr_t peer_rpa_addr; unsigned char idx; } rpa_rec; };
#define ESP_LOGI(tag, ...) ((void)(tag), printf(__VA_ARGS__), puts(""))
#define ESP_LOGE(tag, ...) ((void)(tag), printf(__VA_ARGS__), puts(""))
#define NIMBLE_BOND_NS "nimble_bond"
static const char *TAG = "t";
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }
static bool started, s_forget_pending;
static int ram_bonds, nvs_bonds, nvs_addr_records, ram_addr_records, erase_fails;
static bool muse_link_ble_started(void) { return started; }
/* IDF v6.0.1: the bonds from RAM and their NVS copies; never the address records. */
static int ble_store_clear(void) { ram_bonds = 0; nvs_bonds = 0; return 0; }
static esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) {
    assert(!strcmp(ns, NIMBLE_BOND_NS));
    (void)mode;
    *h = 1;
    return ESP_OK;
}
/* The address records: rpa_rec_1.. in NVS, each with its copy in RAM, which a later store write puts back. */
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len) {
    (void)h;
    int i = 0;
    if (sscanf(key, "rpa_rec_%d", &i) != 1 || i < 1 || i > nvs_addr_records) return ESP_ERR_NVS_NOT_FOUND;
    struct ble_store_value_rpa_rec v;
    memset(&v, 0, sizeof(v));
    v.peer_rpa_addr.val[0] = (unsigned char)i;
    memcpy(out, &v, sizeof(v));
    *len = sizeof(v);
    return ESP_OK;
}
static int ble_store_delete(int type, const union ble_store_key *k) {
    assert(type == BLE_STORE_OBJ_TYPE_PEER_ADDR && k->rpa_rec.peer_rpa_addr.val[0]);
    if (ram_addr_records) ram_addr_records--;
    return 0;
}
static esp_err_t nvs_erase_all(nvs_handle_t h) {
    (void)h;
    if (erase_fails) return 0x1105;
    nvs_bonds = nvs_addr_records = 0;
    return ESP_OK;
}
static esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static void nvs_close(nvs_handle_t h) { (void)h; }
@FNS@
int main(void) {
    for (int on = 0; on < 2; on++) {
        started = on;
        s_forget_pending = false;
        ram_bonds = on ? 2 : 0;
        nvs_bonds = 2;
        nvs_addr_records = 2;   /* two phones' random addresses and identities */
        ram_addr_records = on ? 2 : 0;
        muse_ble_forget_all();
        assert(ram_bonds == 0 && nvs_bonds == 0 && nvs_addr_records == 0);
        assert(ram_addr_records == 0);   /* through the store: RAM's copies go too, so none is written back */
        assert(s_forget_pending == !on);   /* stack down: the first connection clears a store a start loaded */
    }
    puts("PASS nothing of the phones left");
    return 0;
}
""".replace("@FNS@", fns)
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / "forget.c", str(Path(tmp) / "forget")
            src.write_text(harness)
            subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", str(src),
                            "-o", exe], check=True)
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
        self.assertIn("PASS nothing of the phones left", out)
        gap = _function_body(source, "int muse_ble_gap_event(struct ble_gap_event *ev)")
        connect = gap[gap.index("case BLE_GAP_EVENT_CONNECT:"):gap.index("case BLE_GAP_EVENT_DISCONNECT:")]
        self.assertIn("if (s_forget_pending) {", connect)
        self.assertLess(connect.index("s_forget_pending = false;"), connect.index("ble_store_clear();"))

    def test_chunked_transmit_checks_capacity_before_framing(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        ble = BLE_SERVER_C.read_text()
        constants = "\n".join(line for line in ble.splitlines() if line.startswith((
            "#define MAX_NOTIFY_CHUNK", "#define CHUNK_HEADER_BYTES", "#define CHUNK_MAGIC",
        )))
        body = _function_body(ble, "static bool send_chunked_locked(")
        harness = constants + r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
#define vTaskDelay(ticks) ((void)(ticks))
static uint16_t s_mtu;
static bool s_shutting_down;
static char payload[221];
static size_t capacity, total_len, expected_chunks, sent_chunks, sent_bytes;
static bool link_pairing_record_session_is_current(uint32_t generation) {
    return generation == 1;
}
static bool notify_payload(const uint8_t *data, size_t len) {
    assert(s_mtu > 6 && len >= CHUNK_HEADER_BYTES);
    assert(len <= MAX_NOTIFY_CHUNK && len <= (size_t)s_mtu - 3);
    assert(data[0] == CHUNK_MAGIC && data[1] == sent_chunks);
    assert(data[2] == expected_chunks);
    size_t remaining = total_len - sent_bytes;
    size_t expected_len = remaining < capacity ? remaining : capacity;
    assert(len - CHUNK_HEADER_BYTES == expected_len);
    assert(!memcmp(data + CHUNK_HEADER_BYTES, payload + sent_bytes, expected_len));
    sent_bytes += expected_len;
    sent_chunks++;
    return true;
}
"""
        harness += "static bool send_chunked_locked(const char *data, uint32_t record_generation) {"
        harness += body + "}\n"
        harness += r"""
static void check(uint16_t mtu, size_t usable, size_t len) {
    s_mtu = mtu;
    capacity = usable;
    total_len = len;
    sent_chunks = sent_bytes = 0;
    for (size_t i = 0; i < len; i++) payload[i] = (char)('!' + i % 90);
    payload[len] = '\0';
    expected_chunks = usable ? (len ? (len + usable - 1) / usable : 1) : 0;
    assert(send_chunked_locked(payload, 1) == (usable != 0));
    assert(sent_chunks == expected_chunks);
    assert(sent_bytes == (usable ? len : 0));
}
int main(void) {
    const size_t lengths[] = {0, 1, 220};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        for (uint16_t mtu = 0; mtu <= 23; mtu++) {
            check(mtu, mtu > 6 ? mtu - 6 : 0, lengths[i]);
        }
        const struct { uint16_t mtu; size_t usable; } cases[] = {
            {64, 58}, {162, 156}, {163, 157}, {164, 157},
            {185, 157}, {247, 157}, {517, 157}, {UINT16_MAX, 157},
        };
        for (size_t j = 0; j < sizeof(cases) / sizeof(cases[0]); j++) {
            check(cases[j].mtu, cases[j].usable, lengths[i]);
        }
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "ble_chunk_capacity.c"
            binary = source.with_suffix("")
            source.write_text(harness)
            compiled = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 str(source), "-o", str(binary)], capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=5)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_chunked_receive_sizes_its_buffer_to_the_message(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        ble = BLE_SERVER_C.read_text()
        constants = "\n".join(line for line in ble.splitlines() if line.startswith((
            "#define MAX_RX_TOTAL_BYTES", "#define CHUNK_HEADER_BYTES", "#define CHUNK_MAGIC",
        )))
        harness = constants + r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
static size_t largest_free_block;
static void *limited_malloc(size_t n) {
    return n > largest_free_block ? NULL : malloc(n);
}
static void *limited_realloc(void *p, size_t n) {
    return n > largest_free_block ? NULL : realloc(p, n);
}
#define malloc limited_malloc
#define realloc limited_realloc
static uint16_t s_mtu;
static uint8_t *s_rx_buf;
static size_t s_rx_len, s_rx_cap;
static uint8_t s_rx_total, s_rx_count, s_rx_next_idx;
"""
        harness += "static void rx_reset_locked(void) {"
        harness += _function_body(ble, "static void rx_reset_locked(") + "}\n"
        harness += ("static void handle_rx_write_locked(const uint8_t *data, size_t len,"
                    " uint8_t **complete, size_t *complete_len) {")
        harness += _function_body(ble, "static void handle_rx_write_locked(") + "}\n"
        harness += r"""
// Returns the reassembled length, or 0 when the message was dropped.
// Chunk i is chunks[i] long, the last one whatever remains.
static size_t send_chunks(size_t len, const size_t *chunks, size_t total) {
    static uint8_t message[MAX_RX_TOTAL_BYTES + 1], frame[CHUNK_HEADER_BYTES + 512];
    for (size_t i = 0; i < len; i++) message[i] = (uint8_t)(i * 7 + 1);
    uint8_t *complete = NULL;
    size_t complete_len = 0;
    for (size_t i = 0, off = 0; i < total; off += chunks[i++]) {
        size_t flen = i + 1 == total ? len - off : chunks[i];
        frame[0] = CHUNK_MAGIC;
        frame[1] = (uint8_t)i;
        frame[2] = (uint8_t)total;
        memcpy(frame + CHUNK_HEADER_BYTES, message + off, flen);
        assert(!complete);
        handle_rx_write_locked(frame, flen + CHUNK_HEADER_BYTES, &complete, &complete_len);
    }
    if (!complete) return 0;
    assert(complete_len == len && !memcmp(complete, message, len));
    free(complete);
    return complete_len;
}
static size_t send_message(size_t len, size_t chunk) {
    static size_t chunks[MAX_RX_TOTAL_BYTES + 1];
    size_t total = (len + chunk - 1) / chunk;
    for (size_t i = 0; i < total; i++) chunks[i] = chunk;
    return send_chunks(len, chunks, total);
}
int main(void) {
    // The Muse app's credentials message, with the 7 KB largest free block
    // the FoloToy AI Passport has while pairing.
    s_mtu = 247;
    largest_free_block = 7168;
    assert(send_message(2800, 241) == 2800);
    // The overall limit stays.
    largest_free_block = SIZE_MAX;
    assert(send_message(MAX_RX_TOTAL_BYTES, 241) == MAX_RX_TOTAL_BYTES);
    assert(send_message(MAX_RX_TOTAL_BYTES + 1, 241) == 0);
    // Chunks longer than one ATT write, and chunks before the MTU is known.
    assert(send_message(1500, 500) == 1500);
    s_mtu = 23;
    assert(send_message(2800, 241) == 2800);
    // A later chunk longer than the first, e.g. a long write after a short
    // one, or a first chunk that arrived before the MTU was known.
    s_mtu = 247;
    assert(send_chunks(741, (const size_t[]){241, 500}, 2) == 741);
    s_mtu = 23;
    assert(send_chunks(1100, (const size_t[]){100, 500, 500}, 3) == 1100);
    // ...but still not past the overall limit.
    s_mtu = 247;
    size_t past_limit[17] = {241};
    for (size_t i = 1; i < 17; i++) past_limit[i] = 500;
    assert(send_chunks(MAX_RX_TOTAL_BYTES + 1, past_limit, 17) == 0);
    // Growing needs the memory too.
    largest_free_block = 482;
    assert(send_chunks(741, (const size_t[]){241, 500}, 2) == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "ble_rx_reassembly.c"
            binary = source.with_suffix("")
            source.write_text(harness)
            compiled = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 str(source), "-o", str(binary)], capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=5)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


if __name__ == "__main__":
    unittest.main()
