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

// MARK: - Wire Types & Errors

/// Proto3 wire types supported by the Muse Noise framing and envelope layer.
public enum Proto3WireType: UInt8, Equatable, Sendable {
    case varint = 0
    case fixed64 = 1
    case delimited = 2
    case fixed32 = 5
}

/// Errors raised while encoding or decoding a Proto3 message.
public enum Proto3Error: Error, Equatable, Sendable {
    case truncatedVarint
    case malformedVarint
    case invalidFieldNumber(UInt64)
    case invalidWireType(UInt8)
    case lengthExceedsIntMax(UInt64)
    case truncatedField
    case integerOutOfRange
    case invalidUTF8
    case unexpectedWireType(field: UInt32, expected: Proto3WireType, actual: Proto3WireType)
    case unknownEnumValue(Int64)
}

private enum Proto3Limits {
    static let maxFieldNumber: UInt64 = (1 << 29) - 1
    static let firstReservedFieldNumber: UInt64 = 19_000
    static let lastReservedFieldNumber: UInt64 = 19_999

    static func isValidFieldNumber(_ number: UInt64) -> Bool {
        number != 0
            && number <= maxFieldNumber
            && !(firstReservedFieldNumber...lastReservedFieldNumber).contains(number)
    }
}

// MARK: - Proto3Writer

/// Minimal Proto3 binary encoder with checked field tags and varint formatting.
public struct Proto3Writer: Sendable {
    private var buffer = Data()

    public init() {}

    /// Returns the accumulated wire bytes.
    public var data: Data {
        buffer
    }

    /// Appends an unsigned 64-bit varint to the output buffer.
    public mutating func writeVarint(_ value: UInt64) {
        var remaining = value
        while true {
            let byte = UInt8(remaining & 0x7F)
            remaining >>= 7
            if remaining != 0 {
                buffer.append(byte | 0x80)
            } else {
                buffer.append(byte)
                return
            }
        }
    }

    /// Appends a field key (field number and wire type) after validating the field number.
    public mutating func writeKey(fieldNumber: UInt32, wireType: Proto3WireType) throws {
        let wideField = UInt64(fieldNumber)
        guard Proto3Limits.isValidFieldNumber(wideField) else {
            throw Proto3Error.invalidFieldNumber(wideField)
        }
        writeVarint((wideField << 3) | UInt64(wireType.rawValue))
    }

    /// Appends a raw varint field.
    public mutating func writeVarintField(_ fieldNumber: UInt32, value: UInt64) throws {
        try writeKey(fieldNumber: fieldNumber, wireType: .varint)
        writeVarint(value)
    }

    /// Appends a signed 64-bit integer field using two's-complement Proto3 encoding.
    public mutating func writeInt64Field(_ fieldNumber: UInt32, value: Int64) throws {
        try writeVarintField(fieldNumber, value: UInt64(bitPattern: value))
    }

    /// Appends a signed 32-bit integer field using 64-bit sign-extended Proto3 varint encoding.
    public mutating func writeInt32Field(_ fieldNumber: UInt32, value: Int32) throws {
        try writeVarintField(fieldNumber, value: UInt64(bitPattern: Int64(value)))
    }

    /// Appends an unsigned 32-bit integer field.
    public mutating func writeUInt32Field(_ fieldNumber: UInt32, value: UInt32) throws {
        try writeVarintField(fieldNumber, value: UInt64(value))
    }

    /// Appends a boolean field.
    public mutating func writeBoolField(_ fieldNumber: UInt32, value: Bool) throws {
        try writeVarintField(fieldNumber, value: value ? 1 : 0)
    }

    /// Appends a length-delimited byte field.
    public mutating func writeBytesField(_ fieldNumber: UInt32, value: Data) throws {
        try writeKey(fieldNumber: fieldNumber, wireType: .delimited)
        writeVarint(UInt64(value.count))
        buffer.append(value)
    }

    /// Appends a UTF-8 length-delimited string field.
    public mutating func writeStringField(_ fieldNumber: UInt32, value: String) throws {
        try writeBytesField(fieldNumber, value: Data(value.utf8))
    }
}

// MARK: - Proto3Reader

/// Safe Proto3 binary decoder that prevents integer overflow traps on untrusted input.
public struct Proto3Reader: Sendable {
    private let bytes: [UInt8]
    private var offset: Int = 0

    public init(data: Data) {
        self.bytes = Array(data)
    }

    /// Returns whether unread bytes remain in the buffer.
    public var hasMore: Bool {
        offset < bytes.count
    }

    /// Reads an unsigned 64-bit varint and rejects truncated or overlong encodings.
    public mutating func readVarint() throws -> UInt64 {
        var value: UInt64 = 0
        var shift: UInt64 = 0
        for index in 0..<10 {
            guard offset < bytes.count else {
                throw Proto3Error.truncatedVarint
            }
            let byte = bytes[offset]
            offset += 1
            if index == 9 && (byte & 0xFE) != 0 {
                throw Proto3Error.malformedVarint
            }
            value |= UInt64(byte & 0x7F) << shift
            if (byte & 0x80) == 0 {
                return value
            }
            shift += 7
        }
        throw Proto3Error.malformedVarint
    }

    /// Reads and validates the next field tag and wire type.
    public mutating func readKey() throws -> (fieldNumber: UInt32, wireType: Proto3WireType) {
        let key = try readVarint()
        let rawFieldNumber = key >> 3
        let rawWireType = UInt8(key & 0x07)
        guard Proto3Limits.isValidFieldNumber(rawFieldNumber) else {
            throw Proto3Error.invalidFieldNumber(rawFieldNumber)
        }
        guard let wireType = Proto3WireType(rawValue: rawWireType) else {
            throw Proto3Error.invalidWireType(rawWireType)
        }
        return (UInt32(rawFieldNumber), wireType)
    }

    /// Reads a length-delimited byte payload while rejecting lengths above `Int.max` or buffer bounds.
    public mutating func readDelimited() throws -> Data {
        let rawLength = try readVarint()
        guard rawLength <= UInt64(Int.max) else {
            throw Proto3Error.lengthExceedsIntMax(rawLength)
        }
        let length = Int(rawLength)
        let remaining = bytes.count - offset
        guard length <= remaining else {
            throw Proto3Error.truncatedField
        }
        let end = offset + length
        let slice = Data(bytes[offset..<end])
        offset = end
        return slice
    }

    /// Reads a UTF-8 string from a length-delimited field and rejects invalid UTF-8 sequences.
    public mutating func readString() throws -> String {
        let raw = try readDelimited()
        guard let decoded = String(data: raw, encoding: .utf8) else {
            throw Proto3Error.invalidUTF8
        }
        return decoded
    }

    /// Decodes a signed 64-bit integer from a varint.
    public mutating func readInt64() throws -> Int64 {
        let raw = try readVarint()
        return Int64(bitPattern: raw)
    }

    /// Decodes a signed 32-bit integer from a varint and rejects out-of-range values.
    public mutating func readInt32() throws -> Int32 {
        let raw = try readVarint()
        let signed = Int64(bitPattern: raw)
        guard signed >= Int64(Int32.min), signed <= Int64(Int32.max) else {
            throw Proto3Error.integerOutOfRange
        }
        return Int32(signed)
    }

    /// Decodes an unsigned 32-bit integer from a varint and rejects values above `UInt32.max`.
    public mutating func readUInt32() throws -> UInt32 {
        let raw = try readVarint()
        guard raw <= UInt64(UInt32.max) else {
            throw Proto3Error.integerOutOfRange
        }
        return UInt32(raw)
    }

    /// Decodes a boolean from a varint.
    public mutating func readBool() throws -> Bool {
        try readVarint() != 0
    }

    /// Skips an unknown field using its wire type without overflowing buffer offsets.
    public mutating func skipField(wireType: Proto3WireType) throws {
        switch wireType {
        case .varint:
            _ = try readVarint()
        case .fixed64:
            guard 8 <= bytes.count - offset else {
                throw Proto3Error.truncatedField
            }
            offset += 8
        case .delimited:
            _ = try readDelimited()
        case .fixed32:
            guard 4 <= bytes.count - offset else {
                throw Proto3Error.truncatedField
            }
            offset += 4
        }
    }
}
