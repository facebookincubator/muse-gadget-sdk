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

// MARK: - Envelope Enums & Models

/// Target VM backend service inside a `ServiceRequest`.
public enum ServiceType: UInt32, Equatable, Hashable, Sendable {
    case daemon = 0
    case sentinel = 1
    case vault = 2
    case authd = 3
    case gadget = 6
}

/// Stream reset reason code inside a `Reset` frame.
public enum ResetCode: Int32, Equatable, Hashable, Sendable {
    case unspecified = 0
    case cancelled = 1
    case timeout = 2
    case protocolError = 3
    case refusedStream = 4
    case internalError = 5
    case serviceUnavailable = 6
}

/// HTTP-style header carried inside `ApplicationRequest` or `ApplicationResponse`.
public struct NoiseHeader: Equatable, Hashable, Sendable {
    public let key: String
    public let value: String

    public init(key: String = "", value: String = "") {
        self.key = key
        self.value = value
    }

    public func encode() throws -> Data {
        var writer = Proto3Writer()
        if !key.isEmpty {
            try writer.writeStringField(1, value: key)
        }
        if !value.isEmpty {
            try writer.writeStringField(2, value: value)
        }
        return writer.data
    }

    public static func decode(from data: Data) throws -> NoiseHeader {
        var reader = Proto3Reader(data: data)
        var key = ""
        var value = ""
        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .delimited, actual: wireType)
                }
                key = try reader.readString()
            case 2:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 2, expected: .delimited, actual: wireType)
                }
                value = try reader.readString()
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return NoiseHeader(key: key, value: value)
    }
}

/// HTTP-over-Noise request message.
public struct ApplicationRequest: Equatable, Sendable {
    public let verb: String
    public let path: String
    public let headers: [NoiseHeader]
    public let body: Data
    public let endBody: Bool

    public init(
        verb: String = "",
        path: String = "",
        headers: [NoiseHeader] = [],
        body: Data = Data(),
        endBody: Bool = false
    ) {
        self.verb = verb
        self.path = path
        self.headers = headers
        self.body = body
        self.endBody = endBody
    }

    public func encode() throws -> Data {
        var writer = Proto3Writer()
        if !verb.isEmpty {
            try writer.writeStringField(1, value: verb)
        }
        if !path.isEmpty {
            try writer.writeStringField(2, value: path)
        }
        for header in headers {
            try writer.writeBytesField(3, value: try header.encode())
        }
        if !body.isEmpty {
            try writer.writeBytesField(4, value: body)
        }
        if endBody {
            try writer.writeBoolField(5, value: true)
        }
        return writer.data
    }

    public static func decode(from data: Data) throws -> ApplicationRequest {
        var reader = Proto3Reader(data: data)
        var verb = ""
        var path = ""
        var headers: [NoiseHeader] = []
        var body = Data()
        var endBody = false

        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .delimited, actual: wireType)
                }
                verb = try reader.readString()
            case 2:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 2, expected: .delimited, actual: wireType)
                }
                path = try reader.readString()
            case 3:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 3, expected: .delimited, actual: wireType)
                }
                let raw = try reader.readDelimited()
                headers.append(try NoiseHeader.decode(from: raw))
            case 4:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 4, expected: .delimited, actual: wireType)
                }
                body = try reader.readDelimited()
            case 5:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 5, expected: .varint, actual: wireType)
                }
                endBody = try reader.readBool()
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return ApplicationRequest(verb: verb, path: path, headers: headers, body: body, endBody: endBody)
    }
}

/// HTTP-over-Noise response message.
public struct ApplicationResponse: Equatable, Sendable {
    public let status: Int32
    public let headers: [NoiseHeader]
    public let body: Data
    public let endBody: Bool

    public init(
        status: Int32 = 0,
        headers: [NoiseHeader] = [],
        body: Data = Data(),
        endBody: Bool = false
    ) {
        self.status = status
        self.headers = headers
        self.body = body
        self.endBody = endBody
    }

    public func encode() throws -> Data {
        var writer = Proto3Writer()
        if status != 0 {
            try writer.writeInt32Field(1, value: status)
        }
        for header in headers {
            try writer.writeBytesField(2, value: try header.encode())
        }
        if !body.isEmpty {
            try writer.writeBytesField(3, value: body)
        }
        if endBody {
            try writer.writeBoolField(4, value: true)
        }
        return writer.data
    }

    public static func decode(from data: Data) throws -> ApplicationResponse {
        var reader = Proto3Reader(data: data)
        var status: Int32 = 0
        var headers: [NoiseHeader] = []
        var body = Data()
        var endBody = false

        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .varint, actual: wireType)
                }
                status = try reader.readInt32()
            case 2:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 2, expected: .delimited, actual: wireType)
                }
                let raw = try reader.readDelimited()
                headers.append(try NoiseHeader.decode(from: raw))
            case 3:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 3, expected: .delimited, actual: wireType)
                }
                body = try reader.readDelimited()
            case 4:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 4, expected: .varint, actual: wireType)
                }
                endBody = try reader.readBool()
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return ApplicationResponse(status: status, headers: headers, body: body, endBody: endBody)
    }
}

/// Streaming body fragment for an active `ServiceFrame` stream.
public struct BodyChunk: Equatable, Sendable {
    public let data: Data
    public let endBody: Bool

    public init(data: Data = Data(), endBody: Bool = false) {
        self.data = data
        self.endBody = endBody
    }

    public func encode() throws -> Data {
        var writer = Proto3Writer()
        if !data.isEmpty {
            try writer.writeBytesField(1, value: data)
        }
        if endBody {
            try writer.writeBoolField(2, value: true)
        }
        return writer.data
    }

    public static func decode(from rawData: Data) throws -> BodyChunk {
        var reader = Proto3Reader(data: rawData)
        var chunkData = Data()
        var endBody = false
        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .delimited, actual: wireType)
                }
                chunkData = try reader.readDelimited()
            case 2:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 2, expected: .varint, actual: wireType)
                }
                endBody = try reader.readBool()
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return BodyChunk(data: chunkData, endBody: endBody)
    }
}

/// Stream termination message carrying a reset code and human-readable reason.
public struct Reset: Equatable, Sendable {
    public let code: ResetCode
    public let reason: String

    public init(code: ResetCode = .unspecified, reason: String = "") {
        self.code = code
        self.reason = reason
    }

    public func encode() throws -> Data {
        var writer = Proto3Writer()
        if code != .unspecified {
            try writer.writeInt32Field(1, value: code.rawValue)
        }
        if !reason.isEmpty {
            try writer.writeStringField(2, value: reason)
        }
        return writer.data
    }

    public static func decode(from data: Data) throws -> Reset {
        var reader = Proto3Reader(data: data)
        var code: ResetCode = .unspecified
        var reason = ""
        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .varint, actual: wireType)
                }
                let rawCode = try reader.readInt32()
                code = ResetCode(rawValue: rawCode) ?? .unspecified
            case 2:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 2, expected: .delimited, actual: wireType)
                }
                reason = try reader.readString()
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return Reset(code: code, reason: reason)
    }
}

/// Multiplexed stream frame carried inside `ServiceRequest` or `ServiceResponse`.
public struct ServiceFrame: Equatable, Sendable {
    public enum Payload: Equatable, Sendable {
        case request(ApplicationRequest)
        case response(ApplicationResponse)
        case bodyChunk(BodyChunk)
        case reset(Reset)
    }

    public let streamID: Int64
    public let payload: Payload?

    public init(streamID: Int64 = 0, payload: Payload? = nil) {
        self.streamID = streamID
        self.payload = payload
    }

    public static func request(streamID: Int64, _ request: ApplicationRequest) -> ServiceFrame {
        ServiceFrame(streamID: streamID, payload: .request(request))
    }

    public static func response(streamID: Int64, _ response: ApplicationResponse) -> ServiceFrame {
        ServiceFrame(streamID: streamID, payload: .response(response))
    }

    public static func bodyChunk(streamID: Int64, _ chunk: BodyChunk) -> ServiceFrame {
        ServiceFrame(streamID: streamID, payload: .bodyChunk(chunk))
    }

    public static func reset(streamID: Int64, _ reset: Reset) -> ServiceFrame {
        ServiceFrame(streamID: streamID, payload: .reset(reset))
    }

    public func encode() throws -> Data {
        var writer = Proto3Writer()
        if streamID != 0 {
            try writer.writeInt64Field(1, value: streamID)
        }
        if let payload {
            switch payload {
            case .request(let request):
                try writer.writeBytesField(2, value: try request.encode())
            case .response(let response):
                try writer.writeBytesField(3, value: try response.encode())
            case .bodyChunk(let chunk):
                try writer.writeBytesField(4, value: try chunk.encode())
            case .reset(let reset):
                try writer.writeBytesField(5, value: try reset.encode())
            }
        }
        return writer.data
    }

    public static func decode(from data: Data) throws -> ServiceFrame {
        var reader = Proto3Reader(data: data)
        var streamID: Int64 = 0
        var payload: Payload?

        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .varint, actual: wireType)
                }
                streamID = try reader.readInt64()
            case 2:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 2, expected: .delimited, actual: wireType)
                }
                let raw = try reader.readDelimited()
                payload = .request(try ApplicationRequest.decode(from: raw))
            case 3:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 3, expected: .delimited, actual: wireType)
                }
                let raw = try reader.readDelimited()
                payload = .response(try ApplicationResponse.decode(from: raw))
            case 4:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 4, expected: .delimited, actual: wireType)
                }
                let raw = try reader.readDelimited()
                payload = .bodyChunk(try BodyChunk.decode(from: raw))
            case 5:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 5, expected: .delimited, actual: wireType)
                }
                let raw = try reader.readDelimited()
                payload = .reset(try Reset.decode(from: raw))
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return ServiceFrame(streamID: streamID, payload: payload)
    }
}

/// Outer client-to-VM envelope selecting a target service and carrying an encoded `ServiceFrame`.
public struct ServiceRequest: Equatable, Sendable {
    public let service: ServiceType
    public let payload: Data

    public init(service: ServiceType = .daemon, payload: Data = Data()) {
        self.service = service
        self.payload = payload
    }

    public func encode() throws -> Data {
        var writer = Proto3Writer()
        if service != .daemon {
            try writer.writeVarintField(1, value: UInt64(service.rawValue))
        }
        if !payload.isEmpty {
            try writer.writeBytesField(2, value: payload)
        }
        return writer.data
    }

    public static func decode(from data: Data) throws -> ServiceRequest {
        var reader = Proto3Reader(data: data)
        var service: ServiceType = .daemon
        var payload = Data()

        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .varint, actual: wireType)
                }
                let raw = try reader.readUInt32()
                guard let parsed = ServiceType(rawValue: raw) else {
                    throw Proto3Error.unknownEnumValue(Int64(raw))
                }
                service = parsed
            case 2:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 2, expected: .delimited, actual: wireType)
                }
                payload = try reader.readDelimited()
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return ServiceRequest(service: service, payload: payload)
    }
}

/// Outer VM-to-client envelope carrying an encoded `ServiceFrame`.
public struct ServiceResponse: Equatable, Sendable {
    public let payload: Data

    public init(payload: Data = Data()) {
        self.payload = payload
    }

    public func encode() throws -> Data {
        guard !payload.isEmpty else { return Data() }
        var writer = Proto3Writer()
        try writer.writeBytesField(1, value: payload)
        return writer.data
    }

    public static func decode(from data: Data) throws -> ServiceResponse {
        var reader = Proto3Reader(data: data)
        var payload = Data()
        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .delimited, actual: wireType)
                }
                payload = try reader.readDelimited()
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return ServiceResponse(payload: payload)
    }
}

// MARK: - NoiseTransportFrame Chunking & Reassembly

/// Limits for `NoiseTransportFrame` chunking and bounded reassembly.
public enum NoiseFramingLimits {
    public static let maxChunkPayload = 65_489
    public static let maxTotalChunks = 256
    public static let maxPendingAssemblies = 16
    public static let maxAssemblyBytes = 16 * 1024 * 1024
    public static let assemblyTTLSeconds: TimeInterval = 60
}

/// Errors raised while chunking or reassembling `NoiseTransportFrame` messages.
public enum NoiseFramingError: Error, Equatable, Sendable {
    case poisoned
    case payloadTooLarge(bytes: Int, chunks: Int)
    case invalidTotalChunks(UInt32)
    case chunkIndexOutOfRange(index: UInt32, total: UInt32)
    case chunkPayloadTooLarge(Int)
    case tooManyPendingAssemblies
    case inconsistentTotalChunks(expected: UInt32, actual: UInt32)
    case duplicateChunkIndex(UInt32)
    case assemblyExceededByteBudget
}

/// Single chunk frame transported inside one Noise AEAD ciphertext.
public struct NoiseTransportFrame: Equatable, Sendable {
    public let chunkID: Int64
    public let chunkIndex: UInt32
    public let totalChunks: UInt32
    public let payload: Data

    public init(
        chunkID: Int64 = 0,
        chunkIndex: UInt32 = 0,
        totalChunks: UInt32 = 1,
        payload: Data = Data()
    ) {
        self.chunkID = chunkID
        self.chunkIndex = chunkIndex
        self.totalChunks = totalChunks
        self.payload = payload
    }

    public func encode() throws -> Data {
        var writer = Proto3Writer()
        if chunkID != 0 {
            try writer.writeInt64Field(1, value: chunkID)
        }
        if chunkIndex != 0 {
            try writer.writeUInt32Field(2, value: chunkIndex)
        }
        if totalChunks != 0 {
            try writer.writeUInt32Field(3, value: totalChunks)
        }
        if !payload.isEmpty {
            try writer.writeBytesField(4, value: payload)
        }
        return writer.data
    }

    public static func decode(from data: Data) throws -> NoiseTransportFrame {
        var reader = Proto3Reader(data: data)
        var chunkID: Int64 = 0
        var chunkIndex: UInt32 = 0
        var totalChunks: UInt32 = 1
        var payload = Data()

        while reader.hasMore {
            let (field, wireType) = try reader.readKey()
            switch field {
            case 1:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 1, expected: .varint, actual: wireType)
                }
                chunkID = try reader.readInt64()
            case 2:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 2, expected: .varint, actual: wireType)
                }
                chunkIndex = try reader.readUInt32()
            case 3:
                guard wireType == .varint else {
                    throw Proto3Error.unexpectedWireType(field: 3, expected: .varint, actual: wireType)
                }
                totalChunks = try reader.readUInt32()
            case 4:
                guard wireType == .delimited else {
                    throw Proto3Error.unexpectedWireType(field: 4, expected: .delimited, actual: wireType)
                }
                payload = try reader.readDelimited()
            default:
                try reader.skipField(wireType: wireType)
            }
        }
        return NoiseTransportFrame(
            chunkID: chunkID,
            chunkIndex: chunkIndex,
            totalChunks: totalChunks,
            payload: payload
        )
    }

    /// Splits a message payload into encoded `NoiseTransportFrame` chunks.
    public static func encodeFrames(for data: Data, chunkID: Int64? = nil) throws -> [Data] {
        let selectedChunkID = chunkID ?? Int64.random(in: Int64.min...Int64.max)
        if data.isEmpty {
            let single = NoiseTransportFrame(
                chunkID: selectedChunkID,
                chunkIndex: 0,
                totalChunks: 1,
                payload: Data()
            )
            return [try single.encode()]
        }

        let maxChunk = NoiseFramingLimits.maxChunkPayload
        let totalChunks = (data.count + maxChunk - 1) / maxChunk
        if totalChunks > NoiseFramingLimits.maxTotalChunks {
            throw NoiseFramingError.payloadTooLarge(bytes: data.count, chunks: totalChunks)
        }

        var frames: [Data] = []
        frames.reserveCapacity(totalChunks)
        let base = data.startIndex
        for index in 0..<totalChunks {
            let startOffset = index * maxChunk
            let endOffset = min(startOffset + maxChunk, data.count)
            let sliceStart = data.index(base, offsetBy: startOffset)
            let sliceEnd = data.index(base, offsetBy: endOffset)
            let frame = NoiseTransportFrame(
                chunkID: selectedChunkID,
                chunkIndex: UInt32(index),
                totalChunks: UInt32(totalChunks),
                payload: Data(data[sliceStart..<sliceEnd])
            )
            frames.append(try frame.encode())
        }
        return frames
    }
}

/// Bounded reassembler for `NoiseTransportFrame` chunks that poisons permanently on error.
public final class NoiseFrameDecoder: @unchecked Sendable {
    private struct Assembly {
        var chunks: [UInt32: Data]
        let total: UInt32
        var totalBytes: Int
        let createdAt: TimeInterval
        var lastUpdated: TimeInterval
    }

    private let lock = NSLock()
    private let maxAssemblyBytes: Int
    private let clock: @Sendable () -> TimeInterval
    private var pending: [Int64: Assembly] = [:]
    private var poisoned = false

    public init(
        maxAssemblyBytes: Int = NoiseFramingLimits.maxAssemblyBytes,
        clock: @escaping @Sendable () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }
    ) {
        self.maxAssemblyBytes = maxAssemblyBytes
        self.clock = clock
    }

    /// Returns whether this decoder is permanently poisoned.
    public var isPoisoned: Bool {
        lock.lock()
        defer { lock.unlock() }
        return poisoned
    }

    /// Decodes one `NoiseTransportFrame` and returns the complete message when all chunks arrive.
    public func decode(_ frameBytes: Data) throws -> Data? {
        lock.lock()
        defer { lock.unlock() }
        guard !poisoned else {
            throw NoiseFramingError.poisoned
        }
        do {
            let frame = try NoiseTransportFrame.decode(from: frameBytes)
            guard frame.totalChunks >= 1, frame.totalChunks <= UInt32(NoiseFramingLimits.maxTotalChunks) else {
                throw NoiseFramingError.invalidTotalChunks(frame.totalChunks)
            }
            guard frame.chunkIndex < frame.totalChunks else {
                throw NoiseFramingError.chunkIndexOutOfRange(index: frame.chunkIndex, total: frame.totalChunks)
            }
            guard frame.payload.count <= NoiseFramingLimits.maxChunkPayload else {
                throw NoiseFramingError.chunkPayloadTooLarge(frame.payload.count)
            }

            let now = clock()
            evictExpiredLocked(now: now)

            var assembly: Assembly
            if let existing = pending[frame.chunkID] {
                assembly = existing
            } else {
                guard pending.count < NoiseFramingLimits.maxPendingAssemblies else {
                    throw NoiseFramingError.tooManyPendingAssemblies
                }
                assembly = Assembly(
                    chunks: [:],
                    total: frame.totalChunks,
                    totalBytes: 0,
                    createdAt: now,
                    lastUpdated: now
                )
            }

            guard assembly.total == frame.totalChunks else {
                pending.removeValue(forKey: frame.chunkID)
                throw NoiseFramingError.inconsistentTotalChunks(
                    expected: assembly.total,
                    actual: frame.totalChunks
                )
            }
            guard assembly.chunks[frame.chunkIndex] == nil else {
                pending.removeValue(forKey: frame.chunkID)
                throw NoiseFramingError.duplicateChunkIndex(frame.chunkIndex)
            }

            let (newTotalBytes, overflow) = assembly.totalBytes.addingReportingOverflow(frame.payload.count)
            guard !overflow, newTotalBytes <= maxAssemblyBytes else {
                pending.removeValue(forKey: frame.chunkID)
                throw NoiseFramingError.assemblyExceededByteBudget
            }

            assembly.lastUpdated = now
            assembly.totalBytes = newTotalBytes
            assembly.chunks[frame.chunkIndex] = frame.payload

            if assembly.chunks.count < Int(assembly.total) {
                pending[frame.chunkID] = assembly
                return nil
            }

            pending.removeValue(forKey: frame.chunkID)
            if assembly.total == 1 {
                return assembly.chunks[0] ?? Data()
            }

            var assembled = Data()
            assembled.reserveCapacity(assembly.totalBytes)
            for index in 0..<assembly.total {
                if let part = assembly.chunks[index] {
                    assembled.append(part)
                }
            }
            return assembled
        } catch {
            poisoned = true
            pending.removeAll()
            throw error
        }
    }

    private func evictExpiredLocked(now: TimeInterval) {
        let expiredKeys = pending.compactMap { key, assembly in
            now - assembly.createdAt > NoiseFramingLimits.assemblyTTLSeconds ? key : nil
        }
        for key in expiredKeys {
            pending.removeValue(forKey: key)
        }
    }
}

// MARK: - NoiseTransport

/// Encrypted chunks emitted for a newly opened request stream.
public struct EncryptedFrames: Equatable, Sendable {
    public let streamID: Int64
    public let frames: [Data]

    public init(streamID: Int64, frames: [Data]) {
        self.streamID = streamID
        self.frames = frames
    }
}

/// Decrypted and reassembled frame received from the VM over Noise.
public struct DecryptedFrame: Equatable, Sendable {
    public enum Payload: Equatable, Sendable {
        case response(ApplicationResponse)
        case bodyChunk(BodyChunk)
        case reset(Reset)
    }

    public let streamID: Int64
    public let payload: Payload

    public init(streamID: Int64, payload: Payload) {
        self.streamID = streamID
        self.payload = payload
    }
}

/// Stateful Noise transport wrapping Proto3 envelopes, chunking, and directional AEAD ciphers.
///
/// Any encryption, framing, or decryption error permanently poisons the transport and both ciphers.
public final class NoiseTransport: @unchecked Sendable {
    private let lock = NSLock()
    private let sendCipher: CipherState
    private let recvCipher: CipherState
    private let decoder: NoiseFrameDecoder
    private var nextStreamID: Int64 = 1
    private var dead = false

    public init(
        send: CipherState,
        recv: CipherState,
        clock: @escaping @Sendable () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }
    ) {
        self.sendCipher = send
        self.recvCipher = recv
        self.decoder = NoiseFrameDecoder(clock: clock)
    }

    /// Returns whether this transport is permanently dead after a prior error or explicit poison.
    public var isDead: Bool {
        lock.lock()
        defer { lock.unlock() }
        return dead
    }

    /// Permanently poisons the transport and both directional cipher states.
    public func poison() {
        lock.lock()
        defer { lock.unlock() }
        dead = true
        sendCipher.poison()
        recvCipher.poison()
    }

    /// Encrypts a complete single-request HTTP message (`endBody = true`).
    public func encryptHTTPRequest(
        method: String,
        path: String,
        body: Data = Data(),
        service: ServiceType = .daemon,
        headers: [NoiseHeader] = []
    ) throws -> EncryptedFrames {
        try sendApplicationRequest(
            method: method,
            path: path,
            body: body,
            service: service,
            headers: headers,
            endBody: true
        )
    }

    /// Encrypts an opening streaming HTTP request (`endBody = false`).
    public func startStreamRequest(
        method: String,
        path: String,
        service: ServiceType = .daemon,
        headers: [NoiseHeader] = []
    ) throws -> EncryptedFrames {
        try sendApplicationRequest(
            method: method,
            path: path,
            body: Data(),
            service: service,
            headers: headers,
            endBody: false
        )
    }

    /// Encrypts a streaming request body chunk on an existing stream.
    public func encryptBodyChunk(
        streamID: Int64,
        data: Data,
        service: ServiceType = .daemon,
        endBody: Bool = false
    ) throws -> [Data] {
        lock.lock()
        defer { lock.unlock() }
        try assertAliveLocked()
        do {
            let frame = ServiceFrame.bodyChunk(
                streamID: streamID,
                BodyChunk(data: data, endBody: endBody)
            )
            return try encryptRequestLocked(service: service, frame: frame)
        } catch {
            poisonLocked()
            throw error
        }
    }

    /// Encrypts a stream reset frame on an existing stream.
    public func encryptReset(
        streamID: Int64,
        service: ServiceType = .daemon,
        reason: String = "",
        code: ResetCode = .cancelled
    ) throws -> [Data] {
        lock.lock()
        defer { lock.unlock() }
        try assertAliveLocked()
        do {
            let frame = ServiceFrame.reset(
                streamID: streamID,
                Reset(code: code, reason: reason)
            )
            return try encryptRequestLocked(service: service, frame: frame)
        } catch {
            poisonLocked()
            throw error
        }
    }

    /// Decrypts one inbound Noise ciphertext and returns a complete frame when reassembly finishes.
    public func decryptFrame(_ ciphertext: Data) throws -> DecryptedFrame? {
        lock.lock()
        defer { lock.unlock() }
        try assertAliveLocked()
        do {
            let plainFrame = try recvCipher.decryptWithAD(Data(), ciphertext: ciphertext)
            guard let reassembled = try decoder.decode(plainFrame) else {
                return nil
            }
            let response = try ServiceResponse.decode(from: reassembled)
            guard !response.payload.isEmpty else {
                throw NoiseProtocolError.emptyServiceResponse
            }
            let frame = try ServiceFrame.decode(from: response.payload)
            guard let payload = frame.payload else {
                return nil
            }
            switch payload {
            case .response(let appResponse):
                return DecryptedFrame(streamID: frame.streamID, payload: .response(appResponse))
            case .bodyChunk(let chunk):
                return DecryptedFrame(streamID: frame.streamID, payload: .bodyChunk(chunk))
            case .reset(let reset):
                return DecryptedFrame(streamID: frame.streamID, payload: .reset(reset))
            case .request:
                throw NoiseProtocolError.unexpectedFrame("unexpected request frame from server")
            }
        } catch {
            poisonLocked()
            throw error
        }
    }

    private func sendApplicationRequest(
        method: String,
        path: String,
        body: Data,
        service: ServiceType,
        headers: [NoiseHeader],
        endBody: Bool
    ) throws -> EncryptedFrames {
        lock.lock()
        defer { lock.unlock() }
        try assertAliveLocked()
        do {
            let streamID = nextStreamID
            nextStreamID += 1
            let request = ApplicationRequest(
                verb: method,
                path: path,
                headers: headers,
                body: body,
                endBody: endBody
            )
            let frame = ServiceFrame.request(streamID: streamID, request)
            let frames = try encryptRequestLocked(service: service, frame: frame)
            return EncryptedFrames(streamID: streamID, frames: frames)
        } catch {
            poisonLocked()
            throw error
        }
    }

    private func encryptRequestLocked(service: ServiceType, frame: ServiceFrame) throws -> [Data] {
        let frameBytes = try frame.encode()
        let requestBytes = try ServiceRequest(service: service, payload: frameBytes).encode()
        let protoFrames = try NoiseTransportFrame.encodeFrames(for: requestBytes)
        return try protoFrames.map { chunk in
            try sendCipher.encryptWithAD(Data(), plaintext: chunk)
        }
    }

    private func assertAliveLocked() throws {
        if dead {
            throw NoiseProtocolError.poisoned
        }
    }

    private func poisonLocked() {
        dead = true
        sendCipher.poison()
        recvCipher.poison()
    }
}

// MARK: - Envelope Helpers for Loopback Tests

/// Decodes a `ServiceRequest` envelope into its service type and inner `ServiceFrame`.
public func decodeRequestEnvelope(_ data: Data) throws -> (service: ServiceType, frame: ServiceFrame) {
    let request = try ServiceRequest.decode(from: data)
    let frame = try ServiceFrame.decode(from: request.payload)
    return (request.service, frame)
}

/// Encodes a `ServiceFrame` into an outer `ServiceResponse` envelope.
public func encodeResponseEnvelope(_ frame: ServiceFrame) throws -> Data {
    let response = ServiceResponse(payload: try frame.encode())
    return try response.encode()
}
