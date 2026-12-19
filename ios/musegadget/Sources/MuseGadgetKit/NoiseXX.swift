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

import CryptoKit
import Foundation

// MARK: - Protocol Constants

/// Constants for the Noise_XX_25519_AESGCM_SHA256 handshake and transport cipher.
public enum NoiseXXConstants {
    public static let protocolName = Data("Noise_XX_25519_AESGCM_SHA256".utf8)
    public static let dhKeyLength = 32
    public static let aeadTagLength = 16
    public static let minimumMessage2Length = dhKeyLength + (dhKeyLength + aeadTagLength) + aeadTagLength
    public static let minimumMessage3Length = dhKeyLength + aeadTagLength + aeadTagLength
    public static let maxSafeNonce: UInt64 = (1 << 53) - 1
}

// MARK: - Errors

/// Errors raised by the Noise XX handshake or AEAD transport state machine.
public enum NoiseProtocolError: Error, Equatable, Sendable {
    case poisoned
    case deadHandshake
    case wrongPhase(expected: String, actual: String)
    case invalidKeyLength(Int)
    case nonceExhausted
    case encryptionFailed
    case decryptionFailed
    case lowOrderPublicKey
    case zeroSharedSecret
    case dhFailed
    case messageTooShort(expected: Int, actual: Int)
    case missingKey(String)
    case emptyServiceResponse
    case unexpectedFrame(String)
    case unknownService(String)
}

// MARK: - X25519 Low-Order Point Rejection

private enum NoiseCryptoPrimitives {
    static let allZeros32 = [UInt8](repeating: 0, count: 32)

    /// The seven canonical X25519 low-order points (with bit 255 cleared).
    static let lowOrderPoints: [[UInt8]] = [
        [UInt8](repeating: 0x00, count: 32),
        [0x01] + [UInt8](repeating: 0x00, count: 31),
        [
            0xE0, 0xEB, 0x7A, 0x7C, 0x3B, 0x41, 0xB8, 0xAE,
            0x16, 0x56, 0xE3, 0xFA, 0xF1, 0x9F, 0xC4, 0x6A,
            0xDA, 0x09, 0x8D, 0xEB, 0x9C, 0x32, 0xB1, 0xFD,
            0x86, 0x62, 0x05, 0x16, 0x5F, 0x49, 0xB8, 0x00,
        ],
        [
            0x5F, 0x9C, 0x95, 0xBC, 0xA3, 0x50, 0x8C, 0x24,
            0xB1, 0xD0, 0xB1, 0x55, 0x9C, 0x83, 0xEF, 0x5B,
            0x04, 0x44, 0x5C, 0xC4, 0x58, 0x1C, 0x8E, 0x86,
            0xD8, 0x22, 0x4E, 0xDD, 0xD0, 0x9F, 0x11, 0x57,
        ],
        [0xEC] + [UInt8](repeating: 0xFF, count: 30) + [0x7F],
        [0xED] + [UInt8](repeating: 0xFF, count: 30) + [0x7F],
        [0xEE] + [UInt8](repeating: 0xFF, count: 30) + [0x7F],
    ]

    /// Compares two 32-byte arrays in constant time.
    static func constantTimeEqual(_ lhs: [UInt8], _ rhs: [UInt8]) -> Bool {
        guard lhs.count == rhs.count else { return false }
        var diff: UInt8 = 0
        for i in 0..<lhs.count {
            diff |= lhs[i] ^ rhs[i]
        }
        return diff == 0
    }

    /// Computes HMAC-SHA256 over data using the given key bytes.
    static func hmacSHA256(key: Data, data: Data) -> Data {
        let code = HMAC<SHA256>.authenticationCode(for: data, using: SymmetricKey(data: key))
        return Data(code)
    }

    /// Derives two 32-byte keys with Noise HKDF-SHA256.
    static func hkdf2(chainingKey: Data, inputKeyMaterial: Data) -> (Data, Data) {
        let tempKey = hmacSHA256(key: chainingKey, data: inputKeyMaterial)
        let output1 = hmacSHA256(key: tempKey, data: Data([0x01]))
        var input2 = output1
        input2.append(0x02)
        let output2 = hmacSHA256(key: tempKey, data: input2)
        return (output1, output2)
    }

    /// Builds the 12-byte AES-GCM IV as `0x00000000 || uint64_be(nonce)`.
    static func buildNonceIV(_ nonce: UInt64) -> Data {
        var iv = Data(count: 12)
        var bigEndian = nonce.bigEndian
        withUnsafeBytes(of: &bigEndian) { src in
            iv.replaceSubrange(4..<12, with: src)
        }
        return iv
    }

    /// Performs X25519 Diffie-Hellman and rejects all low-order points and all-zeros outputs.
    static func x25519DH(
        privateKey: Curve25519.KeyAgreement.PrivateKey,
        publicKeyBytes: Data
    ) throws -> Data {
        guard publicKeyBytes.count == NoiseXXConstants.dhKeyLength else {
            throw NoiseProtocolError.invalidKeyLength(publicKeyBytes.count)
        }

        // Mask the unused top bit (RFC 7748) so canonical and aliased low-order encodings both fail.
        var normalized = Array(publicKeyBytes)
        normalized[31] &= 0x7F
        for lowOrder in lowOrderPoints {
            if constantTimeEqual(normalized, lowOrder) {
                throw NoiseProtocolError.lowOrderPublicKey
            }
        }

        let peerPublicKey: Curve25519.KeyAgreement.PublicKey
        do {
            peerPublicKey = try Curve25519.KeyAgreement.PublicKey(rawRepresentation: publicKeyBytes)
        } catch {
            throw NoiseProtocolError.dhFailed
        }

        let shared: SharedSecret
        do {
            shared = try privateKey.sharedSecretFromKeyAgreement(with: peerPublicKey)
        } catch {
            throw NoiseProtocolError.dhFailed
        }

        let sharedBytes = shared.withUnsafeBytes { Array($0) }
        guard sharedBytes.count == NoiseXXConstants.dhKeyLength else {
            throw NoiseProtocolError.dhFailed
        }
        if constantTimeEqual(sharedBytes, allZeros32) {
            throw NoiseProtocolError.zeroSharedSecret
        }
        return Data(sharedBytes)
    }

    /// Creates a Curve25519 private key from optional raw bytes, or generates a fresh random key.
    static func makePrivateKey(rawBytes: Data?) throws -> Curve25519.KeyAgreement.PrivateKey {
        guard let rawBytes else {
            return Curve25519.KeyAgreement.PrivateKey()
        }
        guard rawBytes.count == NoiseXXConstants.dhKeyLength else {
            throw NoiseProtocolError.invalidKeyLength(rawBytes.count)
        }
        do {
            return try Curve25519.KeyAgreement.PrivateKey(rawRepresentation: rawBytes)
        } catch {
            throw NoiseProtocolError.dhFailed
        }
    }
}

// MARK: - CipherState

/// Thread-safe AES-256-GCM cipher state for Noise XX handshakes and transport frames.
///
/// The state becomes permanently poisoned after any error or nonce exhaustion.
public final class CipherState: @unchecked Sendable {
    private let lock = NSLock()
    private var key: SymmetricKey?
    private var nonce: UInt64 = 0
    private var poisoned = false

    public init() {}

    /// Builds the 12-byte Noise AES-GCM IV (`0x00000000 || uint64_be(nonce)`).
    public static func buildNonceIV(_ nonce: UInt64) -> Data {
        NoiseCryptoPrimitives.buildNonceIV(nonce)
    }

    /// Returns whether a 32-byte key is currently loaded.
    public var hasKey: Bool {
        lock.lock()
        defer { lock.unlock() }
        return key != nil
    }

    /// Returns whether this cipher state is permanently poisoned.
    public var isPoisoned: Bool {
        lock.lock()
        defer { lock.unlock() }
        return poisoned
    }

    /// Returns the next nonce value that this cipher state will consume.
    public var currentNonce: UInt64 {
        lock.lock()
        defer { lock.unlock() }
        return nonce
    }

    /// Permanently poisons the cipher state so no further operations can succeed.
    public func poison() {
        lock.lock()
        defer { lock.unlock() }
        poisoned = true
        key = nil
    }

    /// Loads a 32-byte AES-256-GCM key and resets the nonce to zero.
    public func initializeKey(_ keyBytes: Data) throws {
        lock.lock()
        defer { lock.unlock() }
        guard !poisoned else {
            throw NoiseProtocolError.poisoned
        }
        guard keyBytes.count == NoiseXXConstants.dhKeyLength else {
            poisoned = true
            key = nil
            throw NoiseProtocolError.invalidKeyLength(keyBytes.count)
        }
        key = SymmetricKey(data: keyBytes)
        nonce = 0
    }

    /// Encrypts plaintext with associated data and increments the nonce.
    public func encryptWithAD(_ ad: Data, plaintext: Data) throws -> Data {
        lock.lock()
        defer { lock.unlock() }
        return try encryptLocked(ad: ad, plaintext: plaintext)
    }

    /// Decrypts ciphertext with associated data and increments the nonce.
    public func decryptWithAD(_ ad: Data, ciphertext: Data) throws -> Data {
        lock.lock()
        defer { lock.unlock() }
        return try decryptLocked(ad: ad, ciphertext: ciphertext)
    }

    /// Sets the internal nonce value for deterministic limit testing.
    internal func setNonceForTesting(_ value: UInt64) {
        lock.lock()
        defer { lock.unlock() }
        nonce = value
    }

    private func nextNonceLocked() throws -> UInt64 {
        if nonce >= NoiseXXConstants.maxSafeNonce {
            poisoned = true
            key = nil
            throw NoiseProtocolError.nonceExhausted
        }
        let current = nonce
        nonce += 1
        return current
    }

    private func encryptLocked(ad: Data, plaintext: Data) throws -> Data {
        guard !poisoned else {
            throw NoiseProtocolError.poisoned
        }
        guard let activeKey = key else {
            return plaintext
        }
        let currentNonce = try nextNonceLocked()
        do {
            let iv = NoiseCryptoPrimitives.buildNonceIV(currentNonce)
            let aesNonce = try AES.GCM.Nonce(data: iv)
            let sealed = try AES.GCM.seal(
                plaintext,
                using: activeKey,
                nonce: aesNonce,
                authenticating: ad
            )
            var out = Data()
            out.reserveCapacity(sealed.ciphertext.count + sealed.tag.count)
            out.append(sealed.ciphertext)
            out.append(sealed.tag)
            return out
        } catch {
            poisoned = true
            key = nil
            throw NoiseProtocolError.encryptionFailed
        }
    }

    private func decryptLocked(ad: Data, ciphertext: Data) throws -> Data {
        guard !poisoned else {
            throw NoiseProtocolError.poisoned
        }
        guard let activeKey = key else {
            return ciphertext
        }
        let currentNonce = try nextNonceLocked()
        guard ciphertext.count >= NoiseXXConstants.aeadTagLength else {
            poisoned = true
            key = nil
            throw NoiseProtocolError.decryptionFailed
        }
        do {
            let iv = NoiseCryptoPrimitives.buildNonceIV(currentNonce)
            let aesNonce = try AES.GCM.Nonce(data: iv)
            let splitIndex = ciphertext.index(ciphertext.endIndex, offsetBy: -NoiseXXConstants.aeadTagLength)
            let body = ciphertext[ciphertext.startIndex..<splitIndex]
            let tag = ciphertext[splitIndex..<ciphertext.endIndex]
            let box = try AES.GCM.SealedBox(nonce: aesNonce, ciphertext: body, tag: tag)
            return try AES.GCM.open(box, using: activeKey, authenticating: ad)
        } catch {
            poisoned = true
            key = nil
            throw NoiseProtocolError.decryptionFailed
        }
    }
}

// MARK: - SymmetricState

private final class SymmetricState {
    private var ck = Data(count: 32)
    private var h = Data(count: 32)
    private var cipher = CipherState()

    func initialize(prologue: Data = Data()) {
        var padded = Data(count: 32)
        padded.replaceSubrange(0..<NoiseXXConstants.protocolName.count, with: NoiseXXConstants.protocolName)
        h = padded
        ck = padded
        mixHash(prologue)
    }

    func mixHash(_ data: Data) {
        var hasher = SHA256()
        hasher.update(data: h)
        hasher.update(data: data)
        h = Data(hasher.finalize())
    }

    func mixKey(_ inputKeyMaterial: Data) throws {
        let (nextCK, tempK) = NoiseCryptoPrimitives.hkdf2(
            chainingKey: ck,
            inputKeyMaterial: inputKeyMaterial
        )
        ck = nextCK
        let nextCipher = CipherState()
        try nextCipher.initializeKey(tempK)
        cipher = nextCipher
    }

    func encryptAndHash(_ plaintext: Data) throws -> Data {
        let ciphertext = try cipher.encryptWithAD(h, plaintext: plaintext)
        mixHash(ciphertext)
        return ciphertext
    }

    func decryptAndHash(_ ciphertext: Data) throws -> Data {
        let plaintext = try cipher.decryptWithAD(h, ciphertext: ciphertext)
        mixHash(ciphertext)
        return plaintext
    }

    func split() throws -> (CipherState, CipherState) {
        let (tempK1, tempK2) = NoiseCryptoPrimitives.hkdf2(
            chainingKey: ck,
            inputKeyMaterial: Data()
        )
        ck = Data(count: 32)
        h = Data(count: 32)
        cipher.poison()

        let c1 = CipherState()
        try c1.initializeKey(tempK1)
        let c2 = CipherState()
        try c2.initializeKey(tempK2)
        return (c1, c2)
    }

    var handshakeHash: Data {
        h
    }

    func clear() {
        ck = Data(count: 32)
        h = Data(count: 32)
        cipher.poison()
    }
}

// MARK: - Handshake Phase

private enum HandshakePhase: String {
    case created
    case initialized
    case message1Done
    case message2Done
    case message3Done
    case split
    case dead
}

private func requirePhase(_ actual: HandshakePhase, expected: HandshakePhase) throws {
    if actual == .dead {
        throw NoiseProtocolError.deadHandshake
    }
    if actual != expected {
        throw NoiseProtocolError.wrongPhase(expected: expected.rawValue, actual: actual.rawValue)
    }
}

// MARK: - NoiseXXInitiator

/// Client-side Noise_XX_25519_AESGCM_SHA256 handshake state machine.
public final class NoiseXXInitiator {
    private let ss = SymmetricState()
    private let injectedEphemeralKey: Data?
    private let injectedStaticKey: Data?
    private var localEphemeral: Curve25519.KeyAgreement.PrivateKey?
    private var localStatic: Curve25519.KeyAgreement.PrivateKey?
    private var remoteEphemeral: Data?
    private var remoteStatic: Data?
    private var phase: HandshakePhase = .created

    /// Creates an initiator with optional deterministic keys for vector verification.
    public init(
        staticPrivateKey: Data? = nil,
        ephemeralPrivateKey: Data? = nil
    ) {
        self.injectedStaticKey = staticPrivateKey
        self.injectedEphemeralKey = ephemeralPrivateKey
    }

    /// Initializes the symmetric handshake state with an optional prologue.
    public func initialize(prologue: Data = Data()) throws {
        try requirePhase(phase, expected: .created)
        ss.initialize(prologue: prologue)
        phase = .initialized
    }

    /// Writes handshake message 1 (`-> e`).
    public func writeMessage1(payload: Data = Data()) throws -> Data {
        try requirePhase(phase, expected: .initialized)
        do {
            let e = try NoiseCryptoPrimitives.makePrivateKey(rawBytes: injectedEphemeralKey)
            let ePub = e.publicKey.rawRepresentation
            localEphemeral = e
            ss.mixHash(ePub)
            let encPayload = try ss.encryptAndHash(payload)
            phase = .message1Done
            var out = Data()
            out.reserveCapacity(ePub.count + encPayload.count)
            out.append(ePub)
            out.append(encPayload)
            return out
        } catch {
            phase = .dead
            ss.clear()
            throw error
        }
    }

    /// Reads handshake message 2 (`<- e, ee, s, es`) and returns its decrypted payload.
    @discardableResult
    public func readMessage2(_ message: Data) throws -> Data {
        try requirePhase(phase, expected: .message1Done)
        guard message.count >= NoiseXXConstants.minimumMessage2Length else {
            phase = .dead
            ss.clear()
            throw NoiseProtocolError.messageTooShort(
                expected: NoiseXXConstants.minimumMessage2Length,
                actual: message.count
            )
        }
        do {
            let base = message.startIndex
            let reEnd = message.index(base, offsetBy: NoiseXXConstants.dhKeyLength)
            let re = Data(message[base..<reEnd])
            remoteEphemeral = re
            ss.mixHash(re)

            guard let e = localEphemeral else {
                throw NoiseProtocolError.missingKey("initiator ephemeral")
            }
            let ee = try NoiseCryptoPrimitives.x25519DH(privateKey: e, publicKeyBytes: re)
            try ss.mixKey(ee)

            let encSEnd = message.index(
                reEnd,
                offsetBy: NoiseXXConstants.dhKeyLength + NoiseXXConstants.aeadTagLength
            )
            let rs = try ss.decryptAndHash(Data(message[reEnd..<encSEnd]))
            remoteStatic = rs

            let es = try NoiseCryptoPrimitives.x25519DH(privateKey: e, publicKeyBytes: rs)
            try ss.mixKey(es)

            let payload = try ss.decryptAndHash(Data(message[encSEnd..<message.endIndex]))
            phase = .message2Done
            return payload
        } catch {
            phase = .dead
            ss.clear()
            throw error
        }
    }

    /// Writes handshake message 3 (`-> s, se`).
    public func writeMessage3(payload: Data = Data()) throws -> Data {
        try requirePhase(phase, expected: .message2Done)
        do {
            let s = try NoiseCryptoPrimitives.makePrivateKey(rawBytes: injectedStaticKey)
            localStatic = s
            let encS = try ss.encryptAndHash(s.publicKey.rawRepresentation)

            guard let re = remoteEphemeral else {
                throw NoiseProtocolError.missingKey("responder ephemeral")
            }
            let se = try NoiseCryptoPrimitives.x25519DH(privateKey: s, publicKeyBytes: re)
            try ss.mixKey(se)

            let encPayload = try ss.encryptAndHash(payload)
            phase = .message3Done
            var out = Data()
            out.reserveCapacity(encS.count + encPayload.count)
            out.append(encS)
            out.append(encPayload)
            return out
        } catch {
            phase = .dead
            ss.clear()
            throw error
        }
    }

    /// Splits the completed handshake into directional send and receive cipher states.
    public func split() throws -> (send: CipherState, recv: CipherState) {
        try requirePhase(phase, expected: .message3Done)
        phase = .split
        let result = try ss.split()
        localEphemeral = nil
        localStatic = nil
        remoteEphemeral = nil
        remoteStatic = nil
        return (send: result.0, recv: result.1)
    }

    /// Clears all handshake secrets and marks the state machine as dead.
    public func destroy() {
        localEphemeral = nil
        localStatic = nil
        remoteEphemeral = nil
        remoteStatic = nil
        ss.clear()
        phase = .dead
    }

    /// Returns the authenticated remote static public key after message 2 is processed.
    public var remoteStaticPublicKey: Data? {
        remoteStatic
    }

    /// Returns the current Noise handshake hash.
    public var handshakeHash: Data {
        ss.handshakeHash
    }
}

// MARK: - NoiseXXResponder

/// Server-side Noise_XX_25519_AESGCM_SHA256 handshake state machine for loopback and vector tests.
public final class NoiseXXResponder {
    private let ss = SymmetricState()
    private let injectedEphemeralKey: Data?
    private let injectedStaticKey: Data?
    private let defaultPayload: Data
    private var localEphemeral: Curve25519.KeyAgreement.PrivateKey?
    private var localStatic: Curve25519.KeyAgreement.PrivateKey?
    private var remoteEphemeral: Data?
    private var remoteStatic: Data?
    private var phase: HandshakePhase = .created

    /// Creates a responder with optional payload and deterministic keys for testing.
    public init(
        payload: Data = Data(),
        staticPrivateKey: Data? = nil,
        ephemeralPrivateKey: Data? = nil
    ) {
        self.defaultPayload = payload
        self.injectedStaticKey = staticPrivateKey
        self.injectedEphemeralKey = ephemeralPrivateKey
    }

    /// Initializes the symmetric handshake state with an optional prologue.
    public func initialize(prologue: Data = Data()) throws {
        try requirePhase(phase, expected: .created)
        ss.initialize(prologue: prologue)
        phase = .initialized
    }

    /// Reads handshake message 1 (`-> e`) and returns its payload.
    @discardableResult
    public func readMessage1(_ message1: Data) throws -> Data {
        try requirePhase(phase, expected: .initialized)
        guard message1.count >= NoiseXXConstants.dhKeyLength else {
            phase = .dead
            ss.clear()
            throw NoiseProtocolError.messageTooShort(
                expected: NoiseXXConstants.dhKeyLength,
                actual: message1.count
            )
        }
        do {
            let base = message1.startIndex
            let reEnd = message1.index(base, offsetBy: NoiseXXConstants.dhKeyLength)
            let re = Data(message1[base..<reEnd])
            remoteEphemeral = re
            ss.mixHash(re)
            let peerPayload = try ss.decryptAndHash(Data(message1[reEnd..<message1.endIndex]))
            phase = .message1Done
            return peerPayload
        } catch {
            phase = .dead
            ss.clear()
            throw error
        }
    }

    /// Writes handshake message 2 (`<- e, ee, s, es`).
    public func writeMessage2(payload: Data? = nil) throws -> Data {
        try requirePhase(phase, expected: .message1Done)
        do {
            guard let re = remoteEphemeral else {
                throw NoiseProtocolError.missingKey("initiator ephemeral")
            }
            let e = try NoiseCryptoPrimitives.makePrivateKey(rawBytes: injectedEphemeralKey)
            let ePub = e.publicKey.rawRepresentation
            localEphemeral = e
            ss.mixHash(ePub)

            let ee = try NoiseCryptoPrimitives.x25519DH(privateKey: e, publicKeyBytes: re)
            try ss.mixKey(ee)

            let s = try NoiseCryptoPrimitives.makePrivateKey(rawBytes: injectedStaticKey)
            localStatic = s
            let encS = try ss.encryptAndHash(s.publicKey.rawRepresentation)

            let es = try NoiseCryptoPrimitives.x25519DH(privateKey: s, publicKeyBytes: re)
            try ss.mixKey(es)

            let encPayload = try ss.encryptAndHash(payload ?? defaultPayload)
            phase = .message2Done

            var out = Data()
            out.reserveCapacity(ePub.count + encS.count + encPayload.count)
            out.append(ePub)
            out.append(encS)
            out.append(encPayload)
            return out
        } catch {
            phase = .dead
            ss.clear()
            throw error
        }
    }

    /// Reads message 1 and writes message 2 in one step.
    public func readMessage1AndWriteMessage2(_ message1: Data, payload: Data? = nil) throws -> Data {
        _ = try readMessage1(message1)
        return try writeMessage2(payload: payload)
    }

    /// Reads handshake message 3 (`-> s, se`) and returns its decrypted payload.
    @discardableResult
    public func readMessage3(_ message3: Data) throws -> Data {
        try requirePhase(phase, expected: .message2Done)
        guard message3.count >= NoiseXXConstants.minimumMessage3Length else {
            phase = .dead
            ss.clear()
            throw NoiseProtocolError.messageTooShort(
                expected: NoiseXXConstants.minimumMessage3Length,
                actual: message3.count
            )
        }
        do {
            let base = message3.startIndex
            let encSEnd = message3.index(
                base,
                offsetBy: NoiseXXConstants.dhKeyLength + NoiseXXConstants.aeadTagLength
            )
            let rs = try ss.decryptAndHash(Data(message3[base..<encSEnd]))
            remoteStatic = rs

            guard let e = localEphemeral else {
                throw NoiseProtocolError.missingKey("responder ephemeral")
            }
            let se = try NoiseCryptoPrimitives.x25519DH(privateKey: e, publicKeyBytes: rs)
            try ss.mixKey(se)

            let payload = try ss.decryptAndHash(Data(message3[encSEnd..<message3.endIndex]))
            phase = .message3Done
            return payload
        } catch {
            phase = .dead
            ss.clear()
            throw error
        }
    }

    /// Splits the completed handshake into directional send (`c2`) and receive (`c1`) cipher states.
    public func split() throws -> (send: CipherState, recv: CipherState) {
        try requirePhase(phase, expected: .message3Done)
        phase = .split
        let (c1, c2) = try ss.split()
        localEphemeral = nil
        localStatic = nil
        remoteEphemeral = nil
        remoteStatic = nil
        return (send: c2, recv: c1)
    }

    /// Clears all handshake secrets and marks the state machine as dead.
    public func destroy() {
        localEphemeral = nil
        localStatic = nil
        remoteEphemeral = nil
        remoteStatic = nil
        ss.clear()
        phase = .dead
    }

    /// Returns the authenticated remote static public key after message 3 is processed.
    public var remoteStaticPublicKey: Data? {
        remoteStatic
    }

    /// Returns the current Noise handshake hash.
    public var handshakeHash: Data {
        ss.handshakeHash
    }
}
