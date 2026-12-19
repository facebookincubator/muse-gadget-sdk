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
import MuseGadgetKit
import XCTest
@testable import MuseGadget

// MARK: - Test Doubles

private final class InMemoryTokenStore: GadgetTokenStoring, @unchecked Sendable {
    private let lock = NSLock()
    private var storedToken: SDKToken?
    var shouldFailSave = false
    var shouldFailClear = false

    init(token: SDKToken? = nil) {
        self.storedToken = token
    }

    func loadSDKToken() throws -> SDKToken? {
        lock.lock()
        defer { lock.unlock() }
        return storedToken
    }

    func saveSDKToken(_ token: SDKToken) throws {
        lock.lock()
        defer { lock.unlock() }
        if shouldFailSave {
            throw SDKTokenStoreError.keychainFailure(errSecIO)
        }
        storedToken = token
    }

    func clearSDKToken() throws {
        lock.lock()
        defer { lock.unlock() }
        if shouldFailClear {
            throw SDKTokenStoreError.keychainFailure(errSecIO)
        }
        storedToken = nil
    }
}

private final class MockGadgetService: GadgetServiceProtocol, @unchecked Sendable {
    private let lock = NSLock()
    private var delegateStorage: (any GadgetServiceDelegate)?
    private var identityStorage: GadgetIdentity
    private var sdkTokenStorage: SDKToken?
    private var snapshotStorage: GadgetServiceSnapshot

    var nextPairingOutcome: SetupOutcome = .cancelled
    private(set) var startCallCount = 0
    private(set) var stopCallCount = 0
    private(set) var stopAndWaitCallCount = 0
    private(set) var cancelPairingCallCount = 0
    private(set) var unpairCallCount = 0
    private(set) var pairingForceFlags: [Bool] = []

    init(
        mac: String = "02:ab:cd:ef:12:34",
        pairedNodeID: String? = nil,
        isPaired: Bool = false,
        sdkToken: SDKToken? = nil,
        state: GadgetServiceState? = nil,
        museName: String? = nil,
        vmName: String? = nil
    ) {
        let initialIdentity = GadgetIdentity(mac: mac, pairedNodeID: pairedNodeID)
        self.identityStorage = initialIdentity
        self.sdkTokenStorage = sdkToken
        self.snapshotStorage = GadgetServiceSnapshot(
            state: state ?? (isPaired ? .idle : .unpaired),
            isPaired: isPaired,
            nodeID: initialIdentity.nodeID,
            bleName: initialIdentity.bleName,
            museName: museName,
            vmName: vmName,
            sdkTokenFingerprint: SDKToken.fingerprint(of: sdkToken)
        )
    }

    var snapshot: GadgetServiceSnapshot {
        lock.withLock { snapshotStorage }
    }

    var delegate: (any GadgetServiceDelegate)? {
        get { lock.withLock { delegateStorage } }
        set { lock.withLock { delegateStorage = newValue } }
    }

    var identity: GadgetIdentity {
        lock.withLock { identityStorage }
    }

    var sdkToken: SDKToken? {
        lock.withLock { sdkTokenStorage }
    }

    func publishSnapshot(_ newSnapshot: GadgetServiceSnapshot) {
        let currentDelegate: (any GadgetServiceDelegate)? = lock.withLock {
            snapshotStorage = newSnapshot
            return delegateStorage
        }
        currentDelegate?.gadgetService(self, didUpdateSnapshot: newSnapshot)
    }

    func setSDKToken(_ token: SDKToken?) {
        let updated: GadgetServiceSnapshot = lock.withLock {
            sdkTokenStorage = token
            snapshotStorage = GadgetServiceSnapshot(
                state: snapshotStorage.state,
                isPaired: snapshotStorage.isPaired,
                nodeID: snapshotStorage.nodeID,
                bleName: snapshotStorage.bleName,
                museName: snapshotStorage.museName,
                vmName: snapshotStorage.vmName,
                sdkTokenFingerprint: SDKToken.fingerprint(of: token),
                bluetoothState: snapshotStorage.bluetoothState,
                lastError: snapshotStorage.lastError
            )
            return snapshotStorage
        }
        delegate?.gadgetService(self, didUpdateSnapshot: updated)
    }

    func start() {
        let updated: GadgetServiceSnapshot = lock.withLock {
            startCallCount += 1
            if snapshotStorage.isPaired {
                snapshotStorage = GadgetServiceSnapshot(
                    state: .connecting(vmName: snapshotStorage.vmName),
                    isPaired: true,
                    nodeID: snapshotStorage.nodeID,
                    bleName: snapshotStorage.bleName,
                    museName: snapshotStorage.museName,
                    vmName: snapshotStorage.vmName,
                    sdkTokenFingerprint: snapshotStorage.sdkTokenFingerprint,
                    bluetoothState: snapshotStorage.bluetoothState,
                    lastError: nil
                )
            }
            return snapshotStorage
        }
        delegate?.gadgetService(self, didUpdateSnapshot: updated)
    }

    func stop() {
        lock.withLock {
            stopCallCount += 1
        }
    }

    func stopAndWait() async {
        let updated: GadgetServiceSnapshot = lock.withLock {
            stopAndWaitCallCount += 1
            snapshotStorage = GadgetServiceSnapshot(
                state: snapshotStorage.isPaired ? .idle : .unpaired,
                isPaired: snapshotStorage.isPaired,
                nodeID: snapshotStorage.nodeID,
                bleName: snapshotStorage.bleName,
                museName: nil,
                vmName: nil,
                sdkTokenFingerprint: snapshotStorage.sdkTokenFingerprint,
                bluetoothState: snapshotStorage.bluetoothState,
                lastError: nil
            )
            return snapshotStorage
        }
        delegate?.gadgetService(self, didUpdateSnapshot: updated)
    }

    func startPairing(force: Bool) async -> SetupOutcome {
        let outcome: SetupOutcome = lock.withLock {
            pairingForceFlags.append(force)
            return nextPairingOutcome
        }

        switch outcome {
        case .paired(let credentials):
            let updated: GadgetServiceSnapshot = lock.withLock {
                let pairedNode = credentials.nodeID.isEmpty ? nil : credentials.nodeID
                identityStorage = identityStorage.withPairedNodeID(pairedNode)
                snapshotStorage = GadgetServiceSnapshot(
                    state: .idle,
                    isPaired: true,
                    nodeID: identityStorage.nodeID,
                    bleName: identityStorage.bleName,
                    museName: nil,
                    vmName: nil,
                    sdkTokenFingerprint: SDKToken.fingerprint(of: sdkTokenStorage),
                    bluetoothState: .poweredOn,
                    lastError: nil
                )
                return snapshotStorage
            }
            delegate?.gadgetService(self, didUpdateSnapshot: updated)
        case .cancelled, .windowClosed, .alreadyPaired:
            let updated: GadgetServiceSnapshot = lock.withLock {
                snapshotStorage = GadgetServiceSnapshot(
                    state: snapshotStorage.isPaired ? .idle : .unpaired,
                    isPaired: snapshotStorage.isPaired,
                    nodeID: snapshotStorage.nodeID,
                    bleName: snapshotStorage.bleName,
                    museName: snapshotStorage.museName,
                    vmName: snapshotStorage.vmName,
                    sdkTokenFingerprint: snapshotStorage.sdkTokenFingerprint,
                    bluetoothState: snapshotStorage.bluetoothState,
                    lastError: snapshotStorage.lastError
                )
                return snapshotStorage
            }
            delegate?.gadgetService(self, didUpdateSnapshot: updated)
        case .invalidSDKToken(let reason), .failed(let reason):
            let updated: GadgetServiceSnapshot = lock.withLock {
                snapshotStorage = GadgetServiceSnapshot(
                    state: snapshotStorage.isPaired ? .idle : .unpaired,
                    isPaired: snapshotStorage.isPaired,
                    nodeID: snapshotStorage.nodeID,
                    bleName: snapshotStorage.bleName,
                    museName: snapshotStorage.museName,
                    vmName: snapshotStorage.vmName,
                    sdkTokenFingerprint: snapshotStorage.sdkTokenFingerprint,
                    bluetoothState: snapshotStorage.bluetoothState,
                    lastError: reason
                )
                return snapshotStorage
            }
            delegate?.gadgetService(self, didUpdateSnapshot: updated)
        }

        delegate?.gadgetService(self, didCompletePairing: outcome)
        return outcome
    }

    func cancelPairing() {
        lock.withLock {
            cancelPairingCallCount += 1
        }
    }

    func unpair() async {
        let updated: GadgetServiceSnapshot = lock.withLock {
            unpairCallCount += 1
            identityStorage = identityStorage.withPairedNodeID(nil)
            snapshotStorage = GadgetServiceSnapshot(
                state: .unpaired,
                isPaired: false,
                nodeID: identityStorage.nodeID,
                bleName: identityStorage.bleName,
                museName: nil,
                vmName: nil,
                sdkTokenFingerprint: SDKToken.fingerprint(of: sdkTokenStorage),
                bluetoothState: snapshotStorage.bluetoothState,
                lastError: nil
            )
            return snapshotStorage
        }
        delegate?.gadgetService(self, didUpdateSnapshot: updated)
    }
}

// MARK: - GadgetViewModelTests

@MainActor
final class GadgetViewModelTests: XCTestCase {
    // Valid 48-character SDK token: "mgst_" + 42 URL-safe chars + valid trailing char ('A').
    private let sampleRawToken = "mgst_ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmno0A"

    private func makeSampleCredentials(
        nodeID: String = "gadget-99aabb",
        pairingID: String = "pair-001"
    ) -> PairingCredentials {
        PairingCredentials(
            accessToken: "device-access-secret-value",
            refreshToken: "device-refresh-secret-value",
            tokenType: "device",
            username: "alex",
            apiURL: MuseGadgetConstants.defaultAPIURL,
            noiseHost: MuseGadgetConstants.defaultNoiseHost,
            nodeID: nodeID,
            preferredVMID: "vm-01",
            sdkTokenHint: String(sampleRawToken.prefix(12)),
            pairingID: pairingID
        )
    }

    private func assertRawTokenNeverExposed(
        in viewModel: GadgetViewModel,
        rawToken: String,
        file: StaticString = #filePath,
        line: UInt = #line
    ) {
        XCTAssertFalse(
            viewModel.sdkTokenFingerprint.contains(rawToken),
            "Fingerprint must never contain the raw SDK token.",
            file: file,
            line: line
        )
        XCTAssertFalse(
            viewModel.sdkTokenFingerprint.contains("mgst_"),
            "Fingerprint must never contain the mgst_ prefix.",
            file: file,
            line: line
        )
        XCTAssertFalse(
            viewModel.status.subtitle.contains(rawToken),
            "Status subtitle must never contain the raw SDK token.",
            file: file,
            line: line
        )
        if let error = viewModel.lastErrorMessage {
            XCTAssertFalse(
                error.contains(rawToken),
                "Error message must never contain the raw SDK token.",
                file: file,
                line: line
            )
            XCTAssertFalse(
                error.contains("mgst_"),
                "Error message must never contain the mgst_ prefix.",
                file: file,
                line: line
            )
        }
        for entry in viewModel.logs {
            XCTAssertFalse(
                entry.message.contains(rawToken),
                "Log entry must never contain the raw SDK token: \(entry.message)",
                file: file,
                line: line
            )
            XCTAssertFalse(
                entry.message.contains("mgst_"),
                "Log entry must never contain the mgst_ prefix: \(entry.message)",
                file: file,
                line: line
            )
        }
    }

    func testInitialUnpairedLoadShowsIdentityAndNoToken() {
        let tokenStore = InMemoryTokenStore()
        let service = MockGadgetService(mac: "02:ab:cd:ef:12:34", isPaired: false)
        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)

        viewModel.loadInitialState()

        XCTAssertEqual(viewModel.status, .unpaired)
        XCTAssertFalse(viewModel.isPaired)
        XCTAssertFalse(viewModel.hasSDKToken)
        XCTAssertEqual(viewModel.sdkTokenFingerprint, "none")
        XCTAssertEqual(viewModel.bleName, "MuseGadgetEF1234")
        XCTAssertEqual(viewModel.nodeID, "gadget-ef1234")
        XCTAssertFalse(viewModel.canStartPairing)
        XCTAssertEqual(service.startCallCount, 0)
    }

    func testInitialPairedLoadStartsServiceAutomatically() throws {
        let token = try SDKToken(rawValue: sampleRawToken)
        let tokenStore = InMemoryTokenStore(token: token)
        let service = MockGadgetService(
            mac: "02:ab:cd:ef:12:34",
            pairedNodeID: "gadget-ef1234",
            isPaired: true,
            sdkToken: token
        )
        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)

        viewModel.loadInitialState()

        XCTAssertTrue(viewModel.isPaired)
        XCTAssertTrue(viewModel.hasSDKToken)
        XCTAssertEqual(viewModel.sdkTokenFingerprint, token.fingerprint)
        XCTAssertEqual(service.startCallCount, 1)
        assertRawTokenNeverExposed(in: viewModel, rawToken: sampleRawToken)
    }

    func testSaveAndClearSDKTokenShowsOnlyRedactedFingerprint() throws {
        let expectedToken = try SDKToken(rawValue: sampleRawToken)
        let tokenStore = InMemoryTokenStore()
        let service = MockGadgetService()
        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)

        viewModel.sdkTokenInput = "  \(sampleRawToken)\n"
        viewModel.saveSDKToken()

        XCTAssertTrue(viewModel.hasSDKToken)
        XCTAssertEqual(viewModel.sdkTokenFingerprint, expectedToken.fingerprint)
        XCTAssertEqual(viewModel.sdkTokenInput, "")
        XCTAssertNil(viewModel.tokenValidationError)
        XCTAssertEqual(try tokenStore.loadSDKToken(), expectedToken)
        XCTAssertEqual(service.sdkToken, expectedToken)
        assertRawTokenNeverExposed(in: viewModel, rawToken: sampleRawToken)

        // Verify redaction when an error or log attempts to embed secrets.
        viewModel.applySnapshot(
            GadgetServiceSnapshot(
                state: .idle,
                isPaired: false,
                nodeID: "gadget-ef1234",
                bleName: "MuseGadgetEF1234",
                sdkTokenFingerprint: expectedToken.fingerprint,
                lastError: "Auth failed for \(sampleRawToken) Bearer secret999"
            )
        )
        viewModel.appendLog(.warning, category: "test", message: "Leaked \(sampleRawToken)")
        assertRawTokenNeverExposed(in: viewModel, rawToken: sampleRawToken)
        XCTAssertTrue(viewModel.lastErrorMessage?.contains("<redacted>") == true)

        viewModel.clearSDKToken()
        XCTAssertFalse(viewModel.hasSDKToken)
        XCTAssertEqual(viewModel.sdkTokenFingerprint, "none")
        XCTAssertNil(try tokenStore.loadSDKToken())
        XCTAssertNil(service.sdkToken)
        assertRawTokenNeverExposed(in: viewModel, rawToken: sampleRawToken)
    }

    func testSaveInvalidSDKTokenRejectsInputWithoutLoggingSecret() {
        let invalidToken = "mgst_not_a_valid_token_value"
        let tokenStore = InMemoryTokenStore()
        let service = MockGadgetService()
        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)

        viewModel.sdkTokenInput = invalidToken
        viewModel.saveSDKToken()

        XCTAssertFalse(viewModel.hasSDKToken)
        XCTAssertEqual(viewModel.sdkTokenFingerprint, "none")
        XCTAssertNotNil(viewModel.tokenValidationError)
        assertRawTokenNeverExposed(in: viewModel, rawToken: invalidToken)
    }

    func testPairingSuccessStartsSessionAndDisplaysMuseAndVMNames() async throws {
        let token = try SDKToken(rawValue: sampleRawToken)
        let credentials = makeSampleCredentials(nodeID: "gadget-778899")
        let tokenStore = InMemoryTokenStore(token: token)
        let service = MockGadgetService(mac: "02:11:22:33:44:55", isPaired: false, sdkToken: token)
        service.nextPairingOutcome = .paired(credentials)

        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)
        viewModel.loadInitialState()
        XCTAssertTrue(viewModel.canStartPairing)

        let outcome = await viewModel.performPairing(forceRepair: false)

        XCTAssertEqual(outcome, .paired(credentials))
        XCTAssertEqual(service.pairingForceFlags, [false])
        XCTAssertEqual(service.startCallCount, 1)
        XCTAssertTrue(viewModel.isPaired)
        XCTAssertEqual(viewModel.nodeID, "gadget-778899")

        viewModel.applySnapshot(
            GadgetServiceSnapshot(
                state: .connected(museName: "Aria", vmName: "Studio VM"),
                isPaired: true,
                nodeID: "gadget-778899",
                bleName: "MuseGadget334455",
                museName: "Aria",
                vmName: "Studio VM",
                sdkTokenFingerprint: token.fingerprint,
                bluetoothState: .poweredOn
            )
        )

        XCTAssertEqual(viewModel.status, .connected)
        XCTAssertEqual(viewModel.museDisplayName, "Aria")
        XCTAssertEqual(viewModel.activeVMName, "Studio VM")
        XCTAssertTrue(viewModel.isSessionActive)

        viewModel.applySnapshot(
            GadgetServiceSnapshot(
                state: .reconnecting(delaySeconds: 4.0, reason: "Socket closed"),
                isPaired: true,
                nodeID: "gadget-778899",
                bleName: "MuseGadget334455",
                museName: "Aria",
                vmName: "Studio VM",
                sdkTokenFingerprint: token.fingerprint
            )
        )
        XCTAssertEqual(viewModel.status, .reconnecting)
        assertRawTokenNeverExposed(in: viewModel, rawToken: sampleRawToken)
    }

    func testPairAgainUsesForceFlagAndReplacesNodeID() async throws {
        let token = try SDKToken(rawValue: sampleRawToken)
        let newCreds = makeSampleCredentials(nodeID: "gadget-222222", pairingID: "pair-new")
        let tokenStore = InMemoryTokenStore(token: token)
        let service = MockGadgetService(
            mac: "02:11:22:33:44:55",
            pairedNodeID: "gadget-111111",
            isPaired: true,
            sdkToken: token,
            state: .connected(museName: "Old Muse", vmName: "Old VM"),
            museName: "Old Muse",
            vmName: "Old VM"
        )
        service.nextPairingOutcome = .paired(newCreds)

        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)
        let outcome = await viewModel.performPairing(forceRepair: true)

        XCTAssertEqual(outcome, .paired(newCreds))
        XCTAssertEqual(service.pairingForceFlags, [true])
        XCTAssertTrue(viewModel.isPaired)
        XCTAssertEqual(viewModel.nodeID, "gadget-222222")
        XCTAssertNil(viewModel.museDisplayName)
        XCTAssertNil(viewModel.activeVMName)
        XCTAssertGreaterThanOrEqual(service.startCallCount, 1)
    }

    func testCancelledPairAgainKeepsExistingPairedState() async throws {
        let token = try SDKToken(rawValue: sampleRawToken)
        let tokenStore = InMemoryTokenStore(token: token)
        let service = MockGadgetService(
            mac: "02:11:22:33:44:55",
            pairedNodeID: "gadget-111111",
            isPaired: true,
            sdkToken: token,
            state: .idle
        )
        service.nextPairingOutcome = .cancelled

        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)
        let outcome = await viewModel.performPairing(forceRepair: true)

        XCTAssertEqual(outcome, .cancelled)
        XCTAssertTrue(viewModel.isPaired)
        XCTAssertEqual(viewModel.nodeID, "gadget-111111")
        XCTAssertEqual(viewModel.status, .disconnected)
    }

    func testUnpairClearsPairedStateAndPreservesStableMACAndSDKToken() async throws {
        let token = try SDKToken(rawValue: sampleRawToken)
        let tokenStore = InMemoryTokenStore(token: token)
        let service = MockGadgetService(
            mac: "02:aa:bb:cc:dd:ee",
            pairedNodeID: "gadget-999999",
            isPaired: true,
            sdkToken: token,
            state: .connected(museName: "Aria", vmName: "Home VM"),
            museName: "Aria",
            vmName: "Home VM"
        )

        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)
        XCTAssertEqual(viewModel.status, .connected)
        XCTAssertEqual(viewModel.nodeID, "gadget-999999")

        await viewModel.performUnpair()

        XCTAssertEqual(service.unpairCallCount, 1)
        XCTAssertFalse(viewModel.isPaired)
        XCTAssertEqual(viewModel.status, .unpaired)
        XCTAssertNil(viewModel.museDisplayName)
        XCTAssertNil(viewModel.activeVMName)
        XCTAssertEqual(viewModel.bleName, "MuseGadgetCCDDEE")
        XCTAssertEqual(viewModel.nodeID, "gadget-ccddee")
        XCTAssertTrue(viewModel.hasSDKToken)
        XCTAssertEqual(viewModel.sdkTokenFingerprint, token.fingerprint)
    }

    func testInvalidSDKTokenOutcomeSetsErrorStatusAndRedactsToken() async throws {
        let token = try SDKToken(rawValue: sampleRawToken)
        let tokenStore = InMemoryTokenStore(token: token)
        let service = MockGadgetService(isPaired: false, sdkToken: token)
        service.nextPairingOutcome = .invalidSDKToken("Rejected \(sampleRawToken)")

        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)
        let outcome = await viewModel.performPairing(forceRepair: false)

        XCTAssertEqual(outcome, .invalidSDKToken("Rejected \(sampleRawToken)"))
        XCTAssertEqual(viewModel.status, .error("SDK token rejected."))
        XCTAssertNotNil(viewModel.lastErrorMessage)
        assertRawTokenNeverExposed(in: viewModel, rawToken: sampleRawToken)
    }

    func testDisconnectCallsStopAndWaitAndUpdatesStatus() async throws {
        let token = try SDKToken(rawValue: sampleRawToken)
        let tokenStore = InMemoryTokenStore(token: token)
        let service = MockGadgetService(
            isPaired: true,
            sdkToken: token,
            state: .connected(museName: "Aria", vmName: "Studio VM"),
            museName: "Aria",
            vmName: "Studio VM"
        )

        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)
        XCTAssertEqual(viewModel.status, .connected)

        await viewModel.performDisconnect()

        XCTAssertEqual(service.stopAndWaitCallCount, 1)
        XCTAssertEqual(viewModel.status, .disconnected)
        XCTAssertNil(viewModel.museDisplayName)
        XCTAssertNil(viewModel.activeVMName)
    }

    func testBoundedLogListEnforcesCapAndSupportsClear() {
        let tokenStore = InMemoryTokenStore()
        let service = MockGadgetService()
        let viewModel = GadgetViewModel(
            service: service,
            tokenStore: tokenStore,
            maxLogEntries: 3
        )

        for index in 1...5 {
            viewModel.appendLog(.info, category: "test", message: "Event \(index)")
        }

        XCTAssertEqual(viewModel.logs.count, 3)
        XCTAssertEqual(viewModel.logs.map(\.message), ["Event 5", "Event 4", "Event 3"])

        viewModel.clearLogs()
        XCTAssertTrue(viewModel.logs.isEmpty)
    }

    func testCancelPairingForwardsToServiceAndConnectGuardsUnpairedState() {
        let tokenStore = InMemoryTokenStore()
        let service = MockGadgetService(isPaired: false)
        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)

        viewModel.connect()
        XCTAssertEqual(service.startCallCount, 0)

        viewModel.cancelPairing()
        XCTAssertEqual(service.cancelPairingCallCount, 1)
    }

    func testRedactForDisplayScrubsSDKTokensBearerAndTokenFields() {
        let raw = "Header Bearer abc.def-123 token=\(sampleRawToken) partial=mgst_12345 access_token:secretA refresh_token=secretB"
        let safe = GadgetViewModel.redactForDisplay(raw)

        XCTAssertFalse(safe.contains(sampleRawToken))
        XCTAssertFalse(safe.contains("mgst_"))
        XCTAssertFalse(safe.contains("abc.def-123"))
        XCTAssertFalse(safe.contains("secretA"))
        XCTAssertFalse(safe.contains("secretB"))
        XCTAssertTrue(safe.contains("<redacted>"))
    }

    func testCompactFingerprintAndInlineTokenEditorTransitions() throws {
        let secondRawToken = "mgst_ZYXWVUTSRQPONMLKJIHGFEDCBAzyxwvutsrqponml1E"
        let firstToken = try SDKToken(rawValue: sampleRawToken)
        let secondToken = try SDKToken(rawValue: secondRawToken)
        let tokenStore = InMemoryTokenStore()
        let service = MockGadgetService(isPaired: false)
        let viewModel = GadgetViewModel(service: service, tokenStore: tokenStore)

        XCTAssertEqual(viewModel.compactSDKTokenFingerprint, "none")
        XCTAssertFalse(viewModel.isEditingSDKToken)
        XCTAssertTrue(viewModel.statusSubtitle.contains("SDK token"))

        viewModel.sdkTokenInput = sampleRawToken
        viewModel.saveSDKToken()

        XCTAssertTrue(viewModel.hasSDKToken)
        XCTAssertFalse(viewModel.isEditingSDKToken)
        XCTAssertTrue(viewModel.compactSDKTokenFingerprint.hasPrefix("sha256: "))
        XCTAssertEqual(viewModel.compactSDKTokenFingerprint.count, 16)
        XCTAssertFalse(viewModel.compactSDKTokenFingerprint.contains("mgst_"))
        XCTAssertFalse(viewModel.compactSDKTokenFingerprint.contains(sampleRawToken))
        XCTAssertTrue(viewModel.statusSubtitle.contains("Pair with Muse"))

        viewModel.beginEditingSDKToken()
        XCTAssertTrue(viewModel.isEditingSDKToken)
        XCTAssertEqual(viewModel.sdkTokenInput, "")

        // Invalid input during edit keeps editor open and preserves saved token.
        viewModel.sdkTokenInput = "mgst_invalid"
        viewModel.saveSDKToken()
        XCTAssertTrue(viewModel.isEditingSDKToken)
        XCTAssertNotNil(viewModel.tokenValidationError)
        XCTAssertEqual(try tokenStore.loadSDKToken(), firstToken)

        // Cancel collapses editor without modifying saved token.
        viewModel.cancelEditingSDKToken()
        XCTAssertFalse(viewModel.isEditingSDKToken)
        XCTAssertEqual(viewModel.sdkTokenInput, "")
        XCTAssertNil(viewModel.tokenValidationError)
        XCTAssertEqual(try tokenStore.loadSDKToken(), firstToken)

        // Replacing with another valid token collapses editor and updates compact digest.
        viewModel.beginEditingSDKToken()
        viewModel.sdkTokenInput = secondRawToken
        viewModel.saveSDKToken()
        XCTAssertFalse(viewModel.isEditingSDKToken)
        XCTAssertEqual(try tokenStore.loadSDKToken(), secondToken)
        XCTAssertEqual(
            viewModel.compactSDKTokenFingerprint,
            GadgetViewModel.compactFingerprint(from: secondToken.fingerprint)
        )
        assertRawTokenNeverExposed(in: viewModel, rawToken: sampleRawToken)
        assertRawTokenNeverExposed(in: viewModel, rawToken: secondRawToken)

        // Remove clears saved token and collapses editor.
        viewModel.clearSDKToken()
        XCTAssertFalse(viewModel.hasSDKToken)
        XCTAssertFalse(viewModel.isEditingSDKToken)
        XCTAssertEqual(viewModel.compactSDKTokenFingerprint, "none")
    }
}
