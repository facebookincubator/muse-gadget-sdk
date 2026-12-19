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

private struct SetupVectorFile: Decodable {
    let vectors: [SetupVector]
}

private struct SetupVector: Decodable {
    let name: String
    let device_id: String
    let node_id: String
    let mac: String
    let firmware_version: String
    let device_private_scalar_hex: String
    let mobile_pub: String
    let mobile_nonce: String
    let device_nonce: String
    let mobile_tx_key_hex: String
    let mobile_rx_key_hex: String
    let session_id: String
    let client_finished_ciphertext: String
    let client_finished_tag: String
}

private enum CapturedWireMessage: Equatable {
    case json([String: JSONValue])
    case barePlaintext(String)
}

private final class FakeSetupTransport: BLESetupTransport, @unchecked Sendable {
    private let lock = NSLock()
    private let mtuValue: Int
    private let assembler = BLEChunkAssembler()
    private var capturedMessages: [CapturedWireMessage] = []
    private var capturedRawPackets: [[Data]] = []
    private var capturedDisconnects: [TimeInterval] = []
    private var cancelCount = 0

    init(mtu: Int = 185) {
        self.mtuValue = mtu
    }

    func currentMTU() -> Int { mtuValue }

    func sendPackets(_ packets: [Data]) {
        lock.lock()
        defer { lock.unlock() }
        capturedRawPackets.append(packets)
        let maxLen = min(max(mtuValue - 3, 20), BLEFraming.maxPacketBytes)
        for packet in packets {
            XCTAssertLessThanOrEqual(packet.count, maxLen)
            guard let msg = assembler.feed(packet) else { continue }
            if packet.first == BLEFraming.chunkMagic {
                if let decoded = CompactJSON.decodeObject(msg) {
                    capturedMessages.append(.json(decoded))
                }
            } else if let text = String(data: msg, encoding: .utf8) {
                capturedMessages.append(.barePlaintext(text))
            }
        }
    }

    func disconnect(after delay: TimeInterval) {
        lock.lock()
        capturedDisconnects.append(delay)
        lock.unlock()
    }

    func cancelPendingDisconnect() {
        lock.lock()
        cancelCount += 1
        lock.unlock()
    }

    var messages: [CapturedWireMessage] {
        lock.lock()
        defer { lock.unlock() }
        return capturedMessages
    }

    var disconnects: [TimeInterval] {
        lock.lock()
        defer { lock.unlock() }
        return capturedDisconnects
    }

    var cancelDisconnectCount: Int {
        lock.lock()
        defer { lock.unlock() }
        return cancelCount
    }
}

private final class SetupMobilePeer {
    private let txKey: SymmetricKey
    private let rxKey: SymmetricKey
    let sessionID: String
    var txCounter: UInt64 = 0

    init(vector: SetupVector) throws {
        self.txKey = SymmetricKey(data: try Self.hex(vector.mobile_tx_key_hex))
        self.rxKey = SymmetricKey(data: try Self.hex(vector.mobile_rx_key_hex))
        self.sessionID = vector.session_id
    }

    func seal(_ command: [String: JSONValue], counter explicit: UInt64? = nil) throws -> [String: JSONValue] {
        let counter: UInt64
        if let explicit {
            counter = explicit
        } else {
            counter = txCounter
            txCounter += 1
        }
        let json = try XCTUnwrap(CompactJSON.encodeObject(command))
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
        return try XCTUnwrap(CompactJSON.decodeObject(plain))
    }

    static func hex(_ text: String) throws -> Data {
        var bytes: [UInt8] = []
        var idx = text.startIndex
        while idx < text.endIndex {
            let next = text.index(idx, offsetBy: 2)
            bytes.append(try XCTUnwrap(UInt8(text[idx..<next], radix: 16)))
            idx = next
        }
        return Data(bytes)
    }
}

private final class SetupResultBox: @unchecked Sendable {
    private let lock = NSLock()
    private var savedCredentials: [PairingCredentials] = []
    private var completedFlag = false

    func appendSaved(_ creds: PairingCredentials) {
        lock.lock()
        savedCredentials.append(creds)
        lock.unlock()
    }

    func markCompleted() {
        lock.lock()
        completedFlag = true
        lock.unlock()
    }

    var saved: [PairingCredentials] {
        lock.lock()
        defer { lock.unlock() }
        return savedCredentials
    }

    var isCompleted: Bool {
        lock.lock()
        defer { lock.unlock() }
        return completedFlag
    }
}

private final class SetupHarness: @unchecked Sendable {
    let vector: SetupVector
    let transport: FakeSetupTransport
    let network: StaticNetworkStatus
    let pairing: PairingSession
    let controller: SetupController
    let mobile: SetupMobilePeer
    private let results = SetupResultBox()

    init(
        online: Bool = true,
        mtu: Int = 185,
        provision: SetupController.ProvisionHandler? = nil
    ) throws {
        let root = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
        let data = try Data(contentsOf: root.appendingPathComponent("linux/tests/vectors/link_pairing_v5.json"))
        let vectors = try JSONDecoder().decode(SetupVectorFile.self, from: data).vectors
        let vector = try XCTUnwrap(vectors.first(where: { $0.name == "community_app_gadget_v5" }))
        self.vector = vector

        let scalar = try SetupMobilePeer.hex(vector.device_private_scalar_hex)
        let deviceNonce = try Base64URL.decode(vector.device_nonce)
        self.pairing = PairingSession(
            nodeID: vector.node_id,
            deviceID: vector.device_id,
            mac: vector.mac,
            firmwareVersion: vector.firmware_version,
            generateKey: {
                (try? P256.KeyAgreement.PrivateKey(rawRepresentation: scalar))
                    ?? P256.KeyAgreement.PrivateKey()
            },
            randomBytes: { _ in deviceNonce }
        )
        self.transport = FakeSetupTransport(mtu: mtu)
        self.network = StaticNetworkStatus(
            online: online,
            entry: WiFiScanEntry(ssid: "HomeNet", rssi: -40, secure: false)
        )
        self.mobile = try SetupMobilePeer(vector: vector)

        let resultsBox = self.results
        let defaultHandler: SetupController.ProvisionHandler = { creds, commit in
            let ok = commit {
                resultsBox.appendSaved(creds)
                return true
            }
            if !ok {
                throw ProvisionFailed("error_storage")
            }
        }
        self.controller = SetupController(
            pairing: pairing,
            identity: GadgetIdentity(mac: vector.mac),
            version: vector.firmware_version,
            transport: transport,
            network: network,
            provision: provision ?? defaultHandler,
            onComplete: {
                resultsBox.markCompleted()
            }
        )
    }

    var saved: [PairingCredentials] { results.saved }

    var isCompleted: Bool { results.isCompleted }

    func hello(overrides: [String: JSONValue] = [:]) -> [String: JSONValue] {
        var msg: [String: JSONValue] = [
            "action": .string("pairing_client_hello"),
            "version": .int(5),
            "pairing_auth": .string("none"),
            "pairing_policy": .string("confirm_app"),
            "mobile_pub": .string(vector.mobile_pub),
            "mobile_nonce": .string(vector.mobile_nonce),
        ]
        for (k, v) in overrides { msg[k] = v }
        return msg
    }

    func clientFinishedRecord() -> [String: JSONValue] {
        [
            "action": .string("pairing_encrypted"),
            "session_id": .string(vector.session_id),
            "counter": .string("0"),
            "ciphertext": .string(vector.client_finished_ciphertext),
            "tag": .string(vector.client_finished_tag),
        ]
    }

    func send(_ object: [String: JSONValue]) throws {
        let encoded = try XCTUnwrap(CompactJSON.encodeObject(object))
        controller.handleMessage(Data(encoded.utf8))
    }

    func sendEncrypted(_ object: [String: JSONValue]) throws {
        try send(try mobile.seal(object))
    }

    func pair() throws {
        try send(hello())
        try send(clientFinishedRecord())
        mobile.txCounter = 1
    }

    func openedMessages() throws -> [[String: JSONValue]] {
        var out: [[String: JSONValue]] = []
        for item in transport.messages {
            if case .json(let obj) = item, obj["type"]?.stringValue == "pairing_encrypted" {
                out.append(try mobile.open(obj))
            }
        }
        return out
    }

    func statuses() throws -> [String] {
        try openedMessages().compactMap { msg in
            msg["type"]?.stringValue == "status" ? msg["status"]?.stringValue : nil
        }
    }

    func waitForStatus(_ target: String, timeout: TimeInterval = 2.0) throws {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if try statuses().contains(target) {
                return
            }
            Thread.sleep(forTimeInterval: 0.01)
        }
        XCTFail("Timed out waiting for status \(target); got \(try statuses())")
    }

    static let validProvision: [String: JSONValue] = [
        "action": .string("provision_v2"),
        "ssid": .string("HomeNet"),
        "password": .string(""),
        "access_token": .string("device-access"),
        "refresh_token": .string("device-refresh"),
        "token_type": .string("device"),
        "username": .string("someone"),
        "api_url": .string("https://hatch-api.meta.ai"),
        "api_url_v2": .string("https://api.muse.ai"),
        "noise_host": .string("hatch.metaaivm.com"),
    ]
}

final class SetupControllerTests: XCTestCase {
    func testFullSetupFlowAndDeviceInfoAtMinimumMTU() throws {
        let h = try SetupHarness(mtu: 23)
        try h.send(["action": .string("get_device_info")])
        guard case .json(let info) = h.transport.messages.last else {
            return XCTFail("Expected device_info JSON")
        }
        XCTAssertEqual(info["type"]?.stringValue, "device_info")
        XCTAssertEqual(info["node_id"]?.stringValue, "gadget-000001")
        XCTAssertEqual(info["pairing_protocol"]?.intValue, 5)
        XCTAssertEqual(info["network_ready"]?.boolValue, true)

        try h.pair()
        XCTAssertEqual(try h.statuses(), ["pairing_confirmed"])

        try h.sendEncrypted(["action": .string("wifi_scan")])
        let scan = try XCTUnwrap(try h.openedMessages().last)
        XCTAssertEqual(scan["type"]?.stringValue, "wifi_scan_result")
        XCTAssertEqual(scan["networks"]?.arrayValue?.count, 1)

        try h.sendEncrypted(SetupHarness.validProvision)
        try h.waitForStatus("auth_ok")
        XCTAssertEqual(try h.statuses(), ["pairing_confirmed", "wifi_connecting", "wifi_connected", "auth_ok"])
        XCTAssertTrue(h.isCompleted)
        XCTAssertEqual(h.saved.count, 1)
        XCTAssertEqual(h.saved[0].accessToken, "device-access")
        XCTAssertEqual(h.saved[0].apiURLV2, "https://api.muse.ai")
        XCTAssertEqual(h.saved[0].noiseHost, "hatch.metaaivm.com")
    }

    func testUnblockedPlaintextErrorsAreBareUnchunkedUTF8Bytes() throws {
        let h = try SetupHarness()
        try h.send(["action": .string("wifi_scan")])
        try h.send(h.hello(overrides: ["pairing_policy": .string("confirm_press")]))
        XCTAssertEqual(h.transport.messages, [
            .barePlaintext("error_encryption_required"),
            .barePlaintext("error_pairing_invalid_hello"),
        ])
    }

    func testDecryptErrorSuppressedAfterPlaintextBlockedAndDisconnectsAt0Point3s() throws {
        let h = try SetupHarness()
        try h.send(h.hello())
        XCTAssertEqual(h.transport.messages.count, 1)

        // Plaintext sensitive command ignored once pairing started.
        try h.send(["action": .string("wifi_scan")])
        XCTAssertEqual(h.transport.messages.count, 1)

        // Bad counter record triggers decrypt error; error_pairing_decrypt is suppressed, 0.3s disconnect issued.
        var bad = h.clientFinishedRecord()
        bad["counter"] = .string("1")
        try h.send(bad)
        XCTAssertEqual(h.transport.messages.count, 1)
        XCTAssertEqual(h.transport.disconnects, [0.3])
        XCTAssertEqual(h.pairing.state, .idle)
    }

    func testInvalidHostStaysReadyWithoutDisconnectAndAllowsRetry() throws {
        let h = try SetupHarness()
        try h.pair()

        var badProvision = SetupHarness.validProvision
        badProvision["noise_host"] = .string("hatch.metaaivm.com.evil.com")
        try h.sendEncrypted(badProvision)

        XCTAssertEqual(try h.statuses().last, "error_invalid_host")
        XCTAssertEqual(h.pairing.state, .ready)
        XCTAssertTrue(h.transport.disconnects.isEmpty)
        XCTAssertTrue(h.saved.isEmpty)

        // Subsequent valid provision succeeds on the same confirmed session.
        try h.sendEncrypted(SetupHarness.validProvision)
        try h.waitForStatus("auth_ok")
        XCTAssertEqual(h.saved.count, 1)
        XCTAssertEqual(h.saved[0].noiseHost, "hatch.metaaivm.com")
    }

    func testNonStringHostFieldsCoercedToEmptyAndPreferredVMIDSanitized() throws {
        let h = try SetupHarness()
        try h.pair()

        var cmd = SetupHarness.validProvision
        cmd["api_url"] = .array([.string("https://evil.example")])
        cmd["api_url_v2"] = .int(42)
        cmd["noise_host"] = .null
        cmd["preferred_vm_id"] = .string("vm with spaces")
        try h.sendEncrypted(cmd)
        try h.waitForStatus("auth_ok")

        XCTAssertEqual(h.saved[0].apiURL, "")
        XCTAssertEqual(h.saved[0].apiURLV2, "")
        XCTAssertEqual(h.saved[0].noiseHost, "")
        XCTAssertEqual(h.saved[0].preferredVMID, "")
    }

    func testGenerationGuardPreventsStaleProvisionFailureFromDisconnectingNewSession() throws {
        let started = DispatchSemaphore(value: 0)
        let release = DispatchSemaphore(value: 0)
        let h = try SetupHarness(provision: { _, _ in
            started.signal()
            release.wait()
            throw ProvisionFailed("auth_failed")
        })

        try h.pair()
        try h.sendEncrypted(SetupHarness.validProvision)
        XCTAssertEqual(started.wait(timeout: .now() + 2.0), .success)

        // Client disconnects and starts a brand-new session before stale provision finishes.
        h.controller.onDisconnect()
        try h.send(h.hello())
        XCTAssertEqual(h.pairing.state, .waitClientFinished)

        // Now let the stale provision fail.
        release.signal()
        Thread.sleep(forTimeInterval: 0.1)

        // Stale failure must not disconnect the new session or emit status for it.
        XCTAssertTrue(h.transport.disconnects.isEmpty)
        XCTAssertEqual(h.pairing.state, .waitClientFinished)
    }

    func testStopPerformsFullResetAndCancelsPendingDisconnect() throws {
        let h = try SetupHarness()
        h.controller.start()
        try h.pair()
        XCTAssertEqual(h.pairing.state, .ready)

        h.controller.stop()
        XCTAssertEqual(h.pairing.state, .idle)
        XCTAssertGreaterThanOrEqual(h.transport.cancelDisconnectCount, 1)

        // Writes arriving while stopped are ignored.
        let chunks = try BLEFraming.encodeChunks(
            Data(try XCTUnwrap(CompactJSON.encodeObject(h.hello())).utf8),
            mtu: 23
        )
        for chunk in chunks {
            h.controller.onWrite(chunk)
        }
        Thread.sleep(forTimeInterval: 0.05)
        XCTAssertEqual(h.pairing.state, .idle)
    }

    func testOnDisconnectDrainsQueuedInboxMessages() throws {
        let h = try SetupHarness()
        // Enqueue complete writes BEFORE calling start(), then disconnect.
        let helloData = Data(try XCTUnwrap(CompactJSON.encodeObject(h.hello())).utf8)
        for packet in try BLEFraming.encodeChunks(helloData, mtu: 23) {
            h.controller.onWrite(packet)
        }
        h.controller.onDisconnect()

        // Starting the worker after disconnect must find an empty inbox.
        h.controller.start()
        Thread.sleep(forTimeInterval: 0.05)
        h.controller.stop()
        XCTAssertTrue(h.transport.messages.isEmpty)
        XCTAssertEqual(h.pairing.state, .idle)
    }

    func testOfflineRetryAndAuthFailedDisconnect() throws {
        let h = try SetupHarness(online: false)
        try h.pair()
        try h.sendEncrypted(SetupHarness.validProvision)
        try h.waitForStatus("wifi_failed")
        XCTAssertTrue(h.transport.disconnects.isEmpty)

        h.network.setOnline(true)
        try h.sendEncrypted(SetupHarness.validProvision)
        try h.waitForStatus("auth_ok")
        XCTAssertEqual(h.saved.count, 1)

        // Auth failure sends auth_failed and disconnects after 0.5s.
        let failing = try SetupHarness(provision: { _, _ in
            throw ProvisionFailed("auth_failed")
        })
        try failing.pair()
        try failing.sendEncrypted(SetupHarness.validProvision)
        try failing.waitForStatus("auth_failed")
        XCTAssertEqual(failing.transport.disconnects, [0.5])
        XCTAssertFalse(failing.isCompleted)
    }
}
