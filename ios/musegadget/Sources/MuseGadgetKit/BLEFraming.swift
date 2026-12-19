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

/// Errors produced by BLE chunk framing.
public enum BLEFramingError: Error, Equatable, Sendable {
    case invalidMTU(Int)
    case tooManyChunks(count: Int, max: Int)
}

/// Chunked framing (`0xFE`) for BLE messages larger than one GATT packet.
public enum BLEFraming {
    public static let chunkMagic: UInt8 = 0xFE
    public static let headerBytes = 3
    public static let maxPacketBytes = 160
    public static let maxChunks = 255
    public static let maxMessageBytes = 8192
    public static let defaultATTMtu = 23
    public static let chunkStaggerInterval: TimeInterval = 0.05

    /// Splits a message into `0xFE`-framed packets sized for the active ATT MTU.
    public static func encodeChunks(_ data: Data, mtu: Int = defaultATTMtu) throws -> [Data] {
        let notifyMax = min(mtu > 3 ? mtu - 3 : 20, maxPacketBytes)
        let usable = notifyMax - headerBytes
        guard usable > 0 else {
            throw BLEFramingError.invalidMTU(mtu)
        }

        var fragments: [Data] = []
        if data.isEmpty {
            fragments.append(Data())
        } else {
            var offset = data.startIndex
            while offset < data.endIndex {
                let end = data.index(offset, offsetBy: usable, limitedBy: data.endIndex) ?? data.endIndex
                fragments.append(Data(data[offset..<end]))
                offset = end
            }
        }

        guard fragments.count <= maxChunks else {
            throw BLEFramingError.tooManyChunks(count: fragments.count, max: maxChunks)
        }

        let total = UInt8(fragments.count)
        return fragments.enumerated().map { index, fragment in
            var packet = Data(capacity: headerBytes + fragment.count)
            packet.append(chunkMagic)
            packet.append(UInt8(index))
            packet.append(total)
            packet.append(fragment)
            return packet
        }
    }
}

/// Reassembles `0xFE`-framed BLE writes in strict sequential order.
public final class BLEChunkAssembler {
    private let maxBytes: Int
    private var buffer = Data()
    private var totalChunks = 0
    private var nextIndex = 0

    public init(maxBytes: Int = BLEFraming.maxMessageBytes) {
        self.maxBytes = maxBytes
    }

    /// Clears all buffered partial chunk state.
    public func reset() {
        buffer.removeAll(keepingCapacity: false)
        totalChunks = 0
        nextIndex = 0
    }

    /// Adds one incoming BLE packet and returns a complete message when ready.
    public func feed(_ packet: Data) -> Data? {
        guard packet.count >= BLEFraming.headerBytes,
              packet[packet.startIndex] == BLEFraming.chunkMagic
        else {
            return Data(packet)
        }

        let index = Int(packet[packet.index(packet.startIndex, offsetBy: 1)])
        let total = Int(packet[packet.index(packet.startIndex, offsetBy: 2)])
        let payloadStart = packet.index(packet.startIndex, offsetBy: BLEFraming.headerBytes)
        let fragment = packet[payloadStart...]

        guard total > 0 else {
            reset()
            return nil
        }

        if index == 0 || total != totalChunks {
            reset()
            totalChunks = total
        }

        guard index == nextIndex, index < totalChunks else {
            reset()
            return nil
        }

        guard buffer.count + fragment.count <= maxBytes else {
            reset()
            return nil
        }

        buffer.append(fragment)
        nextIndex = index + 1

        guard nextIndex == totalChunks else {
            return nil
        }

        let message = buffer
        reset()
        return message
    }
}
