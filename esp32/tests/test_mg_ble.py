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

"""musegadgets BLE: the protocol state machine
(components/muse_gadget_ble/mg_proto.c) with the token proof against
protocols/test-vectors/mg-token-proof-v1.json, the offline clip queue with
power cuts, and the BLE/Wi-Fi routing policy, compiled for the host."""

from __future__ import annotations

import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock on a driver's input: host_child.py)
from host_opus import opus_dir  # noqa: E402 (libopus 1.6.1, fetched and checked: host_opus.py)
from host_sanitizers import sanitizer_flags, sanitizers  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MG = ROOT / "components/muse_gadget_ble"
PROTOCOLS = ROOT.parent / "protocols"
PROOF_VECTORS = PROTOCOLS / "test-vectors/mg-token-proof-v1.json"
# The sealed device session's shared seal and the credentials-only session
# (xplat/mg_device_session layers 1 and 2, vendored unchanged) on the
# component's token proof crypto: built with every harness that builds
# mg_session.c, as components/muse_gadget_ble does.
SEAL_SRCS = [ROOT.parent / "xplat/mg_device_session/src/mg_session_seal.c", MG / "mg_seal_crypto.c",
             ROOT.parent / "xplat/mg_device_session/src/mg_device_session.c"]
SEAL_INCS = [MG / "seal", ROOT.parent / "xplat/mg_device_session/include"]


def proof_vectors_header(directory: Path) -> Path:
    """mg_proof_vectors.h: the token proof vectors as C strings (hex, and the UTF-8 inputs)."""
    data = json.loads(PROOF_VECTORS.read_text(encoding="utf-8"))

    def c(text: str) -> str:
        return '"' + "".join(f"\\x{b:02x}" for b in text.encode("utf-8")) + '"'

    rows = []
    for v in data["vectors"]:
        f = v["frames"]
        rows.append("    { " + ", ".join([
            c(v["access_token"]), c(v["node_id"]), c(v["client_nonce"]), c(v["device_nonce"]), c(v["K"]),
            c(v["device_mac"]), c(v["client_mac"]), c(f["challenge"]), c(f["response"]), c(f["confirm"]),
        ]) + " },")
    header = directory / "mg_proof_vectors.h"
    header.write_text(
        "#pragma once\n/* Generated from protocols/test-vectors/mg-token-proof-v1.json. */\n"
        "static const struct {\n    const char *access, *node, *cn, *dn, *k, *dmac, *cmac, *challenge, "
        "*response, *confirm;\n} PROOF_VECTORS[] = {\n" + "\n".join(rows) + "\n};\n")
    return header


def compile_and_run(test: unittest.TestCase, sources: list[Path], defines: list[str], includes: list[Path],
                    extra: list[str] | None = None, args: list[str] | None = None, cwd: Path | None = None,
                    vendor: list[Path] | None = None) -> str:
    """Builds the harness and firmware sources strictly, vendored codec sources as upstream ships them."""
    cc = shlex.split(os.environ.get("CC", "cc"))
    if any(Path(src).name == "mg_session.c" for src in sources):
        sources = [*sources, *(x for x in SEAL_SRCS if x not in sources)]
        includes = [*includes, *SEAL_INCS]
    with tempfile.TemporaryDirectory(prefix="mg-test-") as tmp:
        exe = Path(tmp) / "harness"
        # _DEFAULT_SOURCE: M_PI, strnlen and posix_memalign under -std=c11 on glibc.
        common = ["-std=c11", "-D_DEFAULT_SOURCE", "-O1", *[f"-D{d}" for d in defines]]
        for inc in includes:
            common += ["-I", str(inc)]
        objs = []
        for i, src in enumerate(vendor or []):
            obj = Path(tmp) / f"v{i}_{src.stem}.o"
            r = subprocess.run([*cc, *common, "-w", "-c", str(src), "-o", str(obj)], text=True, capture_output=True)
            test.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            objs.append(str(obj))
        cmd = [*cc, *common, "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
               "-Wno-missing-field-initializers", *[str(s) for s in sources], *objs, *(extra or []),
               "-lm", "-o", str(exe)]
        r = subprocess.run(cmd, text=True, capture_output=True)
        test.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        r = subprocess.run([str(exe), *(args or [])], text=True, capture_output=True, cwd=cwd or tmp)
        test.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout


LC3_SRCS = ("attdet.c", "bits.c", "bwdet.c", "energy.c", "lc3.c", "ltpf.c",
            "mdct.c", "plc.c", "sns.c", "spec.c", "tables.c", "tns.c")


def lc3_build(fixed: bool) -> tuple[list[Path], list[str], list[Path]]:
    """One LC3 implementation as components/liblc3 builds it: the fixed-point
    lc3fx (xplat/lc3fx) or the floating-point liblc3 (xplat/liblc3)."""
    if fixed:
        l = ROOT.parent / "xplat/lc3fx"
        defs = ["LC3_DEC_LTPF=0", "LC3_DT_MASK=8", "LC3_SR_MASK=6"]
    else:
        l = ROOT.parent / "xplat/liblc3"
        defs = ["LC3_ENC_LTPF=0", "LC3_DEC_LTPF=0", "LC3_PLUS=0", "LC3_PLUS_HR=0", "LC3_DT_MASK=8",
                "LC3_SR_MASK=6"]
    return [l / "src" / f for f in LC3_SRCS], defs, [l / "include", l / "src"]


def opus_build() -> tuple[list[Path], list[str], list[Path]]:
    """libopus's CELT layer as components/libopus builds it: the sources and definitions of its
    opus_config.cmake, which components/muse_gadget_ble builds mg_opus.c with too, from the same
    release (host_opus.py fetches it and checks its SHA-256)."""
    cfg = (ROOT / "components/libopus/opus_config.cmake").read_text()
    srcs = re.search(r"set\(MG_OPUS_CELT_SOURCES\s+([^)]*)\)", cfg).group(1).split()
    defs = re.search(r"set\(MG_OPUS_DEFS\s+([^)]*)\)", cfg).group(1).split()
    opus = opus_dir()
    return [opus / s for s in srcs], defs, [opus / "include", opus / "celt", opus / "silk", opus]


def codec_build(lc3: bool, fixed: bool = False, lc3_24k: bool = True,
                opus: bool = False) -> tuple[list[Path], list[str], list[Path]]:
    """Sources, defines and includes of the vendored codecs as the components build them.
    `fixed` picks the fixed-point LC3 (xplat/lc3fx) instead of liblc3. `opus` adds libopus's
    CELT layer (MG_WITH_OPUS): the caller compiles MG / "mg_opus.c" with its own sources."""
    sbc = ROOT.parent / "xplat/libsbc"
    srcs = [sbc / "src/sbc.c", sbc / "src/bits.c"]
    defs = ["SBC_MAX_CHANNELS=1", "SBC_WITH_4SB=0", "SBC_SMALL_CRC=1", "SBC_FAST_DCT=1",
            f"MG_WITH_LC3={int(lc3)}", f"MG_LC3_24K={int(lc3 and lc3_24k)}", f"MG_WITH_OPUS={int(opus)}"]
    incs = [sbc / "include", sbc / "src"]
    if lc3:
        s, d, i = lc3_build(fixed)
        srcs, defs, incs = srcs + s, defs + d, incs + i
    if opus:
        s, d, i = opus_build()
        srcs, defs, incs = srcs + s, defs + d, incs + i
    return srcs, defs, incs



class NusRingAcrossALink(unittest.TestCase):
    """mg_ble.c's NUS log ring, compiled from the glue itself (nus_ring_reset and nus_drain, the stack faked): a new
    link that empties the ring while a drain is between its copy and its debit (the host task's connect, during the
    drain's notify) moves the ring's generation on, so the drain debits nothing: the count never underflows, and the
    last link's retained bytes never go to the new, unproven central. The new link's own reply, queued
    after the reset, goes out whole, and nothing else."""

    def test_a_connect_during_a_drain(self) -> None:
        ble = (MG / "mg_ble.c").read_text()

        def fn(head: str) -> str:
            i = ble.index(head)
            return ble[i:ble.index("\n}\n", i) + 3]
        decl = "".join(l + "\n" for l in ble.splitlines()
                       if l.startswith(("static uint32_t s_nus_gen;", "static _Atomic uint32_t s_nus_gen;", "#define NUS_RING ")))
        conn = ble[ble.index("    case BLE_GAP_EVENT_CONNECT:"):]
        conn = conn[:conn.index("        break;")]
        if "static void nus_ring_reset(void)\n{" in ble:
            self.assertIn("nus_ring_reset();   /* nothing queued for an earlier link goes to this one */", conn)
            reset = fn("static void nus_ring_reset(void)\n{")
        else:   # a glue without it: what its connect did
            self.assertIn("s_nus_len = 0;   /* nothing queued for an earlier link goes to this one */", conn)
            reset = "static void nus_ring_reset(void) { s_nus_len = 0; }\n"
        drv = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "mg_nus.h"
typedef int portMUX_TYPE;
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
#define BLE_HS_CONN_HANDLE_NONE 0xffff
struct os_mbuf { uint8_t d[256]; uint16_t n; };
static portMUX_TYPE s_nus_mux;
static char ring[4096];
static char *s_nus_ring = ring;
static size_t s_nus_head, s_nus_len;
static volatile uint8_t s_nus_inflight;
static bool s_nus_sub = true;
static uint16_t s_conn = 1, s_nus_tx_handle = 9;
@DECL@
static uint16_t ble_att_mtu(uint16_t c) { (void)c; return 247; }
static int os_msys_num_free(void) { return 100; }
static struct os_mbuf mb;
static struct os_mbuf *ble_hs_mbuf_from_flat(const void *b, uint16_t n) { memcpy(mb.d, b, n); mb.n = n; return &mb; }
static void nus_put(const char *t);
static int connect_in_notify;   /* a new link comes up while this notify is in the stack */
static char sent[8192];
static size_t sent_n;
static void nus_ring_reset(void);
static int ble_gatts_notify_custom(uint16_t c, uint16_t h, struct os_mbuf *om) {
    (void)c; (void)h;
    if (sent_n + om->n < sizeof(sent)) memcpy(sent + sent_n, om->d, om->n);
    sent_n += om->n;
    if (connect_in_notify && !--connect_in_notify) {
        nus_ring_reset();          /* the host task's BLE_GAP_EVENT_CONNECT */
        nus_put("NEWLINK\n");      /* the new link's own status reply */
    }
    return 0;
}
@RESET@
@DRAIN@
static void nus_put(const char *t) {
    for (size_t i = 0; t[i]; i++) s_nus_ring[(s_nus_head + s_nus_len++) % NUS_RING] = t[i];
}
int main(void) {
    /* The last link's mirror: 600 bytes queued (the drain takes 244 a notify). */
    for (int i = 0; i < 60; i++) nus_put("OLDLINK-x\n");
    connect_in_notify = 1;
    (void)nus_drain();   /* the first notify goes, then the connect */
    size_t first = sent_n;
    sent_n = 0;
    s_nus_inflight = 0;
    for (int i = 0; i < 20 && nus_drain(); i++) s_nus_inflight = 0;
    s_nus_inflight = 0;
    (void)nus_drain();
    sent[sent_n < sizeof(sent) ? sent_n : sizeof(sent) - 1] = 0;
    printf("%zu %zu %zu [%s]\n", first, s_nus_len, sent_n, sent);
    return 0;
}
"""
        src = (drv.replace("@DECL@", decl).replace("@RESET@", reset)
               .replace("@DRAIN@", fn("static bool nus_drain(void)\n{")))
        with tempfile.TemporaryDirectory(prefix="mg-nus-") as t:
            Path(t, "d.c").write_text(src)
            cc = shlex.split(os.environ.get("CC", "cc"))
            r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                *sanitizer_flags(), "-I", str(MG), str(Path(t, "d.c")),
                                "-o", str(Path(t, "d"))], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(Path(t, "d"))], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        first, left, n, text = r.stdout.split(" ", 3)
        self.assertEqual((first, left), ("244", "0"), r.stdout)   # one notify of the old link's, then nothing owed
        self.assertEqual(text.strip(), "[NEWLINK\n]", r.stdout)   # the new link gets its own reply, and only that
        self.assertEqual(n, "8")


class OfflineClipsAfterAForget(unittest.TestCase):
    """mg_ble.c's clip_stale(), compiled from the glue itself with its clock (mg_now_ms) and the marks a setup's
    forget sets (mg_ble_queue_forget), esp_timer faked: a clip recorded before the forget is the last owner's and isn't
    saved, and every clip recorded after it is saved, however long after. Before, the 32-bit compare read every clip
    recorded from 24.8 days after a forget as recorded before it, for 24.8 days of every 49.7 (2^31 ms of 2^32)."""

    DRIVER = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define CONFIG_MUSE_GADGET_BLE_QUEUE 1
static int64_t fake_us;
static int64_t esp_timer_get_time(void) { return fake_us; }
@NOW@
@DECL@
static void forget(void)
{
@MARKS@
}
@STALE@
int main(void)
{
    const int64_t min_us = 60000000LL, day_us = 1440 * min_us;
    int bad = 0;
    fake_us = 9 * min_us;   /* a press 9 min after boot */
    uint32_t before = mg_now_ms();
    fake_us = 10 * min_us;   /* the setup's forget */
    forget();
    fake_us += 5000000;   /* that clip saved 5 s later */
    if (!clip_stale(before)) {
        printf("a clip recorded before the forget: saved\n");
        bad++;
    }
    for (int d = 0; d <= 120; d++) {
        fake_us = 10 * min_us + d * day_us + 1000;   /* a press d days after the forget */
        uint32_t start = mg_now_ms();
        fake_us += 5000000;   /* saved 5 s later */
        if (clip_stale(start)) {
            printf("a clip recorded %d days after the forget: not saved\n", d);
            bad++;
        }
    }
    printf("%d\n", bad);
    return 0;
}
"""

    def test_clips_after_a_forget_are_saved_whatever_the_uptime(self) -> None:
        ble = (MG / "mg_ble.c").read_text()

        def fn(head: str) -> str:
            i = ble.index(head)
            return ble[i:ble.index("\n}\n", i) + 3]
        decl = "".join(l + "\n" for l in ble.splitlines() if re.match(r"static \w+ s_forg(et_ms|ot);", l))
        marks = "".join(l + "\n" for l in fn("bool mg_ble_queue_forget(const char *why)").splitlines()
                        if re.match(r"\s+s_forg(et_ms|ot) = ", l))
        self.assertEqual((decl.count("\n"), marks.count("\n")), (2, 2), decl + marks)
        src = (self.DRIVER.replace("@NOW@", fn("uint32_t mg_now_ms(void)\n{")).replace("@DECL@", decl)
               .replace("@MARKS@", marks).replace("@STALE@", fn("static bool clip_stale(uint32_t start_ms)\n{")))
        with tempfile.TemporaryDirectory(prefix="mg-clip-") as t:
            Path(t, "d.c").write_text(src)
            cc = shlex.split(os.environ.get("CC", "cc"))
            r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                *sanitizer_flags(), str(Path(t, "d.c")), "-o", str(Path(t, "d"))],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(Path(t, "d"))], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.splitlines()[-1], "0", r.stdout)

class CommandsThatDecideTheDataApplyInLine(unittest.TestCase):
    """mg_ble.c's GATT write callback (mg_access, compiled from the glue itself with the real mg_proto_at_write
    and mg_proto.h; the stack, the lock and the proto's entry points faked): a Control write whose first two bytes
    name a command applied in line with the Data (the selector, an A/V anchor, a flush, a throughput test's start or
    stop), or a stop_mic, is handed to the proto on the BLE host task, whole and numbered, before the callback
    returns, whatever its length, so it takes effect between the Data writes around it (and a stop_mic is never lost
    to a full worker queue); every other Control write goes to the worker."""

    DRIVER = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mg_proto.h"
#define CONFIG_MUSE_GADGET_BLE_SESSION 1
#define CONFIG_MUSE_GADGET_BLE_VIDEO 0
/* NimBLE */
#define BLE_ATT_MTU_MAX 527
#define BLE_GATT_ACCESS_OP_WRITE_CHR 1
#define BLE_ATT_ERR_INSUFFICIENT_AUTHOR 0x08
#define BLE_ATT_ERR_UNLIKELY 0x0e
#define BLE_ATT_ERR_INSUFFICIENT_RES 0x11
/* Mbed TLS */
static void mbedtls_platform_zeroize(void *p, size_t n) { volatile unsigned char *q = p; while (n--) *q++ = 0; }
struct os_mbuf { uint8_t d[BLE_ATT_MTU_MAX]; uint16_t n; };
#define OS_MBUF_PKTLEN(om) ((om)->n)
struct ble_gatt_access_ctxt { uint8_t op; struct os_mbuf *om; };
static int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max, uint16_t *out) {
    if (om->n > max) return 1;
    memcpy(flat, om->d, om->n);
    *out = om->n;
    return 0;
}
static int os_mbuf_copydata(const struct os_mbuf *om, int off, int len, void *dst) {
    if (off + len > om->n) return -1;
    memcpy(dst, om->d + off, (size_t)len);
    return 0;
}
static int64_t esp_timer_get_time(void) { return 1; }
@EV@
/* FreeRTOS: the worker's queue, which this test never runs */
#define pdTRUE 1
static ev_t inbox[4];
static int queued;
static int xQueueSend(void *q, const void *item, int wait) {
    (void)q; (void)wait;
    if (queued == 4) return 0;
    memcpy(&inbox[queued++], item, sizeof(ev_t));
    return pdTRUE;
}
static void *s_events;
static int64_t s_last_rx_us;
static struct { bool (*muse_gatt_refused)(void); } s_platform;
static bool s_ready = true;
static uint16_t s_conn = 1;
static uint32_t s_conn_gen = 1;
static mg_proto_t s_proto;
static int locks, kicks, arrived;
static void mg_lock(void) { locks++; }
static void mg_unlock(void) { locks--; }
static void kick(void) { kicks++; }
/* The proto: what it was handed on this (the BLE host) task, in order. */
typedef struct { mg_ch_t ch; size_t len; uint32_t seq; uint8_t head[2]; bool locked; } applied_t;
static applied_t applied[4];
static int napplied;
void mg_proto_write_at(mg_proto_t *p, mg_ch_t ch, const uint8_t *data, size_t len, uint32_t seq) {
    (void)p;
    if (napplied == 4) return;
    applied_t a = { ch, len, seq, { data[0], len > 1 ? data[1] : 0 }, locks > 0 };
    applied[napplied++] = a;
}
void mg_proto_write(mg_proto_t *p, mg_ch_t ch, const uint8_t *data, size_t len) {
    mg_proto_write_at(p, ch, data, len, 0);
}
void mg_proto_arrived(mg_proto_t *p, uint32_t seq) { (void)p; (void)seq; arrived++; }
@HOST@
@ATWRITE@
@SESSION@
@ACCESS@
static void reset(void) {
    for (int i = 0; i < queued; i++) free(inbox[i].data);
    queued = napplied = arrived = 0;
}
static int write_(mg_ch_t ch, const uint8_t *d, uint16_t n) {
    struct os_mbuf om;
    memcpy(om.d, d, n);
    om.n = n;
    struct ble_gatt_access_ctxt ctxt = { BLE_GATT_ACCESS_OP_WRITE_CHR, &om };
    return mg_access(s_conn, 0, &ctxt, (void *)(uintptr_t)ch);
}
static const uint16_t LENS[] = { 2, 17, MG_WRITE_MAX };   /* a short write, one past 16, the longest a client writes */
/* One Control write: 1 handed to the proto in line (whole, numbered, under the lock, nothing queued), 0 queued whole
 * for the worker (nothing handed in line), -1 anything else. */
static int control(uint8_t b0, uint8_t b1, uint16_t n) {
    uint8_t d[MG_WRITE_MAX];
    for (int i = 0; i < n; i++) d[i] = (uint8_t)(i * 7 + 3);
    d[0] = b0;
    d[1] = b1;
    reset();
    if (write_(MG_CH_CONTROL, d, n) != 0 || locks) return -1;
    if (napplied == 1 && !queued && applied[0].ch == MG_CH_CONTROL && applied[0].len == n && applied[0].seq
        && applied[0].head[0] == b0 && applied[0].head[1] == b1 && applied[0].locked) return 1;
    if (!napplied && queued == 1 && inbox[0].type == EV_WRITE && inbox[0].ch == MG_CH_CONTROL && inbox[0].len == n
        && inbox[0].seq && arrived == 1 && !memcmp(inbox[0].data, d, n)) return 0;
    return -1;
}
int main(void) {
    /* Each command that decides the Data, short and long, then a Data write: the command is in effect (handed
     * to the proto) before the callback returns, and so before the Data after it. */
    static const uint8_t named[][2] = {
        { mg_command_change_data_type, mg_data_type_video_h264 },
        { mg_command_stream_audio, mg_stream_audio_video_anchor },
        { mg_command_stream_audio, mg_stream_audio_flush },
        { mg_command_device_action, mg_device_action_throughput_test },
    };
    int named_ok = 0;
    for (size_t c = 0; c < sizeof(named) / sizeof(named[0]); c++) {
        for (size_t l = 0; l < sizeof(LENS) / sizeof(LENS[0]); l++) {
            if (control(named[c][0], named[c][1], LENS[l]) != 1) {
                printf("named %u,%u len %u: not in line\n", named[c][0], named[c][1], LENS[l]);
                continue;
            }
            uint8_t data[100] = { 0 };
            (void)write_(MG_CH_DATA, data, sizeof(data));
            if (napplied == 2 && applied[0].ch == MG_CH_CONTROL && applied[1].ch == MG_CH_DATA
                && applied[1].len == sizeof(data) && !queued) named_ok++;
        }
    }
    /* Every first two bytes (the session's own on-host messages aside), at each length: in line exactly when
     * mg_proto_host_command names it, queued whole for the worker otherwise. */
    int inl = 0, worker = 0, wrong = 0;
    for (int b0 = 0; b0 < 256; b0++) {
        if (b0 == mg_command_session) continue;
        for (int b1 = 0; b1 < 256; b1++) {
            const uint8_t head[2] = { (uint8_t)b0, (uint8_t)b1 };
            int want = mg_proto_at_write(&s_proto, head, sizeof(head)) ? 1 : 0;
            for (size_t l = 0; l < sizeof(LENS) / sizeof(LENS[0]); l++) {
                int got = control((uint8_t)b0, (uint8_t)b1, LENS[l]);
                if (got != want) {
                    if (wrong++ < 5) printf("%d,%d len %u: %d, want %d\n", b0, b1, LENS[l], got, want);
                } else if (got) {
                    inl++;
                } else {
                    worker++;
                }
            }
        }
    }
    /* A stop_mic with the worker's queue full (it drops what it can't take): handed to the proto all the same. */
    reset();
    for (int i = 0; i < 6; i++) {
        uint8_t status[1] = { mg_command_request_status };
        (void)write_(MG_CH_CONTROL, status, 1);
    }
    int full = queued;
    uint8_t stop[3] = { mg_command_stop_mic, 0, 0 };
    int rc = write_(MG_CH_CONTROL, stop, sizeof(stop));
    printf("stop with the queue full: queued %d applied %d head %d rc %d\n", full, napplied,
           napplied ? applied[0].head[0] : -1, rc);
    /* Numbering goes on past UINT32_MAX at 1, never 0 (unnumbered). */
    s_ctl_seq = UINT32_MAX - 1;
    uint32_t seqs[3];
    for (int i = 0; i < 3; i++) {
        uint8_t stopw[1] = { mg_command_stop_mic };
        reset();
        (void)write_(MG_CH_CONTROL, stopw, 1);
        seqs[i] = napplied ? applied[0].seq : 0;
    }
    printf("seq past the top: %u %u %u\n", (unsigned)seqs[0], (unsigned)seqs[1], (unsigned)seqs[2]);
    /* A recovery mode captures nothing: its stop_mic is answered in order, from the worker. */
    s_proto.cfg.recovery_mode = 1;
    printf("recovery stop: %d\n", control(mg_command_stop_mic, 0, 2));
    s_proto.cfg.recovery_mode = 0;
    reset();
    printf("named %d inline %d worker %d wrong %d\n", named_ok, inl, worker, wrong);
    return 0;
}
"""

    def test_in_line_whatever_the_length(self) -> None:
        ble = (MG / "mg_ble.c").read_text()
        proto = (MG / "mg_proto.c").read_text()

        def fn(src: str, head: str, start: str | None = None) -> str:
            i = src.index(start or head)
            return src[i:src.index("\n}\n", src.index(head, i)) + 3]
        ev = ble[ble.index("typedef enum {\n    EV_WRITE,"):ble.index("} ev_t;\n") + len("} ev_t;\n")]
        src = (self.DRIVER.replace("@EV@", ev)
               .replace("@HOST@", fn(proto, "bool mg_proto_host_command(const uint8_t *d, size_t n)\n{"))
               .replace("@ATWRITE@", fn(proto, "bool mg_proto_at_write(const mg_proto_t *p, const uint8_t *d, size_t n)\n{"))
               .replace("@SESSION@", fn(ble, "static bool session_on_host(uint8_t sub)\n{"))
               .replace("@ACCESS@", fn(ble, "static int mg_access(uint16_t conn,", start="#define MG_WRITE_MAX ")))
        _, defs, incs = codec_build(False)   # mg_proto.h's codec headers
        with tempfile.TemporaryDirectory(prefix="mg-inline-") as t:
            drv = Path(t, "inline.c")
            drv.write_text(src)
            out = compile_and_run(self, [drv], defs, [MG, MG / "include", ROOT / "components/muse_vstream/include",
                                                      PROTOCOLS, *SEAL_INCS, *incs],
                                  extra=[*sanitizer_flags(), "-g"])
        last = out.strip().splitlines()[-1]
        named, inl, worker, wrong = (int(x) for x in re.fullmatch(r"named (\d+) inline (\d+) worker (\d+) wrong (\d+)",
                                                                   last).groups())
        self.assertIn(f"stop with the queue full: queued 4 applied 1 head {0x02} rc 0", out)
        self.assertIn("recovery stop: 0", out)   # queued whole for the worker, in order
        self.assertIn(f"seq past the top: {2**32 - 1} 1 2", out)
        self.assertEqual(named, 4 * 3, out)   # each named command, at each length, ahead of the Data after it
        self.assertEqual(wrong, 0, out)
        self.assertGreaterEqual(inl, named, out)
        self.assertGreater(worker, 0, out)


class BondingInBleOnlyBuilds(unittest.TestCase):
    """A BLE-only gadget's bonds (the device session's: CONFIG_MUSE_GADGET_BLE_SESSION without the HID), with mg_ble.c's
    own bonding code (its bond policy, mg_ble_configure_host and mg_ble_gap_event's bonding block) compiled against a
    bond store and security manager that model esp-nimble's: MAX_BONDS 3 and MAX_CCCDS 8 tables, ble_store_write
    trying again for as long as the status callback answers 0 to an overflow, ble_store_nvs.c's BLE_HS_ESTORE_CAP for
    a full NVS (the record kept in RAM), ble_store_util_status_rr's evictions, the capacity check at a Pairing Request
    (BLE_STORE_EVENT_FULL) and the repeat-pairing loop. No phone loses its bond to another: a fourth phone with the
    table full is refused, a ninth CCCD is answered Insufficient Resources, a repeat pairing that doesn't bond or comes
    before the token proof leaves the bond, and a failing NVS write gives up without spinning; once the token proof
    matched, a phone that forgot its bond pairs again at once, with a fresh bond."""

    maxDiff = None

    DRIVER = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define BLE_HS_EALREADY 2
#define BLE_HS_EINVAL 3
#define BLE_HS_ENOENT 5
#define BLE_HS_ENOTCONN 7
#define BLE_HS_ENOTSUP 8
#define BLE_HS_EUNKNOWN 17
#define BLE_HS_ESTORE_CAP 27
#define BLE_ATT_ERR_INSUFFICIENT_RES 0x11
#define BLE_STORE_EVENT_OVERFLOW 1
#define BLE_STORE_EVENT_FULL 2
#define BLE_STORE_OBJ_TYPE_OUR_SEC 1
#define BLE_STORE_OBJ_TYPE_PEER_SEC 2
#define BLE_STORE_OBJ_TYPE_CCCD 3
#define BLE_STORE_OBJ_TYPE_PEER_ADDR 6
#define BLE_STORE_OBJ_TYPE_CSFC 8
#define BLE_SM_IO_CAP_NO_IO 3
#define BLE_SM_PAIR_KEY_DIST_ENC 0x01
#define BLE_SM_PAIR_KEY_DIST_ID 0x02
#define BLE_GAP_EVENT_CONNECT 0
#define BLE_GAP_EVENT_ENC_CHANGE 10
#define BLE_GAP_EVENT_REPEAT_PAIRING 17
#define BLE_GAP_REPEAT_PAIRING_RETRY 1
#define BLE_GAP_REPEAT_PAIRING_IGNORE 2
#define MAX_BONDS 3
#define MAX_CCCDS 8
#define CONN 7
typedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;
#define BLE_ADDR_ANY (&(ble_addr_t) { 0, {0, 0, 0, 0, 0, 0} })
static inline int ble_addr_cmp(const ble_addr_t *a, const ble_addr_t *b)
{
    int type_diff = a->type - b->type;
    return type_diff != 0 ? type_diff : memcmp(a->val, b->val, sizeof(a->val));
}
struct ble_store_key_sec { ble_addr_t peer_addr; uint8_t idx; };
struct ble_store_value_sec {
    ble_addr_t peer_addr;
    uint8_t key_size;
    uint16_t ediv;
    uint64_t rand_num;
    uint8_t ltk[16];
    uint8_t ltk_present : 1;
    uint8_t irk[16];
    uint8_t irk_present : 1;
    uint8_t csrk[16];
    uint8_t csrk_present : 1;
    unsigned authenticated : 1;
    uint8_t sc : 1;
    uint32_t sign_counter;
    int key;   /* ltk[0] */
};
union ble_store_key { struct ble_store_key_sec sec; };
union ble_store_value { struct ble_store_value_sec sec; };
#define ESP_LOGW(tag, ...) ((void)(tag))
static const char *TAG __attribute__((unused)) = "mg.ble";
static void ble_store_key_from_value(int t, union ble_store_key *k, const union ble_store_value *v)
{
    (void)t;
    memset(k, 0, sizeof(*k));
    k->sec.peer_addr = v->sec.peer_addr;
}
struct ble_store_status_event {
    int event_code;
    union {
        struct { int obj_type; const union ble_store_value *value; } overflow;
        struct { int obj_type; uint16_t conn_handle; } full;
    };
};
typedef int ble_store_status_fn(struct ble_store_status_event *event, void *arg);
typedef int ble_store_read_fn(int obj_type, const union ble_store_key *key, union ble_store_value *dst);
typedef int ble_store_write_fn(int obj_type, const union ble_store_value *val);
static struct {
    uint8_t sm_io_cap, sm_bonding, sm_mitm, sm_sc, sm_our_key_dist, sm_their_key_dist;
    ble_store_read_fn *store_read_cb;
    ble_store_write_fn *store_write_cb;
    ble_store_status_fn *store_status_cb;
    void *store_status_arg;
} ble_hs_cfg;
struct ble_gap_conn_desc { ble_addr_t peer_id_addr; };
struct ble_gap_repeat_pairing {
    uint16_t conn_handle;
    uint8_t cur_key_size, new_key_size;
    unsigned cur_authenticated : 1, cur_sc : 1, new_authenticated : 1, new_sc : 1, new_bonding : 1;
};
struct ble_gap_event {
    uint8_t type;
    union {
        struct { int status; uint16_t conn_handle; } connect;
        struct { int status; uint16_t conn_handle; } enc_change;
        struct ble_gap_repeat_pairing repeat_pairing;
    };
};

/* The gadget's side: one connection (CONFIG_BT_NIMBLE_MAX_CONNECTIONS 1), its phone, and whether it may change the
 * gadget (mg_proto_owner_ok). */
typedef struct { int unused; } mg_proto_t;
mg_proto_t s_proto;
uint16_t s_conn = 0xffff;
static char phone;
static bool owner;
static void mg_lock(void) {}
static void mg_unlock(void) {}
static bool mg_proto_owner_ok(const mg_proto_t *p) { (void)p; return owner; }

/* The bond store: each bond (both sides' keys) oldest first, as status_rr's oldest goes first; CCCDs; an NVS that
 * can be full (ble_store_config adds the record in RAM, then ble_store_nvs.c's persist answers BLE_HS_ESTORE_CAP).
 * NVS keeps its own records and persists by count, as ble_store_nvs.c does: a RAM count above NVS's appends RAM's
 * newest record, below it deletes the first NVS record equal to no RAM record, equal writes nothing (a record changed
 * in RAM alone stays as it was in NVS). Phone '*' is on the all-zero public address, which ble_store_config takes as
 * a wildcard (BLE_ADDR_ANY): it finds the oldest bond, and deleting it deletes them all. */
static struct { char peer; int key; } bonds[8], nvs_rec[8];
static int nbonds, nnvs;
static struct { char peer; uint16_t handle; } cccds[32];
static int ncccds;
static char overflow_peer;
static int spins;

static bool nvs_full;
static bool delete_fails;   /* ble_store_util_delete_peer fails (an NVS erase that fails) */

static int persist(void)
{
    if (nnvs < nbonds) {
        if (nvs_full) {
            return BLE_HS_ESTORE_CAP;
        }
        nvs_rec[nnvs++] = bonds[nbonds - 1];
    } else if (nnvs > nbonds) {
        for (int n = 0; n < nnvs; n++) {
            bool in_ram = false;
            for (int i = 0; i < nbonds; i++) {
                in_ram |= nvs_rec[n].peer == bonds[i].peer && nvs_rec[n].key == bonds[i].key;
            }
            if (!in_ram) {
                memmove(&nvs_rec[n], &nvs_rec[n + 1], sizeof(nvs_rec[0]) * (size_t)(nnvs - n - 1));
                nnvs--;
                break;
            }
        }
    }
    return 0;
}

static int bond_find(char peer)
{
    if (peer == '*') {
        return nbonds ? 0 : -1;
    }
    for (int i = 0; i < nbonds; i++) {
        if (bonds[i].peer == peer) {
            return i;
        }
    }
    return -1;
}

static void bond_delete(char peer)
{
    if (peer == '*') {
        nbonds = ncccds = nnvs = 0;
        return;
    }
    int i = bond_find(peer);
    if (i >= 0) {
        memmove(&bonds[i], &bonds[i + 1], sizeof(bonds[0]) * (size_t)(nbonds - i - 1));
        nbonds--;
        (void)persist();
    }
    for (int k = 0; k < ncccds;) {
        if (cccds[k].peer == peer) {
            memmove(&cccds[k], &cccds[k + 1], sizeof(cccds[0]) * (size_t)(ncccds - k - 1));
            ncccds--;
        } else {
            k++;
        }
    }
}

static int store_write_cb(int type, char peer, int v)
{
    if (type == BLE_STORE_OBJ_TYPE_OUR_SEC || type == BLE_STORE_OBJ_TYPE_PEER_SEC) {
        int i = bond_find(peer);
        if (i < 0) {
            if (nbonds >= MAX_BONDS) {
                return BLE_HS_ESTORE_CAP;
            }
            i = nbonds++;
            bonds[i].peer = peer;
        } else if (type == BLE_STORE_OBJ_TYPE_OUR_SEC) {
            /* rewritten: the newest bond now (bond_count) */
            int key = bonds[i].key;
            memmove(&bonds[i], &bonds[i + 1], sizeof(bonds[0]) * (size_t)(nbonds - i - 1));
            i = nbonds - 1;
            bonds[i].peer = peer;
            bonds[i].key = key;
        }
        bonds[i].key = v;
        return persist();
    }
    if (type == BLE_STORE_OBJ_TYPE_CCCD) {
        for (int k = 0; k < ncccds; k++) {
            if (cccds[k].peer == peer && cccds[k].handle == v) {
                return nvs_full ? BLE_HS_ESTORE_CAP : 0;
            }
        }
        if (ncccds >= MAX_CCCDS) {
            return BLE_HS_ESTORE_CAP;
        }
        cccds[ncccds].peer = peer;
        cccds[ncccds++].handle = (uint16_t)v;
        return nvs_full ? BLE_HS_ESTORE_CAP : 0;
    }
    return 0;
}

static ble_addr_t peer_addr(char peer)
{
    ble_addr_t a = { 0, { 0 } };
    a.val[0] = peer == '*' ? 0 : (uint8_t)peer;
    return a;
}

static char addr_peer(const ble_addr_t *a);

/* ble_store_config_write, as ble_store_config_init installs it. */
static int config_write(int type, const union ble_store_value *val)
{
    return store_write_cb(type, addr_peer(&val->sec.peer_addr), val->sec.key);
}

/* ble_store_write: through ble_hs_cfg.store_write_cb; an overflow goes to the status callback (none:
 * BLE_HS_ENOTSUP), and 0 means try again. */
static int store_write(int type, char peer, int v)
{
    for (int tries = 0; tries < 64; tries++) {
        union ble_store_value val = { .sec = { .peer_addr = peer_addr(peer), .ltk = { (uint8_t)v }, .ltk_present = 1, .key = v } };
        int rc = type == BLE_STORE_OBJ_TYPE_CCCD ? store_write_cb(type, peer, v) : ble_hs_cfg.store_write_cb(type, &val);
        if (rc != BLE_HS_ESTORE_CAP) {
            return rc;
        }
        struct ble_store_status_event e = { .event_code = BLE_STORE_EVENT_OVERFLOW };
        e.overflow.obj_type = type;
        overflow_peer = peer;
        rc = ble_hs_cfg.store_status_cb ? ble_hs_cfg.store_status_cb(&e, ble_hs_cfg.store_status_arg) : BLE_HS_ENOTSUP;
        if (rc != 0) {
            return rc;
        }
    }
    spins++;   /* the host task would go round until the watchdog */
    return -1;
}

static int unpair_oldest_except(char except)
{
    for (int i = 0; i < nbonds; i++) {
        if (bonds[i].peer != except) {
            bond_delete(bonds[i].peer);
            return 0;
        }
    }
    return BLE_HS_ENOENT;
}

/* esp-nimble's ble_store_util_status_rr. */
int ble_store_util_status_rr(struct ble_store_status_event *ev, void *arg)
{
    (void)arg;
    if (ev->event_code == BLE_STORE_EVENT_FULL) {
        return 0;
    }
    switch (ev->overflow.obj_type) {
    case BLE_STORE_OBJ_TYPE_OUR_SEC:
    case BLE_STORE_OBJ_TYPE_PEER_SEC:
        return unpair_oldest_except(0);   /* ble_gap_unpair_oldest_peer */
    case BLE_STORE_OBJ_TYPE_CCCD:
        return unpair_oldest_except(overflow_peer);   /* ble_gap_unpair_oldest_except */
    default:
        return BLE_HS_EUNKNOWN;
    }
}

static int ble_gap_conn_find(uint16_t c, struct ble_gap_conn_desc *d)
{
    if (c != CONN || !phone) {
        return BLE_HS_ENOTCONN;
    }
    memset(d, 0, sizeof(*d));
    d->peer_id_addr.val[0] = phone == '*' ? 0 : (uint8_t)phone;
    return 0;
}

static char addr_peer(const ble_addr_t *a)
{
    return ble_addr_cmp(a, BLE_ADDR_ANY) == 0 ? '*' : (char)a->val[0];
}

int ble_store_read_peer_sec(const struct ble_store_key_sec *key, struct ble_store_value_sec *v);
int ble_store_read_our_sec(const struct ble_store_key_sec *key, struct ble_store_value_sec *v)
{
    return ble_store_read_peer_sec(key, v);   /* both sides' keys are one bond here */
}

int ble_store_read_peer_sec(const struct ble_store_key_sec *key, struct ble_store_value_sec *v)
{
    int i = bond_find(addr_peer(&key->peer_addr));
    if (i < 0) {
        return BLE_HS_ENOENT;
    }
    memset(v, 0, sizeof(*v));
    v->peer_addr = key->peer_addr;
    v->ltk[0] = (uint8_t)bonds[i].key;
    v->ltk_present = 1;
    v->key = bonds[i].key;
    return 0;
}

/* A delete whose NVS erase failed after the store took the record out of RAM: gone from RAM, still in NVS. */
static void bond_forget_in_ram(char peer)
{
    int i = bond_find(peer);
    if (i >= 0) {
        memmove(&bonds[i], &bonds[i + 1], sizeof(bonds[0]) * (size_t)(nbonds - i - 1));
        nbonds--;
    }
}

int ble_store_util_delete_peer(const ble_addr_t *a)
{
    if (delete_fails) {
        return BLE_HS_EUNKNOWN;
    }
    bond_delete(addr_peer(a));
    return 0;
}

/* ble_store_config_read for the sec tables (both sides' keys are one bond here). */
static int store_read(int t, const union ble_store_key *k, union ble_store_value *d)
{
    (void)t;
    return ble_store_read_peer_sec(&k->sec, &d->sec);
}
@TOP@
void ble_store_config_init(void) { ble_hs_cfg.store_read_cb = store_read; ble_hs_cfg.store_write_cb = config_write; }
@POLICY@
@CONFIGURE@
@SYNCED@
static int gap(struct ble_gap_event *ev)
{
    (void)ev;
@BLOCK@
    return 0;
}

/* The security manager at a Pairing Request (esp-nimble ble_sm.c): the capacity check (ble_sm_chk_store_overflow:
 * BLE_STORE_EVENT_FULL when the table is full; non-zero, Pairing Failed), the repeat-pairing loop for a bonded peer
 * (asked again after RETRY, twice at most; anything else ignores the request), then the keys, kept if both sides bond
 * (ble_sm_persist_keys, which reads no result). */
enum { PAIRED, REFUSED, IGNORED };
static const char *const RESULT[] = { "paired", "refused", "ignored" };

static int pair_as(bool wants_bond, int key, char identity);
static int pair(bool wants_bond, int key) { return pair_as(wants_bond, key, phone); }

/* identity: the identity address the phone distributes with its keys (ble_sm_persist_keys stores them under it). */
static int pair_as(bool wants_bond, int key, char identity)
{
    if (nbonds >= MAX_BONDS) {
        struct ble_store_status_event e = { .event_code = BLE_STORE_EVENT_FULL };
        e.full.obj_type = BLE_STORE_OBJ_TYPE_PEER_SEC;
        e.full.conn_handle = CONN;
        int rc = ble_hs_cfg.store_status_cb ? ble_hs_cfg.store_status_cb(&e, ble_hs_cfg.store_status_arg)
                                            : BLE_HS_ENOTSUP;
        if (rc != 0) {
            return REFUSED;
        }
    }
    bool bonding = wants_bond && ble_hs_cfg.sm_bonding;
    for (int asks = 0; bond_find(phone) >= 0; asks++) {
        struct ble_gap_event ev = { .type = BLE_GAP_EVENT_REPEAT_PAIRING };
        ev.repeat_pairing.conn_handle = CONN;
        ev.repeat_pairing.new_bonding = bonding;
        if (asks == 2 || gap(&ev) != BLE_GAP_REPEAT_PAIRING_RETRY) {
            return IGNORED;
        }
    }
    if (bonding) {
        (void)store_write(BLE_STORE_OBJ_TYPE_OUR_SEC, identity, key);
        (void)store_write(BLE_STORE_OBJ_TYPE_PEER_SEC, identity, key);
    }
    return PAIRED;
}

/* A CCCD write: persisted for a bonded peer, and the store's answer is the write's ATT result (ble_gatts.c). */
static int subscribe(uint16_t handle)
{
    return bond_find(phone) < 0 ? 0 : store_write(BLE_STORE_OBJ_TYPE_CCCD, phone, handle);
}

static void connect(char who, bool proven)
{
    phone = who;
    owner = proven;
    s_conn = CONN;
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_CONNECT };
    ev.connect.conn_handle = CONN;
    (void)gap(&ev);
}

static bool in_nvs(int i)
{
    for (int n = 0; n < nnvs; n++) {
        if (nvs_rec[n].peer == bonds[i].peer && nvs_rec[n].key == bonds[i].key) {
            return true;
        }
    }
    return false;
}

static const char *keys(void)
{
    static char out[64];
    size_t o = 0;
    for (int i = 0; i < nbonds; i++) {
        o += (size_t)snprintf(out + o, sizeof(out) - o, "%s%c%d%s", i ? " " : "", bonds[i].peer, bonds[i].key,
                              in_nvs(i) ? "" : "*");
    }
    out[o] = 0;
    return out;
}

static const char *nvs_keys(void)
{
    static char out[64];
    size_t o = 0;
    for (int n = 0; n < nnvs; n++) {
        o += (size_t)snprintf(out + o, sizeof(out) - o, "%s%c%d", n ? " " : "", nvs_rec[n].peer, nvs_rec[n].key);
    }
    out[o] = 0;
    return out;
}

int main(int argc, char **argv)
{
    mg_ble_configure_host();
    ble_store_config_init();   /* the host's start (ble_hs_pvcy_set_default_irk) puts the store's own callbacks back */
    mg_ble_host_synced();      /* the BLE server's sync, before anything is advertised */
    printf("host bonding=%d policy=%d\n", ble_hs_cfg.sm_bonding, ble_hs_cfg.store_status_cb != NULL);
    int r;
    if (argc > 1 && strcmp(argv[1], "delete") == 0) {   /* its own run: a store fresh from a restart */
        connect('A', true);
        pair(true, 1);
        connect('B', true);
        pair(true, 2);
        delete_fails = true;
        r = pair(true, 24);
        delete_fails = false;
        int again = pair(true, 24);
        printf("a failed delete, then B pairs again after the proof: %s, then %s; %s\n", RESULT[r], RESULT[again],
               keys());
        bond_forget_in_ram('B');   /* B gone from RAM, not from NVS: its next pairing isn't a repeat pairing */
        r = pair(true, 25);
        printf("then B pairs as a new phone: %s; %s; nvs %s\n", RESULT[r], keys(), nvs_keys());
        return 0;
    }
    bonds[0].peer = 'Z';   /* a bond from before the restart, and a link whose pairing runs before its CONNECT */
    bonds[0].key = 9;
    nvs_rec[0] = bonds[0];
    nbonds = nnvs = 1;
    phone = 'E';
    s_conn = CONN;
    r = pair_as(true, 16, 'Z');
    printf("before the first connect, another bond's identity: %s; %s\n", RESULT[r], keys());
    nbonds = nnvs = 0;
    connect('A', true);
    pair(true, 1);
    connect('B', true);
    pair(true, 2);
    connect('C', true);
    pair(true, 3);
    connect('D', true);
    r = pair(true, 4);
    printf("fourth phone, table full: %s; %s\n", RESULT[r], keys());
    int att = 0;
    for (int i = 0; i < 9; i++) {
        connect("AAABBBCCC"[i], true);
        att = subscribe((uint16_t)(20 + i % 3));
    }
    printf("ninth cccd: att %d; %s; cccds %d\n", att, keys(), ncccds);
    connect('A', true);
    r = pair(false, 11);
    printf("repeat pairing, not bonding: %s; %s\n", RESULT[r], keys());
    connect('B', false);
    r = pair(true, 12);
    printf("repeat pairing, before the token proof: %s; %s\n", RESULT[r], keys());
    owner = true;
    r = pair(true, 12);
    printf("repeat pairing, proven: %s; %s; cccds %d\n", RESULT[r], keys(), ncccds);
    connect('*', true);   /* the all-zero address, on a gadget not set up yet (owner_ok open) */
    r = pair(true, 13);
    printf("all-zero address, table full: %s; %s\n", RESULT[r], keys());
    bond_delete('C');
    r = pair(true, 13);
    printf("all-zero address, repeat pairing: %s; %s\n", RESULT[r], keys());
    connect('E', false);   /* a new phone (Just Works bonds anyone) whose keys come under the all-zero identity */
    r = pair_as(true, 14, '*');
    printf("all-zero identity: %s; %s\n", RESULT[r], keys());
    connect('F', false);   /* and one whose keys come under another bond's identity */
    r = pair_as(true, 15, 'A');
    printf("another bond's identity: %s; %s\n", RESULT[r], keys());
    connect('E', false);   /* a bond's own keys again, from another link: nothing written (no reorder) */
    int rc = store_write(BLE_STORE_OBJ_TYPE_OUR_SEC, 'A', 1);
    printf("same keys again: rc %d; %s\n", rc, keys());
    union ble_store_value moved = { .sec = { .peer_addr = peer_addr('A'), .ltk = { 1 }, .ltk_present = 1,
                                             .sign_counter = 1, .key = 1 } };
    rc = ble_hs_cfg.store_write_cb(BLE_STORE_OBJ_TYPE_PEER_SEC, &moved);   /* a signed write's counter, RAM only */
    printf("a counter moved on: rc %d; %s\n", rc, keys());
    nbonds = ncccds = nnvs = 0;
    connect('A', true);
    pair(true, 1);
    connect('B', true);
    pair(true, 2);
    nvs_full = true;
    connect('C', true);
    r = pair(true, 3);
    printf("nvs full: %s; %s; spins %d\n", RESULT[r], keys(), spins);
    nvs_full = false;   /* room again, before any restart: RAM still holds C, NVS doesn't */
    connect('B', true);
    r = pair(true, 22);
    printf("room again, B pairs again after the proof: %s; %s; nvs %s\n", RESULT[r], keys(), nvs_keys());
    return 0;
}
"""

    EXPECTED = """host bonding=1 policy=1
before the first connect, another bond's identity: paired; Z9
fourth phone, table full: refused; A1 B2 C3
ninth cccd: att 17; A1 B2 C3; cccds 8
repeat pairing, not bonding: ignored; A1 B2 C3
repeat pairing, before the token proof: ignored; A1 B2 C3
repeat pairing, proven: paired; A1 C3 B12; cccds 5
all-zero address, table full: refused; A1 C3 B12
all-zero address, repeat pairing: ignored; A1 B12
all-zero identity: paired; A1 B12
another bond's identity: paired; A1 B12
same keys again: rc 0; A1 B12
a counter moved on: rc 3; A1 B12
nvs full: paired; A1 B2 C3*; spins 0
room again, B pairs again after the proof: ignored; A1 B2 C3*; nvs A1 B2
"""

    def test_no_phone_loses_its_bond(self) -> None:
        ble = (MG / "mg_ble.c").read_text()
        head = "#if CONFIG_MUSE_GADGET_BLE_SESSION && !CONFIG_MUSE_GADGET_BLE_HID\n"
        t = ble.index(head)
        top = ble[t:ble.index("#endif\n", t) + len("#endif\n")]
        i = ble.index("void mg_ble_configure_host(void)\n{")
        configure = ble[i:ble.index("\n}\n", i) + 3]
        p = ble.rindex(head, 0, i)
        policy = ble[p:i] if p != t else ""   # the bond policy, just above mg_ble_configure_host
        g = ble.index("int mg_ble_gap_event(struct ble_gap_event *ev)\n{")
        block = ble[ble.index("#if CONFIG_MUSE_GADGET_BLE_HID\n", g):ble.index("#if CONFIG_MUSE_GADGET_BLE_SMP\n", g)]
        self.assertIn("BLE_GAP_EVENT_REPEAT_PAIRING", block)   # the block that answers it, whichever build
        s = ble.index("void mg_ble_host_synced(void)\n{")
        synced = ble[s:ble.index("\n}\n", s) + 3]
        src = (self.DRIVER.replace("@TOP@", top).replace("@POLICY@", policy).replace("@CONFIGURE@", configure)
               .replace("@SYNCED@", synced).replace("@BLOCK@", block))
        with tempfile.TemporaryDirectory(prefix="mg-bond-") as d:
            Path(d, "d.c").write_text(src)
            cc = shlex.split(os.environ.get("CC", "cc"))
            r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                "-DCONFIG_MUSE_GADGET_BLE_SESSION=1", "-DCONFIG_MUSE_GADGET_BLE_HID=0",
                                *sanitizer_flags(), str(Path(d, "d.c")), "-o", str(Path(d, "d"))],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(Path(d, "d"))], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            # Its own run, a store as after a restart: after a bond delete that fails (the store may have taken it
            # out of RAM but not NVS), no bond is replaced until a restart.
            failed_delete = subprocess.run([str(Path(d, "d")), "delete"], capture_output=True, text=True, timeout=60)
            self.assertEqual(failed_delete.returncode, 0, failed_delete.stdout + failed_delete.stderr)
        # Every phone keeps its own keys (a trailing * is a bond NVS couldn't take, kept in RAM): a fourth phone is
        # refused at its Pairing Request, the ninth CCCD gets Insufficient Resources (0x11), a repeat pairing that
        # doesn't bond or comes before the token proof is ignored; once proven, B's old bond and its subscriptions go
        # and its new keys are the newest bond; a phone on the all-zero address (the store's wildcard) is neither
        # taken for a bonded phone nor allowed to delete one, and keys a new phone distributes under that address or
        # another bond's identity replace no bond (the phone pairs without one), a bond's rewrite with its own keys
        # writes nothing and one that moves its counter is refused; a full NVS gives up at once, and while RAM holds a
        # bond NVS didn't take no bond is replaced (a delete by count would erase the wrong NVS record).
        self.assertEqual(r.stdout, self.EXPECTED)
        self.assertEqual(failed_delete.stdout,
                         "host bonding=1 policy=1\n"
                         "a failed delete, then B pairs again after the proof: ignored, then ignored; A1 B2\n"
                         "then B pairs as a new phone: paired; A1; nvs A1 B2\n")
        # NimBLE's own repeat-pairing deletion (it deletes the bond without asking the session) doesn't build.
        with tempfile.TemporaryDirectory(prefix="mg-bond-") as d:
            Path(d, "d.c").write_text(src)
            r = subprocess.run([*cc, "-std=c11", "-fsyntax-only", "-Wno-unused-function",
                                "-DCONFIG_MUSE_GADGET_BLE_SESSION=1", "-DCONFIG_MUSE_GADGET_BLE_HID=0",
                                "-DCONFIG_BT_NIMBLE_HANDLE_REPEAT_PAIRING_DELETION=1", str(Path(d, "d.c"))],
                               capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0, "builds with NimBLE's own repeat-pairing deletion")
        self.assertIn("CONFIG_BT_NIMBLE_HANDLE_REPEAT_PAIRING_DELETION off", r.stderr)


class MgBleTest(unittest.TestCase):
    def test_protocol_queue_and_routing(self) -> None:
        # The token proof's crypto is the host reference here; test_mg_token_proof
        # runs the same harness on the device's PSA implementation.
        # LC3 at 24 kHz listed (the 24 kHz gate on) and not (the shipping default).
        # And Opus beside them (MG_WITH_OPUS, the harness's "opus" cases: one packet per notification, the
        # label, the lists, the reply sizes).
        for lc3, fixed, k24, opus in ((False, False, False, False), (True, False, True, False), (True, True, True, False),
                                      (True, False, False, False), (True, False, False, True)):
            with self.subTest(lc3=lc3, fixed=fixed, lc3_24k=k24, opus=opus), \
                    tempfile.TemporaryDirectory(prefix="mg-gen-") as gen:
                proof_vectors_header(Path(gen))
                srcs, defs, incs = codec_build(lc3, fixed, k24, opus=opus)
                out = compile_and_run(
                    self,
                    [ROOT / "tests/mg_proto_harness.c", MG / "mg_proto.c", MG / "mg_linkpol.c", MG / "mg_session.c", MG / "mg_ui.c", MG / "mg_queue.c",
                     MG / "mg_route.c", MG / "mg_codec.c", MG / "mg_play.c", MG / "mg_resample.c",
                     *([MG / "mg_opus.c"] if opus else []),
                     ROOT / "components/muse_vstream/muse_vstream.c", ROOT / "tests/mg_token_proof_ref.c"],
                    defs, [Path(gen), MG, MG / "include", ROOT / "components/muse_vstream/include", PROTOCOLS, *incs], vendor=srcs,
                    args=["opus"] if opus else None)
                if opus:
                    self.assertIn("PASS mg_proto opus", out)
                    self.assertIn("opus capture: 6 frames of 40 B in 6 notifications (largest 40 B), 1 label", out)
                    self.assertIn("lc3 capture: 6 frames of 40 B in 1 notifications (largest 240 B), 1 label", out)
                    continue
                self.assertIn("PASS mg_proto", out)
                if lc3:
                    self.assertIn("lc3 fits the link: a 96 kb/s capture at MTU 100 takes 96-byte frames", out)
                if not lc3:
                    self.check_stream_vectors(out)
                # speaker_volume reports owed until they leave (the volume report check).
                for line in ("spk owed, busy stack: refused, owed, sent once the stack took it (level 0)",
                             "spk owed, full outbox: 16 replies first, then the report (level 25), 0 dropped",
                             "spk owed, disconnect with one owed: sent at the next ready (level 60)",
                             "spk owed, change while disconnected: sent at the ready (level 70)",
                             "spk owed, no duplicate: nothing at a reconnect with the level the client saw",
                             "spk owed, client write: not echoed, the owed report superseded"):
                    self.assertIn(line, out)
                # The bench guard's held turn (ptt.minrise): off is today's turn to the
                # byte and the instant; a turn that never rose sends nothing; one that rose sends all of
                # itself from touch-down, in order, 0 dropped (3.4 s held too, on three links); a reply at
                # touch-down is held through it and resumes when it never rose.
                for line in ("minrise off: ", "identical to a turn that never asks",
                             "minrise 15, never rose (rise ", "0 control messages, 0 Data bytes, ptt_nothing 1",
                             "minrise 15, rose at ", "minrise long hold, ready link: ",
                             "minrise long hold, sleep link: ", "minrise long hold, ready link, 32 KB (C6): ",
                             "minrise grow: ", "minrise and a reply: rose", "minrise and a reply (Live call): rose",
                             "minrise and a reply, never rose: the reply held through the turn, then resumed",
                             "minrise and a reply (Live call), never rose: the reply held"):
                    self.assertIn(line, out)
                for line in out.splitlines():
                    if line.startswith("minrise long hold"):
                        self.assertIn(" in order, 0 dropped", line)
                # Mic output only to a central that passed this connection's
                # token proof. Talk before the proof is held whole and sent in order at the match; a failed
                # proof, a lost key or the link's end discards it; a full hold stops the capture and keeps
                # what it holds (the C6's 32 KB, PSRAM's whole turn); the bench switch lifts the gate; no key,
                # no output; receive paths ungated; a re-proof holds from its challenge.
                for line in ("output proof, talk before the proof: 0 Data bytes before it",
                             "output proof, proof fails: 20 held frames discarded unsent, the capture ended; no key: discarded",
                             "output proof, link drops mid-hold: 40 held frames discarded",
                             "output proof, hold full (C6, 32 KB): capture stopped at frame 546",
                             "output proof, PSRAM hold: 2000 frames (16 s) held whole",
                             "output proof, bench switch: no gate",
                             "owner reads: unproven on a set-up release gadget, client_app skipped then proof_required, get_unix_time proof_required; proven, both whole",
                             "output proof, bench switch over the Nordic UART: this connection only",
                             "output proof, no token: no capture, start_mic and read_clip proof_required, 0 Data bytes",
                             "clips proof-gated: set up and unproven, status 0 clips / 0 bytes, clip_info and read_clip proof_required; proven, the real ones; not set up, status and clip_info as they are",
                             "queue mount read error: the clips before it kept, none written over the unread rest",
                             "stop answers: two keeps while draining, two keeps at the end; keep then drop, two drops at once",
                             "credit overrun, every build: audio past the credit dropped whole and counted (received 1344); video past it dropped and counted, a keyframe asked for once",
                             "queue wipe: the log gone at once, the whole store erased sector by sector (blank ones skipped), no clips meanwhile; a power cut resumes from the mark; residue past an own clear wiped too",
                             # The clips go when the pairing changes hands.
                             "output proof, ownership change: the clips cleared; the next proven owner finds none, after a reboot too",
                             "output proof, receive: Control answers before any proof; streams to a set-up gadget wait for it, then playback 160 B and video",
                             "output proof, re-proof mid-capture: held from the challenge",
                             "output proof, staleness: released 2.9 s after the capture's end: sent; 3.1 s: discarded, counted",
                             "output proof, start_mic before the proof: opens with a challenge outstanding (held), else proof_required; bench switch: neither applies",
                             "PASS output proof",
                             # Streams to a set-up gadget need the token proof.
                             "stream vectors: streams to a set-up device: ",
                             "stream vectors: streams and the bench override on an automation build: ",
                             "stream vectors: streams and the bench override on a release build: ",
                             "stream vectors: streams to a device that isn't set up: ",
                             "haptics behind the proof: release haptic_play proof_required until the proof, stop always runs; bench plays unproven",
                             "skills: none offered, answered unsupported unproven, release and bench",
                             "streams end with their proof: a failed re-proof, the token's clear and the bench switch off each end the open audio and video",
                             "PASS destructive commands: power_off and the queue's erase need the proof once set up",
                             "PASS stored settings: set_settings that stores needs the proof once set up; the clock stores only then",
                             "PASS owner_ok: not set up, or this connection's proof",
                             # A client's start_mic needs a press of the device's own (release builds).
                             "press for mic: refused without a press, taken 5000 ms after one, refused at 5001",
                             "press for mic: a wake event counts, an injected press doesn't",
                             "press for mic: the proof first; a relay with a forwarded proof and no press refused",
                             "press for mic: an automation build takes the proof alone",
                             "press for mic: a press 2^32 ms back is never taken again",
                             "PASS press for mic",
                             # A parked command never runs on the voice task (its stack can be in PSRAM).
                             "PASS waiting commands: a parked set_settings never runs on the voice task's audio path, only on the worker's pump",
                             # The mute switch discards a turn still waiting on the proof.
                             "PASS mute: a turn not kept and still held for the proof is discarded, nothing of it sent after the proof",
                             "PASS throughput test: a stalled link ends a run in 2 s",
                             "PASS throughput test open unproven on a set-up gadget, release and bench",
                             "PASS in-line commands under reply backpressure: selector, flush and throughput in order with Data",
                             "PASS reply order: replies after kept in-line answers, long commands in their turn",
                             "PASS queue full: a refused command's busy in its turn, repeated commands told apart, bounded",
                             "PASS queues across links: outbox, kept answers and waiting commands end with their link",
                             "PASS no subscription, ATT_MTU 23: bounded; an over-long reply waits for the exchange, then is dropped",
                             "PASS kept answers drain once: a reply sent meanwhile (a stream's stop at the proof timeout) goes after them",
                             "PASS proof timeout: the stops it causes are never in line; one busy, ahead of them",
                             "PASS flush update: owed until it goes, a proof answer ahead of it notwithstanding",
                             "PASS ends past a full queue: places of their own, each run in its turn"):
                    self.assertIn(line, out)
                # The held live turn: a press in the connect
                # burst is held, SBC 16 kHz, and goes live once proven and ready; not by +3 s it's a valid
                # SBC clip; a failed proof discards it; a dropped link queues it; no queue keeps holding.
                for line in ("held turn, proven and ready at +2 s: button_down, change_data_type SBC",
                             "held turn, not proven and ready by +3 s: a 21600 B SBC 16 kHz clip of all 360 frames, nothing live",
                             "held turn, proof fails in the window: 100 frames discarded, nothing queued",
                             "held turn, link drops in the window: a 7200 B clip of all 120 frames",
                             "held turn, no queue at the deadline: kept; live when ready 2.9 s after its end, discarded and counted at 3.1 s",
                             "held turn, hold full (C6, 32 KB): stopped at frame 546",
                             "held turn, bench switch: proven, live at the client's ready",
                             "held turn, unproven central asks: request_status says the pre-capture type",
                             "PASS held live turn"):
                    self.assertIn(line, out)

    def test_the_clips_go_when_the_pairing_changes_hands(self) -> None:
        # A setup reset and a new setup's commit (token-only or full) reach
        # app.c passcode_forget() only after the pairing's own erase or commit succeeded (a failed
        # re-provision keeps the old owner's clips with the old setup); it clears the offline clips
        # through mg_glue and mg_ble, under the protocol's lock, and wipes the whole partition.
        # mg_proto_harness's (6b) runs the clear and the next owner's reads.
        def body(text: str, head: str) -> str:
            i = text.index(head)
            return text[i:text.index("\n}\n", i)]

        app = (ROOT / "main/app.c").read_text()
        forget = body(app, "static bool passcode_forget(const char *why) {")
        self.assertIn('if (mg_glue_queue_forget(why)) (void)config_erase_key("mg_q_forget");', forget)
        commit = body(app, "static bool commit_setup(void) {")
        self.assertLess(commit.index("if (resetup && !config_reprovision_commit()) return false;"),
                        commit.index('passcode_forget("Link setup");'))
        reset = body(app, "static bool reset_setup_with_gate_held(const char *source,")
        self.assertLess(reset.index("if (!setup_wipe_to_clean(scope)) {"), reset.index('passcode_forget("setup reset");'))
        mgble = (MG / "mg_ble.c").read_text()
        ble = body(mgble, "bool mg_ble_queue_forget(const char *why)\n{")
        # Under the lock: the wipe's mark first (NVS), then the head's erase and the rest armed
        # (mg_queue_wipe_begin) and the background wipe started; test_queue_wipe runs the wipe.
        self.assertLess(ble.index("mg_lock();"), ble.index("bool marked = queue_wipe_mark(to);"))
        self.assertLess(ble.index("bool marked = queue_wipe_mark(to);"),
                        ble.index("bool ok = mg_queue_wipe_begin(&s_queue, to);"))
        self.assertIn("s_have_queue = false;", ble)   # a failed clear leaves nothing readable this boot
        # A boot that finds the mark wipes again before anything reads the queue.
        mount = body(mgble, "static void mount_queue(void)\n{")
        self.assertLess(mount.index("s_have_queue = mg_queue_mount(&s_queue, &st);"),
                        mount.index("s_have_queue = mg_queue_wipe_begin(&s_queue, wipe);"))

    def test_requests_never_read_past_their_end(self) -> None:
        # Requests in heap buffers of exactly their length under ASan: a
        # 1-byte setting last, values cut short, start_mic's rate and bitrate
        # cut short (the XIAO's set_one read 2 bytes for 1-byte settings).
        if "address" not in sanitizers().split(","):
            self.skipTest("HOST_SANITIZERS leaves out AddressSanitizer")
        cc = shlex.split(os.environ.get("CC", "cc"))
        probe = run_child([*cc, *sanitizer_flags(kinds="address"), "-x", "c", "-", "-o", os.devnull],
                          input="int main(void){return 0;}", text=True, capture_output=True)
        if probe.returncode != 0:
            self.skipTest("no AddressSanitizer here")
        with tempfile.TemporaryDirectory(prefix="mg-gen-") as gen:
            proof_vectors_header(Path(gen))
            srcs, defs, incs = codec_build(True, False, True)
            out = compile_and_run(
                self,
                [ROOT / "tests/mg_settings_asan_harness.c", MG / "mg_proto.c", MG / "mg_session.c", MG / "mg_ui.c", MG / "mg_queue.c",
                 MG / "mg_route.c", MG / "mg_codec.c", MG / "mg_play.c", MG / "mg_resample.c",
                 ROOT / "components/muse_vstream/muse_vstream.c", ROOT / "tests/mg_token_proof_ref.c"],
                defs, [Path(gen), MG, MG / "include", ROOT / "components/muse_vstream/include", PROTOCOLS, *incs],
                extra=[*sanitizer_flags(), "-g"], vendor=srcs)
            self.assertIn("PASS no over-read", out)

    def test_output_proof_wiring(self) -> None:
        # The output proof's gate is on in every firmware build (mg_ble sets
        # cfg.output_proof outside any #if or proof-key condition, before the proto's init), so
        # no release image differs from a bench one; the harness covers the protocol side.
        ble = (MG / "mg_ble.c").read_text()
        init = ble[ble.index("mg_proto_config_t cfg = {"):]
        init = init[:init.index("mg_proto_init(&s_proto, &cfg, &ops, &settings);")]
        at = init.index("cfg.output_proof = true;")
        self.assertEqual(init[:at].count("#if") - init[:at].count("#endif"), 0, "set under an #if")
        line_start = init.rfind("\n", 0, at) + 1
        self.assertEqual(init[line_start:at], "    ", "set inside a block")
        # The USB console's bench switch (kept across connections) is open in every build; the Nordic UART
        # reaches only its own connection's, never the USB one, nor through !IN or ble_console.
        glue = (ROOT / "main/muse_glue.c").read_text()
        word = glue[glue.index('if (!strncmp(line, "bench.out", 9)) {'):]
        word = word[:word.index("mg_ble_bench_out_word(line, out, sizeof(out))")]
        self.assertNotIn("automation off", word)
        self.assertNotIn("mg_ble_bench_out_word(line", ble.replace("bool mg_ble_bench_out_word(const char *line", ""))
        mg_glue = (ROOT / "main/mg_glue.c").read_text()
        bench_input = mg_glue[mg_glue.index("static int ble_bench_input(char *line) {"):]
        bench_input = bench_input[:bench_input.index("\n}\n")]
        ble_console = mg_glue[mg_glue.index("static bool ble_console(char *line) {"):]
        ble_console = ble_console[:ble_console.index("\n}\n")]
        for allow in (bench_input, ble_console):
            self.assertNotIn("bench.out", allow)
        # The bench override over Bluetooth: the Nordic UART's bench.out=1|0 is this connection's
        # switch, which a release build takes only on a proven connection (it holds '='), logged on
        # and off with the connection, ended (and logged) at the disconnect.
        nus = ble[ble.index("static void nus_command(char *line)\n{"):]
        nus = nus[:nus.index("\n}\n")]
        self.assertLess(nus.index("if (!mg_unlock_remote_ok(line, proven, s_platform.safe_mode)) {"),
                        nus.index("if (nus_bench_out(line)) {"))
        word = ble[ble.index("static bool nus_bench_out(const char *line)\n{"):]
        word = word[:word.index("\n}\n")]
        self.assertIn("mg_proto_set_output_bench_conn(&s_proto, line[10] == '1');", word)
        self.assertNotIn("mg_proto_set_output_bench(&s_proto", word)
        # Camera output over the device session goes only while this connection's proof holds:
        # checked at the request and again before the frame is sent.
        app = (ROOT / "main/app.c").read_text()
        cam = app[app.index("static bool camera_output_ok(void) {"):]
        cam = cam[:cam.index("\n}\n")]
        self.assertIn("#if CONFIG_MUSE_GADGET_BLE_SESSION\n    return mg_ble_output_ok();", cam)
        task = app[app.index("static void watcher_camera_capture_task(void *arg) {"):]
        task = task[:task.index("noise_ctrl_send_command_result(")]
        self.assertIn("if (ok && !camera_output_ok()) {", task)
        req = app[app.index('if (strcmp(command, "camera.capture") == 0) {'):]
        req = req[:req.index("calloc(")]
        self.assertIn("if (!camera_output_ok()) {", req)
        voice_ble = (MG / "mg_voice.c").read_text()
        # Nothing about a held capture reaches an unproven central: the NUS status
        # line's live flag and hold counts, and the link's activity. The log mirror stays open.
        status = ble[ble.index('if (!strcmp(line, "status")) {'):]
        status = status[:status.index('mg_ble_reply_stats(false, replies, sizeof(replies));')]
        self.assertIn("p->live && visible", status)
        self.assertIn('if (!visible) {\n            ESP_LOGI(TAG, "output: %s", mg_proto_output_state(p));', status)
        self.assertIn("    if (!nus_tag_allowed(text)) {\n        return;\n    }", ble)   # console output open for automation
        self.assertIn('(s_capture.requested || held_capture) && capture_visible ? "push-to-talk capture"', ble)
        self.assertIn("if (!quiet) {\n            mg_ble_link_activity();", voice_ble)
        self.assertIn("if (down && sent && !quiet) {", voice_ble)
        self.assertIn('if (!quiet) {\n        mg_ble_link_action("push-to-talk capture");', voice_ble)

    def check_stream_vectors(self, out: str) -> None:
        # The session vectors' streams_and_updates (mg-session-v1.json): the stream exchanges' writes and every
        # notification, byte for byte, through the real mg_proto (mg_proto_harness's test_stream_proof prints them).
        doc = json.loads((PROTOCOLS / "test-vectors" / "mg-session-v1.json").read_text())
        harness = (ROOT / "tests/mg_proto_harness.c").read_text()
        writes = {"audio": re.search(r'#define SP_AUDIO "([^"]+)"', harness).group(1).replace(" ", ""),
                  "video": re.search(r'#define SP_VIDEO "([^"]+)"', harness).group(1).replace(" ", "")}
        for ex in doc["streams_and_updates"]["exchanges"]:
            if not ex["name"].startswith("streams"):
                continue   # the SMP update writes: the update owner's rows
            want = []
            for st in ex["steps"]:
                if "write" in st:
                    self.assertIn(st["write"], writes.values(), ex["name"])
                    want.append("|".join(st["notify"]))
            line = next((l for l in out.splitlines() if l.startswith(f"stream vectors: {ex['name']}: ")), None)
            self.assertIsNotNone(line, ex["name"])
            got = line.split(": ", 2)[2].split()
            self.assertEqual(len(got), len(want), ex["name"])
            for g, w in zip(got, want):
                if w.startswith("19"):
                    self.assertEqual(g, w, ex["name"])   # an error: byte for byte
                else:
                    # A taken stream's buffer_update: the reference's fields byte for byte; this firmware's
                    # buffer_update carries later fields after them (the reference models none).
                    self.assertTrue(g.startswith(w), f"{ex['name']}: {g} vs {w}")

    def test_press_for_mic_window_and_sources(self) -> None:
        # The session vectors' mic_gate window is the firmware's; only the gadget's own talk presses count (its talk
        # key from the board's poll, a finger on a talk surface), and release builds turn the rule on.
        mic = json.loads((PROTOCOLS / "test-vectors/mg-session-v1.json").read_text())["mic_gate"]
        src = (MG / "include/mg_press_src.h").read_text()
        self.assertEqual(int(re.search(r"#define MG_PRESS_WINDOW_MS (\d+)", src).group(1)), mic["press_window_ms"])
        muse = ROOT / "components/muse"
        inp = (muse / "muse_input.c").read_text()
        poll = inp[inp.index("unsigned own = muse_board->poll_buttons();"):]
        self.assertLess(poll.index("muse_input_press(MUSE_PRESS_KEY);"), poll.index("unsigned keys = own | bench_talk();"))
        self.assertEqual(inp.count("muse_input_press(MUSE_PRESS_"), 1)
        self.assertIn("if (muse_touch_real()) {\n            muse_input_press(MUSE_PRESS_PANEL);", (muse / "muse_home.c").read_text())
        # muse_ui.c's: a finger on the panel's own indev, never the cable mirror's (touch_real()).
        self.assertIn("if (touch_real()) {\n            muse_input_press(MUSE_PRESS_PANEL);", (muse / "muse_ui.c").read_text())
        touch = (muse / "muse_touch.c").read_text()
        self.assertLess(touch.index("s_real = scripted < 0;"), touch.index("if (scripted >= 0) {"))
        ble = (MG / "mg_ble.c").read_text()
        self.assertIn("#if !MG_NO_PERSON\n    cfg.press_gate = true;", ble)   # automation images take injected presses

    def test_start_mic_armed_state_expires_on_a_64_bit_clock(self) -> None:
        # A client's start_mic arms the capture (op_capture) with the time on the 64-bit esp_timer; a capture not
        # begun within the press window never begins, so an armed request can't open the mic long after the press
        # it rode on. The press window itself is on ops.mono_ms (mg_proto_harness: a press 2^32 ms back is gone).
        ble = (MG / "mg_ble.c").read_text()
        cap = ble[ble.index("static void op_capture(void *ctx, bool start, const mg_audio_format_t *fmt)"):]
        cap = cap[:cap.index("\n}\n")]
        self.assertIn("s_capture.armed_us = start ? esp_timer_get_time() : 0;", cap)
        self.assertIn(".mono_ms = op_mono,", ble)
        self.assertIn("return esp_timer_get_time() / 1000;", ble[ble.index("static int64_t op_mono(void *ctx)"):])
        self.assertIn("int64_t armed_us;", (MG / "mg_ble_priv.h").read_text())
        voice = (MG / "mg_voice.c").read_text()
        req = voice[voice.index("bool mg_voice_capture_requested(void)"):]
        req = req[:req.index("\n}\n")]
        self.assertIn("esp_timer_get_time() - req->armed_us > MG_PRESS_WINDOW_MS * 1000LL", req)
        self.assertLess(req.index("req->requested = false;"), req.index("bool r = req->requested"))
        proto = (MG / "mg_proto.h").read_text()
        self.assertIn("int64_t press_ms;", proto)

    def test_update_fifo_survives_its_index_wrap(self) -> None:
        # The SMP glue's FIFO (mg_fifo.h): free-running uint32 byte counts on a 2,738-byte ring. Started just short
        # of UINT32_MAX, thousands of writes of every length cross the counters' wrap: each comes out whole, in
        # order, and the ring never jams (head % size jumped at the wrap and misread every length after it).
        driver = r"""
#include <stdio.h>
#include <stdlib.h>
#include "mg_fifo.h"
#define SIZE 2738u
static uint8_t ring[SIZE];
static uint32_t rnd = 12345;
static uint32_t next(void) { rnd = rnd * 1103515245u + 12345u; return rnd >> 8; }
int main(void) {
    mg_fifo_t f = { .head = UINT32_MAX - 4000u, .tail = UINT32_MAX - 4000u };
    f.wpos = f.rpos = f.head % SIZE;   /* where free-running counts would have put them */
    uint32_t in = 0, out = 0, wrapped = 0;
    uint8_t msg[521], got[521];
    static uint16_t lens[200000];   /* each write's length, by its number */
    for (int round = 0; round < 200000 && out < 20000; round++) {
        if (next() % 2) {
            uint16_t n = (uint16_t)(next() % 521);
            for (uint16_t i = 0; i < n; i++) msg[i] = (uint8_t)(in * 31u + i);
            uint32_t before = f.head;
            if (mg_fifo_push(&f, ring, SIZE, msg, n)) {
                lens[in++] = n;
                wrapped |= f.head < before;
            }
        } else {
            int n = mg_fifo_pop(&f, ring, SIZE, got, sizeof(got));
            if (n < 0) continue;
            if (n != lens[out]) { printf("write %u: %d bytes, want %u\n", out, n, lens[out]); return 1; }
            for (int i = 0; i < n; i++) {
                if (got[i] != (uint8_t)(out * 31u + (uint32_t)i)) { printf("write %u byte %d wrong\n", out, i); return 1; }
            }
            out++;
        }
        if (f.head - f.tail > SIZE || f.wpos >= SIZE || f.rpos >= SIZE) { printf("indices broken\n"); return 1; }
    }
    while (mg_fifo_pop(&f, ring, SIZE, got, sizeof(got)) >= 0) out++;
    if (!wrapped || out != in || out < 20000 || !mg_fifo_empty(&f)) { printf("wrapped %u in %u out %u\n", wrapped, in, out); return 1; }
    printf("ok %u writes across the wrap\n", out);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / "fifo.c"
            src.write_text(driver)
            exe = Path(d) / "fifo"
            cc = shlex.split(os.environ.get("CC", "cc"))
            r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(MG), str(src), "-o", str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertTrue(run.stdout.startswith("ok "), run.stdout)


if __name__ == "__main__":
    unittest.main()
