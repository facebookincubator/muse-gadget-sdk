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
import XCTest
@testable import MuseGadgetKit

private struct PairingVectorFile: Decodable {
    let vectors: [PairingVector]
}

private struct PairingVector: Decodable {
    let name: String
    let community: Bool
    let version: Int
    let pairing_auth: String
    let pairing_auth_epoch: Int
    let device_id: String
    let node_id: String
    let mac: String
    let model: String
    let firmware_version: String
    let selected_cipher_suite: String
    let pairing_policy: String
    let confirm_timeout_seconds: Int
    let mobile_private_scalar_hex: String
    let device_private_scalar_hex: String
    let mobile_pub: String
    let device_pub: String
    let mobile_nonce: String
    let device_nonce: String
    let ecdh_secret_hex: String
    let transcript: String
    let transcript_hash: String
    let session_secret_hex: String
    let mobile_tx_key_hex: String
    let mobile_rx_key_hex: String
    let session_id: String
    let client_finished_plaintext: String
    let client_finished_aad: String
    let client_finished_ciphertext: String
    let client_finished_tag: String
}

private final class MutableClock: @unchecked Sendable {
    var now: TimeInterval = 1000.0
    func current() -> TimeInterval { now }
}

private final class MobileTestPeer {
    private let txKey: SymmetricKey
    private let rxKey: SymmetricKey
    let sessionID: String
    var txCounter: UInt64 = 0

    init(vector: PairingVector) throws {
        self.txKey = SymmetricKey(data: try Self.data(fromHex: vector.mobile_tx_key_hex))
        self.rxKey = SymmetricKey(data: try Self.data(fromHex: vector.mobile_rx_key_hex))
        self.sessionID = vector.session_id
    }

    func seal(_ command: [String: JSONValue], counter explicitCounter: UInt64? = nil) throws -> [String: JSONValue] {
        let counter: UInt64
        if let explicitCounter {
            counter = explicitCounter
        } else {
            counter = txCounter
            txCounter += 1
        }
        guard let json = CompactJSON.encodeObject(command) else {
            throw PairingError.decryptFailed
        }
        let nonce = try AES.GCM.Nonce(
            data: PairingV5.recordNonce(direction: PairingV5.directionMobileToDevice, counter: counter)
        )
        let aad = PairingV5.recordAAD(
            sessionIDB64: sessionID,
            direction: PairingV5.directionMobileToDevice,
            counter: counter
        )
        let sealed = try AES.GCM.seal(Data(json.utf8), using: txKey, nonce: nonce, authenticating: aad)
        return [
            "action": .string("pairing_encrypted"),
            "session_id": .string(sessionID),
            "counter": .string(String(counter)),
            "ciphertext": .string(Base64URL.encode(sealed.ciphertext)),
            "tag": .string(Base64URL.encode(sealed.tag)),
        ]
    }

    func open(_ envelope: [String: JSONValue]) throws -> [String: JSONValue] {
        XCTAssertEqual(envelope["type"]?.stringValue, "pairing_encrypted")
        XCTAssertEqual(envelope["session_id"]?.stringValue, sessionID)
        let counter = try PairingV5.parseCounter(envelope["counter"])
        let ct = try Base64URL.decode(envelope["ciphertext"]?.stringValue ?? "")
        let tag = try Base64URL.decode(envelope["tag"]?.stringValue ?? "")
        let nonce = try AES.GCM.Nonce(
            data: PairingV5.recordNonce(direction: PairingV5.directionDeviceToMobile, counter: counter)
        )
        let aad = PairingV5.recordAAD(
            sessionIDB64: sessionID,
            direction: PairingV5.directionDeviceToMobile,
            counter: counter
        )
        let box = try AES.GCM.SealedBox(nonce: nonce, ciphertext: ct, tag: tag)
        let plain = try AES.GCM.open(box, using: rxKey, authenticating: aad)
        guard let decoded = CompactJSON.decodeObject(plain) else {
            throw PairingError.decryptFailed
        }
        return decoded
    }

    static func data(fromHex hex: String) throws -> Data {
        var bytes: [UInt8] = []
        bytes.reserveCapacity(hex.count / 2)
        var index = hex.startIndex
        while index < hex.endIndex {
            let next = hex.index(index, offsetBy: 2)
            guard let byte = UInt8(hex[index..<next], radix: 16) else {
                throw PairingError.decryptFailed
            }
            bytes.append(byte)
            index = next
        }
        return Data(bytes)
    }
}

final class PairingVectorTests: XCTestCase {
    private static func repoRootURL() -> URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent() // MuseGadgetKitTests
            .deletingLastPathComponent() // Tests
            .deletingLastPathComponent() // musegadget
            .deletingLastPathComponent() // ios
            .deletingLastPathComponent() // repo root
    }

    private static func loadVectors() throws -> [PairingVector] {
        let vectorURL = repoRootURL().appendingPathComponent("linux/tests/vectors/link_pairing_v5.json")
        let data = try Data(contentsOf: vectorURL)
        return try JSONDecoder().decode(PairingVectorFile.self, from: data).vectors
    }

    private func appVector() throws -> PairingVector {
        let vectors = try Self.loadVectors()
        return try XCTUnwrap(vectors.first(where: { $0.name == "community_app_v5" }))
    }

    private func makeDevice(
        vector: PairingVector,
        clock: MutableClock = MutableClock(),
        sdkToken: String? = nil
    ) throws -> PairingSession {
        let scalarData = try MobileTestPeer.data(fromHex: vector.device_private_scalar_hex)
        let deviceNonce = try Base64URL.decode(vector.device_nonce)
        return PairingSession(
            nodeID: vector.node_id,
            deviceID: vector.device_id,
            mac: vector.mac,
            firmwareVersion: vector.firmware_version,
            sdkToken: sdkToken,
            clock: { clock.current() },
            generateKey: {
                // Vector private scalar is validated once in tests.
                (try? P256.KeyAgreement.PrivateKey(rawRepresentation: scalarData))
                    ?? P256.KeyAgreement.PrivateKey()
            },
            randomBytes: { _ in deviceNonce }
        )
    }

    private func makeHello(vector: PairingVector, overrides: [String: JSONValue] = [:]) -> [String: JSONValue] {
        var msg: [String: JSONValue] = [
            "action": .string("pairing_client_hello"),
            "version": .int(5),
            "pairing_auth": .string("none"),
            "pairing_policy": .string("confirm_app"),
            "mobile_pub": .string(vector.mobile_pub),
            "mobile_nonce": .string(vector.mobile_nonce),
        ]
        for (k, v) in overrides {
            msg[k] = v
        }
        return msg
    }

    private func makeClientFinishedRecord(vector: PairingVector) -> [String: JSONValue] {
        [
            "action": .string("pairing_encrypted"),
            "session_id": .string(vector.session_id),
            "counter": .string("0"),
            "ciphertext": .string(vector.client_finished_ciphertext),
            "tag": .string(vector.client_finished_tag),
        ]
    }

    // MARK: - Vector Conformance

    func testAllVectorsMatchTranscriptECDHKeysAndClientFinished() throws {
        let vectors = try Self.loadVectors()
        XCTAssertGreaterThanOrEqual(vectors.count, 4)

        for vector in vectors {
            // P-256 key generation and ECDH agreement check.
            let mobilePriv = try P256.KeyAgreement.PrivateKey(
                rawRepresentation: try MobileTestPeer.data(fromHex: vector.mobile_private_scalar_hex)
            )
            let devicePriv = try P256.KeyAgreement.PrivateKey(
                rawRepresentation: try MobileTestPeer.data(fromHex: vector.device_private_scalar_hex)
            )
            XCTAssertEqual(Base64URL.encode(mobilePriv.publicKey.x963Representation), vector.mobile_pub, vector.name)
            XCTAssertEqual(Base64URL.encode(devicePriv.publicKey.x963Representation), vector.device_pub, vector.name)

            let ecdh = try devicePriv.sharedSecretFromKeyAgreement(with: mobilePriv.publicKey)
            let ecdhHex = ecdh.withUnsafeBytes { Data($0).map { String(format: "%02x", $0) }.joined() }
            XCTAssertEqual(ecdhHex, vector.ecdh_secret_hex, vector.name)

            // 18-line canonical transcript check.
            let transcript = try PairingV5.buildTranscript(
                community: vector.community,
                authEpoch: vector.pairing_auth_epoch,
                policy: vector.pairing_policy,
                deviceID: vector.device_id,
                nodeID: vector.node_id,
                mac: vector.mac,
                firmwareVersion: vector.firmware_version,
                mobilePub: vector.mobile_pub,
                devicePub: vector.device_pub,
                mobileNonce: vector.mobile_nonce,
                deviceNonce: vector.device_nonce
            )
            XCTAssertEqual(transcript, vector.transcript, vector.name)

            let transcriptHash = Data(SHA256.hash(data: Data(transcript.utf8)))
            XCTAssertEqual(Base64URL.encode(transcriptHash), vector.transcript_hash, vector.name)

            // HKDF key schedule and session ID check.
            let derived = PairingV5.deriveSessionKeys(
                ecdhSecret: try MobileTestPeer.data(fromHex: vector.ecdh_secret_hex),
                mobileNonce: try Base64URL.decode(vector.mobile_nonce),
                deviceNonce: try Base64URL.decode(vector.device_nonce),
                transcriptHash: transcriptHash
            )
            XCTAssertEqual(derived.sessionSecret.hexString, vector.session_secret_hex, vector.name)
            XCTAssertEqual(derived.mobileToDeviceKey.hexString, vector.mobile_tx_key_hex, vector.name)
            XCTAssertEqual(derived.deviceToMobileKey.hexString, vector.mobile_rx_key_hex, vector.name)
            XCTAssertEqual(Base64URL.encode(derived.sessionID), vector.session_id, vector.name)

            // AAD and AES-256-GCM decryption of client_finished vector.
            let aad = PairingV5.recordAAD(
                sessionIDB64: vector.session_id,
                direction: PairingV5.directionMobileToDevice,
                counter: 0
            )
            XCTAssertEqual(String(data: aad, encoding: .utf8), vector.client_finished_aad, vector.name)

            let nonce = try AES.GCM.Nonce(
                data: PairingV5.recordNonce(direction: PairingV5.directionMobileToDevice, counter: 0)
            )
            let box = try AES.GCM.SealedBox(
                nonce: nonce,
                ciphertext: try Base64URL.decode(vector.client_finished_ciphertext),
                tag: try Base64URL.decode(vector.client_finished_tag)
            )
            let plain = try AES.GCM.open(
                box,
                using: SymmetricKey(data: derived.mobileToDeviceKey),
                authenticating: aad
            )
            XCTAssertEqual(String(data: plain, encoding: .utf8), vector.client_finished_plaintext, vector.name)
        }
    }

    func testFullAppConfirmedHandshakeAndSDKToken() throws {
        let vector = try appVector()
        let token = "mgst_" + String(repeating: "A", count: 43)
        let device = try makeDevice(vector: vector, sdkToken: token)

        let ready = try device.handleHello(makeHello(vector: vector))
        XCTAssertEqual(ready["type"]?.stringValue, "pairing_ready")
        XCTAssertEqual(ready["device_pub"]?.stringValue, vector.device_pub)
        XCTAssertEqual(ready["device_nonce"]?.stringValue, vector.device_nonce)
        XCTAssertEqual(ready["transcript_hash"]?.stringValue, vector.transcript_hash)
        XCTAssertEqual(ready["session_id"]?.stringValue, vector.session_id)
        XCTAssertEqual(device.state, .waitClientFinished)

        let plaintext = try device.decrypt(makeClientFinishedRecord(vector: vector))
        XCTAssertEqual(plaintext, vector.client_finished_plaintext)
        let decoded = try XCTUnwrap(CompactJSON.decodeObject(Data(plaintext.utf8)))
        let generation = device.handleClientFinished(decoded)
        XCTAssertNotEqual(generation, 0)
        XCTAssertTrue(device.confirmed)

        let mobile = try MobileTestPeer(vector: vector)
        mobile.txCounter = 1

        let confirmedEnv = try XCTUnwrap(device.encryptStatus("pairing_confirmed", generation: generation))
        XCTAssertEqual(confirmedEnv["counter"]?.stringValue, "0")
        let confirmedPlain = try mobile.open(confirmedEnv)
        XCTAssertEqual(confirmedPlain["type"]?.stringValue, "status")
        XCTAssertEqual(confirmedPlain["status"]?.stringValue, "pairing_confirmed")
        XCTAssertEqual(confirmedPlain["sdk_token"]?.stringValue, token)

        let connectingEnv = try XCTUnwrap(device.encryptStatus("wifi_connecting", generation: generation))
        XCTAssertEqual(connectingEnv["counter"]?.stringValue, "1")
        let connectingPlain = try mobile.open(connectingEnv)
        XCTAssertNil(connectingPlain["sdk_token"])
        XCTAssertEqual(connectingPlain["status"]?.stringValue, "wifi_connecting")

        let scanPlain = try device.decrypt(try mobile.seal(["action": .string("wifi_scan")]))
        XCTAssertEqual(CompactJSON.decodeObject(Data(scanPlain.utf8))?["action"]?.stringValue, "wifi_scan")
    }

    func testInvalidHelloRejectedAndLeavesSessionIdle() throws {
        let vector = try appVector()
        let invalidOverrides: [[String: JSONValue]] = [
            ["version": .int(4)],
            ["version": .string("5")],
            ["version": .bool(true)],
            ["pairing_auth": .string("fleet_ecdsa_p256_v1")],
            ["pairing_policy": .string("confirm_press")],
            ["pairing_policy": .null],
            ["mobile_pub": .string("")],
            ["mobile_pub": .string(Base64URL.encode(Data([0x04]) + Data(repeating: 0, count: 64)))],
            ["mobile_pub": .string(Base64URL.encode(Data([0x02]) + Data(repeating: 0, count: 32)))],
            ["mobile_pub": .string(vector.mobile_pub + "=")],
            ["mobile_nonce": .string(Base64URL.encode(Data(repeating: 0, count: 15)))],
            ["mobile_nonce": .int(7)],
        ]

        for override in invalidOverrides {
            let device = try makeDevice(vector: vector)
            XCTAssertThrowsError(try device.handleHello(makeHello(vector: vector, overrides: override))) { error in
                XCTAssertEqual(error as? PairingError, PairingError.invalidHello)
            }
            XCTAssertEqual(device.state, .idle)
        }
    }

    func testDecryptFailuresReplayCountersAndTimeouts() throws {
        let vector = try appVector()
        let clock = MutableClock()
        let device = try makeDevice(vector: vector, clock: clock)
        _ = try device.handleHello(makeHello(vector: vector))
        _ = try device.decrypt(makeClientFinishedRecord(vector: vector))
        let gen = device.handleClientFinished(["action": .string("pairing_client_finished")])
        XCTAssertNotEqual(gen, 0)

        let mobile = try MobileTestPeer(vector: vector)
        mobile.txCounter = 1
        let rec1 = try mobile.seal(["action": .string("wifi_scan")])
        _ = try device.decrypt(rec1)

        // Replay clears session.
        XCTAssertThrowsError(try device.decrypt(rec1)) { error in
            XCTAssertEqual(error as? PairingError, PairingError.decryptFailed)
        }
        XCTAssertEqual(device.state, .idle)

        // Malformed counters rejected.
        for bad in ["-1", "+1", " 1", "1.0", "", "18446744073709551616"] {
            XCTAssertThrowsError(try PairingV5.parseCounter(bad))
        }

        // Ciphertext max length 16384 chars enforced.
        let oversize = String(repeating: "A", count: PairingV5.maxCiphertextBase64Chars + 4)
        XCTAssertThrowsError(try Base64URL.decode(oversize, maxChars: PairingV5.maxCiphertextBase64Chars))

        // Confirmed session timeout preserves generation for expiration detection.
        let timedClock = MutableClock()
        let timed = try makeDevice(vector: vector, clock: timedClock)
        _ = try timed.handleHello(makeHello(vector: vector))
        _ = try timed.decrypt(makeClientFinishedRecord(vector: vector))
        let timedGen = timed.handleClientFinished(["action": .string("pairing_client_finished")])
        timedClock.now += 119
        XCTAssertTrue(timed.confirmed)
        timedClock.now += 2
        XCTAssertFalse(timed.confirmed)
        XCTAssertNil(timed.encryptStatus("wifi_connected"))
        XCTAssertTrue(timed.isCurrent(generation: timedGen))
    }

    func testBase64URLStrictValidation() throws {
        for bad in ["", "a", "ab=c", "ab+c", "ab/c", "a b"] {
            XCTAssertThrowsError(try Base64URL.decode(bad), "Should reject \(bad)")
        }
        XCTAssertEqual(Base64URL.encode(Data([0xFB, 0xFF])), "-_8")
        XCTAssertEqual(try Base64URL.decode("-_8"), Data([0xFB, 0xFF]))
    }
}

private extension Data {
    var hexString: String {
        map { String(format: "%02x", $0) }.joined()
    }
}
