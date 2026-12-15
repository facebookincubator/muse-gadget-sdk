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

/// Handshake and record-layer error carrying the exact wire status string.
public struct PairingError: Error, Equatable, Sendable {
    public let status: String

    public init(_ status: String) {
        self.status = status
    }

    public static let invalidHello = PairingError(PairingV5.errorInvalidHello)
    public static let decryptFailed = PairingError(PairingV5.errorDecrypt)
}

/// States of a BLE pairing v5 session.
public enum PairingState: String, Equatable, Sendable {
    case idle = "idle"
    case waitClientFinished = "wait_client_finished"
    case ready = "ready"
    case provisioning = "provisioning"
}

/// Unpadded URL-safe Base64 encoding and strict decoding matching the firmware rules.
public enum Base64URL {
    public static func encode(_ data: Data) -> String {
        data.base64EncodedString()
            .replacingOccurrences(of: "+", with: "-")
            .replacingOccurrences(of: "/", with: "_")
            .replacingOccurrences(of: "=", with: "")
    }

    public static func decode(_ text: String, maxChars: Int = PairingV5.maxBase64Chars) throws -> Data {
        let bytes = Array(text.utf8)
        guard !bytes.isEmpty && bytes.count <= maxChars else {
            throw PairingError.decryptFailed
        }
        guard bytes.count % 4 != 1 else {
            throw PairingError.decryptFailed
        }
        for b in bytes {
            let isUpper = b >= 0x41 && b <= 0x5A
            let isLower = b >= 0x61 && b <= 0x7A
            let isDigit = b >= 0x30 && b <= 0x39
            let isUrlChar = b == 0x2D || b == 0x5F
            if !(isUpper || isLower || isDigit || isUrlChar) {
                throw PairingError.decryptFailed
            }
        }
        var standard = text
            .replacingOccurrences(of: "-", with: "+")
            .replacingOccurrences(of: "_", with: "/")
        let remainder = standard.count % 4
        if remainder != 0 {
            standard.append(String(repeating: "=", count: 4 - remainder))
        }
        guard let decoded = Data(base64Encoded: standard) else {
            throw PairingError.decryptFailed
        }
        return decoded
    }
}

/// Derived key material for a pairing v5 session.
public struct PairingDerivedKeys: Equatable, Sendable {
    public let sessionSecret: Data
    public let mobileToDeviceKey: Data
    public let deviceToMobileKey: Data
    public let sessionID: Data

    public init(
        sessionSecret: Data,
        mobileToDeviceKey: Data,
        deviceToMobileKey: Data,
        sessionID: Data
    ) {
        self.sessionSecret = sessionSecret
        self.mobileToDeviceKey = mobileToDeviceKey
        self.deviceToMobileKey = deviceToMobileKey
        self.sessionID = sessionID
    }
}

/// Protocol v5 constants, canonical transcript builder, and HKDF/AES-GCM primitives.
public enum PairingV5 {
    public static let version = 5
    public static let model = "hatch_link"
    public static let suite = "p256-hkdf-sha256-aes-gcm-v1"
    public static let policyButton = "confirm_press"
    public static let policyApp = "confirm_app"
    public static let authOfficial = "fleet_ecdsa_p256_v1"
    public static let authCommunity = "none"
    public static let buttonConfirmTimeoutSeconds = 60

    public static let recordLabel = "hatch-link ble setup v1"
    public static let sessionIDLabel = Data("hatch-link session id v1".utf8)

    public static let clientFinishedTimeoutSeconds: TimeInterval = 60
    public static let confirmedTimeoutSeconds: TimeInterval = 120
    public static let provisioningTimeoutSeconds: TimeInterval = 120

    public static let errorInvalidHello = "error_pairing_invalid_hello"
    public static let errorDecrypt = "error_pairing_decrypt"

    public static let p256UncompressedPointBytes = 65
    public static let nonceBytes = 16
    public static let sessionIDBytes = 16
    public static let tagBytes = 16
    public static let maxBase64Chars = 4096
    public static let maxCiphertextBase64Chars = 16384

    public static let directionMobileToDevice: UInt8 = 0
    public static let directionDeviceToMobile: UInt8 = 1

    /// Parses a decimal ASCII counter in `0..<2^64`.
    public static func parseCounter(_ value: JSONValue?) throws -> UInt64 {
        guard case .string(let text) = value else {
            throw PairingError.decryptFailed
        }
        return try parseCounter(text)
    }

    /// Parses a decimal ASCII counter string in `0..<2^64`.
    public static func parseCounter(_ text: String) throws -> UInt64 {
        let bytes = Array(text.utf8)
        guard !bytes.isEmpty else {
            throw PairingError.decryptFailed
        }
        for b in bytes {
            if b < 0x30 || b > 0x39 {
                throw PairingError.decryptFailed
            }
        }
        guard let counter = UInt64(text) else {
            throw PairingError.decryptFailed
        }
        return counter
    }

    /// Builds the canonical 18-line `\n`-joined pairing v5 transcript.
    public static func buildTranscript(
        community: Bool,
        authEpoch: Int,
        policy: String,
        deviceID: String,
        nodeID: String,
        mac: String,
        firmwareVersion: String,
        mobilePub: String,
        devicePub: String,
        mobileNonce: String,
        deviceNonce: String
    ) throws -> String {
        let isButton = policy == policyButton
        guard isButton || (community && policy == policyApp) else {
            throw PairingError.invalidHello
        }
        if community {
            guard authEpoch == 0 else { throw PairingError.invalidHello }
        } else {
            guard authEpoch > 0 else { throw PairingError.invalidHello }
        }
        let requiredFields = [
            deviceID, nodeID, mac, firmwareVersion,
            mobilePub, devicePub, mobileNonce, deviceNonce,
        ]
        guard requiredFields.allSatisfy({ !$0.isEmpty }) else {
            throw PairingError.invalidHello
        }

        let lines = [
            "hatch-link-pairing-v\(version)",
            "version=\(version)",
            "initiator_role=mobile",
            "responder_role=link",
            "device_id=\(deviceID)",
            "node_id=\(nodeID)",
            "mac=\(mac)",
            "model=\(model)",
            "firmware_version=\(firmwareVersion)",
            "selected_cipher_suite=\(suite)",
            "pairing_auth=\(community ? authCommunity : authOfficial)",
            "pairing_auth_epoch=\(authEpoch)",
            "pairing_policy=\(policy)",
            "confirm_timeout_seconds=\(isButton ? buttonConfirmTimeoutSeconds : 0)",
            "mobile_pub=\(mobilePub)",
            "device_pub=\(devicePub)",
            "mobile_nonce=\(mobileNonce)",
            "device_nonce=\(deviceNonce)",
        ]
        return lines.joined(separator: "\n")
    }

    /// Derives `session_secret`, `mobile->device` RX key, `device->mobile` TX key, and 16-byte `session_id`.
    public static func deriveSessionKeys(
        ecdhSecret: Data,
        mobileNonce: Data,
        deviceNonce: Data,
        transcriptHash: Data
    ) -> PairingDerivedKeys {
        var saltInput = Data(capacity: mobileNonce.count + deviceNonce.count + transcriptHash.count)
        saltInput.append(mobileNonce)
        saltInput.append(deviceNonce)
        saltInput.append(transcriptHash)
        let salt = Data(SHA256.hash(data: saltInput))

        let sessionSecretKey = HKDF<SHA256>.deriveKey(
            inputKeyMaterial: SymmetricKey(data: ecdhSecret),
            salt: salt,
            info: Data(recordLabel.utf8),
            outputByteCount: 32
        )
        let sessionSecretData = sessionSecretKey.withUnsafeBytes { Data($0) }

        let mobileToDeviceSymKey = HKDF<SHA256>.expand(
            pseudoRandomKey: sessionSecretData,
            info: Data("mobile->device".utf8),
            outputByteCount: 32
        )
        let deviceToMobileSymKey = HKDF<SHA256>.expand(
            pseudoRandomKey: sessionSecretData,
            info: Data("device->mobile".utf8),
            outputByteCount: 32
        )

        var sessionIDInput = Data(capacity: sessionIDLabel.count + transcriptHash.count + ecdhSecret.count)
        sessionIDInput.append(sessionIDLabel)
        sessionIDInput.append(transcriptHash)
        sessionIDInput.append(ecdhSecret)
        let sessionID = Data(SHA256.hash(data: sessionIDInput).prefix(sessionIDBytes))

        return PairingDerivedKeys(
            sessionSecret: sessionSecretData,
            mobileToDeviceKey: mobileToDeviceSymKey.withUnsafeBytes { Data($0) },
            deviceToMobileKey: deviceToMobileSymKey.withUnsafeBytes { Data($0) },
            sessionID: sessionID
        )
    }

    /// Builds the 12-byte AES-GCM record nonce (`[direction, 0, 0, 0] || bigEndian(counter)`).
    public static func recordNonce(direction: UInt8, counter: UInt64) -> Data {
        var nonce = Data(capacity: 12)
        nonce.append(direction)
        nonce.append(0)
        nonce.append(0)
        nonce.append(0)
        var bigEndian = counter.bigEndian
        withUnsafeBytes(of: &bigEndian) { nonce.append(contentsOf: $0) }
        return nonce
    }

    /// Builds the record AAD bytes (`"<label>|<session_id>|<m2d|d2m>|<counter>"`).
    public static func recordAAD(sessionIDB64: String, direction: UInt8, counter: UInt64) -> Data {
        let arrow = direction == directionMobileToDevice ? "m2d" : "d2m"
        return Data("\(recordLabel)|\(sessionIDB64)|\(arrow)|\(counter)".utf8)
    }
}

/// Thread-safe device-side state machine for BLE community pairing v5.
public final class PairingSession: @unchecked Sendable {
    public typealias Clock = @Sendable () -> TimeInterval
    public typealias KeyGenerator = @Sendable () -> P256.KeyAgreement.PrivateKey
    public typealias RandomBytesGenerator = @Sendable (Int) throws -> Data

    private let nodeID: String
    private let deviceID: String
    private let mac: String
    private let firmwareVersion: String
    private let sdkToken: String?
    private let clock: Clock
    private let generateKey: KeyGenerator
    private let randomBytes: RandomBytesGenerator

    private let lock = NSLock()
    private var generation: UInt64 = 0
    private var currentState: PairingState = .idle
    private var deadline: TimeInterval = 0
    private var rxKey: SymmetricKey?
    private var txKey: SymmetricKey?
    private var sessionIDB64 = ""
    private var rxCounter: UInt64 = 0
    private var txCounter: UInt64 = 0

    public init(
        nodeID: String,
        deviceID: String,
        mac: String,
        firmwareVersion: String,
        sdkToken: String? = nil,
        clock: @escaping Clock = { ProcessInfo.processInfo.systemUptime },
        generateKey: @escaping KeyGenerator = { P256.KeyAgreement.PrivateKey() },
        randomBytes: @escaping RandomBytesGenerator = { try GadgetIdentity.secureRandomBytes($0) }
    ) {
        self.nodeID = nodeID
        self.deviceID = deviceID
        self.mac = mac
        self.firmwareVersion = firmwareVersion.isEmpty ? "unknown" : firmwareVersion
        self.sdkToken = sdkToken
        self.clock = clock
        self.generateKey = generateKey
        self.randomBytes = randomBytes
        lock.lock()
        resetLocked()
        lock.unlock()
    }

    /// Pairing capability fields included in `get_device_info` responses.
    public func deviceInfo() -> [String: JSONValue] {
        [
            "device_id": .string(deviceID),
            "mac": .string(mac),
            "model": .string(PairingV5.model),
            "pairing_protocol": .int(Int64(PairingV5.version)),
            "pairing_auth": .string(PairingV5.authCommunity),
            "pairing_auth_epoch": .int(0),
            "pairing_policy": .string(PairingV5.policyApp),
        ]
    }

    /// Current pairing state after applying timeout expiration.
    public var state: PairingState {
        lock.lock()
        defer { lock.unlock() }
        _ = expireLocked()
        return currentState
    }

    /// True when the session is confirmed (`ready` or `provisioning`).
    public var confirmed: Bool {
        let s = state
        return s == .ready || s == .provisioning
    }

    /// Returns true if `generation` matches the current non-zero session generation.
    public func isCurrent(generation candidate: UInt64) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return candidate != 0 && candidate == generation
    }

    /// Resets session keys and advances the generation.
    public func reset() {
        lock.lock()
        defer { lock.unlock() }
        resetLocked()
    }

    /// Processes `pairing_client_hello` and returns the `pairing_ready` response dictionary.
    public func handleHello(_ message: [String: JSONValue]) throws -> [String: JSONValue] {
        guard isValidVersion(message["version"]),
              case .string(let auth) = message["pairing_auth"], auth == PairingV5.authCommunity,
              case .string(let policy) = message["pairing_policy"], policy == PairingV5.policyApp
        else {
            throw PairingError.invalidHello
        }

        lock.lock()
        defer { lock.unlock() }
        resetLocked()

        let mobilePub: Data
        let mobileNonce: Data
        let peerPublicKey: P256.KeyAgreement.PublicKey
        do {
            guard case .string(let mobilePubB64) = message["mobile_pub"],
                  case .string(let mobileNonceB64) = message["mobile_nonce"]
            else {
                throw PairingError.invalidHello
            }
            mobilePub = try Base64URL.decode(mobilePubB64, maxChars: PairingV5.maxBase64Chars)
            mobileNonce = try Base64URL.decode(mobileNonceB64, maxChars: PairingV5.maxBase64Chars)
            guard mobilePub.count == PairingV5.p256UncompressedPointBytes,
                  mobilePub[mobilePub.startIndex] == 0x04,
                  mobileNonce.count == PairingV5.nonceBytes
            else {
                throw PairingError.invalidHello
            }
            peerPublicKey = try P256.KeyAgreement.PublicKey(x963Representation: mobilePub)
        } catch {
            resetLocked()
            throw PairingError.invalidHello
        }

        let deviceKey = generateKey()
        let devicePub = deviceKey.publicKey.x963Representation
        let deviceNonce: Data
        do {
            deviceNonce = try randomBytes(PairingV5.nonceBytes)
            guard deviceNonce.count == PairingV5.nonceBytes else {
                resetLocked()
                throw PairingError.invalidHello
            }
        } catch {
            resetLocked()
            throw PairingError.invalidHello
        }

        let mobilePubEncoded = Base64URL.encode(mobilePub)
        let devicePubEncoded = Base64URL.encode(devicePub)
        let mobileNonceEncoded = Base64URL.encode(mobileNonce)
        let deviceNonceEncoded = Base64URL.encode(deviceNonce)

        let transcript: String
        let ecdhSecret: Data
        do {
            transcript = try PairingV5.buildTranscript(
                community: true,
                authEpoch: 0,
                policy: PairingV5.policyApp,
                deviceID: deviceID,
                nodeID: nodeID,
                mac: mac,
                firmwareVersion: firmwareVersion,
                mobilePub: mobilePubEncoded,
                devicePub: devicePubEncoded,
                mobileNonce: mobileNonceEncoded,
                deviceNonce: deviceNonceEncoded
            )
            let shared = try deviceKey.sharedSecretFromKeyAgreement(with: peerPublicKey)
            ecdhSecret = shared.withUnsafeBytes { Data($0) }
        } catch {
            resetLocked()
            throw PairingError.invalidHello
        }

        let transcriptHash = Data(SHA256.hash(data: Data(transcript.utf8)))
        let derived = PairingV5.deriveSessionKeys(
            ecdhSecret: ecdhSecret,
            mobileNonce: mobileNonce,
            deviceNonce: deviceNonce,
            transcriptHash: transcriptHash
        )

        rxKey = SymmetricKey(data: derived.mobileToDeviceKey)
        txKey = SymmetricKey(data: derived.deviceToMobileKey)
        sessionIDB64 = Base64URL.encode(derived.sessionID)
        rxCounter = 0
        txCounter = 0
        currentState = .waitClientFinished
        deadline = clock() + PairingV5.clientFinishedTimeoutSeconds

        return [
            "type": .string("pairing_ready"),
            "version": .int(Int64(PairingV5.version)),
            "device_id": .string(deviceID),
            "node_id": .string(nodeID),
            "mac": .string(mac),
            "model": .string(PairingV5.model),
            "firmware_version": .string(firmwareVersion),
            "pairing_auth": .string(PairingV5.authCommunity),
            "pairing_auth_epoch": .int(0),
            "pairing_policy": .string(PairingV5.policyApp),
            "device_pub": .string(devicePubEncoded),
            "device_nonce": .string(deviceNonceEncoded),
            "transcript_hash": .string(Base64URL.encode(transcriptHash)),
            "session_id": .string(sessionIDB64),
        ]
    }

    /// Decrypts one mobile-to-device `pairing_encrypted` record; any error resets the session.
    public func decrypt(_ envelope: [String: JSONValue]) throws -> String {
        lock.lock()
        defer { lock.unlock() }

        if expireLocked() || currentState == .idle {
            resetLocked()
            throw PairingError.decryptFailed
        }

        guard let rxKey else {
            resetLocked()
            throw PairingError.decryptFailed
        }

        do {
            guard case .string(let sid) = envelope["session_id"], sid == sessionIDB64 else {
                throw PairingError.decryptFailed
            }
            let counter = try PairingV5.parseCounter(envelope["counter"])
            guard counter == rxCounter else {
                throw PairingError.decryptFailed
            }
            guard case .string(let ciphertextB64) = envelope["ciphertext"],
                  case .string(let tagB64) = envelope["tag"]
            else {
                throw PairingError.decryptFailed
            }
            let ciphertext = try Base64URL.decode(ciphertextB64, maxChars: PairingV5.maxCiphertextBase64Chars)
            let tag = try Base64URL.decode(tagB64, maxChars: PairingV5.maxBase64Chars)
            guard tag.count == PairingV5.tagBytes else {
                throw PairingError.decryptFailed
            }

            let nonceData = PairingV5.recordNonce(direction: PairingV5.directionMobileToDevice, counter: counter)
            let nonce = try AES.GCM.Nonce(data: nonceData)
            let aad = PairingV5.recordAAD(
                sessionIDB64: sessionIDB64,
                direction: PairingV5.directionMobileToDevice,
                counter: counter
            )
            let sealedBox = try AES.GCM.SealedBox(nonce: nonce, ciphertext: ciphertext, tag: tag)
            let plainData = try AES.GCM.open(sealedBox, using: rxKey, authenticating: aad)
            guard let plaintext = String(bytes: plainData, encoding: .utf8) else {
                throw PairingError.decryptFailed
            }
            rxCounter &+= 1
            return plaintext
        } catch {
            resetLocked()
            throw PairingError.decryptFailed
        }
    }

    /// Confirms the session when the first decrypted record is exactly `{"action":"pairing_client_finished"}`.
    public func handleClientFinished(_ command: [String: JSONValue]) -> UInt64 {
        lock.lock()
        defer { lock.unlock() }

        let exactMatch = (command == ["action": .string("pairing_client_finished")])
        let ok = exactMatch
            && !expireLocked()
            && currentState == .waitClientFinished
            && rxCounter == 1

        guard ok else {
            resetLocked()
            return 0
        }

        advanceGenerationLocked()
        currentState = .ready
        deadline = clock() + PairingV5.confirmedTimeoutSeconds
        return generation
    }

    /// Transitions a confirmed session into provisioning and returns its generation token.
    public func markProvisioning() -> UInt64 {
        lock.lock()
        defer { lock.unlock() }

        if !expireLocked() && currentState == .ready {
            advanceGenerationLocked()
            currentState = .provisioning
            deadline = clock() + PairingV5.provisioningTimeoutSeconds
        }
        if currentState == .provisioning {
            return generation
        }
        return 0
    }

    /// Extends the provisioning deadline if the given generation is still active.
    @discardableResult
    public func extendProvisioning(generation expected: UInt64) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        let valid = isProvisioningLocked(expected)
        if valid {
            deadline = clock() + PairingV5.provisioningTimeoutSeconds
        }
        return valid
    }

    /// Runs `commit` under the pairing lock only if the session is still in provisioning for `generation`.
    public func commitProvisioning(generation expected: UInt64, commit: () -> Bool) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return isProvisioningLocked(expected) && commit()
    }

    /// Seals one device-to-mobile JSON string into a `pairing_encrypted` envelope.
    public func encryptJSON(_ plaintext: String, generation expected: UInt64 = 0) -> [String: JSONValue]? {
        lock.lock()
        defer { lock.unlock() }

        if (expected != 0 && expected != generation) || expireLocked() || currentState == .idle {
            return nil
        }
        guard let txKey else {
            return nil
        }

        let counter = txCounter
        let nonceData = PairingV5.recordNonce(direction: PairingV5.directionDeviceToMobile, counter: counter)
        let aad = PairingV5.recordAAD(
            sessionIDB64: sessionIDB64,
            direction: PairingV5.directionDeviceToMobile,
            counter: counter
        )
        guard let nonce = try? AES.GCM.Nonce(data: nonceData),
              let sealed = try? AES.GCM.seal(
                Data(plaintext.utf8),
                using: txKey,
                nonce: nonce,
                authenticating: aad
              )
        else {
            return nil
        }

        txCounter &+= 1
        return [
            "type": .string("pairing_encrypted"),
            "session_id": .string(sessionIDB64),
            "counter": .string(String(counter)),
            "ciphertext": .string(Base64URL.encode(sealed.ciphertext)),
            "tag": .string(Base64URL.encode(sealed.tag)),
        ]
    }

    /// Seals a status message, attaching `sdk_token` only for `pairing_confirmed`.
    public func encryptStatus(_ status: String, generation expected: UInt64 = 0) -> [String: JSONValue]? {
        var message: [String: JSONValue] = [
            "type": .string("status"),
            "status": .string(status),
        ]
        if let sdkToken, !sdkToken.isEmpty, status == "pairing_confirmed" {
            message["sdk_token"] = .string(sdkToken)
        }
        guard let compact = CompactJSON.encodeObject(message) else {
            return nil
        }
        return encryptJSON(compact, generation: expected)
    }

    // MARK: - Private Helpers

    private func isValidVersion(_ value: JSONValue?) -> Bool {
        switch value {
        case .int(let n):
            return n == Int64(PairingV5.version)
        case .double(let d):
            return d == Double(PairingV5.version)
        default:
            return false
        }
    }

    private func isProvisioningLocked(_ expected: UInt64) -> Bool {
        expected != 0
            && expected == generation
            && !expireLocked()
            && currentState == .provisioning
    }

    private func advanceGenerationLocked() {
        generation &+= 1
        if generation == 0 {
            generation = 1
        }
    }

    private func resetLocked() {
        advanceGenerationLocked()
        clearLocked()
    }

    private func clearLocked() {
        currentState = .idle
        deadline = 0
        rxKey = nil
        txKey = nil
        sessionIDB64 = ""
        rxCounter = 0
        txCounter = 0
    }

    private func expireLocked() -> Bool {
        if currentState == .idle || clock() <= deadline {
            return false
        }
        // Drop keys while keeping generation so stale work can recognize expiration.
        clearLocked()
        return true
    }
}

/// Deterministic compact JSON serializer for wire messages.
enum CompactJSON {
    static func encodeObject(_ object: [String: JSONValue]) -> String? {
        let foundation = JSONValue.object(object).toFoundationObject()
        guard let data = try? JSONSerialization.data(
            withJSONObject: foundation,
            options: [.sortedKeys, .withoutEscapingSlashes]
        ) else {
            return nil
        }
        return String(data: data, encoding: .utf8)
    }

    static func decodeObject(_ data: Data) -> [String: JSONValue]? {
        guard let raw = try? JSONSerialization.jsonObject(with: data, options: []),
              let dict = raw as? [String: Any],
              let value = JSONValue(foundationObject: dict),
              case .object(let object) = value
        else {
            return nil
        }
        return object
    }
}
