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
package com.musegadgets.test;

import java.util.Arrays;

/** The throughput bench speaks the firmware's packets and reads its report (esp32 mg_tp_fill, mg_tp_report). */
public final class BenchTest {
    private static int failed;

    private static void check(boolean ok, String what) {
        if (!ok) {
            failed++;
            System.out.println("FAIL: " + what);
        }
    }

    private static byte[] bytes(int... v) {
        byte[] b = new byte[v.length];
        for (int i = 0; i < v.length; i++) {
            b[i] = (byte) v[i];
        }
        return b;
    }

    public static void main(String[] args) {
        /* mg_tp_fill: the sequence (uint32 LE), then (seq + i) & 0xFF at byte i. */
        check(Arrays.equals(Mg.benchPacket(0x01020304, 8), bytes(0x04, 0x03, 0x02, 0x01, 0x08, 0x09, 0x0a, 0x0b)),
                "packet for sequence 0x01020304");
        check(Arrays.equals(Mg.benchPacket(0, 6), bytes(0, 0, 0, 0, 4, 5)), "packet for sequence 0");
        check(Arrays.equals(Mg.benchPacket(0xfe, 6), bytes(0xfe, 0, 0, 0, 0x02, 0x03)), "packet bytes wrap at 0xFF");

        /* mg_tp_report: [device_action, throughput_test, stop] then bytes, packets, ms, gaps. */
        byte[] report = bytes(30, 11, 0, 0xe8, 0x03, 0, 0, 10, 0, 0, 0, 0xfa, 0, 0, 0, 2, 0, 0, 0);
        check(Arrays.equals(Mg.benchReport(report), new long[] {1000, 10, 250, 2}), "the report's counts");
        check(Mg.benchReport(Arrays.copyOf(report, 18)) == null, "a short report read");
        byte[] start = report.clone();
        start[2] = 2;
        check(Mg.benchReport(start) == null, "a message that isn't the stop report read as one");
        check(Mg.benchReport(bytes(25, 30, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) == null,
                "a refusal read as a report");

        if (failed > 0) {
            System.out.println("BenchTest: " + failed + " failed");
            System.exit(1);
        }
        System.out.println("BenchTest: ok");
    }
}
