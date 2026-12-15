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
import XCTest
@testable import MuseGadgetKit

final class BLEFramingTests: XCTestCase {
    func testConstantsMatchWireContract() {
        XCTAssertEqual(BLEFraming.chunkMagic, 0xFE)
        XCTAssertEqual(BLEFraming.headerBytes, 3)
        XCTAssertEqual(BLEFraming.maxPacketBytes, 160)
        XCTAssertEqual(BLEFraming.maxChunks, 255)
        XCTAssertEqual(BLEFraming.maxMessageBytes, 8192)
        XCTAssertEqual(BLEFraming.defaultATTMtu, 23)
    }

    func testRoundTripAtMinimumAndLargeMTU() throws {
        let payload = Data((0..<1200).map { UInt8($0 & 0xFF) })

        // Default MTU 23 => notify max 20, usable payload 17 bytes per chunk.
        let minChunks = try BLEFraming.encodeChunks(payload, mtu: BLEFraming.defaultATTMtu)
        XCTAssertEqual(minChunks.count, (1200 + 16) / 17)
        for (i, chunk) in minChunks.enumerated() {
            XCTAssertLessThanOrEqual(chunk.count, 20)
            XCTAssertEqual(chunk[0], 0xFE)
            XCTAssertEqual(chunk[1], UInt8(i))
            XCTAssertEqual(chunk[2], UInt8(minChunks.count))
        }

        let assembler = BLEChunkAssembler()
        var reassembled: Data?
        for chunk in minChunks {
            reassembled = assembler.feed(chunk)
        }
        XCTAssertEqual(reassembled, payload)

        // Large MTU 517 is capped to MAX_PACKET_BYTES (160) => usable 157 bytes per chunk.
        let cappedChunks = try BLEFraming.encodeChunks(payload, mtu: 517)
        XCTAssertEqual(cappedChunks.count, (1200 + 156) / 157)
        for chunk in cappedChunks {
            XCTAssertLessThanOrEqual(chunk.count, BLEFraming.maxPacketBytes)
        }
        var cappedResult: Data?
        for chunk in cappedChunks {
            cappedResult = assembler.feed(chunk)
        }
        XCTAssertEqual(cappedResult, payload)
    }

    func testEmptyMessageProducesSingleEmptyChunk() throws {
        let chunks = try BLEFraming.encodeChunks(Data(), mtu: 23)
        XCTAssertEqual(chunks, [Data([0xFE, 0, 1])])
        let assembler = BLEChunkAssembler()
        XCTAssertEqual(assembler.feed(chunks[0]), Data())
    }

    func testUnchunkedPassThroughAndResetConditions() {
        let assembler = BLEChunkAssembler(maxBytes: 10)

        // Non-0xFE packet passes through untouched.
        let plain = Data("error_encryption_required".utf8)
        XCTAssertEqual(assembler.feed(plain), plain)

        // Short packet (<3 bytes) passes through untouched even if starting with 0xFE.
        XCTAssertEqual(assembler.feed(Data([0xFE, 0])), Data([0xFE, 0]))

        // Total == 0 resets and returns nil.
        XCTAssertNil(assembler.feed(Data([0xFE, 0, 0, 0x41])))

        // Out-of-order chunk resets partial state.
        XCTAssertNil(assembler.feed(Data([0xFE, 0, 2, 0x41, 0x42])))
        XCTAssertNil(assembler.feed(Data([0xFE, 2, 2, 0x43])))

        // New index 0 restarts cleanly after abandoned partial message.
        XCTAssertNil(assembler.feed(Data([0xFE, 0, 2, 0x41, 0x42])))
        XCTAssertNil(assembler.feed(Data([0xFE, 0, 2, 0x58, 0x59])))
        XCTAssertEqual(assembler.feed(Data([0xFE, 1, 2, 0x5A])), Data([0x58, 0x59, 0x5A]))

        // Oversize payload discards buffer and returns nil.
        XCTAssertNil(assembler.feed(Data([0xFE, 0, 2]) + Data(repeating: 0x41, count: 6)))
        XCTAssertNil(assembler.feed(Data([0xFE, 1, 2]) + Data(repeating: 0x42, count: 6)))
    }

    func testTooManyChunksAndInvalidMTUThrow() {
        let huge = Data(repeating: 0x55, count: 256 * 17)
        XCTAssertThrowsError(try BLEFraming.encodeChunks(huge, mtu: 23)) { error in
            XCTAssertEqual(error as? BLEFramingError, .tooManyChunks(count: 256, max: 255))
        }

        XCTAssertThrowsError(try BLEFraming.encodeChunks(Data([1]), mtu: 5)) { error in
            XCTAssertEqual(error as? BLEFramingError, .invalidMTU(5))
        }
    }
}
