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
import Foundation

/* The throughput bench speaks the firmware's packets and reads its report (esp32 mg_tp_fill, mg_tp_report). */
enum BenchTests {
    static func check(_ ok: Bool, _ what: String, line: Int = #line) {
        Tests.check(ok, "BenchTests: " + what, line: line)
    }

    static func run() {
        /* mg_tp_fill: the sequence (uint32 LE), then (seq + i) & 0xFF at byte i. */
        check(Mg.benchPacket(0x01020304, 8) == Data([0x04, 0x03, 0x02, 0x01, 0x08, 0x09, 0x0a, 0x0b]),
              "packet for sequence 0x01020304")
        check(Mg.benchPacket(0, 6) == Data([0, 0, 0, 0, 4, 5]), "packet for sequence 0")
        check(Mg.benchPacket(0xfe, 6) == Data([0xfe, 0, 0, 0, 0x02, 0x03]), "packet bytes wrap at 0xFF")

        /* mg_tp_report: [device_action, throughput_test, stop] then bytes, packets, ms, gaps. */
        let report: [UInt8] = [30, 11, 0, 0xe8, 0x03, 0, 0, 10, 0, 0, 0, 0xfa, 0, 0, 0, 2, 0, 0, 0]
        check(Mg.benchReport(report) == [1000, 10, 250, 2], "the report's counts")
        check(Mg.benchReport(Array(report.prefix(18))) == nil, "a short report read")
        var start = report
        start[2] = 2
        check(Mg.benchReport(start) == nil, "a message that isn't the stop report read as one")
        check(Mg.benchReport([25, 30, 4] + [UInt8](repeating: 0, count: 16)) == nil, "a refusal read as a report")
    }
}
